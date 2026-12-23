#pragma once

#include <variant>

#include "source-accessor.hh"

namespace nix {

/**
 * @tparam Info Extra information recorded with each mount, for the
 * owner of the accessor to look up with `getMount()`.
 */
template<typename Info = std::monostate>
struct MountedSourceAccessor : SourceAccessor
{
    struct Mount
    {
        ref<SourceAccessor> accessor;
        Info info;
    };

    /**
     * Mount `accessor` on `mountPoint`, unless something is already
     * mounted there, in which case that mount is kept.
     */
    virtual void mount(CanonPath mountPoint, ref<SourceAccessor> accessor, Info info) = 0;

    /**
     * Return what is mounted on `mountPoint`, or `std::nullopt` if
     * there is no such mount point.
     */
    virtual std::optional<Mount> getMount(CanonPath mountPoint) = 0;

    ~MountedSourceAccessor() override;
};

/**
 * Defined in `mounted-source-accessor-impl.hh`. Must be instantiated
 * by the user of each `Info` type.
 *
 * @param mounts Must include the root.
 */
template<typename Info>
ref<MountedSourceAccessor<Info>>
makeMountedSourceAccessor(std::map<CanonPath, typename MountedSourceAccessor<Info>::Mount> mounts);

/**
 * For the common case of no extra information per mount.
 *
 * @param mounts Must include the root.
 */
ref<MountedSourceAccessor<>> makeMountedSourceAccessor(std::map<CanonPath, ref<SourceAccessor>> mounts);

extern template struct MountedSourceAccessor<>;

} // namespace nix
