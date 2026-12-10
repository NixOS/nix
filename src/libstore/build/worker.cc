#include "nix/store/local-store.hh"
#include "nix/store/machines.hh"
#include "nix/store/store-open.hh"
#include "nix/store/build/worker.hh"
#include "goal-scheduling.hh"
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

std::shared_ptr<Goal<build_success::DerivationOutputs>> Worker::makeDerivationTrampolineGoal(
    ref<const SingleDerivedPath> drvReq, const OutputsSpec & wantedOutputs, BuildMode buildMode)
{
    return initGoalIfNeeded(
        derivationTrampolineGoals.ensureSlot(*drvReq).value[wantedOutputs],
        [this, drvReq, wantedOutputs](const GoalPtr & goal) {
            removeTrampolineIfSame(derivationTrampolineGoals, *drvReq, wantedOutputs, goal);
        },
        [&](GoalImpl<build_success::DerivationOutputs> & goal) {
            goal.name = derivationTrampolineGoalName(store, *drvReq, wantedOutputs);
            goal.trace("created outer");
            updateProgress();
            return derivationTrampoline(goal, drvReq, wantedOutputs, buildMode);
        });
}

std::shared_ptr<Goal<build_success::DerivationOutputs>> Worker::makeDerivationTrampolineGoal(
    const StorePath & drvPath, const OutputsSpec & wantedOutputs, const Derivation & drv, BuildMode buildMode)
{
    return initGoalIfNeeded(
        derivationTrampolineGoals.ensureSlot(DerivedPath::Opaque{drvPath}).value[wantedOutputs],
        [this, drvPath, wantedOutputs](const GoalPtr & goal) {
            removeTrampolineIfSame(derivationTrampolineGoals, DerivedPath::Opaque{drvPath}, wantedOutputs, goal);
        },
        [&](GoalImpl<build_success::DerivationOutputs> & goal) {
            goal.name = derivationTrampolineGoalName(store, DerivedPath::Opaque{drvPath}, wantedOutputs);
            goal.trace("created outer");
            updateProgress();
            return derivationTrampoline(goal, drvPath, wantedOutputs, drv, buildMode);
        });
}

std::shared_ptr<Goal<build_success::OutputRealisation>> Worker::makeDerivationGoal(
    const StorePath & drvPath,
    ref<const Derivation> drv,
    const OutputName & wantedOutput,
    BuildMode buildMode,
    bool storeDerivation,
    std::map<StorePath, SingleDerivedPath::Built> inputOrigins)
{
    return initGoalIfNeeded(
        derivationGoals[drvPath][wantedOutput],
        [this, drvPath, wantedOutput](const GoalPtr & goal) {
            if (auto it = derivationGoals.find(drvPath); it != derivationGoals.end()) {
                eraseIfSame(it->second, wantedOutput, goal);
                if (it->second.empty())
                    derivationGoals.erase(it);
            }
        },
        [&](GoalImpl<build_success::OutputRealisation> & goal) {
            goal.name = fmt("getting output '%s' from derivation '%s'", wantedOutput, store.printStorePath(drvPath));
            goal.trace("created");
            return realiseDerivationOutput(
                goal, drvPath, std::move(drv), wantedOutput, buildMode, storeDerivation, std::move(inputOrigins));
        });
}

std::shared_ptr<Goal<DerivationResolutionResult>>
Worker::makeDerivationResolutionGoal(const StorePath & drvPath, ref<const Derivation> drv, BuildMode buildMode)
{
    return initGoalIfNeeded(
        derivationResolutionGoals[drvPath],
        [this, drvPath](const GoalPtr & goal) { eraseIfSame(derivationResolutionGoals, drvPath, goal); },
        [&](GoalImpl<DerivationResolutionResult> & goal) {
            goal.name = fmt("resolving derivation '%s'", store.printStorePath(drvPath));
            goal.trace("created");
            return resolveDerivation(goal, drvPath, drv, buildMode);
        });
}

std::shared_ptr<Goal<build_success::DerivationBuild>>
Worker::makeDerivationBuildingGoal(const StorePath & drvPath, ref<const BasicDerivation> drv, BuildMode buildMode)
{
    return initGoalIfNeeded(
        derivationBuildingGoals[drvPath],
        [this, drvPath](const GoalPtr & goal) { eraseIfSame(derivationBuildingGoals, drvPath, goal); },
        [&](GoalImpl<build_success::DerivationBuild> & goal) {
            goal.name = fmt("building derivation '%s'", store.printStorePath(drvPath));
            goal.trace("created");
            return buildBasicDerivation(goal, drvPath, std::move(drv), buildMode);
        });
}

std::shared_ptr<Goal<build_success::PathSubstitution>>
Worker::makePathSubstitutionGoal(const StorePath & path, RepairFlag repair, std::optional<ContentAddress> ca)
{
    return initGoalIfNeeded(
        substitutionGoals[path],
        [this, path](const GoalPtr & goal) { eraseIfSame(substitutionGoals, path, goal); },
        [&](GoalImpl<build_success::PathSubstitution> & goal) {
            goal.name = fmt("substitution of '%s'", store.printStorePath(path));
            goal.trace("created");
            return substitutePath(goal, path, repair, std::move(ca));
        });
}

std::shared_ptr<Goal<UnkeyedRealisation>> Worker::makeDrvOutputSubstitutionGoal(const DrvOutput & id)
{
    return initGoalIfNeeded(
        drvOutputSubstitutionGoals[id],
        [this, id](const GoalPtr & goal) { eraseIfSame(drvOutputSubstitutionGoals, id, goal); },
        [&](GoalImpl<UnkeyedRealisation> & goal) {
            goal.name = fmt("substitution of '%s'", id.render(store));
            goal.trace("created");
            return substituteDrvOutput(goal, id);
        });
}

std::shared_ptr<Goal<UnkeyedRealisation>> Worker::makeBuildTraceTrampolineGoal(const SingleDerivedPath::Built & id)
{
    return initGoalIfNeeded(
        buildTraceTrampolineGoals.ensureSlot(id).value,
        [this, id](const GoalPtr & goal) { removeSlotIfSame(buildTraceTrampolineGoals, id, goal); },
        [&](GoalImpl<UnkeyedRealisation> & goal) {
            goal.name = fmt("resolving build trace for '%s'", id.to_string(store));
            goal.trace("created");
            return buildTraceTrampoline(goal, id);
        });
}

std::shared_ptr<Goal<StorePath>> Worker::makeDerivedOutputGoal(const SingleDerivedPath::Built & id, BuildMode buildMode)
{
    return initGoalIfNeeded(
        derivedOutputGoals.ensureSlot(id).value,
        [this, id](const GoalPtr & goal) { removeSlotIfSame(derivedOutputGoals, id, goal); },
        [&](GoalImpl<StorePath> & goal) {
            goal.name = fmt("getting derived output '%s'", id.to_string(store));
            goal.trace("created");
            return realiseDerivedOutput(goal, id, buildMode);
        });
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
