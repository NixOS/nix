#pragma once
///@file

#include "nix/store/build/goal.hh"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/compat/move_only_function.hpp>

#include "nix/util/logging.hh"
#include "nix/util/util.hh"

#include <functional>
#include <list>
#include <map>
#include <vector>

namespace nix {

/**
 * The worker's side of a goal: everything about scheduling and running
 * it, which only the @ref Worker (and this scheduling code itself)
 * sees, neither what the worker hands out of the goal nor the goal's
 * own top-level coroutine.
 *
 * A goal is much like a promise of its result, but this is not built on
 * `asio::experimental::promise` (`use_promise`), which does not fit:
 *
 * - A promise has a single consumer, awaiting it once. A goal has any
 *   number of waiters, which come and go.
 *
 * - A promise starts its operation right away. A goal starts only once
 *   something waits for it (see @ref maybeSpawnLazily), and may well
 *   never be waited for.
 *
 * - A promise cancels its operation only when it is destroyed. A goal is
 *   cancelled when its last waiter leaves, however many still hold on to
 *   it.
 *
 * - A promise has no say over when its waiters are told of its outcome,
 *   relative to the release of what it held. A goal tells them before
 *   releasing anything other goals may be waiting for (see @ref finish
 *   and @ref addFinalizer).
 */
class GoalScheduling : public virtual GoalContext
{
    friend class Worker;
    template<typename T, typename Base>
    friend class GoalImpl;
    template<typename V>
    friend class PartGoal;
    template<typename K, typename V>
    friend class MultiGoalScheduling;

    /**
     * Cancellation signal connected to the cancellation slot of the top-level
     * coroutine of this goal.
     */
    asio::cancellation_signal cancelSignal;

    /**
     * Stores the exception that the completion handler has received.
     */
    std::exception_ptr error;

    /**
     * A list of completion handlers (or rather functions invoking those
     * completions handlers) awaiting for this goal to complete.
     */
    std::list<boost::compat::move_only_function<void(boost::system::error_code)>> waiters;

    std::size_t numWaiters = 0;

    /**
     * Run once the goal has finished and its waiters have been notified;
     * see @ref addFinalizer.
     */
    std::vector<boost::compat::move_only_function<void()>> finalizers;

    /**
     * Whether the top-level coroutine has been "co_spawned".
     */
    bool spawned = false;

    /**
     * Remove this goal from the worker's map of goals, so that the next
     * request for the same thing makes a fresh goal. Set by the worker
     * when it creates the goal, and run at most once, by
     * @ref Worker::removeGoal.
     */
    boost::compat::move_only_function<void(const GoalPtr &)> unregister;

    /**
     * Name of this goal for debugging purposes.
     */
    std::string name;

    /**
     * The `BuildError` the top-level coroutine threw, if it did: that is
     * how the goal finished, rather than with a result (see @ref spawn).
     */
    std::optional<BuildResult::Failure> thrownFailure;

    /* `GoalContext`, a virtual base, is initialised by the most derived
       class. */
    GoalScheduling() = default;

    /**
     * The goal as handed out by the worker.
     */
    virtual GoalBase & handle() = 0;

    /**
     * Whether the top-level coroutine has returned a result.
     */
    virtual bool hasResult() const = 0;

    /**
     * What the goal's result failed with, if it is a failure.
     */
    virtual const BuildResult::Failure * getResultFailure() const = 0;

    /**
     * Spawn the top-level coroutine, with @ref cancelSignal connected to
     * it, calling @ref finish once it completes.
     *
     * Called only once.
     */
    virtual void spawn() = 0;

    /**
     * @copydoc GoalBase::finished
     */
    bool hasFinished() const
    {
        return thrownFailure || hasResult();
    }

    /**
     * @copydoc GoalBase::getFailure
     */
    const BuildResult::Failure * failure() const
    {
        return thrownFailure ? &*thrownFailure : getResultFailure();
    }

    /**
     * The worker's executor, for @ref spawn.
     */
    asio::any_io_executor executor() const;

    /**
     * Count as one more waiter of @p goal, which must be running.
     *
     * @return How to stop counting, which does something only the first
     * time. The last waiter to stop while the goal is still running
     * cancels it, as nothing needs it any more.
     */
    static std::function<void()> enter(GoalPtr goal);

    /**
     * Keep this goal running although @p stop's waiter no longer waits
     * for it, until it finishes, or the worker is interrupted: then
     * @p stop, which is how that waiter would have stopped waiting for it
     * (see @ref enter), is run.
     */
    void keepRunning(std::function<void()> stop);

    /**
     * Await for the goal to complete.
     */
    static asio::awaitable<void> join(GoalPtr goal);

    /**
     * Await for a set of goals to complete.
     */
    static asio::awaitable<void> join(Goals goals, bool keepGoing);

    /**
     * Lazily spawn the top-level coroutine.
     */
    void maybeSpawnLazily();

    /**
     * "Finish" the goal by invoking the completion handler that also notifies
     * all the waiters.
     *
     * @param ex Exception thrown by the top-level coroutine, if any,
     * other than a `BuildError`. Otherwise, the result it returned, or the
     * `BuildError` it threw, has already been stored.
     */
    void finish(std::exception_ptr ex);

    /**
     * Whether a failure of this goal is for it to report, rather than for
     * whoever awaits it (see @ref GoalBase::preserveFailure), or whoever
     * ran the worker (for a top-level goal).
     */
    bool failureIsOurs();

    /**
     * Report the failure this goal finished with: logged if it is ours
     * (see @ref failureIsOurs), and only noted otherwise.
     */
    virtual void reportFailure(const BuildResult::Failure & failure);

public:
    ~GoalScheduling() override;

    void trace(std::string_view s) override;

    std::string getName() const override
    {
        return name;
    }

    void addFinalizer(boost::compat::move_only_function<void()> f) override
    {
        finalizers.push_back(std::move(f));
    }

    asio::awaitable<size_t> await(Goals waitees) override;

    asio::awaitable<void> waitForAWhile() override;
};

/**
 * A goal for one key of a multi-goal (see @ref MultiGoalScheduling): a goal
 * like any other to whoever awaits it, but with no coroutine of its own.
 * Its result is handed to it by the coroutine of the multi-goal it is a
 * part of, as that coroutine goes (@ref MultiGoalContext::complete).
 *
 * It needs that coroutine running, so it waits for its multi-goal like
 * any other waiter would, spawning it, and being one of those whose
 * leaving cancels it. Once completed, it hands its place among them to
 * the worker, which keeps it until interrupted: the multi-goal has handed
 * out part of its work, and should see the rest through, rather than
 * being cancelled half done (and so having to start over, and maybe hand
 * out something different, when asked again).
 *
 * If the multi-goal finishes without completing it, it finishes as the
 * multi-goal did: with its failure, or its error.
 */
template<typename V>
class PartGoal final : public Goal<V>, public GoalScheduling
{
    /**
     * The multi-goal, whose coroutine completes us, and its scheduling.
     */
    GoalPtr multiGoal;
    GoalScheduling & multi;

    /**
     * Whether one of the parts of our multi-goal has reported a failure
     * already. They all fail alike, so only the first reports it.
     */
    bool & failureReported;

    /**
     * Stop waiting for the multi-goal; see @ref enter.
     */
    std::function<void()> leaveMultiGoal;

    GoalScheduling & scheduling() override
    {
        return *this;
    }

    GoalBase & handle() override
    {
        return *this;
    }

    bool hasResult() const override
    {
        return this->result.has_value();
    }

    const BuildResult::Failure * getResultFailure() const override
    {
        return this->result ? goalFailure(*this->result) : nullptr;
    }

    void spawn() override
    {
        /* Completed before anything waited for us. */
        if (hasFinished())
            return;

        multi.maybeSpawnLazily();

        /* Finished already, without completing us. */
        if (multi.hasFinished() || multi.error) {
            asio::post(executor(), [self = std::static_pointer_cast<PartGoal>(this->shared_from_this())] {
                self->multiGoalFinished();
            });
            return;
        }

        leaveMultiGoal = enter(multiGoal);

        /* Learn when the multi-goal finishes, in case it does so without
           completing us. */
        multi.waiters.push_back([weak = std::weak_ptr(std::static_pointer_cast<PartGoal>(this->shared_from_this()))](
                                    boost::system::error_code) {
            if (auto self = weak.lock())
                self->multiGoalFinished();
        });

        /* We have no coroutine for our cancellation signal to cancel:
           being cancelled is leaving the multi-goal. */
        cancelSignal.slot().assign([this](asio::cancellation_type) {
            if (hasFinished() || error)
                return;
            leaveMultiGoal();
            finish(std::make_exception_ptr(boost::system::system_error(asio::error::operation_aborted)));
        });
    }

    void multiGoalFinished()
    {
        if (hasFinished() || error)
            return;
        if (multi.error)
            return finish(multi.error);
        if (auto * failure = multi.failure())
            thrownFailure = *failure;
        else
            thrownFailure = BuildError(
                BuildResult::Failure::MiscFailure, "%s finished without completing %s", multi.getName(), getName());
        finish(nullptr);
    }

    void reportFailure(const BuildResult::Failure & failure) override
    {
        if (failureIsOurs() && !failureReported) {
            failureReported = true;
            logError(failure.info());
        } else
            logErrorInfo(lvlDebug, failure.info());
    }

public:
    PartGoal(Worker & worker, GoalPtr multiGoal, GoalScheduling & multi, bool & failureReported, std::string name)
        : GoalContext(worker)
        , multiGoal(std::move(multiGoal))
        , multi(multi)
        , failureReported(failureReported)
    {
        this->name = std::move(name);
    }

    /**
     * Finish with @p value, unless finished already.
     */
    void complete(V value)
    {
        if (hasFinished() || error)
            return;
        this->result = std::move(value);
        /* Our waiters will be gone soon, but the multi-goal should go on
           (see above). */
        if (leaveMultiGoal)
            multi.keepRunning(std::move(leaveMultiGoal));
        finish(nullptr);
    }

    bool finished() const override
    {
        return hasFinished();
    }

    const BuildResult::Failure * getFailure() const override
    {
        return failure();
    }
};

/**
 * The scheduling of a multi-goal: a goal whose coroutine, rather than
 * producing one result for all its waiters, completes a goal per key
 * (a @ref PartGoal), each when it has that goal's result, and goes on.
 *
 * Its parts are what the worker hands out, and what are awaited: whoever
 * awaits one cannot tell it from a plain goal. The multi-goal itself is
 * only awaited by its parts, so its own result (if it has one at all)
 * is just how it finished, for the parts it did not complete.
 */
template<typename K, typename V>
class MultiGoalScheduling : public GoalScheduling, public MultiGoalContext<K, V>
{
    std::map<K, std::weak_ptr<PartGoal<V>>> parts;

    /**
     * Every key completed so far, with its value, for parts asked for
     * only later.
     */
    std::map<K, V> completed;

    /**
     * @see PartGoal::failureReported
     */
    bool failureReported = false;

protected:
    MultiGoalScheduling() = default;

    /**
     * A failure of ours is one of each of our parts, which report it.
     */
    void reportFailure(const BuildResult::Failure &) override {}

public:
    /**
     * The goal for @p key, named @p name if it is made now.
     */
    std::shared_ptr<Goal<V>> part(const K & key, std::string name)
    {
        if (auto * weak = get(parts, key))
            if (auto part = weak->lock())
                return part;
        auto part = std::make_shared<PartGoal<V>>(
            this->worker, handle().shared_from_this(), *this, failureReported, std::move(name));
        if (auto * value = get(completed, key))
            part->complete(*value);
        parts.insert_or_assign(key, part);
        return part;
    }

    void complete(const K & key, V value) override
    {
        auto [it, fresh] = completed.try_emplace(key, std::move(value));
        if (!fresh) {
            /* Too late for the goal, which has been completed already:
               what was handed out cannot be taken back. A failure is still
               worth knowing about, though, and no goal is left to report
               it. */
            if (auto * failure = goalFailure(value); failure && !std::exchange(failureReported, true))
                logError(failure->info());
            return;
        }
        if (auto * weak = get(parts, key))
            if (auto part = weak->lock())
                part->complete(it->second);
    }
};

/**
 * A goal producing a @p T: what the worker hands out of it, and what the
 * scheduler and its top-level coroutine do with it, together.
 *
 * @tparam Base The scheduling of the goal: plain @ref GoalScheduling, or
 * one that also completes other goals (@ref MultiGoalScheduling).
 */
template<typename T, typename Base = GoalScheduling>
class GoalImpl final : public Goal<T>, public Base
{
    /**
     * Top-level coroutine of this goal. Saved in the constructor and
     * moved-from in spawn(). Produces the goal's result.
     */
    asio::awaitable<T> topCoroutine;

    GoalScheduling & scheduling() override
    {
        return *this;
    }

    GoalBase & handle() override
    {
        return *this;
    }

    bool hasResult() const override
    {
        return this->result.has_value();
    }

    const BuildResult::Failure * getResultFailure() const override
    {
        return this->result ? goalFailure(*this->result) : nullptr;
    }

    void spawn() override
    {
        asio::co_spawn(
            this->executor(),
            /* Taking the top-level coroutine and the goal as arguments, so
               that they live in this coroutine's frame. (The goal itself
               is kept alive by the completion handler.) */
            [](asio::awaitable<T> top, GoalImpl & goal) -> asio::awaitable<std::optional<T>> {
                /* A goal may fail by throwing a `BuildError` rather than
                   returning a result: that is a failure of the goal, like
                   any other, not an error for its waiters to propagate. */
                try {
                    co_return co_await std::move(top);
                } catch (BuildError & e) {
                    goal.thrownFailure = std::move(e);
                    co_return std::nullopt;
                }
            }(std::move(topCoroutine), *this),
            asio::bind_cancellation_slot(
                this->cancelSignal.slot(),
                [self = std::static_pointer_cast<GoalImpl>(this->shared_from_this())](
                    std::exception_ptr ex, std::optional<T> result) {
                    if (!ex)
                        self->result = std::move(result);
                    self->finish(ex);
                }));
    }

public:
    /**
     * @param makeTopCoroutine Makes the top-level coroutine, given this
     * goal, which it typically passes on to the coroutine as its
     * @ref GoalContext. It is called right away, but the coroutine only
     * starts once spawned.
     */
    template<typename F>
        requires std::is_invocable_r_v<asio::awaitable<T>, F, GoalImpl &>
    GoalImpl(Worker & worker, F && makeTopCoroutine)
        : GoalContext(worker)
        , topCoroutine(std::forward<F>(makeTopCoroutine)(*this))
    {
    }

    bool finished() const override
    {
        return this->hasFinished();
    }

    const BuildResult::Failure * getFailure() const override
    {
        return this->failure();
    }
};

} // namespace nix
