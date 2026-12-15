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
     * The "unresolution" that would revert what this goal does.
     *
     * Why do we need this? Well, it depends on how we use the newly-resolved
     * derivation. Sometimes we just need it to calculate its store path, e.g.
     * to look up build trace entries. Then we don't need this. But when we
     * want to build a resolved derivation, we need to make sure we have all
     * its inputs, and the problem with them being referred to by store paths
     * (once resolved) is we don't know *how* to get them. (Indeed, the point
     * of resolution is to be agnostic to how the inputs are produced.)
     *
     * This map allows us to look up the original deriving path for any path
     * for which we do not have the corresponding store object. This allows us
     * to try to get them the way they were originally specified, after the
     * fact. That allows building them too, not just trying to substitute them by
     * store path.
     */
    std::map<StorePath, SingleDerivedPath::Built> inputOrigins;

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
