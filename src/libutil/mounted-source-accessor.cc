#include "nix/util/mounted-source-accessor-impl.hh"

namespace nix {

template struct MountedSourceAccessor<>;

ref<MountedSourceAccessor<>> makeMountedSourceAccessor(std::map<CanonPath, ref<SourceAccessor>> mounts)
{
    std::map<CanonPath, MountedSourceAccessor<>::Mount> mounts2;
    for (auto & [path, accessor] : mounts)
        mounts2.emplace(path, MountedSourceAccessor<>::Mount{std::move(accessor), {}});
    return make_ref<MountedSourceAccessorImpl<std::monostate>>(std::move(mounts2));
}

} // namespace nix
