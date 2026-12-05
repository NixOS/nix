#pragma once
///@file

#include "nix/util/types.hh"
#include "nix/util/fun.hh"

#include <memory>

namespace nix {

class InterruptCallback;

/**
 * Does nothing, unlike Unix counterpart, but allows avoiding C++
 */
struct ReceiveInterrupts
{
    /**
     * Explicit destructor avoids dead code warnings.
     */
    ~ReceiveInterrupts() {}
};

inline std::unique_ptr<InterruptCallback> createSignalCallback(SignalType type, fun<void()> callback)
{
    return {};
}

inline std::unique_ptr<InterruptCallback> createInterruptCallback(fun<void()> callback)
{
    return {};
}

} // namespace nix
