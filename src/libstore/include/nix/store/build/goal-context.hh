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
    template<typename T>
    using Co = asio::awaitable<T>;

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
    virtual Co<size_t> await(Goals waitees) = 0;

    /**
     * Awaiting on the resulting coroutine yields the goal for several seconds.
     * Used for retrying goals blocked on acquiring lockfiles.
     */
    virtual Co<void> waitForAWhile() = 0;

protected:
    GoalContext(Worker & worker)
        : worker(worker)
    {
    }
};

} // namespace nix
