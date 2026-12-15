#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/realisation.hh"

namespace nix {

class Worker;

/**
 * A goal for obtaining the
 * [derived build trace entry](https://nix.dev/manual/nix/latest/store/build-trace.html#derived)
 * of a single derived output, building the output if need be.
 *
 * It implements the [output rule](https://nix.dev/manual/nix/latest/store/resolution.html#big-step-output) of
 * big-step resolution, one step for each premise.
 *
 * It handles nested `SingleDerivedPath::Built` (dynamic derivations) by
 * getting the derivation with this goal in turn, which may build it. It
 * then looks the entry up: statically, or with
 * @ref BuildTraceEntrySubstitutionGoal, after resolving the derivation
 * with @ref DerivationResolutionGoal (whose inputs are in turn obtained
 * with this goal) if it needs that.
 *
 * If our stores' build traces (both this store's and the substituters')
 * don't have the entry, it falls back on building the output (with
 * `Worker::makeGoal`) to create a new entry. For a floating
 * content-addressing derivation with no build trace entry, building it
 * is the only way to find out its output.
 *
 * So this goal must not be used to look up an output before building
 * that output itself, which would be a cycle: `DerivationGoal` looks up
 * its own output with @ref BuildTraceEntrySubstitutionGoal directly
 * instead.
 */
class DerivedBuildTraceEntryGoal : public Goal
{
    void anchor() override;

public:
    /**
     * The output deriving path we're trying to realise.
     * This can be nested (dynamic derivations).
     *
     * Also the key by which the `Worker` finds this goal in its goal
     * maps (see `Worker::removeGoal`).
     */
    const SingleDerivedPath::Built id;

    DerivedBuildTraceEntryGoal(const SingleDerivedPath::Built & id, Worker & worker, BuildMode buildMode);

    /**
     * The value of the derived build trace entry for `id`. Will be set once
     * the goal succeeds.
     */
    std::shared_ptr<const build_trace::Value> outputInfo;

private:
    Co<BuildResult> init(BuildMode buildMode);
};

} // namespace nix
