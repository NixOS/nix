#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/build/goal-context.hh"
#include "nix/store/realisation.hh"

namespace nix {

class Worker;

/**
 * What a goal looking up a base build trace entry produces.
 */
struct BuildTraceResult
{
    BuildResult buildResult;

    /**
     * The value of the build trace entry for the given key, if it was
     * found.
     */
    std::shared_ptr<const UnkeyedRealisation> outputInfo;
};

inline const BuildResult::Failure * goalFailure(const BuildTraceResult & result)
{
    return result.buildResult.tryGetFailure();
}

/**
 * Try to obtain a base (not derived)
 * @ref build_trace::Entry "build trace entry" for the given key.
 *
 * This is the build trace lookup of the
 * [output path resolution](https://nix.dev/manual/nix/latest/store/resolution.html#rule-output-path) rule.
 *
 * This goal takes a concrete `build_trace::Key` (a derivation's store path
 * and output name), and looks up its `build_trace::Value`, locally and
 * then from substituters. For nested/dynamic derivations, see
 * `DerivedBuildTraceEntryGoal`, which gets the derivation first.
 *
 * `id.drvPath` should refer to a resolved derivation, since a base build trace
 * only has entries for those. For any other key, a well-behaved store has no
 * entry, and this goal will find nothing. (A derived entry should instead be
 * derived from base entries; see @ref DerivedBuildTraceEntryGoal.)
 *
 * @todo A misbehaving store could still answer an unresolved key with a
 * derived entry, which this goal would trust as is. Such keys should be
 * rejected, or their entries checked against base entries.
 *
 * This goal only obtains the build trace entry. If the output store object
 * itself should also be substituted, that is the responsibility of the
 * caller.
 *
 * It also never falls back on building the output. If it did, that would cause
 * a cycle in certain cases, such as when @ref DerivationGoal looks up its own
 * outputs with this goal before building them.
 *
 * @param id The key of the build trace entry we're trying to find.
 */
asio::awaitable<BuildTraceResult> substituteBuildTraceEntry(GoalContext & goal, DrvOutput id);

} // namespace nix
