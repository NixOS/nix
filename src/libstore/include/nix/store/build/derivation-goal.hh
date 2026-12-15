#pragma once
///@file

#include "nix/store/derivation/structured-attrs.hh"
#include "nix/store/derivations.hh"
#include "nix/store/derivation/options.hh"
#include "nix/store/build/derivation-building-misc.hh"
#include "nix/store/outputs-spec.hh"
#include "nix/store/store-api.hh"
#include "nix/store/pathlocks.hh"
#include "nix/store/build/goal.hh"

namespace nix {

using std::map;

/**
 * A goal for realising a single output of a derivation. Various sorts of
 * fetching (which will be done by other goal types) is tried, and if none of
 * those succeed, the derivation is attempted to be built.
 *
 * This is a purely "administrative" goal type, which doesn't do any
 * "real work" of substituting (that would be `StoreObjectSubstitutionGoal` or
 * `BuildTraceEntrySubstitutionGoal`) or building (that would be a
 * `DerivationBuildingGoal`). This goal type creates those types of
 * goals to attempt each way of realisation a derivation; they are tried
 * sequentially in order of preference.
 *
 * The derivation must already be gotten (in memory, in C++, parsed) and passed
 * to the caller. If the derivation itself needs to be gotten first, a
 * `DerivationTrampolineGoal` goal must be used instead.
 */
struct DerivationGoal : public Goal
{
    void anchor() override;

    /**
     * The path of the derivation.
     *
     * Together with `wantedOutput`, also the key by which the `Worker`
     * finds this goal in its goal maps (see `Worker::removeGoal`).
     */
    StorePath drvPath;

    /**
     * The specific outputs that we need to build.
     *
     * Together with `drvPath`, also the key by which the `Worker` finds
     * this goal in its goal maps (see `Worker::removeGoal`).
     */
    OutputName wantedOutput;

    /**
     * @param storeDerivation See `DerivationBuildingGoal`. This is just passed along.
     *
     * @param inputOrigins For a resolved derivation, the deriving paths
     * its input store paths came from (see
     * `DerivationResolutionGoal::inputOrigins`), so that inputs which
     * cannot be substituted can be built instead.
     */
    DerivationGoal(
        const StorePath & drvPath,
        ref<const Derivation> drv,
        const OutputName & wantedOutput,
        Worker & worker,
        BuildMode buildMode,
        bool storeDerivation,
        std::map<StorePath, SingleDerivedPath::Built> inputOrigins = {});
    ~DerivationGoal() = default;

private:

    /**
     * The states.
     *
     * @param drv The derivation stored at `drvPath`.
     *
     * @param mcExpectedBuilds Counts this goal among the expected builds
     * until it finishes.
     */
    Co<BuildResult> init(
        ref<const Derivation> drv,
        BuildMode buildMode,
        bool storeDerivation,
        std::map<StorePath, SingleDerivedPath::Built> inputOrigins,
        std::unique_ptr<MaintainCount<uint64_t>> mcExpectedBuilds);
};

} // namespace nix
