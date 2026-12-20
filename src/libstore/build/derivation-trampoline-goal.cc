#include "nix/store/build/derivation-trampoline-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/derivations.hh"

#include <ranges>
#include <algorithm>

namespace nix {

namespace derivation_trampoline_goal {

/**
 * Obtain the derivation @p drvReq refers to, and read it.
 */
static asio::awaitable<std::pair<StorePath, Derivation>>
loadDerivation(Goal & goal, ref<const SingleDerivedPath> drvReq, BuildMode buildMode);

/**
 * Realise @p wantedOutputs of the derivation @p drv, with a
 * `DerivationGoal` per output.
 */
static asio::awaitable<BuildResult>
haveDerivation(Goal & goal, StorePath drvPath, Derivation drv, OutputsSpec wantedOutputs, BuildMode buildMode);

static asio::awaitable<BuildResult>
haveToLoadFromStore(Goal & goal, ref<const SingleDerivedPath> drvReq, OutputsSpec wantedOutputs, BuildMode buildMode)
{
    auto [drvPath, drv] = co_await loadDerivation(goal, drvReq, buildMode);
    co_return co_await haveDerivation(goal, std::move(drvPath), std::move(drv), std::move(wantedOutputs), buildMode);
}

} // namespace derivation_trampoline_goal

DerivationTrampolineGoal::DerivationTrampolineGoal(
    ref<const SingleDerivedPath> drvReq, const OutputsSpec & wantedOutputs, Worker & worker, BuildMode buildMode)
    : Goal(worker, derivation_trampoline_goal::haveToLoadFromStore(*this, drvReq, wantedOutputs, buildMode))
    , drvReq(drvReq)
    , wantedOutputs(wantedOutputs)
{
    commonInit();
}

DerivationTrampolineGoal::DerivationTrampolineGoal(
    const StorePath & drvPath,
    const OutputsSpec & wantedOutputs,
    const Derivation & drv,
    Worker & worker,
    BuildMode buildMode)
    : Goal(worker, derivation_trampoline_goal::haveDerivation(*this, drvPath, drv, wantedOutputs, buildMode))
    , drvReq(makeConstantStorePathRef(drvPath))
    , wantedOutputs(wantedOutputs)
{
    commonInit();
}

void DerivationTrampolineGoal::commonInit()
{
    name =
        fmt("obtaining derivation from '%s' and then building outputs %s",
            drvReq->to_string(worker.store),
            std::visit(
                overloaded{
                    [&](const OutputsSpec::All) -> std::string { return "* (all of them)"; },
                    [&](const OutputsSpec::Names os) { return concatStringsSep(", ", quoteStrings(os)); },
                },
                wantedOutputs.raw));
    trace("created outer");

    worker.updateProgress();
}

DerivationTrampolineGoal::~DerivationTrampolineGoal() {}

namespace derivation_trampoline_goal {

static asio::awaitable<std::pair<StorePath, Derivation>>
loadDerivation(Goal & goal, ref<const SingleDerivedPath> drvReq, BuildMode buildMode)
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
                drvPath = resolveDerivedPath(worker.store, *drvReq);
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
                drvReq->to_string(worker.store)));
    } else {
        goal.trace("need to obtain drv we want to build");
        Goals waitees{worker.makeGoal(DerivedPath::fromSingle(*drvReq))};
        nrFailed = co_await goal.await(std::move(waitees));
    }

    goal.trace("outer load and build derivation");

    if (nrFailed != 0) {
        throw BuildResult::Failure{{
            .status = BuildResult::Failure::DependencyFailed,
            .msg = HintFmt("failed to obtain derivation of '%s'", drvReq->to_string(worker.store)),
        }};
    }

    StorePath drvPath = resolveDerivedPath(worker.store, *drvReq);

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

static asio::awaitable<BuildResult>
haveDerivation(Goal & goal, StorePath drvPath, Derivation drv, OutputsSpec wantedOutputs, BuildMode buildMode)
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

    Goals concreteDrvGoals;

    /* Build this step! */

    auto sharedDrv = make_ref<const Derivation>(std::move(drv));

    for (auto & output : resolvedWantedOutputs) {
        auto g = upcast_goal(worker.makeDerivationGoal(drvPath, sharedDrv, output, buildMode, false));
        g->preserveFailure = true;
        /* We will finish with it ourselves, as if we were the derivational goal. */
        concreteDrvGoals.push_back(std::move(g));
    }

    auto nrFailed = co_await goal.await(concreteDrvGoals);

    goal.trace("outer build done");

    if (nrFailed != 0) {
        auto gi = std::ranges::find_if(concreteDrvGoals, [](const GoalPtr & goal) -> bool {
            /* Note that without --keep-going waitees might be cancelled before
               we are woken up. */
            return goal->buildResult && goal->buildResult->tryGetFailure();
        });

        const Goal * g = gi->get();
        assert(gi != concreteDrvGoals.end() && "expected a failing goal");
        const auto * failure = g->buildResult->tryGetFailure();
        assert(failure && "failing goal does not report a failed build result");

        /* Report the exit status of *some* failing goal. This might not be strictly
           correct, since multiple subgoals can fail independently, but this should be
           a good enough heuristic without --keep-going. Return its whole result,
           including the statistics of the build (e.g. its start time and CPU
           time). */
        co_return *g->buildResult;
    }

    SingleDrvOutputs outputs;

    auto successes = std::views::transform(concreteDrvGoals, [](const GoalPtr & a) -> const BuildResult::Success & {
        auto * success = a->buildResult->tryGetSuccess();
        assert(success && "goal succeeded, but some waitees do not report a successful status");
        return *success;
    });

    for (const auto & success : successes)
        std::ranges::copy(success.builtOutputs, std::inserter(outputs, outputs.end()));

    auto statuses = successes | std::views::transform(&BuildResult::Success::status);

    /* Aggregate the status code. If some outputs we already valid, but we had
       to build/substitute the other ones, report it as the smallest common
       denominator. */
    auto compareSuccesses = [](auto a, auto b) {
        /* This is technically an identity mapping of the underlying values, but
           it would be worse to rely on the enum ordering here. */
        auto toPriority = [](auto st) {
            using enum BuildResult::Success::Status;
            switch (st) {
            case Built:
                return 0;
            case Substituted:
                return 1;
            case AlreadyValid:
                return 2;
            case ResolvesToAlreadyValid:
                return 3;
            default:
                unreachable();
            }
        };
        return toPriority(a) < toPriority(b);
    };

    /* The subgoals are for outputs of the same derivation, so take the statistics of
       the build (e.g. its start time and CPU time) from the one that built the most.
       (Others may not have built anything, e.g. if their output was already valid.) */
    auto mostBuilt = *std::ranges::max_element(
        concreteDrvGoals, {}, [](const GoalPtr & goal) { return goal->buildResult->timings.timesBuilt; });
    BuildResult result = *mostBuilt->buildResult;
    result.inner = BuildResult::Success{
        .status = std::ranges::min(statuses, compareSuccesses),
        .builtOutputs = std::move(outputs),
    };

    co_return result;
}

} // namespace derivation_trampoline_goal

} // namespace nix
