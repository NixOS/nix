#pragma once
///@file

#include "nix/util/callback.hh"
#include "nix/util/ref.hh"
#include "nix/util/signals.hh"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/associated_cancellation_slot.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/error.hpp>
#include <boost/system/system_error.hpp>

#include <atomic>
#include <concepts>
#include <memory>
#include <type_traits>
#include <utility>

namespace nix {

namespace asio = boost::asio;

/**
 * Whether an exception means that an asynchronous operation was
 * cancelled (including by the user interrupting), as opposed to having
 * failed. Such exceptions end a coroutine without that being an error
 * of its own.
 */
inline bool isCancellationException(std::exception_ptr ex)
{
    try {
        std::rethrow_exception(ex);
    } catch (const Interrupted &) {
        return true;
    } catch (const Cancelled &) {
        return true;
    } catch (const boost::system::system_error & e) {
        return e.code() == asio::error::operation_aborted;
    } catch (...) {
        return false;
    }
}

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
                    /* The operation itself cannot be cancelled (that would take
                       e.g. a `FileTransfer` handle to cancel by): it runs on, and
                       only this completion is faked, with its result thrown away. */
                    /* Doesn't need to be kept alive for get_future() since it shares the ownership. */
                    std::promise<T> p;
                    p.set_exception(
                        getInterrupted() ? std::make_exception_ptr(Interrupted("interrupted by user"))
                                         : std::make_exception_ptr(Cancelled("operation cancelled")));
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
 * Run the blocking function `f` on `executor` (meant to be a thread pool,
 * not the executor the awaiting coroutine runs on), resuming the awaiting
 * coroutine with its result.
 *
 * Cancelling the awaiting coroutine makes `isInterrupted()` true on the
 * thread running `f`, so that its `checkInterrupt()` calls throw: the
 * interrupt mechanism is the cancellation token for blocking code, until
 * that code is asynchronous itself (see `ScopedInterruptCheck`). An `f`
 * that never checks is not cut short.
 */
template<typename Executor, typename F>
asio::awaitable<std::invoke_result_t<F>> runBlocking(Executor && executor, F f)
{
    using R = std::invoke_result_t<F>;
    co_return co_await asio::co_spawn(
        std::forward<Executor>(executor),
        [f = std::move(f)]() mutable -> asio::awaitable<R> {
            /* `co_spawn` forwards the awaiting coroutine's cancellation to
               this one, whose only suspension point is right here, so the
               handler stays installed while `f` runs. */
            auto cancelled = std::make_shared<std::atomic<bool>>(false);
            auto cs = co_await asio::this_coro::cancellation_state;
            if (cs.cancelled() != asio::cancellation_type::none)
                throw boost::system::system_error(asio::error::operation_aborted);
            if (auto slot = cs.slot(); slot.is_connected())
                slot.assign([cancelled](asio::cancellation_type) { cancelled->store(true); });
            ScopedInterruptCheck check([cancelled] { return cancelled->load(); });
            co_return f();
        },
        asio::use_awaitable);
}

template<typename Range, typename F>
asio::awaitable<void> forEachAsync(Range && range, const F & f)
{
    /* This code only runs on a strand - we don't do multithreaded executors, so
       no need for synchronisation. */
    auto pending = std::ranges::size(range);
    if (pending == 0)
        co_return;
    else if (pending == 1)
        co_return co_await f(*range.begin());

    auto executor = co_await asio::this_coro::executor;
    std::exception_ptr err;

    /* TODO: Handle cancellation on first error. Not very useful for now since we
       do all-or-nothing cancellation typically. */
    co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::exception_ptr)>(
        [&](auto handler) {
            auto h = std::make_shared<decltype(handler)>(std::move(handler));
            for (auto && elt : std::forward<Range>(range)) {
                asio::co_spawn(executor, f(elt), [executor, h, &err, &pending](std::exception_ptr ex) {
                    if (ex && !err)
                        err = ex;
                    if (--pending == 0)
                        /* Post the coroutine resumption to the executor. */
                        asio::post(executor, [h = std::move(h), &err]() mutable { std::move (*h)(err); });
                });
            }
        },
        asio::use_awaitable);
}

} // namespace nix
