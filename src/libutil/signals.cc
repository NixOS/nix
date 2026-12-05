#include "nix/util/signals.hh"

namespace nix {

void Interrupted::anchor() {}

void Cancelled::anchor() {}

std::atomic<bool> _isInterrupted = false;

thread_local std::function<bool()> interruptCheck;

void _interrupted()
{
    /* Block user interrupts while an exception is being handled.
       Throwing an exception while another exception is being handled
       kills the program! */
    if (!std::uncaught_exceptions()) {
        throw Interrupted("interrupted by the user");
    }
}

} // namespace nix
