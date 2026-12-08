#include "nix/util/async/stream-descriptor.hh"
#include "nix/util/file-descriptor.hh"
#include "nix/util/serialise.hh"

#include <boost/asio/as_tuple.hpp>
#include <boost/system/system_error.hpp>
#include <boost/asio/error.hpp>

namespace nix {

void AutoCloseStreamFD::assign(nix::AutoCloseFD & other)
{
    boost::system::error_code ec;
    Base::assign(other.get(), ec);
    if (ec)
        throw SystemError(ec, "registering stream file descriptor");
    other.release();
}

asio::awaitable<void> AutoCloseStreamFD::drainInto(Sink & s)
{
    std::array<char, 4096> buf;
    boost::system::error_code ec;
    std::size_t n = 0;
    while (true) {
        std::tie(ec, n) = co_await async_read_some(asio::buffer(buf), asio::as_tuple(asio::deferred));
        /* This is only really used for reading from pipes. */
        if (ec == asio::error::eof)
            co_return;
        /* Cancellation. */
        else if (ec == asio::error::operation_aborted)
            throw boost::system::system_error(asio::error::operation_aborted);
        if (ec)
            throw SystemError(ec, "reading from stream");
        s(std::string_view(buf.data(), n));
    }
}

void AutoCloseStreamFD::close()
{
    boost::system::error_code ec;
    Base::close(ec);
    if (ec)
        throw SystemError(ec, "de-registering stream file descriptor");
}

} // namespace nix
