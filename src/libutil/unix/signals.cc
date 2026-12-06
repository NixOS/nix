#include "nix/util/signals.hh"
#include "nix/util/system-error.hh"
#include "nix/util/terminal.hh"

#include "unix/signals-private.hh"
#include "../signals-private.hh"

#include <thread>

namespace nix {

static void signalHandlerThread(sigset_t set)
{
    using namespace nix::unix;
    while (true) {
        int signal = 0;
        sigwait(&set, &signal);

        if (signal == SIGINT || signal == SIGTERM || signal == SIGHUP)
            triggerInterrupt();

        else if (signal == SIGWINCH) {
            updateWindowSize();
            detail::triggerSignalCallbacks(SignalType::Winch);
        }

        else if (signal == SIGCONT) {
            /* The terminal may have been resized while we were
               stopped, and we won't have received SIGWINCH for it,
               since the kernel only sends it to the foreground process
               group. */
            updateWindowSize();
            detail::triggerSignalCallbacks(SignalType::Cont);
        }

#ifndef __FreeBSD__
        else if (signal == SIGTSTP) {
            detail::triggerSignalCallbacks(SignalType::Stop);
            /* Since we consumed SIGTSTP via sigwait(), its default
               action (stopping the process) no longer happens, so stop
               ourselves explicitly. SIGSTOP cannot be blocked. On
               resumption, SIGCONT is delivered via sigwait() as
               usual. */
            kill(getpid(), SIGSTOP);
        }
#endif
    }
}

void triggerInterrupt()
{
    _isInterrupted.store(true, std::memory_order_relaxed);
    detail::triggerSignalCallbacks(SignalType::Int);
}

sigset_t unix::savedSignalMask;
bool unix::savedSignalMaskIsSet = false;

void unix::saveSignalMask()
{
    if (sigprocmask(SIG_BLOCK, nullptr, &savedSignalMask))
        throw SysError("querying signal mask");

    savedSignalMaskIsSet = true;
}

void startSignalHandlerThread()
{
    updateWindowSize();

    unix::saveSignalMask();

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGHUP);
    sigaddset(&set, SIGPIPE);
    sigaddset(&set, SIGWINCH);
    sigaddset(&set, SIGCONT);
#ifndef __FreeBSD__
    /* Not on FreeBSD, where SIGTSTP doubles as NIX_SIG_MULTI_INT and is
       delivered to specific threads using pthread_kill(). */
    sigaddset(&set, SIGTSTP);
#endif
    if (pthread_sigmask(SIG_BLOCK, &set, nullptr))
        throw SysError("blocking signals");

    std::thread(signalHandlerThread, set).detach();
}

void unix::restoreSignals()
{
    // If startSignalHandlerThread wasn't called, that means we're not running
    // in a proper libmain process, but a process that presumably manages its
    // own signal handlers. Such a process should call either
    //  - initNix(), to be a proper libmain process
    //  - startSignalHandlerThread(), to resemble libmain regarding signal
    //    handling only
    //  - saveSignalMask(), for processes that define their own signal handling
    //    thread
    // TODO: Warn about this? Have a default signal mask? The latter depends on
    //       whether we should generally inherit signal masks from the caller.
    //       I don't know what the larger unix ecosystem expects from us here.
    if (!savedSignalMaskIsSet)
        return;

    if (sigprocmask(SIG_SETMASK, &savedSignalMask, nullptr))
        throw SysError("restoring signals");
}

ReceiveInterrupts::ReceiveInterrupts()
    : callback(createInterruptCallback([target = ::pthread_self()]() { ::pthread_kill(target, NIX_SIG_MULTI_INT); }))
{
}

} // namespace nix
