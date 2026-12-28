#include "nix/fetchers/fetch-to-store.hh"
#include "nix/fetchers/fetchers.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/logging.hh"

#include <boost/unordered/concurrent_flat_map.hpp>

namespace nix {

struct SrcToStore
{
    boost::concurrent_flat_map<
        std::tuple<SourcePath, ContentAddressMethod::Raw, std::string>,
        std::tuple<StorePath, Hash, FetchMode>>
        cache;
};

ref<SrcToStore> fetchers::Settings::createSrcToStore()
{
    return make_ref<SrcToStore>();
}

fetchers::Cache::Key
makeSourcePathToHashCacheKey(std::string_view fingerprint, ContentAddressMethod method, const CanonPath & path)
{
    return fetchers::Cache::Key{
        "sourcePathToHash",
        {{"fingerprint", std::string(fingerprint)}, {"method", std::string{method.render()}}, {"path", path.abs()}}};
}

/**
 * The content address from a `sourcePathToHash` cache entry.
 *
 * @return `std::nullopt` if there is no file type but the method needs
 * one, as in entries written by older versions of Nix.
 */
static std::optional<ContentAddress> caFromCache(const fetchers::Attrs & attrs, ContentAddressMethod method)
{
    std::optional<merkle::Mode> fileType;
    if (method == ContentAddressMethod::Raw::Git) {
        auto s = fetchers::maybeGetStrAttr(attrs, "fileType");
        if (!s)
            return std::nullopt;
        fileType = merkle::parseMode(*s);
    }
    return ContentAddress{
        .method = ContentAddressMethodWithTypeAsNeeded::make(method, fileType),
        .hash = Hash::parseSRI(fetchers::getStrAttr(attrs, "hash")),
    };
}

static fetchers::Attrs caToCache(const ContentAddress & ca)
{
    fetchers::Attrs attrs{{"hash", ca.hash.to_string(HashFormat::SRI, true)}};
    if (auto fileType = ca.method.getFileType())
        attrs.insert_or_assign("fileType", std::string{merkle::renderMode(*fileType)});
    return attrs;
}

StorePath fetchToStore(
    const fetchers::Settings & settings,
    Store & store,
    const SourcePath & path,
    FetchMode mode,
    std::string_view name,
    ContentAddressMethod method,
    PathFilter * filter,
    RepairFlag repair)
{
    return fetchToStore2(settings, store, path, mode, name, method, filter, repair).first;
}

std::pair<StorePath, Hash> fetchToStore2(
    const fetchers::Settings & settings,
    Store & store,
    const SourcePath & path,
    FetchMode mode,
    std::string_view name,
    ContentAddressMethod method,
    PathFilter * filter,
    RepairFlag repair)
{
    auto srcToStoreKey = std::make_tuple(path, method.raw, std::string(name));

    if (!filter) {
        auto dstPathCached = getConcurrent(settings.srcToStore->cache, srcToStoreKey);
        if (dstPathCached && (mode == FetchMode::DryRun || std::get<2>(*dstPathCached) == FetchMode::Copy))
            return std::make_pair(std::get<0>(*dstPathCached), std::get<1>(*dstPathCached));
    }

    std::optional<fetchers::Cache::Key> cacheKey;

    auto [subpath, fingerprint] = filter ? std::pair<CanonPath, std::optional<std::string>>{path.path, std::nullopt}
                                         : path.accessor->getFingerprint(path.path);

    if (fingerprint) {
        cacheKey = makeSourcePathToHashCacheKey(*fingerprint, method, subpath);
        auto res = settings.getCache()->lookup(*cacheKey);
        if (auto ca = res ? caFromCache(*res, method) : std::nullopt) {
            auto & hash = ca->hash;
            auto storePath =
                store.makeFixedOutputPathFromCA(name, ContentAddressWithReferences::fromParts(ca->method, hash, {}));

            /* Add a temproot before the call to isValidPath to prevent accidental GC in case the
               input is cached. Note that this must be done before to avoid races. */
            if (mode != FetchMode::DryRun)
                store.addTempRoot(storePath);

            if (mode == FetchMode::DryRun || store.isValidPath(storePath)) {
                debug(
                    "source path '%s' cache hit in '%s' (hash '%s')",
                    path,
                    store.printStorePath(storePath),
                    hash.to_string(HashFormat::SRI, true));
                settings.srcToStore->cache.insert_or_assign(srcToStoreKey, std::make_tuple(storePath, hash, mode));
                return {storePath, hash};
            }
            debug("source path '%s' not in store", path);
        }
    } else {
        static auto barf = getEnv("_NIX_TEST_BARF_ON_UNCACHEABLE").value_or("") == "1";
        if (barf && !filter)
            throw Error("source path '%s' is uncacheable (filter=%d)", path, (bool) filter);
        debug("source path '%s' is uncacheable", path);
    }

    Activity act(
        *logger,
        lvlChatty,
        actFetchToStore,
        fmt(mode == FetchMode::DryRun ? "hashing '%s'"_fmt : "copying '%s' to the store"_fmt, path),
        std::to_array<Logger::Field>({path.to_string(), (uint64_t) (mode == FetchMode::DryRun)}));

    auto filter2 = filter ? *filter : defaultPathFilter;

    auto [storePath, ca] =
        mode == FetchMode::DryRun
            ? [&]() {
                  // FIXME: we may have already computed this above.
                  auto [storePath, fileType, hash] =
                      store.computeStorePath(name, path, method, HashAlgorithm::SHA256, {}, filter2);
                  ContentAddress ca{
                      .method = ContentAddressMethodWithTypeAsNeeded::forFile(method, fileType),
                      .hash = hash,
                  };
                  debug(
                      "hashed '%s' to '%s' (hash '%s')",
                      path,
                      store.printStorePath(storePath),
                      ca.hash.to_string(HashFormat::SRI, true));
                  return std::make_pair(storePath, ca);
              }()
            : [&]() {
                  // FIXME: ideally addToStore() would return the hash
                  // right away (like computeStorePath()).
                  auto storePath = store.addToStore(name, path, method, HashAlgorithm::SHA256, {}, filter2, repair);
                  auto info = store.queryPathInfo(storePath);
                  assert(info->references.empty());
                  auto ca = [&]() -> ContentAddress {
                      if (method == ContentAddressMethod::Raw::NixArchive)
                          return {
                              .method = ContentAddressMethodWithTypeAsNeeded::NixArchive,
                              .hash = info->narHash,
                          };
                      if (!info->ca || info->ca->method.withoutFileType() != method)
                          throw Error("path '%s' lacks a CA field", store.printStorePath(storePath));
                      return *info->ca;
                  }();
                  printMsg(
                      lvlChatty,
                      "copied source '%s' -> '%s' (hash '%s')",
                      path,
                      store.printStorePath(storePath),
                      ca.hash.to_string(HashFormat::SRI, true));
                  return std::make_pair(storePath, ca);
              }();

    act.result(resFetchToStore, store.printStorePath(storePath));

    if (cacheKey)
        settings.getCache()->upsert(*cacheKey, caToCache(ca));

    if (!filter)
        settings.srcToStore->cache.insert_or_assign(srcToStoreKey, std::make_tuple(storePath, ca.hash, mode));

    return {storePath, ca.hash};
}

} // namespace nix
