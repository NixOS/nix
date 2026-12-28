#pragma once
///@file

#include "nix/util/async.hh"

#include <boost/compat/move_only_function.hpp>

#include <list>
#include <memory>
#include <string>
#include <string_view>

namespace nix {

/**
 * Forward definition.
 */
struct GoalBase;
class Worker;

/**
 * A pointer to a goal.
 */
typedef std::shared_ptr<GoalBase> GoalPtr;

/**
 * Goals, in the order they were asked for, each at most once. That is
 * the order in which awaiting them spawns them, and so in which they
 * ask for build and substitution slots.
 */
typedef std::list<GoalPtr> Goals;

/**
 * What the top-level coroutine of a goal may do as that goal: await other
 * goals, trace, and so on. Only that coroutine gets it, so that no other
 * goal can do any of this as this goal.
 */
class GoalContext
{
public:
    GoalContext(GoalContext &&) = delete;
    GoalContext(const GoalContext &) = delete;
    GoalContext & operator=(GoalContext &&) = delete;
    GoalContext & operator=(const GoalContext &) = delete;

    virtual ~GoalContext();

    /**
     * Backlink to the worker.
     */
    Worker & worker;

    virtual void trace(std::string_view s) = 0;

    /**
     * Name of this goal for debugging purposes.
     */
    virtual std::string getName() const = 0;

    /**
     * Register something to run only after this goal has finished and
     * the completions notifying its waiters have run. Typically, the
     * release of a resource that other goals may be waiting for, such as
     * a build slot: a coroutine frame is destroyed before the goal
     * finishes, so a resource dying with the frame would be granted to
     * the next goal in line before that goal has learnt of our outcome,
     * and in particular before it has been cancelled if our outcome was
     * a failure without `--keep-going`.
     */
    virtual void addFinalizer(boost::compat::move_only_function<void()> f) = 0;

    /**
     * @brief Wait for a set of Goals.
     *
     * Awaiting on the resulting coroutine will suspend the caller until:
     *
     * - Without --keep-going, until all waitees complete successfully, or any one of them fails.
     *   In the latter case, other waitees will be cancelled.
     * - Otherwise until goals complete (successfully or with failures).
     *
     * Returns how many of the waitees failed. (Waitees that were
     * cancelled, not having finished, do not count.)
     *
     * If any goal throws an exception, we'll receive it and are expected to propagate it up
     * the awaitable chain to the top level.
     */
    virtual asio::awaitable<size_t> await(Goals waitees) = 0;

    /**
     * Awaiting on the resulting coroutine yields the goal for several seconds.
     * Used for retrying goals blocked on acquiring lockfiles.
     */
    virtual asio::awaitable<void> waitForAWhile() = 0;

protected:
    GoalContext(Worker & worker)
        : worker(worker)
    {
    }
};

/**
 * What the top-level coroutine of a *multi-goal* may do: the same as any
 * goal, and also complete the goals it is responsible for, one per key,
 * each when it has that goal's result.
 *
 * A plain goal's coroutine produces its one result by returning, which
 * wakes all its waiters at once. A multi-goal's coroutine instead hands
 * out results as it goes, each to the waiters of one key only, and keeps
 * running: it calls their continuations, rather than returning to them.
 * Those waiters see an ordinary goal per key, which they cannot tell
 * apart from a plain goal.
 *
 * Put another way, a goal is an event that happens at most once: it
 * fires with its result, or never fires if it is cancelled. Awaiting
 * goals is how a coroutine sequences such events, and returning is how
 * it fires its own. A multi-goal's coroutine instead drives a whole
 * family of at-most-once events, one per key, which fire at different
 * times. That is not something a coroutine can express by returning, so
 * it fires each one explicitly with `complete`.
 */
template<typename K, typename V>
class MultiGoalContext : public virtual GoalContext
{
public:
    /**
     * Complete the goal for @p key with @p value, waking its waiters,
     * and return to carry on. Only the first completion of a key counts:
     * later ones are ignored. A key nobody has asked for (yet) is
     * remembered, for the goal made for it later.
     *
     * Must be called on the worker's executor.
     */
    virtual void complete(const K & key, V value) = 0;
};

} // namespace nix
