#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/build/goal-context.hh"
#include "nix/store/realisation.hh"

namespace nix {

class Worker;

/**
 * What a goal looking up the build trace of a derivation output
 * produces.
 */
struct BuildTraceResult
{
    BuildResult buildResult;

    /**
     * The realisation corresponding to the given output id, if it
     * was found.
     */
    std::shared_ptr<const UnkeyedRealisation> outputInfo;
};

inline const BuildResult::Failure * goalFailure(const BuildTraceResult & result)
{
    return result.buildResult.tryGetFailure();
}

/**
 * Try to obtain build trace key-value pairs for a concrete derivation output.
 *
 * This goal takes a concrete `DrvOutput` (StorePath + output name) and queries
 * substituters for the realisation. For nested/dynamic derivations, use
 * `BuildTraceTrampolineGoal` which resolves the path first.
 *
 * If the output store object itself should also be substituted, that is
 * the responsibility of the caller to do so.
 *
 * It never falls back on building the output: `DerivationGoal` looks
 * up its own outputs with this goal before building them, so building
 * here would cause a cycle.
 *
 * @param id The concrete derivation output we're trying to find.
 *
 * @todo rename this `BuildTraceGoal` (hence `BuildTraceTrampolineGoal`'s
 * name), which will make sense especially once `Realisation` is renamed
 * to `BuildTraceEntry`.
 */
GoalBase::Co<BuildTraceResult> substituteDrvOutput(GoalContext & goal, DrvOutput id);

} // namespace nix
