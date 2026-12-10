#pragma once
///@file

#include "nix/store/build/goal-context.hh"
#include "nix/store/store-api.hh"
#include "nix/store/build-result.hh"
#include "nix/util/async.hh"
#include "nix/util/exception-ptr.hh"

namespace nix {

typedef std::weak_ptr<GoalBase> WeakGoalPtr;
typedef std::set<WeakGoalPtr, std::owner_less<WeakGoalPtr>> WeakGoals;

/**
 * A map of paths to goals (and the other way around).
 */
typedef std::map<StorePath, WeakGoalPtr> WeakGoalMap;

class GoalScheduling;

/**
 * A goal, as handed out by the @ref Worker: how it turned out, if it
 * has. The worker makes goals for its callers and for other goals (which
 * await them through their @ref GoalContext), and this is all either
 * gets to see of them. The part that does not depend on what the goal
 * produces: see @ref Goal for the rest.
 *
 * What the goal's own top-level coroutine may do as that goal is a
 * @ref GoalContext, and the rest is the scheduler's.
 */
struct GoalBase : public std::enable_shared_from_this<GoalBase>
{
    template<typename T>
    using Co = asio::awaitable<T>;

    GoalBase(GoalBase &&) = delete;
    GoalBase(const GoalBase &) = delete;
    GoalBase & operator=(GoalBase &&) = delete;
    GoalBase & operator=(const GoalBase &) = delete;

    virtual ~GoalBase();

    /**
     * Whether the goal has finished, successfully or not. Not while the
     * goal is still running, or if it never ran, was cancelled, or ended
     * with an error other than a `BuildError`.
     */
    virtual bool finished() const = 0;

    /**
     * What the goal failed with, if it has finished and failed: goals fail
     * by their top-level coroutine throwing a `BuildError`.
     */
    virtual const BuildError * getFailure() const = 0;

    /**
     * What the goal failed with (see @ref getFailure), as it was thrown.
     * Only to be called once the goal has failed.
     */
    virtual const ExceptionPtr<BuildError> & getFailurePtr() const = 0;

    /**
     * Rethrow what the goal failed with (see @ref getFailure), as a
     * copy of the same type, e.g. keeping the timings of a
     * `FailedBuild`. Only to be called once the goal has failed.
     */
    [[noreturn]] void rethrowFailure() const
    {
        getFailurePtr().rethrow();
    }

    /**
     * Hack to say that this goal should not log the failure, but instead keep
     * it around. Set by a waitee which sees itself as the designated
     * continuation of this goal, responsible for reporting its
     * successes or failures.
     *
     * @todo this is yet another not-nice hack in the goal system that
     * we ought to get rid of. See #11927
     */
    bool preserveFailure = false;

protected:
    GoalBase() = default;

private:
    friend class GoalScheduling;
    friend class Worker;

    /**
     * The scheduler's side of this goal.
     */
    virtual GoalScheduling & scheduling() = 0;
};

/**
 * A goal producing a @p T, as handed out by the @ref Worker.
 */
template<typename T>
struct Goal : GoalBase
{
    /**
     * What the top-level coroutine returned, once it has. A goal fails
     * by throwing instead (see @ref getFailure), so this is only ever
     * what it produces on success.
     */
    std::optional<T> result;

protected:
    Goal() = default;
};

void addToWeakGoals(WeakGoals & goals, GoalPtr p);

} // namespace nix
