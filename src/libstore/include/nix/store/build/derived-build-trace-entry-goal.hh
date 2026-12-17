#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/build/goal-context.hh"
#include "nix/store/realisation.hh"

namespace nix {

class Worker;

/**
 * What a goal obtaining a derived build trace entry produces.
 */
struct DerivedBuildTraceEntryResult
{
    BuildResult buildResult;

    /**
     * The value of the derived build trace entry for the goal's output
     * deriving path. Set if the goal succeeds.
     */
    std::shared_ptr<const build_trace::Value> outputInfo;
};

inline const BuildResult::Failure * goalFailure(const DerivedBuildTraceEntryResult & result)
{
    return result.buildResult.tryGetFailure();
}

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
 *
 * @param id The output deriving path we're trying to realise.
 * This can be nested (dynamic derivations).
 */
asio::awaitable<DerivedBuildTraceEntryResult>
deriveBuildTraceEntry(GoalContext & goal, SingleDerivedPath::Built id, BuildMode buildMode);

} // namespace nix
