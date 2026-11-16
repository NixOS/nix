#pragma once
///@file

#include "nix/util/error.hh"
#include "nix/util/fun.hh"

#include <atomic>
#include <functional>

#if defined(__FreeBSD__)
// SIGUSR1 is used by bdwgc
#  define NIX_SIG_MULTI_INT SIGTSTP
#elif !defined(_WIN32)
#  define NIX_SIG_MULTI_INT SIGUSR1
#endif

namespace nix {

/* User interruption and per-thread cancellation tokens. */

extern std::atomic<bool> _isInterrupted;

extern thread_local std::function<bool()> interruptCheck;

void _interrupted();

inline void setInterrupted(bool isInterrupted) noexcept
{
    _isInterrupted = isInterrupted;
}

inline bool getInterrupted() noexcept
{
    return _isInterrupted;
}

inline bool isInterrupted()
{
    return _isInterrupted || (interruptCheck && interruptCheck());
}

/**
 * Throw `Interrupted` exception if the process has been interrupted.
 *
 * Call this in long-running loops and between slow operations to terminate
 * them as needed.
 */
inline void checkInterrupt()
{
    if (isInterrupted())
        _interrupted();
}

/**
 * Set the global nix::_isInterrupted flag and invoke SignalType::Int callbacks.
 */
void triggerInterrupt();

MakeError(Interrupted, BaseError);
MakeError(Cancelled, BaseError);

/**
 * Start a thread that handles various signals.
 *
 * Also block those signals on the current thread (and thus any threads created by it).
 * Saves the signal mask before changing the mask to block those signals.
 *
 * See nix::unix::saveSignalMask().
 */
void startSignalHandlerThread();

struct InterruptCallback
{
    virtual ~InterruptCallback();
};

/**
 * Portable identifiers for the signal events that callbacks can be
 * registered for via `createSignalCallback()`.
 */
enum class SignalType {
    /**
     * SIGINT/SIGTERM/SIGHUP, or a programmatic `triggerInterrupt()`.
     */
    Int,
    /**
     * SIGTSTP, called just before the process stops itself.
     */
    Stop,
    /**
     * SIGCONT, i.e. the process was resumed after being stopped.
     */
    Cont,
    /**
     * SIGWINCH, i.e. the terminal size changed.
     */
    Winch,
};

/**
 * Register a function that gets called from the signal handler thread
 * (in a non-signal context) when the given signal type is received.
 *
 * Destroying the returned object deregisters the callback, and waits
 * until no other thread is running a signal callback. So the callback
 * can safely refer to objects that are destroyed after deregistration,
 * but callbacks must not wait for a thread that is deregistering a
 * callback (e.g. by acquiring a lock that that thread holds).
 *
 * Furthermore, a callback must not invoke `triggerInterrupt()`, to avoid deadlock.
 */
std::unique_ptr<InterruptCallback> createSignalCallback(SignalType type, fun<void()> callback);

/**
 * Register a function that gets called on SIGINT (in a non-signal
 * context). See createSignalCallback().
 */
std::unique_ptr<InterruptCallback> createInterruptCallback(fun<void()> callback);

/**
 * A RAII class that causes the current thread to receive NIX_SIG_MULTI_INT when
 * the signal handler thread receives SIGINT. That is, this allows
 * SIGINT to be multiplexed to multiple threads.
 */
class ReceiveInterrupts
{
    std::unique_ptr<InterruptCallback> callback;

public:
    ReceiveInterrupts();
};

/**
 * @brief Make @ref nix::isInterrupted check an additional per-thread cancellation callback.
 */
class ScopedInterruptCheck
{
    std::function<bool()> previous;

public:
    ScopedInterruptCheck(fun<bool()> check);
    ScopedInterruptCheck(const ScopedInterruptCheck &) = delete;
    ScopedInterruptCheck & operator=(const ScopedInterruptCheck &) = delete;
    ScopedInterruptCheck(ScopedInterruptCheck &&) = delete;
    ScopedInterruptCheck & operator=(ScopedInterruptCheck &&) = delete;
    ~ScopedInterruptCheck();
};

#ifndef _WIN32

namespace unix {

/**
 * Saves the signal mask, which is the signal mask that nix will restore
 * before creating child processes.
 */
void saveSignalMask();

/**
 * To use in a process that already called `startSignalHandlerThread()`
 * or `saveSignalMask()` first.
 */
void restoreSignals();

} // namespace unix

#endif

} // namespace nix
