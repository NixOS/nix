#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/build/goal-context.hh"

namespace nix {

class Worker;

/**
 * What a goal realising a derivation output produces.
 */
struct DerivedOutputResult
{
    BuildResult buildResult;

    /**
     * The output path. Set if the goal succeeds.
     */
    std::optional<StorePath> outputPath;
};

inline const BuildResult::Failure * goalFailure(const DerivedOutputResult & result)
{
    return result.buildResult.tryGetFailure();
}

/**
 * A goal for finding out which store object a single derived output is.
 *
 * This is used by `DerivationResolutionGoal` to find out the outputs of
 * a derivation's inputs, for resolving CA derivations.
 *
 * `BuildTraceTrampolineGoal` and this goal are very similar. They both only
 * aim to find what the output should be given the build trace, and not to
 * actually download that output. The difference is what happens if our stores'
 * build traces (both this store's and the substituters') don't have it:
 *
 * - `BuildTraceTrampolineGoal` will just give up.
 *
 * - This goal will fall back on building the derivation to create a new entry.
 *
 * This fallback is *the* way that transitive dependencies get built in
 * the content-addressed case: resolving a derivation needs the outputs
 * of its inputs, and for a floating content-addressed input with no
 * build trace entry, building it is the only way to find out. It is
 * safe because this goal is only used for a derivation's inputs.
 *
 * (In contrast, the goals that only look the build trace up must not build:
 * `DerivationGoal` looks up its own outputs with `DrvOutputSubstitutionGoal`
 * before building them, so building there would cause a cycle.)
 *
 * Only such a build obtains the store object itself. When the output is
 * known statically, or from the build trace, the store object is not
 * obtained: resolving needs just its path, and `DerivationGoal` obtains
 * the store objects of its inputs if and when it builds. The exception
 * is repairing, where a known output that is not valid is built too.
 *
 * @param id The output deriving path we're trying to realise.
 * This can be nested (dynamic derivations).
 */
GoalBase::Co<DerivedOutputResult>
realiseDerivedOutput(GoalContext & goal, SingleDerivedPath::Built id, BuildMode buildMode);

} // namespace nix
