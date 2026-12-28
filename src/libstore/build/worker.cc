#include "nix/store/local-store.hh"
#include "nix/store/machines.hh"
#include "nix/store/store-open.hh"
#include "nix/store/build/worker.hh"
#include "goal-scheduling.hh"
#include "nix/store/build/goals.hh"
#include "nix/util/system-error.hh"
#ifndef _WIN32 // TODO Enable building on Windows
#  include "nix/store/build/hook-instance.hh"
#endif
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

/* Only remove the map entry if it is still this goal: a cancelled
   goal may have been replaced by a fresh one for the same key (see
   `initGoalIfNeeded`), which must stay. */
static void eraseIfSame(auto & map, const auto & key, const GoalPtr & goal)
{
    if (auto it = map.find(key); it != map.end() && it->second.lock() == goal)
        map.erase(it);
}

/* The same, for the goal maps keyed by output deriving paths. */
static void removeSlotIfSame(auto & map, const SingleDerivedPath & key, const GoalPtr & goal)
{
    map.removeSlot(key, [&](auto & node) {
        if (node.value.lock() == goal)
            node.value.reset();
        return !node.value.expired();
    });
}

template<typename T, typename F>
std::shared_ptr<Goal<T>> Worker::initGoalIfNeeded(
    std::weak_ptr<Goal<T>> & goal_weak,
    boost::compat::move_only_function<void(const GoalPtr &)> unregister,
    F && makeTopCoroutine)
{
    if (auto goal = goal_weak.lock())
        return goal;
    auto goal = std::make_shared<GoalImpl<T>>(*this, std::forward<F>(makeTopCoroutine));
    goal->unregister = std::move(unregister);
    goal_weak = goal;
    return goal;
}

/* Unregistering a derivation trampoline goal, keyed by both the
   derivation and its wanted outputs. */
static void removeTrampolineIfSame(
    auto & map, const SingleDerivedPath & drvReq, const OutputsSpec & wantedOutputs, const GoalPtr & goal)
{
    map.removeSlot(drvReq, [&](auto & node) {
        eraseIfSame(node.value, wantedOutputs, goal);
        /* Return true if ancestors don't need to be pruned. */
        return !node.value.empty();
    });
}

/* Shared between both kinds of derivation trampoline goal. */
static std::string
derivationTrampolineGoalName(const Store & store, const SingleDerivedPath & drvReq, const OutputsSpec & wantedOutputs)
{
    return fmt(
        "obtaining derivation from '%s' and then building outputs %s",
        drvReq.to_string(store),
        std::visit(
            overloaded{
                [&](const OutputsSpec::All) -> std::string { return "* (all of them)"; },
                [&](const OutputsSpec::Names os) { return concatStringsSep(", ", quoteStrings(os)); },
            },
            wantedOutputs.raw));
}

std::shared_ptr<Goal<BuildResult>> Worker::makeDerivationTrampolineGoal(
    ref<const SingleDerivedPath> drvReq, const OutputsSpec & wantedOutputs, BuildMode buildMode)
{
    return initGoalIfNeeded(
        derivationTrampolineGoals.ensureSlot(*drvReq).value[wantedOutputs],
        [this, drvReq, wantedOutputs](const GoalPtr & goal) {
            removeTrampolineIfSame(derivationTrampolineGoals, *drvReq, wantedOutputs, goal);
        },
        [&](GoalImpl<BuildResult> & goal) {
            goal.name = derivationTrampolineGoalName(store, *drvReq, wantedOutputs);
            goal.trace("created outer");
            updateProgress();
            return derivationTrampoline(goal, drvReq, wantedOutputs, buildMode);
        });
}

std::shared_ptr<Goal<BuildResult>>
Worker::makeOutputRealisationGoal(const SingleDerivedPath::Built & id, BuildMode buildMode)
{
    return initGoalIfNeeded(
        outputRealisationGoals.ensureSlot(id).value,
        [this, id](const GoalPtr & goal) { removeSlotIfSame(outputRealisationGoals, id, goal); },
        [&](GoalImpl<BuildResult> & goal) {
            goal.name = fmt("realising output '%s'", id.to_string(store));
            goal.trace("created");
            return realiseOutput(goal, id, buildMode);
        });
}

std::shared_ptr<Goal<OutputResolution>> Worker::makeOutputResolutionGoal(const SingleDerivedPath::Built & id)
{
    return initGoalIfNeeded(
        outputResolutionGoals.ensureSlot(id).value,
        [this, id](const GoalPtr & goal) { removeSlotIfSame(outputResolutionGoals, id, goal); },
        [&](GoalImpl<OutputResolution> & goal) {
            goal.name = fmt("resolving output '%s'", id.to_string(store));
            goal.trace("created");
            return resolveOutput(goal, id);
        });
}

std::shared_ptr<Goal<std::shared_ptr<const Resolution>>>
Worker::makeDerivationResolutionGoal(const StorePath & drvPath, ref<const Derivation> drv)
{
    auto & slot = derivationResolutionGoals[drvPath];
    if (!slot) {
        auto goal = std::make_shared<GoalImpl<std::shared_ptr<const Resolution>>>(
            *this, [&](GoalImpl<std::shared_ptr<const Resolution>> & goal) {
                goal.name = fmt("resolving derivation '%s'", store.printStorePath(drvPath));
                goal.trace("created");
                return resolveDerivation(goal, drvPath, drv);
            });
        goal->unregister = [this, drvPath](const GoalPtr & goal) {
            /* Kept once finished (see `derivationResolutionGoals`), but not
               once given up on unfinished. */
            if (!goal->finished())
                if (auto it = derivationResolutionGoals.find(drvPath);
                    it != derivationResolutionGoals.end() && it->second == goal)
                    derivationResolutionGoals.erase(it);
        };
        slot = goal;
    }
    return slot;
}

std::shared_ptr<Goal<BuildResult>> Worker::makeDerivationBuildingGoal(
    const StorePath & drvPath, ref<const BasicDerivation> drv, BuildMode buildMode, const OutputName & output)
{
    /* As `initGoalIfNeeded`, but for the goal running the build, which is
       not handed out itself: only its parts are. */
    auto & weak = derivationBuildingGoals[drvPath];
    auto goal = weak.lock();
    if (!goal) {
        goal = std::make_shared<DerivationBuildingGoal>(*this, [&](DerivationBuildingGoal & goal) {
            goal.name = fmt("building derivation '%s'", store.printStorePath(drvPath));
            goal.trace("created");

            /* Prevent the .chroot directory from being
               garbage-collected. (See isActiveTempFile() in gc.cc.) */
            store.addTempRoot(drvPath);

            /* Counted from now on, rather than from when the goal starts. */
            auto mcExpectedBuilds = std::make_unique<MaintainCount<uint64_t>>(expectedBuilds);
            updateProgress();

            return [](asio::awaitable<void> build) -> asio::awaitable<std::monostate> {
                co_await std::move(build);
                co_return std::monostate{};
            }(buildBasicDerivation(goal, drvPath, std::move(drv), buildMode, std::move(mcExpectedBuilds)));
        });
        goal->unregister = [this, drvPath](const GoalPtr & goal) { eraseIfSame(derivationBuildingGoals, drvPath, goal); };
        weak = goal;
    }
    return goal->part(output, fmt("building output '%s' of '%s'", output, store.printStorePath(drvPath)));
}


std::shared_ptr<Goal<BuildResult>>
Worker::makeStoreObjectSubstitutionGoal(const StorePath & path, RepairFlag repair, std::optional<ContentAddress> ca)
{
    return initGoalIfNeeded(
        storeObjectSubstitutionGoals[path],
        [this, path](const GoalPtr & goal) { eraseIfSame(storeObjectSubstitutionGoals, path, goal); },
        [&](GoalImpl<BuildResult> & goal) {
            goal.name = fmt("substitution of '%s'", store.printStorePath(path));
            goal.trace("created");
            return substituteStoreObject(goal, path, repair, std::move(ca));
        });
}

std::shared_ptr<Goal<std::optional<build_trace::Value>>>
Worker::makeBuildTraceEntrySubstitutionGoal(const DrvOutput & id)
{
    return initGoalIfNeeded(
        buildTraceEntrySubstitutionGoals[id],
        [this, id](const GoalPtr & goal) { eraseIfSame(buildTraceEntrySubstitutionGoals, id, goal); },
        [&](GoalImpl<std::optional<build_trace::Value>> & goal) {
            goal.name = fmt("substitution of '%s'", id.render(store));
            goal.trace("created");
            return substituteBuildTraceEntry(goal, id);
        });
}

std::shared_ptr<Goal<BuildResult>> Worker::makeGoal(const DerivedPath & req, BuildMode buildMode)
{
    return std::visit(
        overloaded{
            [&](const DerivedPath::Built & bfd) -> std::shared_ptr<Goal<BuildResult>> {
                return makeDerivationTrampolineGoal(bfd.drvPath, bfd.outputs, buildMode);
            },
            [&](const DerivedPath::Opaque & bo) -> std::shared_ptr<Goal<BuildResult>> {
                return makeStoreObjectSubstitutionGoal(bo.path, buildMode == bmRepair ? Repair : NoRepair);
            },
        },
        req.raw());
}

void Worker::removeGoal(GoalPtr goal)
{
    if (auto unregister = std::exchange(goal->scheduling().unregister, nullptr))
        unregister(goal);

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
    co_await GoalScheduling::join(goals, settings.keepGoing);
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
            /* Stop keeping running what nothing waits for, so that it is
               cancelled too. */
            for (auto & [_, stops] : std::exchange(keptRunning, {}))
                for (auto & stop : stops)
                    stop();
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

} // namespace nix
