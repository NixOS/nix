#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/realisation.hh"

namespace nix {

class Worker;
class BuildTraceEntrySubstitutionGoal;

/**
 * A goal for obtaining the
 * [derived build trace entry](https://nix.dev/manual/nix/latest/store/build-trace.html#derived)
 * of a single derived output, without building the output.
 *
 * It handles nested `SingleDerivedPath::Built` (dynamic derivations) by
 * getting the derivation with `DerivedBuildTraceEntryGoal`, which may
 * build it, before delegating to `BuildTraceEntrySubstitutionGoal`,
 * after resolving the derivation with `DerivationResolutionGoal` if it
 * needs that.
 *
 * It never builds the output it looks up, only (through
 * `DerivedBuildTraceEntryGoal` and `DerivationResolutionGoal`) its
 * dependencies. So it can look an output up before that output is
 * built, without building it in turn.
 *
 * This is analogous to `DerivationTrampolineGoal` which handles nested paths
 * for derivation building.
 */
class DerivedBuildTraceEntrySubstitutionGoal : public Goal
{
    void anchor() override;

public:
    /**
     * The output deriving path we're trying to resolve.
     * This can be nested (dynamic derivations).
     *
     * Also the key by which the `Worker` finds this goal in its goal
     * maps (see `Worker::removeGoal`).
     */
    const SingleDerivedPath::Built id;

    DerivedBuildTraceEntrySubstitutionGoal(const SingleDerivedPath::Built & id, Worker & worker);

    /**
     * The realisation corresponding to the given output id.
     * Will be filled once we can get it.
     */
    std::shared_ptr<const UnkeyedRealisation> outputInfo;

private:
    Co<BuildResult> init();
};

} // namespace nix
