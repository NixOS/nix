#include "nix/store/build/derivation-resolution-goal.hh"
#include "nix/store/build/derived-build-trace-entry-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"
#include "nix/store/derivation/resolution.hh"

#include <nlohmann/json.hpp>

#include <array>

namespace nix {

void DerivationResolutionGoal::anchor() {}

DerivationResolutionGoal::DerivationResolutionGoal(
    const StorePath & drvPath, ref<const Derivation> drv, Worker & worker, BuildMode buildMode)
    : Goal(worker, init(std::move(drv), buildMode))
    , drvPath(drvPath)
{
    name = fmt("resolving derivation '%s'", worker.store.printStorePath(drvPath));
    trace("created");
}

namespace derivation_resolution_goal {

/**
 * Map from output deriving path to the `DerivedBuildTraceEntryGoal` that gets
 * its output path (from the build trace, or by building).
 */
using ResolutionInputGoals = std::map<SingleDerivedPath::Built, std::shared_ptr<DerivedBuildTraceEntryGoal>>;

/**
 * Resolve `drv` with the output paths of its inputs, as found by
 * `inputGoals`.
 */
static std::unique_ptr<std::pair<StorePath, BasicDerivation>> resolveWithInputGoals(
    Worker & worker, const StorePath & drvPath, const Derivation & drv, const ResolutionInputGoals & inputGoals)
{
    /* A derivation that does not need resolving (see `shouldResolve`)
       is resolved in place: built as it is, only with the outputs of its input derivations
       as input sources, rather than as a derivation of its own. In
       particular, it keeps its output paths, which resolving it would
       compute anew. */
    if (!shouldResolve(drv))
        return std::make_unique<std::pair<StorePath, BasicDerivation>>(
            drvPath, drv.mapInputs([&](const std::set<SingleDerivedPath> & inputs) {
                StorePathSet srcs;
                for (auto & input : inputs)
                    std::visit(
                        overloaded{
                            [&](const SingleDerivedPath::Opaque & op) { srcs.insert(op.path); },
                            [&](const SingleDerivedPath::Built & built) {
                                /* Every input goal succeeded (see `init`), and a
                                   `DerivedBuildTraceEntryGoal` that succeeds always knows its
                                   output path. */
                                auto mGoal = get(inputGoals, built);
                                assert(mGoal && (*mGoal)->outputPath);
                                srcs.insert(*(*mGoal)->outputPath);
                            },
                        },
                        input.raw());
                return srcs;
            }));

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
            if (!(*mGoal)->outputInfo)
                return std::nullopt;
            return (*mGoal)->outputInfo->outPath;
        });

    /* Every input goal succeeded (see `init`), and a `DerivedBuildTraceEntryGoal`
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

    return std::make_unique<std::pair<StorePath, BasicDerivation>>(std::move(pathResolved), std::move(*attempt));
}

} // namespace derivation_resolution_goal

Goal::Co<BuildResult> DerivationResolutionGoal::init(ref<const Derivation> drvRef, BuildMode buildMode)
{
    using namespace derivation_resolution_goal;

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
                        auto g =
                            worker.makeDerivedBuildTraceEntryGoal(built, buildMode == bmRepair ? bmRepair : bmNormal);
                        inputGoals.insert_or_assign(built, g);
                        waitees.push_back(upcast_goal(g));
                    }},
                input.raw());
        }

        nrFailed = co_await await(std::move(waitees));

        trace("all inputs realised");
    }

    if (nrFailed != 0) {
        throw dependenciesFailed(worker.store, drvPath, drv, nrFailed);
    }

    for (auto & [input, goal] : inputGoals)
        if (goal->outputInfo)
            inputOrigins.insert_or_assign(goal->outputInfo->outPath, input);

    resolvedDrv = resolveWithInputGoals(worker, drvPath, drv, inputGoals);
    co_return BuildResult{.inner = BuildResult::Success{.status = BuildResult::Success::AlreadyValid}};
}

} // namespace nix
