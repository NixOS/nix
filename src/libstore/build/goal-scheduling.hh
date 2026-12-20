#pragma once
///@file

#include "nix/store/build/goal.hh"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/compat/move_only_function.hpp>

#include <list>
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
class GoalScheduling : public GoalContext
{
    friend class Worker;
    template<typename T>
    friend class GoalImpl;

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

    GoalScheduling(Worker & worker)
        : GoalContext(worker)
    {
    }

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
 * A goal producing a @p T: what the worker hands out of it, and what the
 * scheduler and its top-level coroutine do with it, together.
 */
template<typename T>
class GoalImpl final : public Goal<T>, public GoalScheduling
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
            executor(),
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
                cancelSignal.slot(),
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
        : GoalScheduling(worker)
        , topCoroutine(std::forward<F>(makeTopCoroutine)(*this))
    {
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

} // namespace nix
