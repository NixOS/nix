#include "nix/store/derivations.hh"
#include "nix/store/derivation/resolution.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/build/goals.hh"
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

build_success::DerivationOutputs
LocalBuilder::buildDerivation(const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode)
{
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

/**
 * The result of a goal that has finished: what it produced, as a
 * `BuildSuccess`, or the `BuildError` it failed with.
 */
template<typename T>
static BuildResult resultOf(const Goal<T> & goal)
{
    if (goal.result)
        return BuildSuccess{*goal.result};
    return goal.getFailurePtr();
}

/**
 * Throw what @p goal failed with, with @p exitStatus.
 */
[[noreturn]] static void throwFailure(const GoalBase & goal, unsigned int exitStatus)
{
    ExceptionPtr<BuildError>::clone(*goal.getFailure(), [&](BuildError & e) {
        e.withExitStatus(exitStatus);
    }).rethrow();
}

void Worker::buildPaths(const std::vector<DerivedPath> & reqs, BuildMode buildMode)
{
    /* In the order requested, so that which failure is thrown and which
       are merely logged does not depend on how goals are ordered. */
    std::vector<GoalPtr> goalList;
    for (auto & br : reqs)
        goalList.push_back(makeGoal(br, buildMode));

    /* The same goal, once each, however many times it is requested. */
    Goals goals;
    std::set<GoalPtr> requested;
    for (auto & goal : goalList)
        if (requested.insert(goal).second)
            goals.push_back(goal);

    run(goals);

    StringSet failed;
    GoalPtr failure;
    std::set<GoalPtr> reported;
    for (size_t n = 0; n < reqs.size(); ++n) {
        auto & req = reqs[n];
        auto & i = goalList[n];
        /* A goal requested more than once is reported once. */
        if (!reported.insert(i).second)
            continue;
        if (auto * f = i->getFailure()) {
            if (failure)
                logError(f->info());
            else
                failure = i;
        }
        if (!i->finished() || i->getFailure())
            failed.insert(
                std::visit(
                    overloaded{
                        [&](const DerivedPath::Built & bfd) { return bfd.drvPath->to_string(store); },
                        [&](const DerivedPath::Opaque & bo) { return store.printStorePath(bo.path); },
                    },
                    req.raw()));
    }

    if (failed.size() == 1 && failure) {
        throwFailure(*failure, exitStatusFlags.failingExitStatus());
    } else if (!failed.empty()) {
        auto exitStatus = exitStatusFlags.failingExitStatus();
        if (failure)
            logError(failure->getFailure()->info());
        throw Error(exitStatus, "build of %s failed", concatStringsSep(", ", quoteStrings(failed)));
    }
}

std::vector<KeyedBuildResult> Worker::buildPathsWithResults(const std::vector<DerivedPath> & reqs, BuildMode buildMode)
{
    Goals goals;

    /* For each request, its goal, and how to get its result once done. */
    struct Request
    {
        const DerivedPath & req;
        GoalPtr goal;
        fun<BuildResult()> result;
    };

    std::vector<Request> state;

    /* The same goal, once each, however many times it is requested
       (and then reported for each request). */
    std::set<GoalPtr> requested;

    for (const auto & req : reqs) {
        auto request = std::visit(
            overloaded{
                [&](const DerivedPath::Built & bfd) -> Request {
                    auto goal = makeDerivationTrampolineGoal(bfd.drvPath, bfd.outputs, buildMode);
                    return {req, goal, [goal] { return resultOf(*goal); }};
                },
                [&](const DerivedPath::Opaque & bo) -> Request {
                    auto goal = makeStoreObjectSubstitutionGoal(bo.path, buildMode == bmRepair ? Repair : NoRepair);
                    return {req, goal, [goal] { return resultOf(*goal); }};
                },
            },
            req.raw());
        if (requested.insert(request.goal).second)
            goals.push_back(request.goal);
        state.push_back(std::move(request));
    }

    run(goals);

    std::vector<KeyedBuildResult> results;
    results.reserve(state.size());

    for (auto & request : state) {
        /* Goals that were never started or were cancelled have not
           finished, so have no result to report. Skip them. */
        if (!request.goal->finished())
            continue;
        results.push_back(
            KeyedBuildResult{
                .path = request.req,
                .result = request.result(),
            });
    }

    return results;
}

build_success::DerivationOutputs
Worker::buildDerivation(const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode)
{
    /* The derivation is only in memory, not in a store, so seed it for
       obtaining it to find. */
    knownDerivations.insert_or_assign(drvPath, make_ref<const Derivation>(unresolve(drv)));
    auto goal = makeDerivationTrampolineGoal(makeConstantStorePathRef(drvPath), OutputsSpec::All{}, buildMode);

    run(Goals{goal});

    if (!goal->result)
        goal->rethrowFailure();
    return *goal->result;
}

void Worker::ensurePath(const StorePath & path)
{
    /* If the path is already valid, we're done. */
    if (store.isValidPath(path))
        return;

    auto goal = makeStoreObjectSubstitutionGoal(path);
    Goals goals = {goal};

    run(goals);

    if (!goal->finished() || goal->getFailure()) {
        auto exitStatus = exitStatusFlags.failingExitStatus();
        if (goal->getFailure())
            throwFailure(*goal, exitStatus);
        throw Error(exitStatus, "path '%s' does not exist and cannot be created", store.printStorePath(path));
    }
}

void Worker::repairPath(const StorePath & path)
{
    auto goal = makeStoreObjectSubstitutionGoal(path, Repair);
    Goals goals = {goal};

    run(goals);

    if (!goal->finished() || goal->getFailure()) {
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
