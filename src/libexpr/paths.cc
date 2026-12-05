#include "nix/store/store-api.hh"
#include "nix/expr/eval.hh"
#include "nix/util/mounted-source-accessor-impl.hh"
#include "nix/fetchers/fetch-to-store.hh"

#ifdef _WIN32
#  include <cwctype>
#endif

namespace nix {

template struct MountedSourceAccessor<StoreMountInfo>;
template ref<MountedSourceAccessor<StoreMountInfo>>
makeMountedSourceAccessor<StoreMountInfo>(std::map<CanonPath, MountedSourceAccessor<StoreMountInfo>::Mount> mounts);

SourcePath EvalState::rootPath(CanonPath path)
{
    return {rootFS, std::move(path)};
}

std::optional<CanonPath> EvalState::maybeRootCanonPath(const std::filesystem::path & path)
{
    auto abs = absPath(path);
#ifdef _WIN32
    /* Drive letters are case-insensitive. */
    auto lower = [](const std::filesystem::path & p) {
        auto s = p.native();
        for (auto & c : s)
            c = std::towlower(c);
        return s;
    };
    if (lower(abs.root_name()) != lower(std::filesystem::current_path().root_name()))
        return std::nullopt;
#endif
    return CanonPath(std::string_view(abs.relative_path().generic_string()));
}

SourcePath EvalState::rootPath(std::string_view path)
{
    /* FIXME: Move this out of EvalState, since it's using native
       std::filesystem::path and current working directory. */
    auto canonPath = maybeRootCanonPath(std::filesystem::path{path});
    if (!canonPath)
        throw Error(
            "path '%s' is not on the current drive, which is all the evaluator can access on Windows for now", path);
    return {rootFS, std::move(*canonPath)};
}

SourcePath EvalState::storePath(const StorePath & path)
{
    return {rootFS, CanonPath{store->printStorePath(path)}};
}

bool EvalState::isLazyStorePath(const StorePath & path) const
{
    auto mount = storeFS->getMount(CanonPath(path.to_string()));
    return mount && mount->info.lazy;
}

void EvalState::ensureLazyPathCopied(const StorePath & path)
{
    if (settings.isReadOnly())
        return;

    auto mount = storeFS->getMount(CanonPath(path.to_string()));
    if (!mount || !mount->info.lazy)
        return;

    /* TODO: We could memoise this in-memory if necessary. */
    auto storePath = fetchToStore(
        fetchSettings,
        *store,
        SourcePath{mount->accessor},
        /* Force a copy. mountInput does a dryRun to just calculate the storePath and narHash. */
        FetchMode::Copy,
        path.name());

    /* This can happen if the source gets modified by another process while we are evaluaing
       from it. Alternatively, the caching might be unsound and fetcher cache is poisoned somehow.
       See https://github.com/NixOS/nix/issues/14317. */
    if (storePath != path) {
        throw Error(
            (unsigned int) 102,
            "store path ('%1%') was hashed to avoid a full copy at first, but upon reading it again, the contents have changed ('%2%'), so we can not proceed. Make sure files do not change during evaluation",
            store->printStorePath(path),
            store->printStorePath(storePath));
    }
}

void EvalState::ensureLazyPathsCopied(const NixStringContext & context)
{
    for (const auto & c : context)
        if (auto * o = std::get_if<NixStringContextElem::Opaque>(&c.raw))
            /* TODO: This could be done in parallel. */
            ensureLazyPathCopied(o->path);
}

StorePath
EvalState::mountInput(fetchers::Input & input, const fetchers::Input & originalInput, ref<SourceAccessor> accessor)
{
    /* To mount the input, dryRun is sufficient. We still compute the narHash (to check for mismatches) and the store
       path to figure out where to mount it. TODO: This could be relaxed in the future by making outPath and narHash
       lazier. Good code that doesn't do `toString ./.` or otherwise inspects the outPath string and only uses it for
       doing relative imports does not even require computing the store path. That is a big invasive change though and
       would require having a special "LazyStorePathString" thunk. narHash also doesn't need to be computed eagerly in
       case it's not actually specified (like during local development with a dirty tree) - in that case narHash could
       also become a lazy app/thunk that shares the state with the storePath delayed computation. */
    auto [storePath, narHash] = fetchToStore2(fetchSettings, *store, accessor, FetchMode::DryRun, input.getName());

    /* Mounting the input's accessor is what makes it visible in pure
       eval mode, so don't use `allowPath()`: if the store object is
       already valid (e.g. copied by an earlier evaluation), it would
       mount that first, and since `mount()` keeps the first mount, the
       lazy one would be lost. Restricted mode still needs telling.

       FIXME: should just whitelist the entire virtual store */
    allowPathRestricted(storePath);

    storeFS->mount(CanonPath(storePath.to_string()), accessor, {.lazy = true});

    input.attrs.insert_or_assign("narHash", narHash.to_string(HashFormat::SRI, true));

    if (originalInput.getNarHash() && narHash != *originalInput.getNarHash())
        throw Error(
            (unsigned int) 102,
            "NAR hash mismatch in input '%s', expected '%s' but got '%s'",
            originalInput.to_string(),
            narHash.to_string(HashFormat::SRI, true),
            originalInput.getNarHash()->to_string(HashFormat::SRI, true));

    return storePath;
}

} // namespace nix
