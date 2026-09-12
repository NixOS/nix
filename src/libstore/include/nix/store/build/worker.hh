#pragma once
///@file

#include "nix/util/types.hh"
#include "nix/util/logging.hh"
#include "nix/store/store-api.hh"
#include "nix/store/build.hh"
#include "nix/store/derived-path-map.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/build-result.hh"
#include "nix/store/realisation.hh"
#include "nix/util/async.hh"
#include "nix/util/sync.hh"

#include <boost/compat/move_only_function.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/error.hpp>

#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <queue>

namespace nix {

/**
 * A counting semaphore for coroutines. Not thread-safe by itself: all
 * operations must run on the executor it was created with, which is the
 * worker's strand.
 */
class AsyncSemaphore
{
    asio::any_io_executor ex;

    /**
     * Number of slots that can be acquired right now.
     */
    std::size_t available;

    /**
     * Acquirers waiting for a slot, in FIFO order. Handing a waiter the
     * slot returns whether it took it: a waiter that has been cancelled
     * in the meantime does not, and the slot goes to the next one.
     */
    std::deque<boost::compat::move_only_function<bool(boost::system::error_code)>> waiters;

    void release()
    {
        while (!waiters.empty()) {
            auto waiter = std::move(waiters.front());
            waiters.pop_front();
            if (waiter(boost::system::error_code{}))
                return;
        }
        ++available;
    }

public:
    AsyncSemaphore(asio::any_io_executor ex, std::size_t initialCount)
        : ex(std::move(ex))
        , available(initialCount)
    {
    }

    /**
     * An acquired slot; releases it when destroyed.
     */
    struct Handle
    {
        friend class AsyncSemaphore;
        AsyncSemaphore * sem = nullptr;

        Handle(AsyncSemaphore & sem)
            : sem(&sem)
        {
        }

    public:

        Handle(Handle && other) noexcept
            : sem(std::exchange(other.sem, nullptr))
        {
        }

        Handle & operator=(Handle && other) noexcept
        {
            if (this == &other)
                return *this;
            if (sem)
                sem->release();
            sem = std::exchange(other.sem, nullptr);
            return *this;
        }

        Handle(const Handle &) = delete;
        Handle & operator=(const Handle &) = delete;

        ~Handle()
        {
            if (sem)
                sem->release();
        }
    };

    /**
     * Acquire a slot if one is free right now.
     */
    std::optional<Handle> tryAcquire()
    {
        if (available == 0)
            return std::nullopt;
        --available;
        return Handle(*this);
    }

    /**
     * Whether @ref tryAcquire would succeed right now.
     */
    bool canAcquireNow() const noexcept
    {
        return available > 0;
    }

    /**
     * Wait for a slot to become free and acquire it.
     */
    asio::awaitable<Handle> asyncAcquire()
    {
        if (auto handle = tryAcquire())
            co_return std::move(*handle);

        co_await asio::async_initiate<decltype(asio::use_awaitable), void(boost::system::error_code)>(
            [&](auto handler) {
                using Handler = std::decay_t<decltype(handler)>;
                auto state = std::make_shared<std::optional<Handler>>(std::move(handler));
                auto slot = asio::get_associated_cancellation_slot(**state);

                waiters.push_back([state, ex = ex](boost::system::error_code ec) {
                    auto h = std::exchange(*state, std::nullopt);
                    if (!h)
                        return false;
                    asio::post(ex, [h = std::move(*h), ec]() mutable { std::move(h)(ec); });
                    return true;
                });

                if (slot.is_connected())
                    slot.assign([state, ex = ex](asio::cancellation_type) {
                        if (auto h = std::exchange(*state, std::nullopt))
                            asio::post(ex, [h = std::move(*h)]() mutable {
                                std::move(h)(boost::system::error_code(asio::error::operation_aborted));
                            });
                    });
            },
            asio::use_awaitable);

        co_return Handle(*this);
    }

    /**
     * Add a slot, for the duration until @ref reclaim is called. Used to
     * let a build that is itself waiting on nested builds hand its slot
     * down to them.
     */
    void lend()
    {
        release();
    }

    /**
     * Take back a slot added by @ref lend: the next one released, if none
     * is free right now.
     */
    void reclaim()
    {
        if (available > 0) {
            --available;
            return;
        }
        /* Eat the next slot released. Until then the lender runs without
           one, over-subscribing by one. */
        waiters.push_back([](boost::system::error_code) { return true; });
    }

    /**
     * Fail every pending acquisition with `operation_aborted`, which
     * counts as a cancellation. Slots handed out are unaffected.
     */
    void cancel()
    {
        for (auto & waiter : std::exchange(waiters, {}))
            waiter(asio::error::operation_aborted);
    }
};

/* Forward definition. */
struct WorkerSettings;
struct DerivationTrampolineGoal;
struct DerivationGoal;
struct DerivationResolutionGoal;
struct DerivationBuildingGoal;
class PathSubstitutionGoal;
class DrvOutputSubstitutionGoal;

/**
 * Workaround for not being able to declare a something like
 *
 * ```c++
 * class PathSubstitutionGoal : public Goal;
 * ```
 * even when Goal is a complete type.
 *
 * This is still a static cast. The purpose of exporting it is to define it in
 * a place where `PathSubstitutionGoal` is concrete, and use it in a place where it
 * is opaque.
 */
GoalPtr upcast_goal(std::shared_ptr<PathSubstitutionGoal> subGoal);
GoalPtr upcast_goal(std::shared_ptr<DrvOutputSubstitutionGoal> subGoal);
GoalPtr upcast_goal(std::shared_ptr<DerivationGoal> subGoal);

#ifndef _WIN32 // TODO Enable building on Windows
/* Forward definition. */
struct HookInstance;
#endif

/**
 * Owns a worker. Optimization around ensurePath to prevent a Worker from
 * being constructed when it's not needed.
 */
class LocalBuilder : public Builder
{
public:
    LocalBuilder(ref<Store> store, ref<Store> evalStore)
        : store(store)
        , evalStore(evalStore) {};

    /* Builder interface — see `Builder` for documentation. */

    void buildPaths(const std::vector<DerivedPath> & reqs, BuildMode buildMode) override;
    std::vector<KeyedBuildResult>
    buildPathsWithResults(const std::vector<DerivedPath> & reqs, BuildMode buildMode) override;
    BuildResult buildDerivation(const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode) override;
    void ensurePath(const StorePath & path) override;
    void repairPath(const StorePath & path) override;

private:
    /**
     * Intentionally construct a new worker for each operation, to avoid
     * reusing a worker between calls, allowing for thread safety.
     */
    inline std::shared_ptr<Worker> getWorker()
    {
        return std::make_shared<Worker>(store, evalStore);
    }

    ref<Store> store;
    ref<Store> evalStore;
};

/**
 * Coordinates one or more realisations and their interdependencies:
 * the local build scheduler, and the `Builder` for local stores.
 *
 * Thread safety: the `Builder` methods may be called concurrently from
 * any thread. All goal state lives on a single strand, `ex`, so goals
 * run one at a time, as on a single (green) thread, and need no locks.
 * Only the strand ever touches goals, the goal maps, or the counters
 * below. Other threads only post onto it, which is thread-safe.
 *
 * The worker owns its `io_context` for now, but does not run it on any
 * threads of its own: the thread that calls @ref run drives it (see
 * there). Since everything already goes through the strand, the
 * `io_context` can later become a shared, process-wide event loop, per
 * the TODO on @ref ioContext, without changing the rest of `Worker`.
 */
class Worker : public Builder
{
public:
    const WorkerSettings & settings;

private:
    friend struct Goal;

    /* Note: the worker should only have strong pointers to the
       top-level goals. */

    /* TODO: Once we are more done with asyncification, this should be
       be gone and the executer should be a strand on a shared event loop. */
    asio::io_context ioContext;

    /**
     * Executor on which all the coroutines are run.
     */
    asio::strand<asio::any_io_executor> ex = asio::make_strand(ioContext.get_executor());

    /**
     * Who is driving @ref ioContext on behalf of @ref run calls, and how
     * many other calls are waiting on it to do so. Synchronised, as
     * @ref run is called from any thread.
     */
    struct Driver
    {
        /**
         * The thread driving the loop, if any.
         */
        std::optional<std::thread::id> thread;

        /**
         * @ref run calls from other threads that rely on that thread
         * to keep driving the loop until they are done.
         */
        std::size_t waiting = 0;
    };

    Sync<Driver> driver;

    /**
     * Number of @ref run calls currently in progress. Strand-only.
     */
    std::size_t activeRuns = 0;

    /**
     * Stops the background auto-GC loop, which runs while @ref activeRuns
     * is non-zero. Strand-only.
     */
    std::shared_ptr<asio::cancellation_signal> stopAutoGC;

    /**
     * The periodic auto-GC loop; see @ref run.
     */
    asio::awaitable<void> autoGCLoop();

    /**
     * Thread pool to run blocking work on.
     */
    std::optional<asio::thread_pool> substitutionThreadPool;

    /**
     * The top-level goals of all @ref run calls in progress. Strand-only.
     */
    Goals topGoals;

    /**
     * Maps used to prevent multiple instantiations of a goal for the
     * same derivation / path.
     */

    DerivedPathMap<std::map<OutputsSpec, std::weak_ptr<DerivationTrampolineGoal>>> derivationTrampolineGoals;

    std::map<StorePath, std::map<OutputName, std::weak_ptr<DerivationGoal>>> derivationGoals;
    std::map<StorePath, std::weak_ptr<DerivationResolutionGoal>> derivationResolutionGoals;
    std::map<StorePath, std::weak_ptr<DerivationBuildingGoal>> derivationBuildingGoals;
    std::map<StorePath, std::weak_ptr<PathSubstitutionGoal>> substitutionGoals;
    std::map<DrvOutput, std::weak_ptr<DrvOutputSubstitutionGoal>> drvOutputSubstitutionGoals;

    /**
     * Cache for pathContentsGood().
     */
    std::map<StorePath, bool> pathContentsGoodCache;

public:

    /**
     * The pool to run substituters on, started on first use.
     */
    asio::thread_pool & getSubstitutionThreadPool();

    /**
     * Semaphore limiting acquired build slots.
     */
    AsyncSemaphore buildSemaphore;

    /**
     * Semaphore limiting acquired substitution slots.
     */
    AsyncSemaphore substitutionSemaphore;

    const Activity act;
    const Activity actDerivations;
    const Activity actSubstitutions;

    /**
     * Tracks different types of build failures for exit status computation.
     */
    ExitStatusFlags exitStatusFlags;

private:
    ref<Store> storeRef, evalStoreRef;

public:
    /**
     * Aliases of @ref storeRef and @ref evalStoreRef.
     */
    Store & store;
    Store & evalStore;

    /**
     * Function to get the substituters to use for path substitution.
     *
     * Defaults to `getDefaultSubstituters`. This allows tests to
     * inject custom substituters.
     */
    fun<const std::list<ref<Store>> &()> getSubstituters;

#ifndef _WIN32 // TODO Enable building on Windows
    std::unique_ptr<HookInstance> hook;
#endif

    uint64_t expectedBuilds = 0;
    uint64_t doneBuilds = 0;
    uint64_t failedBuilds = 0;
    uint64_t runningBuilds = 0;

    uint64_t expectedSubstitutions = 0;
    uint64_t doneSubstitutions = 0;
    uint64_t failedSubstitutions = 0;
    uint64_t runningSubstitutions = 0;
    uint64_t expectedDownloadSize = 0;
    uint64_t doneDownloadSize = 0;
    uint64_t expectedNarSize = 0;
    uint64_t doneNarSize = 0;

    /**
     * Whether to ask the build hook if it can build a derivation. If
     * it answers with "decline-permanently", we don't try again.
     */
    bool tryBuildHook = true;

    Worker(ref<Store> store, ref<Store> evalStore);
    ~Worker();

private:
    template<class G, typename... Args>
    std::shared_ptr<G> initGoalIfNeeded(std::weak_ptr<G> & goal_weak, Args &&... args);

    std::shared_ptr<DerivationTrampolineGoal> makeDerivationTrampolineGoal(
        ref<const SingleDerivedPath> drvReq, const OutputsSpec & wantedOutputs, BuildMode buildMode);

public:
    std::shared_ptr<DerivationTrampolineGoal> makeDerivationTrampolineGoal(
        const StorePath & drvPath, const OutputsSpec & wantedOutputs, const Derivation & drv, BuildMode buildMode);

    std::shared_ptr<DerivationGoal> makeDerivationGoal(
        const StorePath & drvPath,
        ref<const Derivation> drv,
        const OutputName & wantedOutput,
        BuildMode buildMode,
        bool storeDerivation);

    /**
     * @ref DerivationResolutionGoal "derivation resolution goal"
     */
    std::shared_ptr<DerivationResolutionGoal>
    makeDerivationResolutionGoal(const StorePath & drvPath, ref<const Derivation> drv, BuildMode buildMode);

    /**
     * @ref DerivationBuildingGoal "derivation building goal"
     */
    std::shared_ptr<DerivationBuildingGoal>
    makeDerivationBuildingGoal(const StorePath & drvPath, ref<const BasicDerivation> drv, BuildMode buildMode);

    /**
     * @ref PathSubstitutionGoal "substitution goal"
     */
    std::shared_ptr<PathSubstitutionGoal> makePathSubstitutionGoal(
        const StorePath & storePath, RepairFlag repair = NoRepair, std::optional<ContentAddress> ca = std::nullopt);
    std::shared_ptr<DrvOutputSubstitutionGoal> makeDrvOutputSubstitutionGoal(const DrvOutput & id);

    /**
     * Make a goal corresponding to the `DerivedPath`.
     *
     * It will be a `DerivationGoal` for a `DerivedPath::Built` or
     * a `PathSubstitutionGoal` for a `DerivedPath::Opaque`.
     */
    GoalPtr makeGoal(const DerivedPath & req, BuildMode buildMode = bmNormal);

    /**
     * Remove a dead goal.
     */
    void removeGoal(GoalPtr goal);

    /**
     * Run `body` on the worker's strand and block until it has finished,
     * rethrowing any exception it threw. This is the only way in: goals
     * must be created, awaited (see @ref awaitTopGoals) and inspected
     * inside `body`, since all of that touches strand-only state.
     *
     * If no thread is driving the event loop yet, the calling thread
     * does, until `body` has finished and no other call is waiting on
     * it. Otherwise, as for a recursive Nix build's requests arriving on
     * a daemon thread while the build is running, `body` is posted to
     * the strand and the calling thread just waits for the thread
     * driving the loop to run it.
     *
     * Interrupting the calling thread cancels this call's goals only.
     *
     * Must not be called from the strand itself, i.e. from inside a
     * goal, nor from the thread driving the loop, since either would
     * block the very thread that has to run it.
     */
    void run(fun<asio::awaitable<void>()> body);

    /**
     * Await a set of top-level goals, cancelling the rest on the first
     * failure unless `keep-going` is set. To be called from within
     * @ref run.
     */
    asio::awaitable<void> awaitTopGoals(Goals goals);

    /**
     * Lend the build slot of a running build to the builds it requests
     * recursively (see `DerivationBuilderCallbacks::processDaemonConnection`),
     * and take it back. Thread-safe.
     */
    void lendBuildSlot();
    void reclaimBuildSlot();

    /**
     * Check whether the given valid path exists and has the right
     * contents.
     */
    bool pathContentsGood(const StorePath & path);

    void markContentsGood(const StorePath & path);

    void updateProgress()
    {
        actDerivations.progress(doneBuilds, expectedBuilds + doneBuilds, runningBuilds, failedBuilds);
        actSubstitutions.progress(
            doneSubstitutions, expectedSubstitutions + doneSubstitutions, runningSubstitutions, failedSubstitutions);
        act.setExpected(actFileTransfer, expectedDownloadSize + doneDownloadSize);
        act.setExpected(actCopyPath, expectedNarSize + doneNarSize);
    }

    /* Builder interface — see `Builder` for documentation. */

    void buildPaths(const std::vector<DerivedPath> & reqs, BuildMode buildMode) override;
    std::vector<KeyedBuildResult>
    buildPathsWithResults(const std::vector<DerivedPath> & reqs, BuildMode buildMode) override;
    BuildResult buildDerivation(const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode) override;
    void ensurePath(const StorePath & path) override;
    void repairPath(const StorePath & path) override;
};

} // namespace nix
