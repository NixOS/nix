#pragma once
///@file

#include "nix/util/async.hh"

#include <boost/asio/async_result.hpp>
#include <boost/asio/associator.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/steady_timer.hpp>

#include <chrono>
#include <memory>
#include <optional>

namespace nix {

template<typename Token>
struct WithTimeout;

template<typename Handler>
struct TimeoutHandler;

/**
 * A reusable timeout for asynchronous operations, applied through
 * their completion token:
 *
 * ```
 * Timeout timeout(executor);
 * timeout.expiresAt(deadline);
 * auto [ec, n] = co_await stream.async_read_some(buf, timeout(asio::as_tuple(asio::use_awaitable)));
 * if (ec == asio::error::operation_aborted && timeout.expired())
 *     ...
 * ```
 *
 * Starting an operation with such a token starts the timer; if the
 * deadline passes first, just that operation is cancelled, and when
 * the operation completes the timer is stopped. Cancellation of the
 * wrapped token (e.g. of the awaiting coroutine) still reaches the
 * operation.
 *
 * The object must outlive the operations it is used for, and can be
 * used for only one operation at a time.
 */
class Timeout
{
public:
    using Clock = std::chrono::steady_clock;

    explicit Timeout(asio::any_io_executor ex)
        : timer(std::move(ex))
    {
    }

    Timeout(const Timeout &) = delete;
    Timeout(Timeout &&) = delete;
    Timeout & operator=(const Timeout &) = delete;
    Timeout & operator=(Timeout &&) = delete;

    ~Timeout()
    {
        disarm();
    }

    /**
     * Set the deadline for the operations started from now on. Without
     * one they are not timed.
     */
    void expiresAt(Clock::time_point at)
    {
        deadline = at;
    }

    /**
     * Whether the most recently started operation was cancelled
     * because the deadline passed.
     */
    bool expired() const
    {
        return fired;
    }

    template<typename Token>
    WithTimeout<std::decay_t<Token>> operator()(Token && token)
    {
        return {this, std::forward<Token>(token)};
    }

private:
    template<typename Handler>
    friend struct TimeoutHandler;

    asio::steady_timer timer;
    std::optional<Clock::time_point> deadline;
    bool fired = false;

    /**
     * What the operation listens to for cancellation: emitted by the
     * timer, and on behalf of `parent`.
     */
    asio::cancellation_signal signal;

    /**
     * The cancellation slot of the wrapped handler.
     */
    asio::cancellation_slot parent;

    /**
     * Identifies the operation being timed. Shared with the timer's
     * handler, which may already be queued when the operation
     * completes or this object is destroyed, and must then do nothing.
     */
    std::shared_ptr<uint64_t> generation = std::make_shared<uint64_t>(0);

    void arm(asio::cancellation_slot parent_)
    {
        fired = false;
        parent = parent_;
        if (parent.is_connected())
            parent.assign([this](asio::cancellation_type type) { signal.emit(type); });
        if (!deadline)
            return;
        timer.expires_at(*deadline);
        timer.async_wait([this, generation = generation, armed = *generation](boost::system::error_code ec) {
            if (ec || *generation != armed)
                return;
            fired = true;
            signal.emit(asio::cancellation_type::terminal);
        });
    }

    void disarm()
    {
        ++*generation;
        timer.cancel();
        if (parent.is_connected())
            parent.clear();
        parent = {};
    }
};

/**
 * The completion token made by @ref Timeout::operator().
 */
template<typename Token>
struct WithTimeout
{
    Timeout * timeout;
    Token token;
};

/**
 * The completion handler that @ref WithTimeout wraps around that of
 * its inner token.
 */
template<typename Handler>
struct TimeoutHandler
{
    Timeout * timeout;
    Handler handler;

    TimeoutHandler(Timeout * timeout, Handler handler)
        : timeout(timeout)
        , handler(std::move(handler))
    {
        timeout->arm(asio::get_associated_cancellation_slot(this->handler));
    }

    asio::cancellation_slot slot() const noexcept
    {
        return timeout->signal.slot();
    }

    template<typename... Args>
    void operator()(Args &&... args)
    {
        timeout->disarm();
        std::move(handler)(std::forward<Args>(args)...);
    }
};

} // namespace nix

namespace boost::asio {

template<typename Token, typename... Signatures>
struct async_result<nix::WithTimeout<Token>, Signatures...>
{
    template<typename Initiation, typename RawToken, typename... Args>
    static auto initiate(Initiation && init, RawToken && token, Args &&... args)
    {
        return async_initiate<Token, Signatures...>(
            [timeout = token.timeout, init = std::forward<Initiation>(init)](auto handler, auto &&... args) mutable {
                std::move(init)(
                    nix::TimeoutHandler<decltype(handler)>(timeout, std::move(handler)),
                    std::forward<decltype(args)>(args)...);
            },
            token.token,
            std::forward<Args>(args)...);
    }
};

/**
 * Everything associated with the inner handler (executor, allocator,
 * ...) is associated with the wrapping one as well...
 */
template<template<typename, typename> class Associator, typename Handler, typename DefaultCandidate>
struct associator<Associator, nix::TimeoutHandler<Handler>, DefaultCandidate> : Associator<Handler, DefaultCandidate>
{
    static auto get(const nix::TimeoutHandler<Handler> & h) noexcept
    {
        return Associator<Handler, DefaultCandidate>::get(h.handler);
    }

    static auto get(const nix::TimeoutHandler<Handler> & h, const DefaultCandidate & c) noexcept
    {
        return Associator<Handler, DefaultCandidate>::get(h.handler, c);
    }
};

/**
 * ... except for the cancellation slot, which is the timeout's.
 */
template<typename Handler, typename CancellationSlot>
struct associated_cancellation_slot<nix::TimeoutHandler<Handler>, CancellationSlot>
{
    using type = cancellation_slot;

    static type get(const nix::TimeoutHandler<Handler> & h, const CancellationSlot & = CancellationSlot()) noexcept
    {
        return h.slot();
    }
};

} // namespace boost::asio
