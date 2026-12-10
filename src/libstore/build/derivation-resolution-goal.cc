#include "nix/store/build/derivation-resolution-goal.hh"
#include "nix/store/build/derived-output-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"
#include "nix/store/derivation/resolution.hh"

#include <nlohmann/json.hpp>

#include <array>

namespace nix {

/**
 * Map from output deriving path to the `DerivedOutputGoal` that gets
 * its output path (from the build trace, or by building).
 */
using ResolutionInputGoals = std::map<SingleDerivedPath::Built, std::shared_ptr<Goal<StorePath>>>;

/**
 * Resolve `drv` with the output paths of its inputs, as found by
 * `inputGoals`.
 */
static std::pair<StorePath, BasicDerivation> resolveWithInputGoals(
    Worker & worker, const StorePath & drvPath, const Derivation & drv, const ResolutionInputGoals & inputGoals)
{
    experimentalFeatureSettings.require(Xp::CaDerivations);

    /* We are be able to resolve this derivation based on the
       now-known results of dependencies. If so, we become a
       stub goal aliasing that resolved derivation goal. */

    auto attempt = tryResolve(
        drv,
        worker.store,
        [&](ref<const SingleDerivedPath> inputDrv, const std::string & outputName) -> std::optional<StorePath> {
            auto mGoal = get(inputGoals, SingleDerivedPath::Built{inputDrv, outputName});
            if (!mGoal)
                return std::nullopt;
            return (*mGoal)->result;
        });

    /* Every input goal succeeded (see `init`), and a `DerivedOutputGoal`
       that succeeds always knows its output path. */
    assert(attempt);

    auto pathResolved = computeStorePath(worker.store, unresolve(*attempt));

    Activity act(
        *logger,
        lvlInfo,
        actBuildWaiting, /* TODO: Is this the right type of activity? */
        fmt("resolved derivation: '%s' -> '%s'",
            worker.store.printStorePath(drvPath),
            worker.store.printStorePath(pathResolved)),
        std::to_array<Logger::Field>({
            worker.store.printStorePath(drvPath),
            worker.store.printStorePath(pathResolved),
        }));

    return {std::move(pathResolved), std::move(*attempt)};
}

GoalBase::Co<DerivationResolutionResult>
resolveDerivation(GoalContext & goal, StorePath drvPath, ref<const Derivation> drvRef, BuildMode buildMode)
{
    auto & worker = goal.worker;

    const Derivation & drv = *drvRef;

    ResolutionInputGoals inputGoals;
    size_t nrFailed;
    {
        Goals waitees;

        for (const auto & input : drv.inputs) {
            std::visit(
                overloaded{
                    [&](const SingleDerivedPath::Opaque &) {
                        /* Source paths don't need to be waited on */
                    },
                    [&](const SingleDerivedPath::Built & built) {
                        auto g = worker.makeDerivedOutputGoal(built, buildMode == bmRepair ? bmRepair : bmNormal);
                        inputGoals.insert_or_assign(built, g);
                        waitees.push_back(g);
                    }},
                input.raw());
        }

        nrFailed = co_await goal.await(std::move(waitees));

        goal.trace("all inputs realised");
    }

    if (nrFailed != 0) {
        throw dependenciesFailed(worker.store, drvPath, drv, nrFailed);
    }

    std::map<StorePath, SingleDerivedPath::Built> inputOrigins;
    for (auto & [input, goal] : inputGoals)
        inputOrigins.insert_or_assign(*goal->result, input);

    co_return DerivationResolutionResult{
        .resolvedDrv = resolveWithInputGoals(worker, drvPath, drv, inputGoals),
        .inputOrigins = std::move(inputOrigins),
    };
}

} // namespace nix
