#include "nix/util/signals.hh"

namespace nix {

void triggerInterrupt()
{
    _isInterrupted.store(true, std::memory_order_relaxed);
}

} // namespace nix
