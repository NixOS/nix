#include "nix/util/signals.hh"
#include "nix/util/system-error.hh"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../signals-private.hh"

namespace nix {

void triggerInterrupt()
{
    _isInterrupted.store(true, std::memory_order_relaxed);
    detail::triggerSignalCallbacks(SignalType::Int);
}

BOOL WINAPI controlEventHandler(DWORD fdwCtrlType)
{
    switch (fdwCtrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
        triggerInterrupt();
        return true;
    case CTRL_CLOSE_EVENT:
        triggerInterrupt();
        /* Not entirely correct, but returning true apparently immediately kills the process.
           So just wait and pray that other threads clean up properly. */
        ::Sleep(INFINITE);
        return true;
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
    default:
        return false;
    }
}

void startSignalHandlerThread()
{
    if (!::SetConsoleCtrlHandler(controlEventHandler, /*Add=*/true))
        throw windows::WinError("installing a control event handler");

    /* TODO: Spin up a thread to read WINDOW_BUFFER_SIZE_EVENT events. */
}

ReceiveInterrupts::ReceiveInterrupts()
    : callback(createInterruptCallback([target = ::GetCurrentThread()]() { ::CancelSynchronousIo(target); }))
{
}

} // namespace nix
