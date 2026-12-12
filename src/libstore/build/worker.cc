#include "nix/store/local-store.hh"
#include "nix/store/machines.hh"
#include "nix/store/store-open.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/build/substitution-goal.hh"
#include "nix/store/build/drv-output-substitution-goal.hh"
#include "nix/store/build/derivation-goal.hh"
#include "nix/store/build/derivation-resolution-goal.hh"
#include "nix/store/build/derivation-building-goal.hh"
#include "nix/store/build/derivation-trampoline-goal.hh"
#include "nix/store/build/build-trace-trampoline-goal.hh"
#include "nix/store/build/derived-output-goal.hh"
#include "nix/util/system-error.hh"
#ifndef _WIN32 // TODO Enable building on Windows
#  include "nix/store/build/hook-instance.hh"
#endif
#include "nix/util/signals.hh"
#include "nix/util/finally.hh"
#include "nix/store/globals.hh"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/executor_work_guard.hpp>

namespace nix {

Worker::Worker(ref<Store> store, ref<Store> evalStore)
    : settings(nix::settings.getWorkerSettings())
    , buildSemaphore(ex, settings.maxBuildJobs)
    , substitutionSemaphore(ex, std::max<std::size_t>(settings.maxSubstitutionJobs, 1))
    , act(*logger, actRealise)
    , actDerivations(*logger, actBuilds)
    , actSubstitutions(*logger, actCopyPaths)
    , storeRef(std::move(store))
    , evalStoreRef(std::move(evalStore))
    , store(*storeRef)
    , evalStore(*evalStoreRef)
    , getSubstituters{[]() -> const std::list<ref<Store>> & {
        static const std::list<ref<Store>> none;
        return nix::settings.getWorkerSettings().useSubstitutes ? getDefaultSubstituters() : none;
    }}
{
}

Worker::~Worker()
{
    /* Run whatever is left (e.g. goals still unwinding after a
       cancellation) here, so that nothing runs once the members below
       are destroyed. Nobody is driving the loop any more: every `run`
       call has returned. */
    ioContext.restart();
    while (ioContext.poll() > 0)
        ;

    assert(topGoals.empty());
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
    const StorePath & drvPath,
    ref<const Derivation> drv,
    const OutputName & wantedOutput,
    BuildMode buildMode,
    bool storeDerivation,
    std::map<StorePath, SingleDerivedPath::Built> inputOrigins)
{
    return initGoalIfNeeded(
        derivationGoals[drvPath][wantedOutput],
        drvPath,
        std::move(drv),
        wantedOutput,
        *this,
        buildMode,
        storeDerivation,
        std::move(inputOrigins));
}

std::shared_ptr<DerivationResolutionGoal>
Worker::makeDerivationResolutionGoal(const StorePath & drvPath, ref<const Derivation> drv, BuildMode buildMode)
{
    return initGoalIfNeeded(derivationResolutionGoals[drvPath], drvPath, drv, *this, buildMode);
}

std::shared_ptr<DerivationBuildingGoal>
Worker::makeDerivationBuildingGoal(const StorePath & drvPath, ref<const BasicDerivation> drv, BuildMode buildMode)
{
    return initGoalIfNeeded(derivationBuildingGoals[drvPath], drvPath, std::move(drv), *this, buildMode);
}

std::shared_ptr<PathSubstitutionGoal>
Worker::makePathSubstitutionGoal(const StorePath & path, RepairFlag repair, std::optional<ContentAddress> ca)
{
    return initGoalIfNeeded(substitutionGoals[path], path, *this, repair, ca);
}

std::shared_ptr<DrvOutputSubstitutionGoal> Worker::makeDrvOutputSubstitutionGoal(const DrvOutput & id)
{
    return initGoalIfNeeded(drvOutputSubstitutionGoals[id], id, *this);
}

std::shared_ptr<BuildTraceTrampolineGoal> Worker::makeBuildTraceTrampolineGoal(const SingleDerivedPath::Built & id)
{
    return initGoalIfNeeded(buildTraceTrampolineGoals.ensureSlot(id).value, id, *this);
}

std::shared_ptr<DerivedOutputGoal>
Worker::makeDerivedOutputGoal(const SingleDerivedPath::Built & id, BuildMode buildMode)
{
    return initGoalIfNeeded(derivedOutputGoals.ensureSlot(id).value, id, *this, buildMode);
}

GoalPtr Worker::makeGoal(const DerivedPath & req, BuildMode buildMode)
{
    return std::visit(
        overloaded{
            [&](const DerivedPath::Built & bfd) -> GoalPtr {
                return makeDerivationTrampolineGoal(bfd.drvPath, bfd.outputs, buildMode);
            },
            [&](const DerivedPath::Opaque & bo) -> GoalPtr {
                return makePathSubstitutionGoal(bo.path, buildMode == bmRepair ? Repair : NoRepair);
            },
        },
        req.raw());
}

void Worker::removeGoal(GoalPtr goal)
{
    /* Only remove the map entry if it is still this goal: a cancelled
       goal is removed as soon as it is cancelled (see `Goal::join`), and
       may by the time it finishes have been replaced by a fresh one for
       the same key, which must stay. */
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
        eraseIfSame(derivationResolutionGoals, drvResolutionGoal->drvPath);
    } else if (auto drvBuildingGoal = std::dynamic_pointer_cast<DerivationBuildingGoal>(goal)) {
        eraseIfSame(derivationBuildingGoals, drvBuildingGoal->drvPath);
    } else if (auto subGoal = std::dynamic_pointer_cast<PathSubstitutionGoal>(goal)) {
        eraseIfSame(substitutionGoals, subGoal->getStorePath());
    } else if (auto subGoal = std::dynamic_pointer_cast<DrvOutputSubstitutionGoal>(goal)) {
        eraseIfSame(drvOutputSubstitutionGoals, subGoal->id);
    } else if (auto btGoal = std::dynamic_pointer_cast<BuildTraceTrampolineGoal>(goal)) {
        removeSlotIfSame(buildTraceTrampolineGoals, btGoal->id);
    } else if (auto doGoal = std::dynamic_pointer_cast<DerivedOutputGoal>(goal)) {
        removeSlotIfSame(derivedOutputGoals, doGoal->id);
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

asio::awaitable<void> Worker::autoGCLoop()
{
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
}

asio::awaitable<void> Worker::awaitTopGoals(Goals goals)
{
    for (auto & goal : goals)
        topGoals.insert(goal);

    /* Goals that finished have already been removed by `removeGoal`;
       this takes care of the ones that were cancelled instead. */
    Finally cleanup([&] {
        for (auto & goal : goals)
            topGoals.erase(goal);
    });

    co_await Goal::join(goals, settings.keepGoing);
}

void Worker::lendBuildSlot()
{
    asio::post(ex, [this] { buildSemaphore.lend(); });
}

void Worker::reclaimBuildSlot()
{
    asio::post(ex, [this] { buildSemaphore.reclaim(); });
}

void Worker::run(fun<asio::awaitable<void>()> body)
{
    if (ex.running_in_this_thread())
        throw Error("Worker::run() called from within a goal, which would deadlock");

    /* Either drive the event loop ourselves, or, if another thread is
       already doing so (e.g. we are a recursive Nix build's daemon
       thread, and the build is running), have that thread run `body`
       for us. Then the work guard keeps it driving until we are done. */
    bool drive;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> keepDriving;
    {
        auto d(driver.lock());
        if (d->thread == std::this_thread::get_id())
            throw Error("Worker::run() called from the thread driving its event loop, which would deadlock");
        drive = !d->thread;
        if (drive)
            d->thread = std::this_thread::get_id();
        else {
            ++d->waiting;
            keepDriving.emplace(asio::make_work_guard(ioContext));
        }
    }

    /* Whether `body` has finished. Only set and read on the thread driving
       the loop. */
    bool finished = false;

    std::promise<void> done;
    auto future = done.get_future();

    /* Shared with the interrupt callback, which may still have a post in
       flight when this function returns. */
    auto interrupted = std::make_shared<asio::cancellation_signal>();
    auto callback = createInterruptCallback([this, interrupted]() {
        asio::post(ex, [this, interrupted] {
            interrupted->emit(asio::cancellation_type::terminal);
            /* No new builds are expected. */
            buildSemaphore.cancel();
            substitutionSemaphore.cancel();
        });
    });

    asio::co_spawn(
        ex,
        [this, body = std::move(body)]() -> asio::awaitable<void> {
            /* Periodically give the local store a chance to collect garbage
               while anything is running (see `min-free`). The signal is kept
               alive by the loop's completion handler. */
            if (activeRuns++ == 0) {
                stopAutoGC = std::make_shared<asio::cancellation_signal>();
                asio::co_spawn(
                    ex,
                    autoGCLoop(),
                    asio::bind_cancellation_slot(stopAutoGC->slot(), [keepAlive = stopAutoGC](std::exception_ptr) {}));
            }
            Finally cleanup([this] {
                if (--activeRuns == 0)
                    std::exchange(stopAutoGC, nullptr)->emit(asio::cancellation_type::terminal);
            });

            /* An interrupt that arrived before this coroutine started found
               no cancellation slot to emit into yet, so look. */
            checkInterrupt();
            co_await body();
        },
        asio::bind_cancellation_slot(interrupted->slot(), [&](std::exception_ptr e) {
            /* No longer rely on the driving thread, before waking up. */
            if (!drive) {
                --driver.lock()->waiting;
                keepDriving.reset();
            }
            finished = true;
            /* Being cancelled is only fine when it was the interrupt that did
               it; `checkInterrupt` below reports that. Any other cancellation
               (e.g. a `Cancelled` from a torn-down download) is an error, or
               the run would look like a success. */
            if (e && !(isCancellationException(e) && getInterrupted()))
                done.set_exception(e);
            else
                done.set_value();
        }));

    if (drive) {
        /* Drive the loop until `body` has finished and nobody else is
           waiting on us to keep driving it. Checked and given up under the
           lock, so that a caller cannot start waiting on us as we leave. */
        Finally stopDriving([&] {
            auto d(driver.lock());
            if (d->thread == std::this_thread::get_id())
                d->thread.reset();
        });
        while (true) {
            {
                auto d(driver.lock());
                if (finished && d->waiting == 0) {
                    d->thread.reset();
                    break;
                }
            }
            if (ioContext.stopped())
                ioContext.restart();
            ioContext.run_one();
        }
    }

    future.get();

    checkInterrupt();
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

GoalPtr upcast_goal(std::shared_ptr<PathSubstitutionGoal> subGoal)
{
    return subGoal;
}

GoalPtr upcast_goal(std::shared_ptr<DrvOutputSubstitutionGoal> subGoal)
{
    return subGoal;
}

GoalPtr upcast_goal(std::shared_ptr<DerivationGoal> subGoal)
{
    return subGoal;
}

GoalPtr upcast_goal(std::shared_ptr<BuildTraceTrampolineGoal> subGoal)
{
    return subGoal;
}

GoalPtr upcast_goal(std::shared_ptr<DerivedOutputGoal> subGoal)
{
    return subGoal;
}

} // namespace nix
