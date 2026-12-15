#include "nix/store/local-store.hh"
#include "nix/store/machines.hh"
#include "nix/store/store-open.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/build/store-object-substitution-goal.hh"
#include "nix/store/build/build-trace-entry-substitution-goal.hh"
#include "nix/store/build/derivation-goal.hh"
#include "nix/store/build/derivation-resolution-goal.hh"
#include "nix/store/build/derivation-building-goal.hh"
#include "nix/store/build/derivation-trampoline-goal.hh"
#include "nix/store/build/derived-build-trace-entry-substitution-goal.hh"
#include "nix/store/build/derived-build-trace-entry-goal.hh"
#include "nix/util/system-error.hh"
#include "nix/util/signals.hh"
#include "nix/store/globals.hh"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/steady_timer.hpp>

namespace nix {

Worker::Worker(Store & store, Store & evalStore)
    : settings(nix::settings.getWorkerSettings())
    , buildSemaphore(ex, settings.maxBuildJobs)
    , substitutionSemaphore(ex, std::max<std::size_t>(settings.maxSubstitutionJobs, 1))
    , act(*logger, actRealise)
    , actDerivations(*logger, actBuilds)
    , actSubstitutions(*logger, actCopyPaths)
    , store(store)
    , evalStore(evalStore)
    , getSubstituters{[]() -> const std::list<ref<Store>> & {
        static const std::list<ref<Store>> none;
        return nix::settings.getWorkerSettings().useSubstitutes ? getDefaultSubstituters() : none;
    }}
{
}

Worker::~Worker()
{
    /* Explicitly get rid of all strong pointers now.  After this all
       goals that refer to this worker should be gone. */
    topGoals.clear();

    assert(expectedSubstitutions == 0);
    assert(expectedDownloadSize == 0);
    assert(expectedNarSize == 0);
}

template<class G, typename... Args>
std::shared_ptr<G> Worker::initGoalIfNeeded(std::weak_ptr<G> & goal_weak, Args &&... args)
{
    if (auto goal = goal_weak.lock())
        return goal;
    auto goal = std::make_shared<G>(std::forward<Args>(args)...);
    goal_weak = goal;
    return goal;
}

std::shared_ptr<DerivationTrampolineGoal> Worker::makeDerivationTrampolineGoal(
    ref<const SingleDerivedPath> drvReq, const OutputsSpec & wantedOutputs, BuildMode buildMode)
{
    return initGoalIfNeeded(
        derivationTrampolineGoals.ensureSlot(*drvReq).value[wantedOutputs], drvReq, wantedOutputs, *this, buildMode);
}

std::shared_ptr<DerivationTrampolineGoal> Worker::makeDerivationTrampolineGoal(
    const StorePath & drvPath, const OutputsSpec & wantedOutputs, const Derivation & drv, BuildMode buildMode)
{
    return initGoalIfNeeded(
        derivationTrampolineGoals.ensureSlot(DerivedPath::Opaque{drvPath}).value[wantedOutputs],
        drvPath,
        wantedOutputs,
        drv,
        *this,
        buildMode);
}

std::shared_ptr<DerivationGoal> Worker::makeDerivationGoal(
    const StorePath & drvPath, ref<const Derivation> drv, const OutputName & wantedOutput, BuildMode buildMode)
{
    return initGoalIfNeeded(
        derivationGoals[drvPath][wantedOutput], drvPath, std::move(drv), wantedOutput, *this, buildMode);
}

std::shared_ptr<DerivationResolutionGoal>
Worker::makeDerivationResolutionGoal(const StorePath & drvPath, ref<const Derivation> drv, BuildMode buildMode)
{
    auto & goal = derivationResolutionGoals[drvPath];
    if (!goal)
        goal = std::make_shared<DerivationResolutionGoal>(drvPath, drv, *this, buildMode);
    return goal;
}

std::shared_ptr<DerivationBuildingGoal>
Worker::makeDerivationBuildingGoal(const StorePath & drvPath, ref<const BasicDerivation> drv, BuildMode buildMode)
{
    return initGoalIfNeeded(derivationBuildingGoals[drvPath], drvPath, std::move(drv), *this, buildMode);
}

std::shared_ptr<StoreObjectSubstitutionGoal>
Worker::makeStoreObjectSubstitutionGoal(const StorePath & path, RepairFlag repair, std::optional<ContentAddress> ca)
{
    return initGoalIfNeeded(storeObjectSubstitutionGoals[path], path, *this, repair, ca);
}

std::shared_ptr<BuildTraceEntrySubstitutionGoal> Worker::makeBuildTraceEntrySubstitutionGoal(const DrvOutput & id)
{
    return initGoalIfNeeded(buildTraceEntrySubstitutionGoals[id], id, *this);
}

std::shared_ptr<DerivedBuildTraceEntrySubstitutionGoal>
Worker::makeDerivedBuildTraceEntrySubstitutionGoal(const SingleDerivedPath::Built & id)
{
    return initGoalIfNeeded(derivedBuildTraceEntrySubstitutionGoals.ensureSlot(id).value, id, *this);
}

std::shared_ptr<DerivedBuildTraceEntryGoal>
Worker::makeDerivedBuildTraceEntryGoal(const SingleDerivedPath::Built & id, BuildMode buildMode)
{
    return initGoalIfNeeded(derivedBuildTraceEntryGoals.ensureSlot(id).value, id, *this, buildMode);
}

GoalPtr Worker::makeGoal(const DerivedPath & req, BuildMode buildMode)
{
    return std::visit(
        overloaded{
            [&](const DerivedPath::Built & bfd) -> GoalPtr {
                return makeDerivationTrampolineGoal(bfd.drvPath, bfd.outputs, buildMode);
            },
            [&](const DerivedPath::Opaque & bo) -> GoalPtr {
                return makeStoreObjectSubstitutionGoal(bo.path, buildMode == bmRepair ? Repair : NoRepair);
            },
        },
        req.raw());
}

void Worker::removeGoal(GoalPtr goal)
{
    /* Only remove the map entry if it is still this goal: a cancelled
       goal may have been replaced by a fresh one for the same key (see
       `initGoalIfNeeded`), which must stay. */
    auto eraseIfSame = [&](auto & map, const auto & key) {
        if (auto it = map.find(key); it != map.end() && it->second.lock() == goal)
            map.erase(it);
    };

    /* The same, for the goal maps keyed by output deriving paths. */
    auto removeSlotIfSame = [&](auto & map, const SingleDerivedPath & key) {
        map.removeSlot(key, [&](auto & node) {
            if (node.value.lock() == goal)
                node.value.reset();
            return !node.value.expired();
        });
    };

    if (auto drvGoal = std::dynamic_pointer_cast<DerivationTrampolineGoal>(goal)) {
        derivationTrampolineGoals.removeSlot(*drvGoal->drvReq, [&](auto & node) {
            eraseIfSame(node.value, drvGoal->wantedOutputs);
            /* Return true if ancestors don't need to be pruned. */
            return !node.value.empty();
        });
    } else if (auto drvGoal = std::dynamic_pointer_cast<DerivationGoal>(goal)) {
        if (auto it = derivationGoals.find(drvGoal->drvPath); it != derivationGoals.end()) {
            eraseIfSame(it->second, drvGoal->wantedOutput);
            if (it->second.empty())
                derivationGoals.erase(it);
        }
    } else if (auto drvResolutionGoal = std::dynamic_pointer_cast<DerivationResolutionGoal>(goal)) {
        /* Kept once finished (see `derivationResolutionGoals`), but not
           once given up on unfinished. */
        if (!drvResolutionGoal->buildResult)
            if (auto it = derivationResolutionGoals.find(drvResolutionGoal->drvPath);
                it != derivationResolutionGoals.end() && it->second == drvResolutionGoal)
                derivationResolutionGoals.erase(it);
    } else if (auto drvBuildingGoal = std::dynamic_pointer_cast<DerivationBuildingGoal>(goal)) {
        eraseIfSame(derivationBuildingGoals, drvBuildingGoal->drvPath);
    } else if (auto subGoal = std::dynamic_pointer_cast<StoreObjectSubstitutionGoal>(goal)) {
        eraseIfSame(storeObjectSubstitutionGoals, subGoal->getStorePath());
    } else if (auto subGoal = std::dynamic_pointer_cast<BuildTraceEntrySubstitutionGoal>(goal)) {
        eraseIfSame(buildTraceEntrySubstitutionGoals, subGoal->id);
    } else if (auto btGoal = std::dynamic_pointer_cast<DerivedBuildTraceEntrySubstitutionGoal>(goal)) {
        /* Kept once finished, for as long as anyone holds it (see
           `derivedBuildTraceEntrySubstitutionGoals`), but not once given up on unfinished. */
        if (!btGoal->buildResult)
            removeSlotIfSame(derivedBuildTraceEntrySubstitutionGoals, btGoal->id);
    } else if (auto doGoal = std::dynamic_pointer_cast<DerivedBuildTraceEntryGoal>(goal)) {
        removeSlotIfSame(derivedBuildTraceEntryGoals, doGoal->id);
    } else {
        unreachable();
    }

    topGoals.erase(goal);
}

asio::thread_pool & Worker::getSubstitutionThreadPool()
{
    /* Initialise lazily. */
    if (!substitutionThreadPool)
        substitutionThreadPool.emplace(std::max<std::size_t>(settings.maxSubstitutionJobs, 1));
    return *substitutionThreadPool;
}

asio::awaitable<void> Worker::awaitTopGoals(Goals goals)
{
    /* An interrupt that arrived before this coroutine started found no
       cancellation slot to emit into yet (see @ref run), so look. */
    checkInterrupt();
    co_await Goal::join(goals, settings.keepGoing);
}

void Worker::run(const Goals & _topGoals)
{
    /* The same worker may be run more than once (see `repairPath`), and
       a stopped `io_context` must be restarted before it does work again. */
    ioContext.restart();

    for (auto & goal : _topGoals)
        topGoals.insert(goal);

    std::exception_ptr runError;
    asio::cancellation_signal interrupted;

    auto callback = createInterruptCallback([&]() {
        asio::post(ex, [&interrupted, this] {
            interrupted.emit(asio::cancellation_type::terminal);
            /* No new builds are expected. */
            buildSemaphore.cancel();
            substitutionSemaphore.cancel();
        });
    });

    /* Periodically give the local store a chance to collect garbage while
       builds are running (see `min-free`). Stops once the top-level goals
       are done. */
    asio::cancellation_signal stopBackground;
    asio::co_spawn(
        ex,
        [this]() -> asio::awaitable<void> {
            // TODO GC interface?
            auto localStore = dynamic_cast<LocalStore *>(&store);
            if (!localStore)
                co_return;
            asio::steady_timer timer(co_await asio::this_coro::executor);
            while (true) {
                localStore->autoGC(false);
                timer.expires_after(std::chrono::seconds(10));
                co_await timer.async_wait(asio::use_awaitable);
            }
        },
        asio::bind_cancellation_slot(stopBackground.slot(), asio::detached));

    asio::co_spawn(
        ex, awaitTopGoals(_topGoals), asio::bind_cancellation_slot(interrupted.slot(), [&](std::exception_ptr e) {
            runError = e;
            stopBackground.emit(asio::cancellation_type::terminal);
        }));

    ioContext.run();

    checkInterrupt();
    if (runError)
        std::rethrow_exception(runError);
}

bool Worker::pathContentsGood(const StorePath & path)
{
    auto i = pathContentsGoodCache.find(path);
    if (i != pathContentsGoodCache.end())
        return i->second;
    printInfo("checking path '%s'...", store.printStorePath(path));
    auto info = store.queryPathInfo(path);
    bool res = false;
    if (auto accessor = store.getFSAccessor(path, /*requireValidPath=*/false)) {
        auto current = hashPath({ref{accessor}}, FileIngestionMethod::NixArchive, info->narHash.algo).first;
        Hash nullHash(HashAlgorithm::SHA256);
        res = info->narHash == nullHash || info->narHash == current;
    }
    pathContentsGoodCache.insert_or_assign(path, res);
    if (!res)
        printError("path '%s' is corrupted or missing!", store.printStorePath(path));
    return res;
}

void Worker::markContentsGood(const StorePath & path)
{
    pathContentsGoodCache.insert_or_assign(path, true);
}

GoalPtr upcast_goal(std::shared_ptr<StoreObjectSubstitutionGoal> subGoal)
{
    return subGoal;
}

GoalPtr upcast_goal(std::shared_ptr<BuildTraceEntrySubstitutionGoal> subGoal)
{
    return subGoal;
}

GoalPtr upcast_goal(std::shared_ptr<DerivationGoal> subGoal)
{
    return subGoal;
}

GoalPtr upcast_goal(std::shared_ptr<DerivedBuildTraceEntrySubstitutionGoal> subGoal)
{
    return subGoal;
}

GoalPtr upcast_goal(std::shared_ptr<DerivedBuildTraceEntryGoal> subGoal)
{
    return subGoal;
}

} // namespace nix
