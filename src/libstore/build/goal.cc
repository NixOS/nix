#include "goal-scheduling.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/worker-settings.hh"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/steady_timer.hpp>

namespace nix {

void WorkerSettings::anchor() {}

TimedOut::TimedOut(time_t maxDuration)
    : CloneableError(BuildResult::Failure::TimedOut, "timed out after %1% seconds", maxDuration)
    , maxDuration(maxDuration)
{
}

void TimedOut::anchor() {}

GoalBase::~GoalBase() = default;

GoalContext::~GoalContext() = default;

GoalScheduling::~GoalScheduling()
{
    trace("goal destroyed");
}

asio::any_io_executor GoalScheduling::executor() const
{
    return worker.ex;
}

void addToWeakGoals(WeakGoals & goals, GoalPtr p)
{
    if (goals.find(p) != goals.end())
        return;
    goals.insert(p);
}

void GoalScheduling::maybeSpawnLazily()
{
    /* Launch work only once, and only when actually requested. */
    if (std::exchange(spawned, true))
        return;

    spawn();
}

void GoalScheduling::finish(std::exception_ptr ex)
{
    /* Should be finished only once. */
    assert(!error);

    /* Stash the exception internally so that waiters are aware of it. */
    error = ex;

    if (!ex)
        trace("done");

    /* Log the failure if we have one and shouldn't preserve it.
       Not for a mere lack of substituters, which indicates "couldn't
       substitute, will try building" - that's expected behavior, not an
       error. Top-level goals are not logged either: their failure is
       reported by whoever ran the worker. */
    if (const auto * failure = this->failure(); failure && failure->status != BuildResult::Failure::NoSubstituters)
        reportFailure(*failure);

    for (auto && waiter : std::exchange(waiters, {}))
        /* Would be nicer to return pass a borrowed BuildResult (or nullopt if cancelled) to the handlers. */
        asio::post(worker.ex, [completionHandler = std::move(waiter)]() mutable {
            (std::move(completionHandler))(boost::system::error_code{});
        });

    /* Only now let go of what other goals may be waiting for, and behind
       the notifications just posted: by the time the next goal in line is
       granted it, it has been told of our outcome, and if that was a
       failure without `--keep-going`, has been cancelled, so that its
       pending acquisition is no longer there to be granted anything. */
    asio::post(worker.ex, [finalizers = std::move(finalizers)]() mutable {
        for (auto & f : finalizers)
            f();
    });

    /* Nothing need keep us running any more. What did holds on to us,
       so let go of it later, rather than maybe being destroyed here. */
    if (auto kept = worker.keptRunning.extract(&handle()))
        asio::post(worker.ex, [stops = std::move(kept.mapped())] {});

    /* Clean up the weak pointer. */
    worker.removeGoal(handle().shared_from_this());
}

bool GoalScheduling::failureIsOurs()
{
    return !handle().preserveFailure && !worker.topGoals.count(handle().shared_from_this());
}

void GoalScheduling::reportFailure(const BuildResult::Failure & failure)
{
    if (failureIsOurs())
        logError(failure.info());
    else
        logErrorInfo(lvlDebug, failure.info());
}

std::function<void()> GoalScheduling::enter(GoalPtr goalPtr)
{
    ++goalPtr->scheduling().numWaiters;

    return [goalPtr, left = std::make_shared<bool>(false)]() {
        auto & goal = goalPtr->scheduling();
        if (std::exchange(*left, true))
            return;
        if (--goal.numWaiters == 0 && !goal.hasFinished() && !goal.error) {
            /* Erase if from the scheduler entirely now, since it's no longer needed
               by anything. */
            goal.worker.removeGoal(goalPtr);
            goal.cancelSignal.emit(asio::cancellation_type::terminal);
        }
    };
}

void GoalScheduling::keepRunning(std::function<void()> stop)
{
    worker.keptRunning[&handle()].push_back(std::move(stop));
}

asio::awaitable<void> GoalScheduling::join(GoalPtr goalPtr)
{
    auto & goal = goalPtr->scheduling();

    goal.maybeSpawnLazily();

    if (goal.hasFinished())
        co_return;

    if (goal.error)
        rethrowExceptionCopy(goal.error);

    /* Stop waiting for the goal. The last waiter to leave while the goal is
       still running cancels it, as nothing needs it any more. Done from
       our cancellation handler too, right when cancellation is emitted
       rather than when this coroutine next runs: the goal must count as
       cancelled before anything already posted gets to run, such as
       the semaphore handing it the build slot its failed sibling just
       released. Emitting here is safe, since cancelling an operation
       only schedules its completion; nothing resumes inline. */
    auto leave = enter(goalPtr);

    Finally onExit(leave);

    auto cs = co_await asio::this_coro::cancellation_state;
    if (cs.cancelled() != asio::cancellation_type::none)
        throw boost::system::system_error(asio::error::operation_aborted);

    /* Initiate an async op that will complete once the awaited-for Goal completes or
       throws an exception. Awaiting will throw on cancellation or failures. */
    co_await asio::async_initiate<decltype(asio::use_awaitable), void(boost::system::error_code)>(
        [&](auto handler) {
            using Handler = std::decay_t<decltype(handler)>;
            auto state = std::make_shared<std::optional<Handler>>(std::move(handler));
            auto slot = asio::get_associated_cancellation_slot(**state);

            /* This is the completion handler that will be posted by the waitee upon
               completion. */
            goal.waiters.push_back([state](boost::system::error_code ec) {
                if (auto h = std::exchange(*state, std::nullopt))
                    (*std::move(h))(ec);
            });

            if (slot.is_connected())
                slot.assign([state, leave, ex = goal.worker.ex](asio::cancellation_type) {
                    leave();
                    if (auto h = std::exchange(*state, std::nullopt))
                        asio::post(ex, [h = std::move(*h)]() mutable {
                            std::move(h)(boost::system::error_code(asio::error::operation_aborted));
                        });
                });
        },
        asio::use_awaitable);

    if (goal.error)
        rethrowExceptionCopy(goal.error);

    assert(goal.hasFinished());
}

asio::awaitable<void> GoalScheduling::join(Goals goals, bool keepGoing)
{
    if (goals.empty())
        co_return;

    auto ex = co_await asio::this_coro::executor;

    /* Join each goal, telling whether it failed in a way that should stop
       the others: a mere lack of substituters is not that kind of
       failure. */
    auto ops = std::ranges::views::transform(
                   goals,
                   [&ex](const GoalPtr & goal) {
                       return asio::co_spawn(
                           ex,
                           [](GoalPtr goal) -> asio::awaitable<bool> {
                               co_await join(goal);
                               auto * failure = goal->getFailure();
                               co_return failure && failure->status != BuildResult::Failure::NoSubstituters;
                           }(goal),
                           asio::deferred);
                   })
               | std::ranges::to<std::vector>();

    /* Without --keep-going, cancel all the other goals on the first such
       failure, or error. Being merely cancelled is not an error: a
       user-level interruption is terminal, whereas this is not. (Our own
       cancellation is passed on to all the goals by the group.) */
    auto [order, errors, failed] = co_await asio::make_parallel_group(std::move(ops))
                                       .async_wait(
                                           [keepGoing](std::exception_ptr ex, bool failed) {
                                               bool realError = ex && !isCancellationException(ex);
                                               return !keepGoing && (realError || failed)
                                                          ? asio::cancellation_type::terminal
                                                          : asio::cancellation_type::none;
                                           },
                                           asio::use_awaitable);

    /* The first error, in the order the goals completed. */
    for (auto i : order)
        if (auto & error = errors[i]; error && !isCancellationException(error))
            rethrowExceptionCopy(error);

    auto cs = co_await asio::this_coro::cancellation_state;
    if (cs.cancelled() != asio::cancellation_type::none)
        throw boost::system::system_error(asio::error::operation_aborted);
}

asio::awaitable<size_t> GoalScheduling::await(Goals waitees)
{
    co_await join(waitees, worker.settings.keepGoing);

    size_t nrFailed = 0;
    for (auto & w : waitees) {
        /* A waitee that was cancelled never finished. */
        if (w->getFailure())
            ++nrFailed;
    }
    co_return nrFailed;
}

asio::awaitable<void> GoalScheduling::waitForAWhile()
{
    trace("wait for a while");
    asio::steady_timer timer(co_await asio::this_coro::executor);
    timer.expires_after(std::chrono::seconds(worker.settings.pollInterval));
    co_await timer.async_wait(asio::use_awaitable);
}

void GoalScheduling::trace(std::string_view s)
{
    debug("%1%: %2%", name, s);
}

} // namespace nix
