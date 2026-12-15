#pragma once
///@file

#include "nix/store/derivations.hh"
#include "nix/store/derivation/options.hh"
#include "nix/store/build/derivation-building-misc.hh"
#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"

namespace nix {

struct BuilderFailureError;
class DerivedBuildTraceEntryGoal;

/**
 * A goal for resolving a derivation. Resolving a derivation (@see
 * `Derivation::tryResolve`) simplifies its inputs, replacing
 * `inputDrvs` with `inputSrcs`.
 *
 * It implements the [derivation rule](https://nix.dev/manual/nix/latest/store/resolution.html#big-step-derivation)
 * of big-step resolution, resolving each input with
 * @ref DerivedBuildTraceEntryGoal.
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
 */
struct DerivationResolutionGoal : public Goal
{
    void anchor() override;

    friend class Worker;

    DerivationResolutionGoal(
        const StorePath & drvPath, ref<const Derivation> drv, Worker & worker, BuildMode buildMode);

    /**
     * The resolved derivation and its path, once the goal succeeds. A
     * derivation that does not need resolving (see `shouldResolve`)
     * keeps its own path.
     */
    std::unique_ptr<std::pair<StorePath, BasicDerivation>> resolvedDrv;

    /**
     * The store path each output of an input derivation resolved to,
     * once the goal succeeds. Only the path: the store object itself
     * may not have been obtained (it may be known from the build trace
     * alone), which is for whoever builds the derivation to see to.
     */
    std::map<SingleDerivedPath::Built, StorePath> inputPaths;

private:

    /**
     * The path of the derivation.
     *
     * Also the key by which the `Worker` finds this goal in its goal
     * maps (see `Worker::removeGoal`).
     */
    StorePath drvPath;

    Co<BuildResult> init(ref<const Derivation> drvRef, BuildMode buildMode);
};

} // namespace nix
