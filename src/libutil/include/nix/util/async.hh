#pragma once
///@file

#include "nix/util/async/util.hh"
#include "nix/util/callback.hh"
#include "nix/util/signals.hh"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/deferred.hpp>
#include <boost/asio/associated_cancellation_slot.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/error.hpp>
#include <boost/system/system_error.hpp>
#include <boost/asio/as_tuple.hpp>

#include <boost/asio/experimental/parallel_group.hpp>

#include <atomic>
#include <concepts>
#include <memory>
#include <type_traits>
#include <utility>
#include <algorithm>
#include <ranges>

namespace nix {

namespace asio {

/* Re-export in our namespace for ease of use. When this inevitably gets changed in boost
   we can apply compat shims/version-dependent ifdefs easily in one place. */
using experimental::make_parallel_group;
using experimental::wait_for_all;
using experimental::wait_for_one;

} // namespace asio

template<typename T, std::invocable<Callback<T>> F, typename CompletionToken>
auto callbackToAwaitable(F && initiate, CompletionToken && token)
{
    return asio::async_initiate<CompletionToken, void(std::future<T>)>(
        [initiate = std::forward<F>(initiate)](auto handler) mutable {
            auto executor = asio::get_associated_executor(handler);
            auto done = std::make_shared<std::atomic<bool>>(false);
            auto h = std::make_shared<decltype(handler)>(std::move(handler));

            if (auto slot = asio::get_associated_cancellation_slot(*h); slot.is_connected()) {
                std::weak_ptr wh = h; /* To handle the cyclic ownership. */
                std::weak_ptr wdone = done;
                slot.assign([executor, wh, wdone](asio::cancellation_type /*don't care*/) {
                    auto h = wh.lock();
                    auto done = wdone.lock();
                    if (!h || !done || done->exchange(true))
                        return; /* Gracefully die. */
                    /* Doesn't need to be kept alive for get_future() since it shares the ownership. */
                    std::promise<T> p;
                    p.set_exception(
                        std::make_exception_ptr(boost::system::system_error(asio::error::operation_aborted)));
                    asio::post(executor, [h, fut = p.get_future()]() mutable { std::move (*h)(std::move(fut)); });
                });
            }

            initiate(
                Callback<T>([executor,
                             done,
                             h,
                             /* Ugly, but we need a work guard for the actual executor to ensure that the io_context
                                stays alive until the callback has finished on possibly another thread. */
                             guard = asio::make_work_guard(
                                 static_cast<asio::io_context &>(asio::query(executor, asio::execution::context)))](
                                std::future<T> fut) mutable {
                    auto releaseOwnership = [&]() {
                        /* Release our ownership. If the callback is owned by another thread, we don't want to be
                           responsible for tearing down the last reference to any of the captured objects. */
                        executor = {};
                        h.reset();
                        done.reset();
                        guard.reset();
                    };

                    if (done->exchange(true)) {
                        releaseOwnership();
                        /* Early return for cooperative cancellation. The callback has been called
                           later than we've been cancelled. In practice we'll get an error, the handler
                           has already been posted by the cancellation handler. */
                        return;
                    }

                    asio::post(executor, [h, fut = std::move(fut)]() mutable { std::move (*h)(std::move(fut)); });
                    releaseOwnership();
                }));
        },
        std::forward<CompletionToken>(token));
}

/**
 * Convert a completion handler callback into a stackless coroutine. The
 * callback can be invoked on any thread and the completion handler will be
 * marshalled to the coroutines executer.
 */
template<typename T, std::invocable<Callback<T>> F>
asio::awaitable<T> callbackToAwaitable(F && initiate)
{
    auto fut = co_await callbackToAwaitable<T>(std::forward<F>(initiate), asio::use_awaitable);
    co_return fut.get();
}

/**
 * Run the blocking function @p f on @p executor (meant to be a thread pool,
 * not the executor the awaiting coroutine runs on), resuming the awaiting
 * coroutine with its result.
 *
 * Cancelling the awaiting coroutine makes @ref nix::isInterrupted() true on the
 * thread running @p f, so that its @ref nix::checkInterrupt() calls throw: the
 * interrupt mechanism is the cancellation token for blocking code, until
 * that code is asynchronous itself (see @ref ScopedInterruptCheck).
 */
template<typename Executor, typename F>
asio::awaitable<std::invoke_result_t<F>> runBlocking(Executor && executor, F f)
{
    using R = std::invoke_result_t<F>;
    co_return co_await asio::co_spawn(
        std::forward<Executor>(executor),
        [f = std::move(f)]() mutable -> asio::awaitable<R> {
            auto cancelled = std::make_shared<std::atomic<bool>>(false);
            auto cs = co_await asio::this_coro::cancellation_state;
            if (cs.cancelled() != asio::cancellation_type::none)
                throw boost::system::system_error(asio::error::operation_aborted);
            if (auto slot = cs.slot(); slot.is_connected())
                slot.assign(
                    [cancelled](asio::cancellation_type) { cancelled->store(true, std::memory_order_relaxed); });
            /* Interrupt blocking syscalls. */
            ReceiveInterrupts receiveInterrupts;
            ScopedInterruptCheck check([cancelled] { return cancelled->load(std::memory_order_relaxed); });
            co_return f();
        },
        asio::use_awaitable);
}

template<typename Range, typename F>
asio::awaitable<void> forEachAsync(Range && range, const F & f)
{
    auto pending = std::ranges::size(range);
    if (pending == 0)
        co_return;
    else if (pending == 1)
        co_return co_await f(*range.begin());

    auto ex = co_await asio::this_coro::executor;
    auto ops = std::ranges::views::transform(
                   std::forward<Range>(range),
                   [&ex, &f](const auto & val) { return asio::co_spawn(ex, f(val), asio::deferred); })
               | std::ranges::to<std::vector>();

    auto [order, exs] =
        co_await asio::make_parallel_group(std::move(ops)).async_wait(asio::wait_for_all(), asio::use_awaitable);
    for (std::size_t i : order)
        if (std::exception_ptr err = exs[i])
            std::rethrow_exception(err);
}

} // namespace nix
