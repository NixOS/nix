#include "nix/store/build/worker.hh"
#include "nix/util/logging.hh"
#include "nix/util/signature/local-keys.hh"
#include "nix/util/source-accessor.hh"
#include "nix/store/globals.hh"
#include "nix/store/derived-path.hh"
#include "nix/store/realisation.hh"
#include "nix/store/derivations.hh"
#include "nix/store/derivation/v2/aterm.hh"
#include "nix/store/derivation/v2/convert.hh"
#include "nix/store/derivation/resolution.hh"
#include "nix/store/derivation/v1/aterm.hh"
#include "nix/store/derivation/v1.hh"
#include "nix/store/store-api.hh"
#include "nix/store/build.hh"
#include "nix/store/store-open.hh"
#include "nix/store/outputs-query.hh"
#include "nix/util/util.hh"
#include "nix/store/nar-info-disk-cache.hh"
#include "nix/util/thread-pool.hh"
#include "nix/util/archive.hh"
#include "nix/util/callback.hh"
#include "nix/util/git.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/signals.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/file-system.hh"

#include "store-config-private.hh"

#include <filesystem>
#include <array>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#  include "nix/util/windows-known-folders.hh"
#endif

using json = nlohmann::json;

namespace nix {

void StoreConfig::anchor() {}

void InvalidPath::anchor() {}

void Unsupported::anchor() {}

void InvalidStoreReference::anchor() {}

void StoreConfigBase::anchor() {}

void Builder::anchor() {}

static std::string canonStoreDir(std::string path)
{
    if (path.empty() || path[0] != '/')
        throw UsageError("store directory path \"%s\" is not an absolute path", path);
    return CanonPath(std::move(path)).abs();
}

static std::string canonStoreDir(std::filesystem::path path)
{
    if (!path.is_absolute())
        throw UsageError("store directory path %s is not an absolute path", PathFmt(path));
    return canonPath(std::move(path)).string();
}

StoreConfigBase::StoreDirSetting::StoreDirSetting(Config * options, FilePathType pathType)
    : BaseSetting(
          [pathType]() -> std::string {
              auto envOverrides = getEnvOsNonEmpty(OS_STR("NIX_STORE_DIR")).or_else([] {
                  return getEnvOsNonEmpty(OS_STR("NIX_STORE"));
              });

              switch (pathType) {
              case FilePathType::Unix:
                  return canonStoreDir(envOverrides.transform([](const auto & s) { return os_string_to_string(s); })
                                           .value_or(NIX_STORE_DIR));

              case FilePathType::Native:
                  return canonStoreDir(envOverrides.transform([](const auto & s) { return std::filesystem::path(s); })
                                           .or_else([]() -> std::optional<std::filesystem::path> {
#ifdef _WIN32
                                               return windows::known_folders::getProgramData() / "nix" / "store";
#else
                                               return std::filesystem::path{NIX_STORE_DIR};
#endif
                                           })
                                           .value());
              }
              assert(false);
          }(),
          true,
          "store",
          R"(
            Logical location of the Nix store, usually `/nix/store`.

            Defaults to [`NIX_STORE_DIR`](@docroot@/command-ref/env-common.md#env-NIX_STORE_DIR) if unset.

            Note that you can only copy store paths between stores if they have the same `store` setting.
          )",
          {})
    , pathType(pathType)
{
    options->addSetting(this);
}

std::string StoreConfigBase::StoreDirSetting::parse(const std::string & str) const
{
    if (str.empty())
        throw UsageError("setting '%s' is a path and paths cannot be empty", name);

    switch (pathType) {
    case FilePathType::Unix:
        return canonStoreDir(str);
    case FilePathType::Native:
        return canonStoreDir(std::filesystem::path(str));
    }
    assert(false);
}

StoreConfigBase::StoreConfigBase(const StoreReference::Params & params, FilePathType pathType)
    : Config(params)
    , storeDir_{this, pathType}
{
}

StoreConfig::StoreConfig(const Params & params, FilePathType pathType)
    : StoreConfigBase(params, pathType)
    , StoreDirConfig{storeDir_}
{
}

bool StoreDirConfig::isInStore(std::string_view path) const
{
    return isInDir(path, storeDir);
}

std::pair<StorePath, CanonPath> StoreDirConfig::toStorePath(std::string_view path) const
{
    if (!isInStore(path))
        throw Error("path '%1%' is not in the Nix store", path);
    auto slash = path.find('/', storeDir.size() + 1);
    if (slash == std::string::npos)
        return {parseStorePath(path), CanonPath::root};
    else
        return {parseStorePath(path.substr(0, slash)), CanonPath{path.substr(slash)}};
}

ref<Builder> Store::getBuilder(std::shared_ptr<Store> evalStore)
{
    auto store = ref<Store>(shared_from_this());
    auto evalStoreRef = evalStore ? ref<Store>(std::move(evalStore)) : store;
    return make_ref<LocalBuilder>(store, evalStoreRef);
}

std::filesystem::path Store::followLinksToStore(std::string_view _path) const
{
    auto path = absPath(std::string(_path));

    // Limit symlink follows to prevent infinite loops
    unsigned int followCount = 0;
    const unsigned int maxFollow = 1024;

    while (!isInStore(path.string())) {
        if (!isSymlink(path))
            break;

        if (++followCount >= maxFollow)
            throw SymlinkResolutionTooDeep(
                std::filesystem::path(_path), "too many symbolic links encountered while resolving '%s'", _path);

        auto target = readLink(path);
        auto parentPath = path.parent_path();
        path = absPath(target, &parentPath);
    }

    if (!isInStore(path.string()))
        throw BadStorePath("path %1% is not in the Nix store", PathFmt(path));
    return path;
}

StorePath Store::followLinksToStorePath(std::string_view path) const
{
    return toStorePath(followLinksToStore(path).string()).first;
}

StorePath Store::addToStore(
    std::string_view name,
    const SourcePath & path,
    ContentAddressMethod method,
    HashAlgorithm hashAlgo,
    const StorePathSet & references,
    PathFilter & filter,
    RepairFlag repair)
{
    FileSerialisationMethod fsm;
    switch (method.getFileIngestionMethod()) {
    case FileIngestionMethod::Flat:
        fsm = FileSerialisationMethod::Flat;
        break;
    case FileIngestionMethod::NixArchive:
        fsm = FileSerialisationMethod::NixArchive;
        break;
    case FileIngestionMethod::Git:
        // Use NAR; Git is not a serialization method
        fsm = FileSerialisationMethod::NixArchive;
        break;
    }
    std::optional<StorePath> storePath;
    auto sink = sourceToSink([&](Source & source) {
        LengthSource lengthSource(source);
        storePath = addToStoreFromDump(lengthSource, name, fsm, method, hashAlgo, references, repair);
        if (settings.warnLargePathThreshold && lengthSource.total >= settings.warnLargePathThreshold)
            warn("copied large path '%s' to the store (%s)", path, renderSize(lengthSource.total));
    });
    dumpPath(path, *sink, fsm, filter);
    sink->finish();
    return storePath.value();
}

void Store::addTempRoots(const StorePathSet & paths)
{
    debug("not creating temporary roots, store doesn't support GC");
}

void Store::addMultipleToStore(PathsSource && pathsToCopy, Activity & act, RepairFlag repair, CheckSigsFlag checkSigs)
{
    std::atomic<size_t> nrDone{0};
    std::atomic<size_t> nrFailed{0};
    std::atomic<uint64_t> nrRunning{0};

    using PathWithInfo = std::pair<ValidPathInfo, std::unique_ptr<Source>>;

    uint64_t bytesExpected = 0;

    std::map<StorePath, PathWithInfo *> infosMap;
    StorePathSet storePathsToAdd;
    for (auto & thingToAdd : pathsToCopy) {
        bytesExpected += thingToAdd.first.narSize;
        infosMap.insert_or_assign(thingToAdd.first.path, &thingToAdd);
        storePathsToAdd.insert(thingToAdd.first.path);
    }

    act.setExpected(actCopyPath, bytesExpected);

    auto showProgress = [&, nrTotal = pathsToCopy.size()]() { act.progress(nrDone, nrTotal, nrRunning, nrFailed); };

    processGraph<StorePath>(
        storePathsToAdd,

        [&](const StorePath & path) {
            auto & [info, _] = *infosMap.at(path);

            if (isValidPath(info.path)) {
                nrDone++;
                showProgress();
                return StorePathSet();
            }

            return info.references;
        },

        [&](const StorePath & path) {
            checkInterrupt();

            auto & [info_, source_] = *infosMap.at(path);
            auto info = info_;
            info.ultimate = false;

            /* Make sure that the Source object is destroyed when
               we're done. In particular, a SinkToSource object must
               be destroyed to ensure that the destructors on its
               stack frame are run; this includes
               LegacySSHStore::narFromPath()'s connection lock. */
            auto source = std::move(source_);

            if (!isValidPath(info.path)) {
                MaintainCount<decltype(nrRunning)> mc(nrRunning);
                showProgress();
                try {
                    addToStore(info, *source, repair, checkSigs);
                } catch (Error & e) {
                    nrFailed++;
                    if (!settings.getWorkerSettings().keepGoing)
                        throw e;
                    printMsg(lvlError, "could not copy %s: %s", printStorePath(path), e.what());
                    showProgress();
                    return;
                }
            }

            nrDone++;
            showProgress();
        });
}

/*
The aim of this function is to compute in one pass the correct ValidPathInfo for
the files that we are trying to add to the store. To accomplish that in one
pass, given the different kind of inputs that we can take (normal nar archives,
nar archives with non SHA-256 hashes, and flat files), we set up a net of sinks
and aliases. Also, since the dataflow is obfuscated by this, we include here a
graphviz diagram:

digraph graphname {
    node [shape=box]
    fileSource -> narSink
    narSink [style=dashed]
    narSink -> unusualHashTee [style = dashed, label = "Recursive && !SHA-256"]
    narSink -> narHashSink [style = dashed, label = "else"]
    unusualHashTee -> narHashSink
    unusualHashTee -> caHashSink
    fileSource -> parseSink
    parseSink [style=dashed]
    parseSink-> fileSink [style = dashed, label = "Flat"]
    parseSink -> blank [style = dashed, label = "Recursive"]
    fileSink -> caHashSink
}
*/
ValidPathInfo Store::addToStoreSlow(
    std::string_view name,
    const SourcePath & srcPath,
    ContentAddressMethod method,
    HashAlgorithm hashAlgo,
    const StorePathSet & references,
    std::optional<Hash> expectedCAHash)
{
    HashSink narHashSink{HashAlgorithm::SHA256};
    HashSink caHashSink{hashAlgo};

    /* Note that fileSink and unusualHashTee must be mutually exclusive, since
       they both write to caHashSink. Note that that requisite is currently true
       because the former is only used in the flat case. */
    RegularFileSink fileSink{caHashSink};
    TeeSink unusualHashTee{narHashSink, caHashSink};

    auto & narSink = method == ContentAddressMethod::Raw::NixArchive && hashAlgo != HashAlgorithm::SHA256
                         ? static_cast<Sink &>(unusualHashTee)
                         : narHashSink;

    /* Functionally, this means that fileSource will yield the content of
       srcPath. The fact that we use scratchpadSink as a temporary buffer here
       is an implementation detail. */
    auto fileSource = sinkToSource([&](Sink & scratchpadSink) { srcPath.dumpPath(scratchpadSink); });

    /* tapped provides the same data as fileSource, but we also write all the
       information to narSink. */
    TeeSource tapped{*fileSource, narSink};

    NullFileSystemObjectSink blank;
    auto & parseSink = method.getFileIngestionMethod() == FileIngestionMethod::Flat
                           ? (FileSystemObjectSink &) fileSink
                           : (FileSystemObjectSink &) blank; // for recursive or git we do recursive

    /* The information that flows from tapped (besides being replicated in
       narSink), is now put in parseSink. */
    parseDump(parseSink, tapped);

    /* We extract the result of the computation from the sink by calling
       finish. */
    auto [narHash, narSize] = narHashSink.finish();

    auto hash = method == ContentAddressMethod::Raw::NixArchive && hashAlgo == HashAlgorithm::SHA256 ? narHash
                : method == ContentAddressMethod::Raw::Git ? git::dumpHash(hashAlgo, srcPath).hash
                                                           : caHashSink.finish().hash;

    if (expectedCAHash && expectedCAHash != hash)
        throw Error("hash mismatch for '%s'", srcPath);

    auto info = ValidPathInfo::makeFromCA(
        *this,
        name,
        ContentAddressWithReferences::fromParts(
            method,
            hash,
            {
                .others = references,
                .self = false,
            }),
        narHash);
    info.narSize = narSize;

    if (!isValidPath(info.path)) {
        auto source = sinkToSource([&](Sink & scratchpadSink) { srcPath.dumpPath(scratchpadSink); });
        addToStore(info, *source);
    }

    return info;
}

void Store::narFromPath(const StorePath & path, Sink & sink)
{
    auto accessor = requireStoreObjectAccessor(path);
    SourcePath sourcePath{accessor};
    dumpPath(sourcePath, sink, FileSerialisationMethod::NixArchive);
}

StringSet Store::Config::getDefaultSystemFeatures()
{
    auto res = settings.systemFeatures.get();

    if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations))
        res.insert("ca-derivations");

    if (experimentalFeatureSettings.isEnabled(Xp::RecursiveNix)) {
        res.insert("recursive-nix");
    }

    if (experimentalFeatureSettings.isEnabled(Xp::DynamicDerivations)) {
        res.insert(std::string{drvFeatureBuilderRpcV0});
    }

    return res;
}

Store::Store(const Store::Config & config)
    : StoreDirConfig{config}
    , config{config}
    , pathInfoCache(
          config.pathInfoCacheSize
              ? std::make_shared<decltype(pathInfoCache)::element_type>((size_t) config.pathInfoCacheSize)
              : nullptr)
{
    assertLibStoreInitialized();
}

StoreReference StoreConfig::getReference() const
{
    return {.variant = StoreReference::Auto{}};
}

bool StoreConfig::getReadOnly() const
{
    return settings.readOnlyMode;
}

bool Store::PathInfoCacheValue::isKnownNow(const NarInfoDiskCacheSettings & settings)
{
    std::chrono::duration ttl =
        didExist() ? std::chrono::seconds(settings.ttlPositive) : std::chrono::seconds(settings.ttlNegative);

    return std::chrono::steady_clock::now() < time_point + ttl;
}

void Store::invalidatePathInfoCacheFor(const StorePath & path)
{
    if (pathInfoCache)
        pathInfoCache->lock()->erase(path);
}

std::map<std::string, std::optional<StorePath>> Store::queryStaticPartialDerivationOutputMap(const StorePath & path)
{
    std::map<std::string, std::optional<StorePath>> outputs;
    auto drv = readInvalidDerivation(path);
    for (auto & [outputName, output] : outputsAndOptPaths(drv, *this)) {
        outputs.emplace(outputName, output.second);
    }
    return outputs;
}

std::optional<StorePath>
Store::queryStaticPartialDerivationOutput(const StorePath & path, const std::string & outputName)
{
    auto drv = readInvalidDerivation(path);
    auto outputs = outputsAndOptPaths(drv, *this);
    auto it = outputs.find(outputName);
    if (it == outputs.end())
        throw Error("derivation '%s' does not have an output named '%s'", printStorePath(path), outputName);
    return it->second.second;
}

std::map<std::string, std::optional<StorePath>>
Store::queryPartialDerivationOutputMap(const StorePath & path, Store * evalStore_)
{
    auto & evalStore = evalStore_ ? *evalStore_ : *this;

    auto outputs = evalStore.queryStaticPartialDerivationOutputMap(path);

    if (!experimentalFeatureSettings.isEnabled(Xp::CaDerivations))
        return outputs;

    auto drv = evalStore.readInvalidDerivation(path);
    queryPartialDerivationOutputMapCA(*this, path, drv, outputs);

    return outputs;
}

OutputPathMap Store::queryDerivationOutputMap(const StorePath & path, Store * evalStore)
{
    auto resp = queryPartialDerivationOutputMap(path, evalStore);
    OutputPathMap result;
    for (auto & [outName, optOutPath] : resp) {
        if (!optOutPath)
            throw MissingRealisation(*this, path, outName);
        result.insert_or_assign(outName, *optOutPath);
    }
    return result;
}

StorePathSet Store::queryDerivationOutputs(const StorePath & path)
{
    auto outputMap = nix::deepQueryDerivationOutputMap(*this, path);
    StorePathSet outputPaths;
    for (auto & i : outputMap) {
        outputPaths.emplace(std::move(i.second));
    }
    return outputPaths;
}

StorePathSet Store::querySubstitutablePaths(const StorePathSet & paths)
{
    if (!settings.getWorkerSettings().useSubstitutes)
        return StorePathSet();

    StorePathSet remaining;
    for (auto & i : paths)
        remaining.insert(i);

    StorePathSet res;

    for (auto & sub : getDefaultSubstituters()) {
        if (remaining.empty())
            break;
        if (sub->storeDir != storeDir)
            continue;
        if (!sub->config.wantMassQuery)
            continue;

        auto valid = sub->queryValidPaths(remaining);

        StorePathSet remaining2;
        for (auto & path : remaining)
            if (valid.count(path))
                res.insert(path);
            else
                remaining2.insert(path);

        std::swap(remaining, remaining2);
    }

    return res;
}

bool Store::isValidPath(const StorePath & storePath)
{
    if (pathInfoCache) {
        auto res = pathInfoCache->lock()->get(storePath);
        if (res && res->isKnownNow(settings.getNarInfoDiskCacheSettings()))
            return res->didExist();
    }

    if (diskCache) {
        auto res = diskCache->lookupNarInfo(
            config.getReference().render(/*FIXME withParams=*/false), std::string(storePath.hashPart()));
        if (res.first != NarInfoDiskCache::oUnknown) {
            pathInfoCache->lock()->upsert(
                storePath,
                res.first == NarInfoDiskCache::oInvalid ? PathInfoCacheValue{}
                                                        : PathInfoCacheValue{.value = res.second});
            return res.first == NarInfoDiskCache::oValid;
        }
    }

    bool valid = isValidPathUncached(storePath);

    if (diskCache && !valid)
        // FIXME: handle valid = true case.
        diskCache->upsertNarInfo(
            config.getReference().render(/*FIXME withParams=*/false), std::string(storePath.hashPart()), 0);

    return valid;
}

/* Default implementation for stores that only implement
   queryPathInfoUncached(). */
bool Store::isValidPathUncached(const StorePath & path)
{
    try {
        queryPathInfo(path);
        return true;
    } catch (InvalidPath &) {
        return false;
    }
}

ref<const ValidPathInfo> Store::queryPathInfo(const StorePath & storePath)
{
    std::promise<ref<const ValidPathInfo>> promise;

    queryPathInfo(storePath, {[&](std::future<ref<const ValidPathInfo>> result) {
                      try {
                          promise.set_value(result.get());
                      } catch (...) {
                          promise.set_exception(std::current_exception());
                      }
                  }});

    return promise.get_future().get();
}

static bool goodStorePath(const StorePath & expected, const StorePath & actual)
{
    return expected.hashPart() == actual.hashPart()
           && (expected.name() == Store::MissingName || expected.name() == actual.name());
}

std::optional<std::shared_ptr<const ValidPathInfo>> Store::queryPathInfoFromClientCache(const StorePath & storePath)
{
    auto hashPart = std::string(storePath.hashPart());

    if (pathInfoCache) {
        auto res = pathInfoCache->lock()->get(storePath);
        if (res && res->isKnownNow(settings.getNarInfoDiskCacheSettings())) {
            if (res->didExist())
                return std::make_optional(res->value);
            else
                return std::make_optional(nullptr);
        }
    }

    if (diskCache) {
        auto res = diskCache->lookupNarInfo(config.getReference().render(/*FIXME withParams=*/false), hashPart);
        if (res.first != NarInfoDiskCache::oUnknown) {
            if (pathInfoCache)
                pathInfoCache->lock()->upsert(
                    storePath,
                    res.first == NarInfoDiskCache::oInvalid ? PathInfoCacheValue{}
                                                            : PathInfoCacheValue{.value = res.second});

            if (res.first == NarInfoDiskCache::oInvalid || !goodStorePath(storePath, res.second->path))
                return std::make_optional(nullptr);
            assert(res.second);
            return std::make_optional(res.second);
        }
    }

    return std::nullopt;
}

void Store::queryPathInfo(const StorePath & storePath, Callback<ref<const ValidPathInfo>> callback) noexcept
{
    auto hashPart = std::string(storePath.hashPart());

    try {
        auto r = queryPathInfoFromClientCache(storePath);
        if (r.has_value()) {
            std::shared_ptr<const ValidPathInfo> & info = *r;
            if (info)
                return callback(ref(info));
            else
                throw InvalidPath("path '%s' is not valid", printStorePath(storePath));
        }
    } catch (...) {
        return callback.rethrow();
    }

    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    queryPathInfoUncached(
        storePath, {[this, storePath, hashPart, callbackPtr](std::future<std::shared_ptr<const ValidPathInfo>> fut) {
            try {
                auto info = fut.get();

                if (diskCache)
                    diskCache->upsertNarInfo(config.getReference().render(/*FIXME withParams=*/false), hashPart, info);

                if (pathInfoCache)
                    pathInfoCache->lock()->upsert(storePath, PathInfoCacheValue{.value = info});

                if (!info || !goodStorePath(storePath, info->path))
                    throw InvalidPath("path '%s' is not valid", printStorePath(storePath));

                (*callbackPtr)(ref<const ValidPathInfo>(info));
            } catch (...) {
                callbackPtr->rethrow();
            }
        }});
}

void Store::queryRealisation(
    const DrvOutput & id, Callback<std::shared_ptr<const UnkeyedRealisation>> callback) noexcept
{
    if (!experimentalFeatureSettings.isEnabled(Xp::CaDerivations)) {
        /* then we should not be checking any experimental realisations
           data structures. */
        callback(nullptr);
        return;
    }

    try {
        if (diskCache) {
            auto [cacheOutcome, maybeCachedRealisation] =
                diskCache->lookupRealisation(config.getReference().render(/*FIXME: withParams=*/false), id);
            switch (cacheOutcome) {
            case NarInfoDiskCache::oValid:
                debug("Returning a cached realisation for %s", id.to_string());
                callback(maybeCachedRealisation);
                return;
            case NarInfoDiskCache::oInvalid:
                debug("Returning a cached missing realisation for %s", id.to_string());
                callback(nullptr);
                return;
            case NarInfoDiskCache::oUnknown:
                break;
            }
        }
    } catch (...) {
        return callback.rethrow();
    }

    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    queryRealisationUncached(id, {[this, id, callbackPtr](std::future<std::shared_ptr<const UnkeyedRealisation>> fut) {
                                 try {
                                     auto info = fut.get();

                                     if (diskCache) {
                                         if (info)
                                             diskCache->upsertRealisation(
                                                 config.getReference().render(/*FIXME withParams=*/false), {*info, id});
                                         else
                                             diskCache->upsertAbsentRealisation(
                                                 config.getReference().render(/*FIXME withParams=*/false), id);
                                     }

                                     (*callbackPtr)(std::shared_ptr<const UnkeyedRealisation>(info));

                                 } catch (...) {
                                     callbackPtr->rethrow();
                                 }
                             }});
}

std::shared_ptr<const UnkeyedRealisation> Store::queryRealisation(const DrvOutput & id)
{
    using RealPtr = std::shared_ptr<const UnkeyedRealisation>;
    std::promise<RealPtr> promise;

    queryRealisation(id, {[&](std::future<RealPtr> result) {
                         try {
                             promise.set_value(result.get());
                         } catch (...) {
                             promise.set_exception(std::current_exception());
                         }
                     }});

    return promise.get_future().get();
}

void Store::substitutePaths(const StorePathSet & paths)
{
    std::vector<DerivedPath> paths2;
    for (auto & path : paths)
        if (!path.isDerivation())
            paths2.emplace_back(DerivedPath::Opaque{path});
    auto missing = queryMissing(paths2);

    if (!missing.willSubstitute.empty())
        try {
            std::vector<DerivedPath> subs;
            for (auto & p : missing.willSubstitute)
                subs.emplace_back(DerivedPath::Opaque{p});
            getBuilder()->buildPaths(subs, bmNormal);
        } catch (Error & e) {
            logWarning(e.info());
        }
}

StorePathSet Store::queryValidPaths(const StorePathSet & paths, SubstituteFlag maybeSubstitute)
{
    struct State
    {
        size_t left;
        StorePathSet valid;
        std::exception_ptr exc;
    };

    Sync<State> state_(State{paths.size(), StorePathSet()});

    std::condition_variable wakeup;
    ThreadPool pool;

    auto doQuery = [&](const StorePath & path) {
        checkInterrupt();
        queryPathInfo(path, {[path, &state_, &wakeup](std::future<ref<const ValidPathInfo>> fut) {
                          bool exists = false;
                          std::exception_ptr newExc{};

                          try {
                              auto info = fut.get();
                              exists = true;
                          } catch (InvalidPath &) {
                          } catch (...) {
                              newExc = std::current_exception();
                          }

                          auto state(state_.lock());

                          if (exists)
                              state->valid.insert(path);

                          if (newExc)
                              state->exc = newExc;

                          assert(state->left);
                          if (!--state->left)
                              wakeup.notify_one();
                      }});
    };

    for (auto & path : paths)
        pool.enqueue(std::bind(doQuery, path));

    pool.process();

    while (true) {
        auto state(state_.lock());
        if (!state->left) {
            if (state->exc)
                std::rethrow_exception(state->exc);
            return std::move(state->valid);
        }
        state.wait(wakeup);
    }
}

/* Return a string accepted by decodeValidPathInfo() that
   registers the specified paths as valid.  Note: it's the
   responsibility of the caller to provide a closure. */
std::string Store::makeValidityRegistration(const StorePathSet & paths, bool showDerivers, bool showHash)
{
    std::string s = "";

    for (auto & i : paths) {
        s += printStorePath(i) + "\n";

        auto info = queryPathInfo(i);

        if (showHash) {
            s += info->narHash.to_string(HashFormat::Base16, false) + "\n";
            s += fmt("%1%\n", info->narSize);
        }

        auto deriver = showDerivers && info->deriver ? printStorePath(*info->deriver) : "";
        s += deriver + "\n";

        s += fmt("%1%\n", info->references.size());

        for (auto & j : info->references)
            s += printStorePath(j) + "\n";
    }

    return s;
}

StorePathSet Store::exportReferences(const StorePathSet & storePaths, const StorePathSet & inputPaths)
{
    StorePathSet paths;

    for (auto & storePath : storePaths) {
        if (!inputPaths.count(storePath))
            throw BuildError(
                BuildResult::Failure::InputRejected,
                "cannot export references of path '%s' because it is not in the input closure of the derivation",
                printStorePath(storePath));

        computeFSClosure({storePath}, paths);
    }

    /* If there are derivations in the graph, then include their
       outputs as well.  This is useful if you want to do things
       like passing all build-time dependencies of some path to a
       derivation that builds a NixOS DVD image. */
    auto paths2 = paths;

    for (auto & j : paths2) {
        if (j.isDerivation()) {
            Derivation drv = derivationFromPath(j);
            for (auto & k : outputsAndOptPaths(drv, *this)) {
                if (!k.second.second)
                    /* FIXME: I am confused why we are calling
                       `computeFSClosure` on the output path, rather than
                       derivation itself. That doesn't seem right to me, so I
                       won't try to implemented this for CA derivations. */
                    throw UnimplementedError("exportReferences on CA derivations is not yet implemented");
                computeFSClosure(*k.second.second, paths);
            }
        }
    }

    return paths;
}

static std::string
makeCopyPathMessage(const StoreConfig & srcCfg, const StoreConfig & dstCfg, std::string_view storePath)
{
    auto src = srcCfg.getReference();
    auto dst = dstCfg.getReference();

    auto isShorthand = [](const StoreReference & ref) {
        /* At this point StoreReference **must** be resolved. */
        const auto & specified = std::visit(
            overloaded{
                [](const StoreReference::Auto &) -> const StoreReference::Specified & { unreachable(); },
                [](const StoreReference::Specified & specified) -> const StoreReference::Specified & {
                    return specified;
                }},
            ref.variant);
        const auto & scheme = specified.scheme;
        return (scheme == "local" || scheme == "unix") && specified.authority.empty();
    };

    if (isShorthand(src))
        return fmt("copying path '%s' to '%s'", storePath, dstCfg.getHumanReadableURI());

    if (isShorthand(dst))
        return fmt("copying path '%s' from '%s'", storePath, srcCfg.getHumanReadableURI());

    return fmt(
        "copying path '%s' from '%s' to '%s'", storePath, srcCfg.getHumanReadableURI(), dstCfg.getHumanReadableURI());
}

/**
 * Return the path under which the path described by `info` (obtained
 * from `srcStore`) is to be added to `dstStore`. This differs from
 * `info.path` only for content-addressed paths without references
 * when the two stores have different store directories.
 */
static StorePath computeStorePathForDst(const Store & srcStore, const Store & dstStore, const ValidPathInfo & info)
{
    if (!info.ca || !info.references.empty())
        return info.path;

    auto storePathForDst =
        dstStore.makeFixedOutputPathFromCA(info.path.name(), info.contentAddressWithReferences().value());

    if (storePathForDst != info.path) {
        /* With the same store directory, the content address must
           produce the same path. If it doesn't, the source store's
           metadata is corrupt (e.g. a .narinfo with a wrong 'CA'
           field). */
        if (dstStore.storeDir == srcStore.storeDir)
            throw Error(
                "path '%s' in '%s' claims to be content-addressed but isn't: its content address '%s' corresponds to path '%s'",
                srcStore.printStorePath(info.path),
                srcStore.config.getHumanReadableURI(),
                renderContentAddress(info.ca),
                dstStore.printStorePath(storePathForDst));
        debug(
            "replaced path '%s' to '%s' for substituter '%s'",
            srcStore.printStorePath(info.path),
            dstStore.printStorePath(storePathForDst),
            dstStore.config.getHumanReadableURI());
    }

    return storePathForDst;
}

void copyStorePath(
    Store & srcStore, Store & dstStore, const StorePath & storePath, RepairFlag repair, CheckSigsFlag checkSigs)
{
    /* Bail out early (before starting a download from srcStore) if
       dstStore already has this path. */
    if (!repair && dstStore.isValidPath(storePath))
        return;

    const auto & srcCfg = srcStore.config;
    const auto & dstCfg = dstStore.config;
    auto storePathS = srcStore.printStorePath(storePath);
    Activity act(
        *logger,
        lvlInfo,
        actCopyPath,
        makeCopyPathMessage(srcCfg, dstCfg, storePathS),
        std::to_array<Logger::Field>({storePathS, srcCfg.getHumanReadableURI(), dstCfg.getHumanReadableURI()}));
    PushActivity pact(act.id);

    auto info = srcStore.queryPathInfo(storePath);

    uint64_t total = 0;

    // recompute store path on the chance dstStore does it differently
    if (auto storePathForDst = computeStorePathForDst(srcStore, dstStore, *info); storePathForDst != info->path) {
        auto info2 = make_ref<ValidPathInfo>(*info);
        info2->path = storePathForDst;
        info = info2;
    }

    if (info->ultimate) {
        auto info2 = make_ref<ValidPathInfo>(*info);
        info2->ultimate = false;
        info = info2;
    }

    if (getEnv("_NIX_TEST_CONCURRENT_SUBSTITUTION"))
        std::this_thread::sleep_for(std::chrono::seconds(1));

    auto source = sinkToSource(
        [&](Sink & sink) {
            LambdaSink progressSink([&](std::string_view data) {
                total += data.size();
                act.progress(total, info->narSize);
            });
            TeeSink tee{sink, progressSink};
            srcStore.narFromPath(storePath, tee);
        },
        [&]() {
            throw EndOfFile(
                "NAR for '%s' fetched from '%s' is incomplete",
                srcStore.printStorePath(storePath),
                srcStore.config.getHumanReadableURI());
        });

    dstStore.addToStore(*info, *source, repair, checkSigs);
}

std::map<StorePath, StorePath> copyPaths(
    Store & srcStore,
    Store & dstStore,
    const RealisedPath::Set & paths,
    RepairFlag repair,
    CheckSigsFlag checkSigs,
    SubstituteFlag substitute)
{
    StorePathSet storePaths;
    std::vector<const Realisation *> realisations;
    for (auto & path : paths) {
        std::visit(
            overloaded{
                [&](const Realisation & realisation) {
                    experimentalFeatureSettings.require(Xp::CaDerivations);
                    realisations.push_back(&realisation);
                    storePaths.insert(realisation.outPath);
                },
                [&](const OpaquePath & op) { storePaths.insert(op.path); },
            },
            path.raw);
    }

    auto pathsMap = copyPaths(srcStore, dstStore, storePaths, repair, checkSigs, substitute);

    try {
        // Copy the realisations. TODO batch this
        for (const auto * realisation : realisations)
            dstStore.registerDrvOutput(*realisation, checkSigs);
    } catch (MissingExperimentalFeature & e) {
        // Don't fail if the remote doesn't support CA derivations is it might
        // not be within our control to change that, and we might still want
        // to at least copy the output paths.
        if (e.missingFeature == Xp::CaDerivations)
            ignoreExceptionExceptInterrupt();
        else
            throw;
    }

    return pathsMap;
}

std::map<StorePath, StorePath> copyPaths(
    Store & srcStore,
    Store & dstStore,
    const StorePathSet & storePaths,
    RepairFlag repair,
    CheckSigsFlag checkSigs,
    SubstituteFlag substitute)
{
    dstStore.addTempRoots(storePaths);

    auto valid = dstStore.queryValidPaths(storePaths, substitute);

    StorePathSet missing;
    for (auto & path : storePaths)
        if (!valid.count(path))
            missing.insert(path);

    /* Don't start an activity if there's no work to do. */
    if (missing.empty())
        return {};

    Activity act(*logger, lvlInfo, actCopyPaths, fmt("copying %d paths", missing.size()));

    // In the general case, `addMultipleToStore` requires a sorted list of
    // store paths to add, so sort them right now
    auto sortedMissing = srcStore.topoSortPaths(missing);

    std::map<StorePath, StorePath> pathsMap;
    for (auto & path : storePaths)
        pathsMap.insert_or_assign(path, path);

    Store::PathsSource pathsToCopy;

    for (auto & missingPath : sortedMissing | std::views::reverse) {
        auto info = srcStore.queryPathInfo(missingPath);

        auto storePathForDst = computeStorePathForDst(srcStore, dstStore, *info);
        pathsMap.insert_or_assign(missingPath, storePathForDst);

        ValidPathInfo infoForDst = *info;
        infoForDst.path = storePathForDst;

        auto source = sinkToSource([&, narSize = info->narSize](Sink & sink) {
            // We can reasonably assume that the copy will happen whenever we
            // read the path, so log something about that at that point
            uint64_t total = 0, latch = 0;
            const auto & srcCfg = srcStore.config;
            const auto & dstCfg = dstStore.config;
            auto storePathS = srcStore.printStorePath(missingPath);
            Activity act(
                *logger,
                lvlInfo,
                actCopyPath,
                makeCopyPathMessage(srcCfg, dstCfg, storePathS),
                std::to_array<Logger::Field>({storePathS, srcCfg.getHumanReadableURI(), dstCfg.getHumanReadableURI()}));
            PushActivity pact(act.id);

            LambdaSink progressSink([&](std::string_view data) {
                /* Accumulate progress. narFromPath implementation will almost
                   certainly either emit dumpPath or tee parseDump, which gives
                   us data in small pieces like NAR framing. 128 KiB seems like
                   a reasonable threshold. */
                static constexpr size_t progressThreshold = 128 * 1024;
                total += data.size();
                latch += data.size();
                /* Emit progress update once we cross the threshold. */
                if (latch >= progressThreshold) {
                    latch = 0;
                    act.progress(total, narSize);
                }
            });
            TeeSink tee{sink, progressSink};

            srcStore.narFromPath(missingPath, tee);
            act.progress(total, narSize);
        });
        pathsToCopy.emplace_back(std::move(infoForDst), std::move(source));
    }

    dstStore.addMultipleToStore(std::move(pathsToCopy), act, repair, checkSigs);

    return pathsMap;
}

void copyClosure(
    Store & srcStore,
    Store & dstStore,
    const RealisedPath::Set & paths,
    RepairFlag repair,
    CheckSigsFlag checkSigs,
    SubstituteFlag substitute,
    bool includeOutputs)
{
    if (&srcStore == &dstStore)
        return;

    StorePathSet closure0;
    for (auto & path : paths) {
        closure0.insert(path.path());
    }

    StorePathSet closure1;
    srcStore.computeFSClosure(closure0, closure1, false, includeOutputs);

    RealisedPath::Set closure = paths;
    for (auto && path : closure1)
        closure.insert({std::move(path)});

    copyPaths(srcStore, dstStore, closure, repair, checkSigs, substitute);
}

void copyClosure(
    Store & srcStore,
    Store & dstStore,
    const StorePathSet & storePaths,
    RepairFlag repair,
    CheckSigsFlag checkSigs,
    SubstituteFlag substitute,
    bool includeOutputs)
{
    if (&srcStore == &dstStore)
        return;

    StorePathSet closure;
    srcStore.computeFSClosure(storePaths, closure, false, includeOutputs);
    copyPaths(srcStore, dstStore, closure, repair, checkSigs, substitute);
}

std::optional<ValidPathInfo>
decodeValidPathInfo(const Store & store, std::istream & str, std::optional<HashResult> hashGiven)
{
    std::string path;
    getline(str, path);
    if (str.eof()) {
        return {};
    }
    if (!hashGiven) {
        std::string s;
        getline(str, s);
        auto narHash = Hash::parseAny(s, HashAlgorithm::SHA256);
        getline(str, s);
        auto narSize = string2Int<uint64_t>(s);
        if (!narSize)
            throw Error("number expected");
        hashGiven = {narHash, *narSize};
    }
    ValidPathInfo info(store.parseStorePath(path), {store, hashGiven->hash});
    info.narSize = hashGiven->numBytesDigested;
    std::string deriver;
    getline(str, deriver);
    if (deriver != "")
        info.deriver = store.parseStorePath(deriver);
    std::string s;
    getline(str, s);
    auto n = string2Int<int>(s);
    if (!n)
        throw Error("number expected");
    while ((*n)--) {
        getline(str, s);
        info.references.insert(store.parseStorePath(s));
    }
    if (!str || str.eof())
        throw Error("missing input");
    return std::optional<ValidPathInfo>(std::move(info));
}

Derivation Store::derivationFromPath(const StorePath & drvPath)
{
    getBuilder()->ensurePath(drvPath);
    return readDerivation(drvPath);
}

/**
 * Parse a version 2 derivation, checking the output paths it records
 * against static speculation.
 */
static derivation::v2::Parsed<SingleDerivedPath>
parseV2Derivation(Store & store, std::string_view contents, std::string_view name)
{
    auto parsed = derivation::v2::parse<SingleDerivedPath>(store, contents, name);

    auto computed = derivation::v2::staticOutputPaths(store, parsed.drv, derivation::v2::staticPathOf(store));
    if (parsed.recordedOutputPaths != computed.value_or(decltype(parsed.recordedOutputPaths){}))
        throw FormatError(
            computed && !computed->empty() && parsed.recordedOutputPaths.empty()
                ? "output paths that can be known in advance are not recorded"
                : "recorded output paths do not agree with static speculation");

    return parsed;
}

/**
 * A version 2 derivation's elaborated form.
 */
static Derivation readV2Derivation(Store & store, std::string_view contents, std::string_view name)
{
    auto parsed = parseV2Derivation(store, contents, name);
    return derivation::v2::toElaborated(store, parsed.drv, derivation::v2::staticPathOf(store));
}

ref<const derivation::FullInterface> Store::readDerivationInterface(const StorePath & drvPath, bool requireValidPath)
{
    auto accessor = requireStoreObjectAccessor(drvPath, requireValidPath);
    auto contents = accessor->readFile(CanonPath::root);
    auto name = Derivation::nameFromPath(drvPath);

    try {
        /* Special case for an empty file to show the user a better message */
        if (contents.empty())
            throw FormatError("file is empty (possible filesystem corruption)");

        if (derivation::v2::isV2(contents)) {
            auto parsed = parseV2Derivation(*this, contents, name);
            return make_ref<const derivation::v2::Derivation<SingleDerivedPath>>(
                std::move(parsed.drv), std::move(parsed.recordedOutputPaths));
        }

        return std::visit(
            [](auto && drv) -> ref<const derivation::FullInterface> {
                return make_ref<const std::decay_t<decltype(drv)>>(std::move(drv));
            },
            derivation::v1::fromParsed(
                derivation::TraditionalParsed::parse(*this, std::move(contents), name), std::string{name}, *this));
    } catch (FormatError & e) {
        throw Error("error parsing derivation '%s': %s", printStorePath(drvPath), e.message());
    }
}

static Derivation readDerivationCommon(Store & store, const StorePath & drvPath, bool requireValidPath)
{
    auto accessor = store.requireStoreObjectAccessor(drvPath, requireValidPath);
    auto contents = accessor->readFile(CanonPath::root);

    try {
        /* Special case for an empty file to show the user a better message */
        if (contents.empty())
            throw FormatError("file is empty (possible filesystem corruption)");

        if (derivation::v2::isV2(contents))
            return readV2Derivation(store, contents, Derivation::nameFromPath(drvPath));

        return derivation::parse(store, std::move(contents), Derivation::nameFromPath(drvPath));
    } catch (FormatError & e) {
        throw Error("error parsing derivation '%s': %s", store.printStorePath(drvPath), e.message());
    }
}

std::optional<StorePath> Store::getBuildDerivationPath(const StorePath & path)
{

    if (!path.isDerivation()) {
        try {
            auto info = queryPathInfo(path);
            if (!info->deriver)
                return std::nullopt;
            return *info->deriver;
        } catch (InvalidPath &) {
            return std::nullopt;
        }
    }

    if (!experimentalFeatureSettings.isEnabled(Xp::CaDerivations) || !isValidPath(path))
        return path;

    auto drv = readDerivation(path);
    if (!type(drv).hasKnownOutputPaths() && shouldResolve(drv)) {
        // The build log is actually attached to the corresponding
        // resolved derivation, so we need to get it first. That is
        // only so if the derivation is built resolved at all, as
        // `shouldResolve` decides.
        auto resolvedDrv = tryResolve(drv, *this);
        if (resolvedDrv) {
            // TODO check options compatibility with ATerm.
            return nix::computeStorePath(*this, unresolve(*resolvedDrv));
        }
    }

    return path;
}

Derivation Store::readDerivation(const StorePath & drvPath)
{
    return readDerivationCommon(*this, drvPath, true);
}

Derivation Store::readInvalidDerivation(const StorePath & drvPath)
{
    return readDerivationCommon(*this, drvPath, false);
}

void Store::signPathInfo(ValidPathInfo & info)
{
    // FIXME: keep secret keys in memory.

    auto secretKeyFiles = settings.secretKeyFiles;

    for (auto & secretKeyFile : secretKeyFiles.get()) {
        SecretKey secretKey(readFile(secretKeyFile));
        LocalSigner signer(std::move(secretKey));
        info.sign(*this, signer);
    }
}

void Store::signRealisation(Realisation & realisation)
{
    // FIXME: keep secret keys in memory.

    auto secretKeyFiles = settings.secretKeyFiles;

    for (auto & secretKeyFile : secretKeyFiles.get()) {
        SecretKey secretKey(readFile(secretKeyFile));
        LocalSigner signer(std::move(secretKey));
        realisation.sign(realisation.id, signer);
    }
}

const std::filesystem::path & StoreConfig::getStateDir() const
{
    return settings.nixStateDir;
}

const std::filesystem::path & StoreConfig::getLogDir() const
{
    static std::filesystem::path logDir = [] {
        return getEnvOsNonEmpty(OS_STR("NIX_LOG_DIR"))
            .transform([](auto && s) { return std::filesystem::path(s); })
            .or_else([]() -> std::optional<std::filesystem::path> {
#ifdef _WIN32
#  ifdef NIX_LOG_DIR
#    error "NIX_LOG_DIR should not be defined on Windows"
#  endif
                return windows::known_folders::getProgramData() / "nix" / "log";
#else
                return NIX_LOG_DIR;
#endif
            })
            .transform([](auto && s) { return canonPath(s); })
            .value();
    }();
    return logDir;
}

} // namespace nix
