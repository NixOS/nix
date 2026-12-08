#pragma once

#include <boost/asio/fwd.hpp>

namespace nix {

namespace asio {

using namespace boost::asio; // NOLINT(nix-using-namespace)

} // namespace asio

/**
 * Whether an exception represents a cancelled unit of work.
 */
bool isCancellationException(std::exception_ptr ex) noexcept;

/**
 * When an exception represents an aborted operation, cancelled task
 * or a user-level interruption.
 */
bool isInterruptionException(std::exception_ptr ex) noexcept;

} // namespace nix
