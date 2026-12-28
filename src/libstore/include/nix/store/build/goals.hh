#pragma once
///@file
///
/// The goals of the `Worker`, each a coroutine run as a goal (see
/// `Goal`), and made by the `Worker` (see its `make…Goal` functions).
///
/// They implement [resolution](https://nix.dev/manual/nix/latest/store/resolution.html)
/// in two layers:
///
/// - The *primitive steps*, which each take terms that are resolved
///   already, and do one thing, without falling back on anything else:
///   looking up the build trace (`substituteBuildTraceEntry`),
///   substituting a store object (`substituteStoreObject`), and building
///   a resolved derivation (`buildBasicDerivation`).
///
/// - The *strategy*, which combines them: resolving a derivation
///   (`resolveDerivation`), and, for an output of a derivation given by a
///   deriving path, finding out which store object it is
///   (`resolveOutput`, the reference) and making that store object
///   present (`realiseOutput`, the referent). These are mutually
///   recursive, but only ever on smaller terms: the derivation an output
///   is of, and its inputs. Requests for sets of outputs fan out to them
///   (`derivationTrampoline`).

#include "nix/store/build/goal.hh"
#include "nix/store/build/goal-context.hh"
#include "nix/store/build-result.hh"
#include "nix/store/derivations.hh"
#include "nix/store/derived-path.hh"
#include "nix/store/realisation.hh"
#include "nix/store/store-api.hh"
#include "nix/util/util.hh"

namespace nix {

/* ---------------------------------------------------------------------------
 * Primitive steps
 * ------------------------------------------------------------------------ */

/**
 * What the coroutine building a derivation (`buildBasicDerivation`) may
 * do: complete the goal for each output with its result.
 */
using BuildingGoalContext = MultiGoalContext<OutputName, BuildResult>;

/**
 * Make a store object present by substituting it (with its closure).
 *
 * @param storePath The store path that should be realised through a
 * substitute.
 * @param repair Whether to try to repair a valid path.
 * @param ca Content address for recomputing the store path.
 */
asio::awaitable<BuildResult>
substituteStoreObject(GoalContext & goal, StorePath storePath, RepairFlag repair, std::optional<ContentAddress> ca);

/**
 * Look up a base build trace entry: the
 * [build trace lookup](https://nix.dev/manual/nix/latest/store/resolution.html#rule-output-path)
 * of output path resolution.
 *
 * It looks the entry up locally (in both the store and the eval
 * store), and then in the substituters, recording what it finds
 * there locally. It never builds anything.
 *
 * `id.drvPath` must refer to a resolved derivation, since a base build
 * trace only has entries for those: for any other key, a well-behaved
 * store has no entry, and this finds nothing.
 *
 * @return The value of the entry, or nothing if no store has one. A
 * substituter failing (rather than just not having it) is thrown,
 * unless we may fall back on building (`--fallback`), in which case it
 * is just nothing found either.
 *
 * @todo A misbehaving store could still answer an unresolved key with a
 * derived entry, which this would trust as is.
 */
asio::awaitable<std::optional<build_trace::Value>> substituteBuildTraceEntry(GoalContext & goal, build_trace::Key id);

/**
 * Build a resolved derivation, whose inputs must all be present
 * already: obtaining them is for the caller to do first. Substitution,
 * (or any other method of obtaining the outputs) will not be attempted
 * either.
 *
 * Its goal is a multi-goal, with a goal per output (see `MultiGoalContext`),
 * which it completes with the result of the build for that output. It
 * does so as soon as it has that output: with `builder-rpc-v0`, the
 * builder may submit an output long before it has finished the others,
 * so that whoever needs only that one can go on (e.g. building a Rust
 * crate that only needs the metadata of its dependency, which `rustc`
 * emits long before it is done compiling it).
 *
 * @param drvPath The path of the derivation.
 *
 * @param drv The derivation to build, with the outputs of its input
 * derivations already added to its input sources.
 *
 * @param mcExpectedBuilds Counts this build among the expected builds
 * until it finishes.
 */
asio::awaitable<void> buildBasicDerivation(
    BuildingGoalContext & goal,
    StorePath drvPath,
    ref<const BasicDerivation> drv,
    BuildMode buildMode,
    std::unique_ptr<MaintainCount<uint64_t>> mcExpectedBuilds);

/* ---------------------------------------------------------------------------
 * Strategy
 * ------------------------------------------------------------------------ */

/**
 * A derivation, resolved: what to build for it.
 */
struct Resolution
{
    /**
     * The path of the derivation to build: the resolved derivation's
     * own, or, if it was resolved in place (see `resolveDerivation`),
     * that of the derivation it was resolved from.
     */
    StorePath drvPath;

    /**
     * The derivation to build, whose inputs are all store paths.
     */
    ref<const BasicDerivation> drv;

    /**
     * Where each input of `drv` that is the output of an input
     * derivation came from: the reverse of resolving it, so that it can
     * be obtained (by realising where it came from) if it is missing.
     * Inputs that were input sources all along are not here.
     */
    std::map<StorePath, SingleDerivedPath::Built> inputOrigins;
};

/**
 * Resolve a derivation (@see `Derivation::tryResolve`): replace its
 * inputs with the store paths they resolve to.
 *
 * It implements the
 * [derivation rule](https://nix.dev/manual/nix/latest/store/resolution.html#big-step-derivation)
 * of big-step resolution, resolving each input with `resolveOutput`
 * (which needs only the input's path, not its contents).
 *
 * Conceptually, we resolve all derivations. For input-addressed
 * derivations (that don't transtively depend on content-addressed
 * derivations), however, the resolved derivation is not a derivation of
 * its own, but keeps the path of the original, which is built with its
 * inputs resolved. As a derivation of its own, its output paths would
 * appear invalid (if we tried to verify them), since they are computed
 * from the original, unresolved inputs.
 *
 * That said, if we ever made the new flavor of input-addressing as described
 * in issue #9259, then the input-addressing would be based on the resolved
 * inputs, and we like the CA case *would* use the output of this goal.
 *
 * (The point of this discussion is not to randomly stuff information on
 * a yet-unimplemented feature (issue #9259) in the codebase, but
 * rather, to illustrate that there is no inherent tension between
 * explicit derivation resolution and input-addressing in general. That
 * tension only exists with the type of input-addressing we've
 * historically used.)
 *
 * @param drvPath The path of the derivation.
 */
asio::awaitable<std::shared_ptr<const Resolution>>
resolveDerivation(GoalContext & goal, StorePath drvPath, ref<const Derivation> drv);

/**
 * A derivation, and its path.
 */
struct LoadedDerivation
{
    StorePath drvPath;
    ref<const Derivation> drv;
};

/**
 * Obtain the derivation @p drvReq refers to, and read it, on behalf of
 * @p goal. If it is the output of another derivation, that output is
 * realised (with `realiseOutput`), since we need its contents to read
 * it. Otherwise it is one we were given in memory (see
 * `Worker::knownDerivations`), or in one of our stores, or else
 * substituted.
 */
asio::awaitable<LoadedDerivation> getDerivation(GoalContext & goal, const SingleDerivedPath & drvReq);

/**
 * Which store object an output of a derivation is.
 */
struct OutputResolution
{
    /**
     * The value of the output's (derived) build trace entry. Only
     * missing if finding it out needed a build that failed (`built`).
     */
    std::optional<build_trace::Value> value;

    /**
     * If finding it out needed building the output (because no build
     * trace had an entry for it), the result of that build, for this
     * output. Building it also obtained the output itself, as well as
     * the derivation's other outputs.
     */
    std::optional<BuildResult> built;
};

inline const BuildResult::Failure * goalFailure(const OutputResolution & result)
{
    return result.built ? result.built->tryGetFailure() : nullptr;
}

/**
 * Find out which store object an output of a derivation is: the
 * [output rule](https://nix.dev/manual/nix/latest/store/resolution.html#big-step-output)
 * of big-step resolution, which only needs references, not referents.
 *
 * Its premises, one step each:
 *
 * - the derivation, obtained (if it is the output of another derivation,
 *   with `realiseOutput`, since we must read it);
 *
 * - the output's path, if the derivation fixes it statically;
 *
 * - otherwise, the derivation resolved (with `resolveDerivation`), and
 *   the base build trace entry for the resolved derivation (with
 *   `substituteBuildTraceEntry`).
 *
 * When there is no such entry, resolution is stuck: then this builds the
 * resolved derivation, which adds the entry. Building needs the contents
 * of its inputs, which it obtains with `realiseOutput`: so this
 * recurses, but only on the derivation's inputs.
 */
asio::awaitable<OutputResolution> resolveOutput(GoalContext & goal, SingleDerivedPath::Built id);

/**
 * Make an output of a derivation present in the store: find out which
 * store object it is (with `resolveOutput`, which may have built it),
 * and then find it valid already, or substitute it, or failing that,
 * build it.
 *
 * This is the goal per output that requests for outputs fan out to
 * (see `derivationTrampoline`), so that requests for overlapping sets of
 * outputs share it.
 */
asio::awaitable<BuildResult> realiseOutput(GoalContext & goal, SingleDerivedPath::Built id, BuildMode buildMode);

/**
 * Realise a set of outputs of a derivation, for a request for them (a
 * `DerivedPath::Built`).
 *
 * It only expands the set of outputs (for which it gets the derivation,
 * if the request is for all of them), makes a goal per output
 * (`realiseOutput`), and merges their results. Requests for overlapping
 * sets of outputs (one goal of this kind each) thus share the goals for
 * the outputs they have in common, and the work they do.
 *
 * @param drvReq How to obtain the derivation (its path, or, for dynamic
 * derivations, the output of another derivation that it is).
 */
asio::awaitable<BuildResult> derivationTrampoline(
    GoalContext & goal, ref<const SingleDerivedPath> drvReq, OutputsSpec wantedOutputs, BuildMode buildMode);

} // namespace nix
