#pragma once
/**
 * @file
 *
 * Template implementation of `MountedSourceAccessor`. Include this only
 * where `makeMountedSourceAccessor` is instantiated for an `Info` type.
 */

#include "nix/util/mounted-source-accessor.hh"
#include "nix/util/util.hh"

#include <boost/unordered/concurrent_flat_map.hpp>

namespace nix {

template<typename Info>
struct MountedSourceAccessorImpl : MountedSourceAccessor<Info>
{
private:
    void anchor() override {};

public:
    using typename MountedSourceAccessor<Info>::Mount;
    using DirEntries = SourceAccessor::DirEntries;
    using Stat = SourceAccessor::Stat;

    boost::concurrent_flat_map<CanonPath, Mount> mounts;

    MountedSourceAccessorImpl(std::map<CanonPath, Mount> _mounts)
    {
        this->displayPrefix.clear();

        // Currently we require a root filesystem. This could be relaxed.
        assert(_mounts.contains(CanonPath::root));

        for (auto & [path, m] : _mounts)
            mount(path, m.accessor, m.info);

        // FIXME: return dummy parent directories automatically?
    }

    void readFile(const CanonPath & path, Sink & sink, fun<void(uint64_t)> sizeCallback) override
    {
        auto [accessor, subpath] = resolve(path);
        return accessor->readFile(subpath, sink, sizeCallback);
    }

    Stat lstat(const CanonPath & path) override
    {
        auto [accessor, subpath] = resolve(path);
        return accessor->lstat(subpath);
    }

    std::optional<Stat> maybeLstat(const CanonPath & path) override
    {
        auto [accessor, subpath] = resolve(path);
        return accessor->maybeLstat(subpath);
    }

    DirEntries readDirectory(const CanonPath & path) override
    {
        auto [accessor, subpath] = resolve(path);
        return accessor->readDirectory(subpath);
    }

    std::string readLink(const CanonPath & path) override
    {
        auto [accessor, subpath] = resolve(path);
        return accessor->readLink(subpath);
    }

    std::string showPath(const CanonPath & path) override
    {
        auto [accessor, subpath] = resolve(path);
        return this->displayPrefix + accessor->showPath(subpath) + this->displaySuffix;
    }

    std::pair<ref<SourceAccessor>, CanonPath> resolve(CanonPath path)
    {
        // Find the nearest parent of `path` that is a mount point.
        std::vector<std::string> subpath;
        while (true) {
            if (auto mount = getMount(path)) {
                std::reverse(subpath.begin(), subpath.end());
                return {mount->accessor, CanonPath(subpath)};
            }

            assert(!path.isRoot());
            subpath.push_back(std::string(*path.baseName()));
            path.pop();
        }
    }

    void invalidateCache() override
    {
        mounts.visit_all([](auto & kv) { kv.second.accessor->invalidateCache(); });
    }

    std::optional<std::filesystem::path> getPhysicalPath(const CanonPath & path) override
    {
        auto [accessor, subpath] = resolve(path);
        return accessor->getPhysicalPath(subpath);
    }

    void mount(CanonPath mountPoint, ref<SourceAccessor> accessor, Info info) override
    {
        mounts.emplace(std::move(mountPoint), Mount{std::move(accessor), std::move(info)});
    }

    std::optional<Mount> getMount(CanonPath mountPoint) override
    {
        return getConcurrent(mounts, mountPoint);
    }

    std::pair<CanonPath, std::optional<std::string>> getFingerprint(const CanonPath & path) override
    {
        if (this->fingerprint)
            return {path, this->fingerprint};
        auto [accessor, subpath] = resolve(path);
        return accessor->getFingerprint(subpath);
    }
};

template<typename Info>
MountedSourceAccessor<Info>::~MountedSourceAccessor()
{
}

template<typename Info>
ref<MountedSourceAccessor<Info>>
makeMountedSourceAccessor(std::map<CanonPath, typename MountedSourceAccessor<Info>::Mount> mounts)
{
    return make_ref<MountedSourceAccessorImpl<Info>>(std::move(mounts));
}

} // namespace nix
