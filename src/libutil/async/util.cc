#include "nix/util/async/util.hh"
#include "nix/util/signals.hh"

#include <boost/system/system_error.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/experimental/channel_error.hpp>

#include <exception>

namespace nix {

bool isCancellationException(std::exception_ptr ex) noexcept
try {
    std::rethrow_exception(ex);
} catch (const boost::system::system_error & e) {
    return e.code() == asio::error::operation_aborted || e.code() == asio::channel_errc::channel_cancelled;
} catch (...) {
    return false;
}

bool isInterruptionException(std::exception_ptr ex) noexcept
try {
    std::rethrow_exception(ex);
} catch (const Interrupted &) {
    return true;
} catch (const Cancelled &) {
    return true;
} catch (const boost::system::system_error & e) {
    return e.code() == asio::error::operation_aborted || e.code() == asio::channel_errc::channel_cancelled;
} catch (...) {
    return false;
}

} // namespace nix
