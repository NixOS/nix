#include "nix/store/build/derivation-trampoline-goal.hh"
#include "nix/store/build/derivation-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/derivations.hh"

#include <ranges>
#include <algorithm>

namespace nix {

using LoadedDerivation = std::pair<StorePath, Derivation>;

static GoalBase::Co<LoadedDerivation>
loadDerivation(GoalContext & goal, const SingleDerivedPath & drvReq, BuildMode buildMode);

GoalBase::Co<build_success::DerivationOutputs> derivationTrampoline(
    GoalContext & goal, ref<const SingleDerivedPath> drvReq, OutputsSpec wantedOutputs, BuildMode buildMode)
{
    auto [drvPath, drv] = co_await loadDerivation(goal, *drvReq, buildMode);
    co_return co_await derivationTrampoline(
        goal, std::move(drvPath), std::move(wantedOutputs), std::move(drv), buildMode);
}

static GoalBase::Co<LoadedDerivation>
loadDerivation(GoalContext & goal, const SingleDerivedPath & drvReq, BuildMode buildMode)
{
    auto & worker = goal.worker;

    goal.trace("need to load derivation from file");

    size_t nrFailed = 0;

    /* The first thing to do is to make sure that the derivation
       exists.  If it doesn't, it may be built from another derivation,
       or merely substituted. We can make goal to get it and not worry
       about which method it takes to get the derivation. */
    if (auto optDrvPath = [&]() -> std::optional<StorePath> {
            if (buildMode != bmNormal)
                return std::nullopt;

            auto drvPath = StorePath::dummy;
            try {
                drvPath = resolveDerivedPath(worker.store, drvReq);
            } catch (MissingRealisation &) {
                return std::nullopt;
            }
            /* Make `drvPath` a temporary root *before* checking
               whether it's valid. Otherwise the garbage collector
               could delete it right after the check, and we would
               skip obtaining it but then fail to read it below. If
               the garbage collector is deleting it right now,
               `addTempRoot()` waits for that to finish, so the
               check will see that it's gone. */
            worker.evalStore.addTempRoot(drvPath);
            auto cond = worker.evalStore.isValidPath(drvPath) || worker.store.isValidPath(drvPath);
            return cond ? std::optional{drvPath} : std::nullopt;
        }()) {
        goal.trace(
            fmt("already have drv '%s' for '%s', can go straight to building",
                worker.store.printStorePath(*optDrvPath),
                drvReq.to_string(worker.store)));
    } else {
        goal.trace("need to obtain drv we want to build");
        Goals waitees{worker.makeGoal(DerivedPath::fromSingle(drvReq))};
        nrFailed = co_await goal.await(std::move(waitees));
    }

    goal.trace("outer load and build derivation");

    if (nrFailed != 0) {
        throw build_error::DependencyFailed(
            HintFmt("failed to obtain derivation of '%s'", drvReq.to_string(worker.store)));
    }

    StorePath drvPath = resolveDerivedPath(worker.store, drvReq);

    /* `drvPath' should already be a root, but let's be on the safe
       side: if the user forgot to make it a root, we wouldn't want
       things being garbage collected while we're busy. */
    worker.evalStore.addTempRoot(drvPath);

    /* Get the derivation. It is probably in the eval store, but it might be in the main store:

         - Resolved derivation are resolved against main store realisations, and so must be stored there.

         - Dynamic derivations are built, and so are found in the main store.
     */
    auto drv = [&] {
        for (auto * drvStore : {&worker.evalStore, &worker.store})
            if (drvStore->isValidPath(drvPath))
                return drvStore->readDerivation(drvPath);
        /* This can only happen if something deleted the derivation
           despite the temporary root. */
        throw Error("derivation '%s' disappeared while trying to build it", worker.store.printStorePath(drvPath));
    }();

    co_return std::pair{std::move(drvPath), std::move(drv)};
}

GoalBase::Co<build_success::DerivationOutputs> derivationTrampoline(
    GoalContext & goal, StorePath drvPath, OutputsSpec wantedOutputs, Derivation drv, BuildMode buildMode)
{
    auto & worker = goal.worker;

    goal.trace("have derivation, will kick off derivations goals per wanted output");

    auto resolvedWantedOutputs = std::visit(
        overloaded{
            [&](const OutputsSpec::Names & names) -> OutputsSpec::Names { return names; },
            [&](const OutputsSpec::All &) -> OutputsSpec::Names {
                StringSet outputs;
                for (auto & [outputName, _] : drv.outputs)
                    outputs.insert(outputName);
                return outputs;
            },
        },
        wantedOutputs.raw);

    /* Must have at least one wanted output. This is assumed below. */
    assert(!resolvedWantedOutputs.empty());

    std::map<OutputName, std::shared_ptr<Goal<build_success::OutputRealisation>>> concreteDrvGoals;

    /* Build this step! */

    auto sharedDrv = make_ref<const Derivation>(std::move(drv));

    for (auto & output : resolvedWantedOutputs) {
        auto g = worker.makeDerivationGoal(drvPath, sharedDrv, output, buildMode, false);
        g->preserveFailure = true;
        /* We will finish with it ourselves, as if we were the derivational goal. */
        concreteDrvGoals.insert_or_assign(output, std::move(g));
    }

    Goals waitees;
    for (auto & [_, g] : concreteDrvGoals)
        waitees.push_back(g);
    auto nrFailed = co_await goal.await(std::move(waitees));

    goal.trace("outer build done");

    if (nrFailed != 0) {
        auto gi = std::ranges::find_if(concreteDrvGoals, [](const auto & entry) -> bool {
            /* Note that without --keep-going waitees might be cancelled before
               we are woken up. */
            return entry.second->getFailure();
        });

        assert(gi != concreteDrvGoals.end() && "expected a failing goal");
        assert(gi->second->getFailure() && "failing goal does not report a failed build result");

        /* Report the exit status of *some* failing goal. This might not be strictly
           correct, since multiple subgoals can fail independently, but this should be
           a good enough heuristic without --keep-going. */
        gi->second->rethrowFailure();
    }

    build_success::DerivationOutputs outputs;

    for (auto & [output, g] : concreteDrvGoals)
        std::visit(
            overloaded{
                [&](const build_success::Built<UnkeyedRealisation> & built) {
                    /* The outputs built were built by at most one build, so
                       they share its timings. */
                    if (!outputs.built)
                        outputs.built = build_success::Built<SingleDrvOutputs>{.timings = built.timings};
                    outputs.built->value.insert_or_assign(output, built.value);
                },
                [&](const auto & obtained) { outputs.obtained.insert_or_assign(output, obtained); },
            },
            *g->result);

    co_return outputs;
}

} // namespace nix
