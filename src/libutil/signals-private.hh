#pragma once

#include "nix/util/signals.hh"

namespace nix {
namespace detail {

/**
 * @brief Invoke registered interrupt callbacks of the specified @p type.
 */
void triggerSignalCallbacks(SignalType type);

} // namespace detail
} // namespace nix
