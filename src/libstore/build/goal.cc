#include "nix/store/build/goal.hh"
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

void Goal::anchor() {}

bool CompareGoalPtrs::operator()(const GoalPtr & a, const GoalPtr & b) const
{
    return a->keyCached() < b->keyCached();
}

void addToWeakGoals(WeakGoals & goals, GoalPtr p)
{
    if (goals.find(p) != goals.end())
        return;
    goals.insert(p);
}

void Goal::maybeSpawnLazily()
{
    /* Launch work only once, and only when actually requested. */
    if (std::exchange(spawned, true))
        return;

    asio::co_spawn(
        worker.ex,
        /* Taking the top-level coroutine as an argument, so that it lives
           in this coroutine's frame. */
        [](Co<BuildResult> top) -> Co<BuildResult> {
            /* A goal may fail by throwing a `BuildError` rather than
               returning it: that is a failure of the goal, like any
               other, not an error for its waiters to propagate. */
            try {
                co_return co_await std::move(top);
            } catch (BuildError & e) {
                co_return BuildResult{.inner = std::move(e)};
            }
        }(std::move(topCoroutine)),
        asio::bind_cancellation_slot(
            cancelSignal.slot(), [self = shared_from_this()](std::exception_ptr ex, BuildResult result) {
                self->finish(ex, std::move(result));
            }));
}

void Goal::finish(std::exception_ptr ex, BuildResult result)
{
    /* Should be finished only once. */
    assert(!error);
    assert(!buildResult);

    /* Stash the exception internally so that waiters are aware of it. */
    error = ex;

    if (!ex) {
        buildResult = std::move(result);
        trace("done");
    }

    /* Log the failure if we have one and shouldn't preserve it.
       Not for a mere lack of substituters, which indicates "couldn't
       substitute, will try building" - that's expected behavior, not an
       error. Top-level goals are not logged either: their failure is
       reported by whoever ran the worker. */
    if (const auto * failure = buildResult ? buildResult->tryGetFailure() : nullptr;
        failure && failure->status != BuildResult::Failure::NoSubstituters) {
        if (!preserveFailure && !worker.topGoals.count(shared_from_this()))
            logError(failure->info());
        else
            logErrorInfo(lvlDebug, failure->info());
    }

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

    /* Clean up the weak pointer. */
    worker.removeGoal(shared_from_this());
}

Goal::Co<void> Goal::join(GoalPtr goal)
{
    goal->maybeSpawnLazily();

    if (goal->buildResult)
        co_return;

    if (goal->error)
        rethrowExceptionCopy(goal->error);

    ++goal->numWaiters;

    /* Stop waiting for the goal. The last waiter to leave while the goal is
       still running cancels it, as nothing needs it any more. Done from
       our cancellation handler too, right when cancellation is emitted
       rather than when this coroutine next runs: the goal must count as
       cancelled before anything already posted gets to run, such as
       the semaphore handing it the build slot its failed sibling just
       released. Emitting here is safe, since cancelling an operation
       only schedules its completion; nothing resumes inline. */
    auto left = std::make_shared<bool>(false);
    auto leave = [goal, left]() {
        if (std::exchange(*left, true))
            return;
        if (--goal->numWaiters == 0 && !goal->buildResult && !goal->error) {
            /* Erase if from the scheduler entirely now, since it's no longer needed
               by anything. */
            goal->worker.removeGoal(goal);
            goal->cancelSignal.emit(asio::cancellation_type::terminal);
        }
    };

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
            goal->waiters.push_back([state](boost::system::error_code ec) {
                if (auto h = std::exchange(*state, std::nullopt))
                    (*std::move(h))(ec);
            });

            if (slot.is_connected())
                slot.assign([state, leave, ex = goal->worker.ex](asio::cancellation_type) {
                    leave();
                    if (auto h = std::exchange(*state, std::nullopt))
                        asio::post(ex, [h = std::move(*h)]() mutable {
                            std::move(h)(boost::system::error_code(asio::error::operation_aborted));
                        });
                });
        },
        asio::use_awaitable);

    if (goal->error)
        rethrowExceptionCopy(goal->error);

    assert(goal->buildResult);
}

Goal::Co<void> Goal::join(Goals goals, bool keepGoing)
{
    if (goals.empty())
        co_return;

    auto ex = co_await asio::this_coro::executor;

    std::list<asio::cancellation_signal> cancelSignal;
    size_t pending = goals.size();
    std::exception_ptr error;

    co_await asio::async_initiate<decltype(asio::use_awaitable), void()>(
        [&](auto handler) {
            auto done = std::make_shared<decltype(handler)>(std::move(handler));

            /* Cancel all waitees if we are cancelled. */
            if (auto slot = asio::get_associated_cancellation_slot(*done); slot.is_connected())
                slot.assign([&cancelSignal](asio::cancellation_type ct) {
                    for (auto & s : cancelSignal)
                        s.emit(ct);
                });

            for (auto & goal : goals) {
                auto & stop = cancelSignal.emplace_back();
                asio::co_spawn(
                    ex,
                    join(goal),
                    asio::bind_cancellation_slot(
                        stop.slot(), [goal, &cancelSignal, &pending, &error, keepGoing, done](std::exception_ptr ex) {
                            /* Do nothing if we are just cancelled. A user-level interruption
                               is terminal, whereas this is not. This is only really needed
                               for --no-keep-going when awaiting multiple goals. */
                            bool realError = ex && !isCancellationException(ex);
                            if (realError && !error)
                                error = ex;
                            /* Without --keep-going, we cancel all other goals on first error.
                               A mere lack of substituters is not that kind of failure. */
                            auto * failure = goal->buildResult ? goal->buildResult->tryGetFailure() : nullptr;
                            bool failed = failure && failure->status != BuildResult::Failure::NoSubstituters;
                            if (!keepGoing && (realError || failed))
                                for (auto & s : cancelSignal)
                                    s.emit(asio::cancellation_type::terminal);
                            /* The last completion handler will complete the whole async op. */
                            if (--pending == 0)
                                (*done)();
                        }));
            }
        },
        asio::use_awaitable);

    if (error)
        rethrowExceptionCopy(error);

    auto cs = co_await asio::this_coro::cancellation_state;
    if (cs.cancelled() != asio::cancellation_type::none)
        throw boost::system::system_error(asio::error::operation_aborted);
}

Goal::Co<size_t> Goal::await(Goals waitees)
{
    co_await join(waitees, worker.settings.keepGoing);

    size_t nrFailed = 0;
    for (auto & w : waitees) {
        /* A waitee that was cancelled never finished. */
        if (w->buildResult && w->buildResult->tryGetFailure())
            ++nrFailed;
    }
    co_return nrFailed;
}

Goal::Co<void> Goal::waitForAWhile()
{
    trace("wait for a while");
    asio::steady_timer timer(co_await asio::this_coro::executor);
    timer.expires_after(std::chrono::seconds(worker.settings.pollInterval));
    co_await timer.async_wait(asio::use_awaitable);
}

void Goal::trace(std::string_view s)
{
    debug("%1%: %2%", name, s);
}

} // namespace nix
