#pragma once

///@file

#include "nix/util/async.hh"
#include "nix/util/async/stream-descriptor.hh"
#include "nix/util/serialise.hh"
#include "nix/util/file-descriptor.hh"
#include "nix/util/logging.hh"

#include <boost/asio/spawn.hpp>

#include <cassert>
#include <exception>
#include <thread>

namespace nix {

/**
 * @brief Source that reads from an owning Descriptor asynchronously.
 *
 * When the read would block, the caller is suspended. Only the coroutine that
 * `yield` belongs to may use this object. The assertion catches use from another
 * thread, but not from another coroutine on the same thread.
 *
 * End of file throws `EndOfFile`, since returning 0 would make `Source::operator()` spin.
 *
 * Not used on Windows yet: it needs overlapped handles, which `Pipe` does not create.
 */
class AsyncFdSource : public BufferedSource
{
    AutoCloseStreamFD fd;
    asio::yield_context yield;
    std::thread::id owner = std::this_thread::get_id();
    bool _good = true;

    void anchor() override;

public:
    BackedStringView endOfFileError{"unexpected end-of-file"};

    AsyncFdSource(asio::io_context & ctx, asio::yield_context yield, AutoCloseFD fd)
        : fd(ctx)
        , yield(std::move(yield))
    {
        this->fd = fd;
    }

    size_t readUnbuffered(char * data, size_t len) override
    {
        assert(std::this_thread::get_id() == owner);
        /* Suspending now could run the rest of the thread with our exception in flight. */
        if (std::uncaught_exceptions()) {
            _good = false;
            throw Error("cannot read while an exception unwinds the stack");
        }
        boost::system::error_code ec;
        std::size_t res;
        try {
            /* The current activity is per-thread, so whatever else runs on the thread
               meanwhile must not see ours, and we need it back on resumption. */
            PushActivity noActivity(0);
            res = fd.async_read_some(asio::mutable_buffer(data, len), yield[ec]);
        } catch (boost::system::system_error & e) {
            /* After a cancellation, `throw_if_cancelled` throws here instead of setting `ec`. */
            _good = false;
            throw SystemError(e.code(), "read of %1% bytes", len);
        }
        if (ec == boost::asio::error::eof || (!ec && res == 0)) {
            _good = false;
            throw EndOfFile(std::string(*endOfFileError));
        } else if (ec) {
            _good = false;
            throw SystemError(ec, "read of %1% bytes", len);
        }
        return res;
    }

    bool good() override
    {
        return _good;
    }

    bool hasData() override
    {
        if (BufferedSource::hasData())
            return true;
#ifdef _WIN32
        /* Not probed on Windows. */
        return false;
#else
        return unix::hasPendingInput(fd.native_handle());
#endif
    }
};

/**
 * @brief Sink that writes to an owning Descriptor asynchronously.
 *
 * When the write would block, the caller is suspended. As with `AsyncFdSource`,
 * only the coroutine that `yield` belongs to may use this object.
 */
class AsyncFdSink : public BufferedSink
{
    AutoCloseStreamFD fd;
    asio::yield_context yield;
    std::thread::id owner = std::this_thread::get_id();
    bool _good = true;

    void anchor() override;

public:
    AsyncFdSink(asio::io_context & ctx, asio::yield_context yield, AutoCloseFD fd)
        : fd(ctx)
        , yield(std::move(yield))
    {
        this->fd = fd;
    }

    /* Note that unlike ~FdSink we are intentionally not flushing on
       destruction, because potentially switching contexts during stack
       unwinding is very sketchy. */

    /** Drops unflushed data instead of writing it, so it is safe in a destructor. */
    void close()
    {
        bufPos = 0;
        /* `AutoCloseStreamFD::close` can throw. */
        boost::system::error_code ec;
        if (fd.is_open())
            static_cast<detail::AutoCloseStreamFDBase &>(fd).close(ec);
    }

    void writeUnbuffered(std::string_view data) override
    {
        assert(std::this_thread::get_id() == owner);
        /* As in `AsyncFdSource`, but this happens: `~FramedSink` writes its end marker.
           Drop the data, so that the stream is not used again. */
        if (std::uncaught_exceptions()) {
            _good = false;
            return;
        }
        while (!data.empty()) {
            boost::system::error_code ec;
            std::size_t consumed;
            try {
                PushActivity noActivity(0);
                consumed = fd.async_write_some(asio::buffer(data.data(), data.size()), yield[ec]);
            } catch (boost::system::system_error & e) {
                _good = false;
                throw SystemError(e.code(), "write of %1% bytes", data.size());
            }
            if (ec) {
                _good = false;
                throw SystemError(ec, "write of %1% bytes", data.size());
            }
            data.remove_prefix(consumed);
        }
    }

    bool good() override
    {
        return _good;
    }
};

} // namespace nix
