#pragma once

#include "nix/util/async/util.hh"

#ifndef _WIN32
#  include <boost/asio/posix/stream_descriptor.hpp>
#else
#  include <boost/asio/windows/stream_handle.hpp>
#endif

#include <boost/asio/awaitable.hpp>

namespace nix {

class AutoCloseFD;

namespace detail {

using AutoCloseStreamFDBase =
#ifndef _WIN32
    boost::asio::posix::stream_descriptor;
#else
    boost::asio::windows::stream_handle;
#endif

} // namespace detail

struct Sink;

class AutoCloseStreamFD : public detail::AutoCloseStreamFDBase
{
    using Base = detail::AutoCloseStreamFDBase;

public:
    using Base::Base;

    /**
     * Take ownership of the AutoCloseFD.
     * If the operation fails, the @p other object is unchanged.
     */
    void assign(nix::AutoCloseFD & other);

    void close();

    AutoCloseStreamFD & operator=(nix::AutoCloseFD & other)
    {
        assign(other);
        return *this;
    }

    /**
     * @brief Asynchronously drain the stream into a Sink.
     *
     * @note Ideally writing to the Sink should not be blocking.
     *
     * @todo We don't have a good concept of stackless async Sinks at the moment.
     *       We need to figure out a way to read and sink asynchronously, which
     *       would be easiest with stackful coroutines, but it's not feasible for lightweight
     *       coroutines.
     */
    asio::awaitable<void> drainInto(Sink & s);
};

} // namespace nix
