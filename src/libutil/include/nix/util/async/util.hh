#pragma once

#include <boost/asio/fwd.hpp>

namespace nix {

namespace asio = boost::asio;

/**
 * Whether an exception means that an asynchronous operation was
 * cancelled (including by the user interrupting), as opposed to having
 * failed. Such exceptions end a coroutine without that being an error
 * of its own.
 */
bool isCancellationException(std::exception_ptr ex) noexcept;

} // namespace nix
