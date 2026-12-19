#include "nix/store/derivations.hh"
#include "nix/store/derivation/resolution.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/build/store-object-substitution-goal.hh"
#include "nix/store/build/derivation-trampoline-goal.hh"
#include "nix/util/strings.hh"
#include <memory>

namespace nix {

void LocalBuilder::buildPaths(const std::vector<DerivedPath> & reqs, BuildMode buildMode)
{
    getWorker()->buildPaths(reqs, buildMode);
}

std::vector<KeyedBuildResult>
LocalBuilder::buildPathsWithResults(const std::vector<DerivedPath> & reqs, BuildMode buildMode)
{
    return getWorker()->buildPathsWithResults(reqs, buildMode);
}

BuildResult LocalBuilder::buildDerivation(const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode)
{
    /* A BasicDerivation may not have a registered .drv path whose references
       keep its inputs alive. */
    store->addTempRoots(drv.inputs);

    return getWorker()->buildDerivation(drvPath, drv, buildMode);
}

void LocalBuilder::ensurePath(const StorePath & path)
{
    /* Protect existing paths too, before checking validity so that GC cannot
       delete the path between the check and registering the root. */
    store->addTempRoot(path);

    /* If the path is already valid, we're done. */
    if (store->isValidPath(path))
        return;

    getWorker()->ensurePath(path);
}

void LocalBuilder::repairPath(const StorePath & path)
{
    getWorker()->repairPath(path);
}

void Worker::buildPaths(const std::vector<DerivedPath> & reqs, BuildMode buildMode)
{
    /* The same goal, once each, however many times it is requested. */
    Goals goals;
    std::set<GoalPtr> requested;
    for (auto & br : reqs)
        if (auto goal = makeGoal(br, buildMode); requested.insert(goal).second)
            goals.push_back(goal);

    run(goals);

    StringSet failed;
    std::optional<BuildResult::Failure> failure;
    for (auto & i : goals) {
        if (auto * f = i->buildResult ? i->buildResult->tryGetFailure() : nullptr) {
            if (failure)
                logError(f->info());
            else
                failure = *f;
        }
        if (!i->buildResult || i->buildResult->tryGetFailure()) {
            if (auto i2 = dynamic_cast<DerivationTrampolineGoal *>(i.get()))
                failed.insert(i2->drvReq->to_string(store));
            else if (auto i2 = dynamic_cast<StoreObjectSubstitutionGoal *>(i.get()))
                failed.insert(store.printStorePath(i2->getStorePath()));
        }
    }

    if (failed.size() == 1 && failure) {
        failure->withExitStatus(exitStatusFlags.failingExitStatus());
        throw BuildError(std::move(*failure));
    } else if (!failed.empty()) {
        auto exitStatus = exitStatusFlags.failingExitStatus();
        if (failure)
            logError(failure->info());
        throw Error(exitStatus, "build of %s failed", concatStringsSep(", ", quoteStrings(failed)));
    }
}

std::vector<KeyedBuildResult> Worker::buildPathsWithResults(const std::vector<DerivedPath> & reqs, BuildMode buildMode)
{
    Goals goals;
    std::vector<std::pair<const DerivedPath &, GoalPtr>> state;

    /* The same goal, once each, however many times it is requested
       (and then reported for each request). */
    std::set<GoalPtr> requested;

    for (const auto & req : reqs) {
        auto goal = makeGoal(req, buildMode);
        if (requested.insert(goal).second)
            goals.push_back(goal);
        state.push_back({req, goal});
    }

    run(goals);

    std::vector<KeyedBuildResult> results;
    results.reserve(state.size());

    for (auto & [req, goalPtr] : state) {
        /* Goals that were never started or were cancelled have not
           finished, so have no result to report. Skip them. */
        if (!goalPtr->buildResult)
            continue;
        results.emplace_back(
            KeyedBuildResult{
                *goalPtr->buildResult,
                /* .path = */ req,
            });
    }

    return results;
}

BuildResult Worker::buildDerivation(const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode)
{
    auto goal = makeDerivationTrampolineGoal(drvPath, OutputsSpec::All{}, unresolve(drv), buildMode);

    try {
        run(Goals{goal});
        assert(goal->buildResult);
        return *goal->buildResult;
    } catch (Error & e) {
        return BuildResult{
            .inner = BuildResult::Failure{{
                .status = BuildResult::Failure::MiscFailure,
                .msg = e.msg(),
            }}};
    };
}

void Worker::ensurePath(const StorePath & path)
{
    /* If the path is already valid, we're done. */
    if (store.isValidPath(path))
        return;

    GoalPtr goal = makeStoreObjectSubstitutionGoal(path);
    Goals goals = {goal};

    run(goals);

    if (!goal->buildResult || goal->buildResult->tryGetFailure()) {
        auto exitStatus = exitStatusFlags.failingExitStatus();
        if (goal->buildResult)
            goal->buildResult->tryThrowBuildError(exitStatus);
        throw Error(exitStatus, "path '%s' does not exist and cannot be created", store.printStorePath(path));
    }
}

void Worker::repairPath(const StorePath & path)
{
    GoalPtr goal = makeStoreObjectSubstitutionGoal(path, Repair);
    Goals goals = {goal};

    run(goals);

    if (!goal->buildResult || goal->buildResult->tryGetFailure()) {
        /* Since substituting the path didn't work, if we have a valid
           deriver, then rebuild the deriver. */
        auto info = store.queryPathInfo(path);
        if (info->deriver && store.isValidPath(*info->deriver)) {
            goals.clear();
            goals.push_back(makeGoal(
                DerivedPath::Built{
                    .drvPath = makeConstantStorePathRef(*info->deriver),
                    // FIXME: Should just build the specific output we need.
                    .outputs = OutputsSpec::All{},
                },
                bmRepair));
            run(goals);
        } else
            throw Error(exitStatusFlags.failingExitStatus(), "cannot repair path '%s'", store.printStorePath(path));
    }
}

} // namespace nix
