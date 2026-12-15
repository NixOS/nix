#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/realisation.hh"

namespace nix {

class Worker;
class BuildTraceEntrySubstitutionGoal;

/**
 * This is the "outermost" goal type relating to build trace lookups.
 *
 * It handles nested `SingleDerivedPath::Built` (dynamic derivations) by
 * recursively resolving the path before delegating to
 * `BuildTraceEntrySubstitutionGoal`.
 *
 * This is analogous to `DerivationTrampolineGoal` which handles nested paths
 * for derivation building.
 */
class BuildTraceTrampolineGoal : public Goal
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

    BuildTraceTrampolineGoal(const SingleDerivedPath::Built & id, Worker & worker);

    /**
     * The realisation corresponding to the given output id.
     * Will be filled once we can get it.
     */
    std::shared_ptr<const UnkeyedRealisation> outputInfo;

private:
    Co<BuildResult> init();
};

} // namespace nix
