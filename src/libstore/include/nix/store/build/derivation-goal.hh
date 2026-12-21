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
#include "nix/store/build/goal-context.hh"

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
 *
 * @param drvPath The path of the derivation.
 * @param drv The derivation stored at `drvPath`.
 * @param wantedOutput The specific output that we need to build.
 *
 * @param storeDerivation Whether to write the (resolved) derivation to the
 * store before building it.
 *
 * @param inputOrigins For a resolved derivation, the deriving paths
 * its input store paths came from (see
 * `DerivationResolutionResult::inputOrigins`), so that inputs which
 * cannot be substituted can be built instead.
 *
 * @param mcExpectedBuilds Counts this goal among the expected builds
 * until it finishes.
 */
asio::awaitable<BuildResult> realiseDerivationOutput(
    GoalContext & goal,
    StorePath drvPath,
    ref<const Derivation> drv,
    OutputName wantedOutput,
    BuildMode buildMode,
    bool storeDerivation,
    std::map<StorePath, SingleDerivedPath::Built> inputOrigins,
    std::unique_ptr<MaintainCount<uint64_t>> mcExpectedBuilds);

} // namespace nix
