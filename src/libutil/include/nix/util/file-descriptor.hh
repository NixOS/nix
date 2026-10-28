#pragma once
/**
 * @file
 *
 * @brief File descriptor operations for almost arbitrary file
 * descriptors.
 *
 * More specialized file-system-specific operations are in
 * @ref file-system-at.hh.
 */

#include "nix/util/error.hh"
#include "nix/util/result.hh"
#include "nix/util/system-error.hh"

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <io.h>
#endif

#include <sys/types.h>

#include <span>
#include <cstddef>
#include <type_traits>

namespace nix {

struct Sink;
struct Source;

/**
 * Operating System capability
 */
using Descriptor =
#ifdef _WIN32
    HANDLE
#else
    int
#endif
    ;

const Descriptor INVALID_DESCRIPTOR =
#ifdef _WIN32
    INVALID_HANDLE_VALUE
#else
    -1
#endif
    ;

/**
 * Convert a native `Descriptor` to a POSIX file descriptor
 *
 * This is a no-op except on Windows.
 */
static inline Descriptor toDescriptor(int fd)
{
#ifdef _WIN32
    return reinterpret_cast<HANDLE>(_get_osfhandle(fd));
#else
    return fd;
#endif
}

/**
 * Read the contents of a resource into a string.
 */
std::string readFile(Descriptor fd);

/**
 * Platform-specific read into a buffer.
 *
 * Thin wrapper around ::read (Unix) or ReadFile (Windows).
 * Handles EINTR on Unix. Treats ERROR_BROKEN_PIPE as EOF on Windows.
 *
 * @param fd The file descriptor to read from
 * @param buffer The buffer to read into
 * @return The number of bytes actually read (0 indicates EOF)
 * @throws SystemError on failure
 */
size_t read(Descriptor fd, std::span<std::byte> buffer);

/**
 * Platform-specific write from a buffer.
 *
 * Thin wrapper around ::write (Unix) or WriteFile (Windows).
 * Handles EINTR on Unix.
 *
 * @param fd The file descriptor to write to
 * @param buffer The buffer to write from
 * @return The number of bytes actually written
 * @throws SystemError on failure
 */
size_t write(Descriptor fd, std::span<const std::byte> buffer, bool allowInterrupts);

/**
 * Get the size of a file.
 *
 * Thin wrapper around fstat (Unix) or GetFileSizeEx (Windows).
 *
 * @param fd The file descriptor
 * @return The file size
 * @throws SystemError on failure
 */
std::make_unsigned_t<off_t> getFileSize(Descriptor fd);

/**
 * Platform-specific positioned read into a buffer.
 *
 * Thin wrapper around pread (Unix) or ReadFile with OVERLAPPED (Windows).
 * Does NOT handle EINTR on Unix - caller must catch and retry if needed.
 *
 * @param fd The file descriptor to read from (must be seekable)
 * @param offset The offset to read from
 * @param buffer The buffer to read into
 * @return The number of bytes actually read (0 indicates EOF)
 * @throws SystemError on failure
 */
size_t readOffset(Descriptor fd, off_t offset, std::span<std::byte> buffer);

/**
 * Read @p nbytes starting at @p offset from a seekable file into a sink.
 *
 * @param tryCoW Used as a hint to use optimised file copying like copy_file_range.
 *
 * @throws SystemError if @p fd is not seekable or any operation fails
 * @throws Interrupted if the operation was interrupted
 * @throws EndOfFile if an EOF was reached before reading @p nbytes
 */
void copyFdRange(Descriptor fd, off_t offset, size_t nbytes, Sink & sink, bool tryCoW = false);

/**
 * Wrappers around read()/write() that read/write exactly the
 * requested number of bytes.
 */
void readFull(Descriptor fd, char * buf, size_t count);

void writeFull(Descriptor fd, std::string_view s, bool allowInterrupts = true);

/**
 * Read a line from an unbuffered file descriptor.
 * See BufferedSource::readLine for a buffered variant.
 *
 * @param fd The file descriptor to read from
 * @param eofOk If true, return an unterminated line if EOF is reached. (e.g. the empty string)
 * @param terminator The chartacter that ends the line
 *
 * @return A line of text ending in `\n`, or a string without `\n` if `eofOk` is true and EOF is reached.
 */
std::string readLine(Descriptor fd, bool eofOk = false, char terminator = '\n');

/**
 * Write a line to a file descriptor.
 */
void writeLine(Descriptor fd, std::string s);

/**
 * Perform a blocking fsync operation on a file descriptor.
 */
void syncDescriptor(Descriptor fd);

/**
 * Options for draining a file descriptor to a sink.
 */
struct DrainFdSinkOpts
{
    /**
     * If provided, read exactly this many bytes (throws EndOfFile if EOF occurs before reading all bytes).
     */
    std::optional<std::make_unsigned_t<off_t>> expectedSize = {};

#ifndef _WIN32
    /**
     * Whether to block on read.
     */
    bool block = true;
#endif
};

/**
 * Options for draining a file descriptor to a string.
 */
struct DrainFdOpts
{
    /**
     * If expected=true: read exactly this many bytes (throws EndOfFile if EOF occurs before reading all bytes).
     * If expected=false: size hint for string allocation.
     */
    std::make_unsigned_t<off_t> size = 0;

    /**
     * If true, size is exact expected size. If false, size is just a reservation hint.
     */
    bool expected = false;

#ifndef _WIN32
    /**
     * Whether to block on read.
     */
    bool block = true;
#endif
};

/**
 * Read a file descriptor until EOF occurs.
 *
 * @param fd The file descriptor to drain
 * @param opts Options for the drain operation
 */
std::string drainFD(Descriptor fd, DrainFdOpts opts = {});

/**
 * Read a file descriptor until EOF occurs, writing to a sink.
 *
 * @param fd The file descriptor to drain
 * @param sink The sink to write data to
 * @param opts Options for the drain operation
 */
void drainFD(Descriptor fd, Sink & sink, DrainFdSinkOpts opts = {});

/**
 * Get [Standard Input](https://en.wikipedia.org/wiki/Standard_streams#Standard_input_(stdin))
 */
[[gnu::always_inline]]
inline Descriptor getStandardInput()
{
#ifndef _WIN32
    return STDIN_FILENO;
#else
    return GetStdHandle(STD_INPUT_HANDLE);
#endif
}

/**
 * Get [Standard Output](https://en.wikipedia.org/wiki/Standard_streams#Standard_output_(stdout))
 */
[[gnu::always_inline]]
inline Descriptor getStandardOutput()
{
#ifndef _WIN32
    return STDOUT_FILENO;
#else
    return GetStdHandle(STD_OUTPUT_HANDLE);
#endif
}

/**
 * Get [Standard Error](https://en.wikipedia.org/wiki/Standard_streams#Standard_error_(stderr))
 */
[[gnu::always_inline]]
inline Descriptor getStandardError()
{
#ifndef _WIN32
    return STDERR_FILENO;
#else
    return GetStdHandle(STD_ERROR_HANDLE);
#endif
}

/**
 * Automatic cleanup of resources.
 */
class AutoCloseFD
{
    Descriptor fd;
public:
    AutoCloseFD() noexcept
        : fd(INVALID_DESCRIPTOR)
    {
    }

    AutoCloseFD(Descriptor fd) noexcept
        : fd(fd)
    {
    }

    AutoCloseFD(const AutoCloseFD & fd) = delete;
    AutoCloseFD(AutoCloseFD && fd) noexcept;
    ~AutoCloseFD();
    AutoCloseFD & operator=(const AutoCloseFD & fd) = delete;
    // NOLINTNEXTLINE(performance-noexcept-move-constructor) - technically can throw because of close()
    AutoCloseFD & operator=(AutoCloseFD && fd);

    Descriptor get() const noexcept
    {
        return fd;
    }

    explicit operator bool() const noexcept
    {
        return fd != INVALID_DESCRIPTOR;
    }

    Descriptor release() noexcept;
    void close();

    /**
     * Perform a blocking fsync operation.
     */
    void fsync() const
    {
        if (fd != INVALID_DESCRIPTOR)
            nix::syncDescriptor(fd);
    }

    /**
     * Asynchronously flush to disk without blocking, if available on
     * the platform. This is just a performance optimization, and
     * fsync must be run later even if this is called.
     */
    void startFsync() const;
};

/**
 * Duplicate a file descriptor.
 *
 * Returns a new file descriptor that refers to the same open file
 * description as the original.
 */
AutoCloseFD dupDescriptor(Descriptor fd);

/**
 * Open a /dev/null file descriptor as read/write.
 *
 * @throws SystemError on error.
 */
AutoCloseFD openNullFD();

class Pipe
{
public:
    AutoCloseFD readSide, writeSide;

    void create(
#ifndef _WIN32
        bool nonBlocking = false
#endif
    );

    void close();
};

/**
 * Prevent the given descriptor from being passed on to child processes.
 *
 * On Unix this sets `FD_CLOEXEC`, so the descriptor is closed on `exec`.
 * On Windows there is no `exec`; inheritance is a per-handle property, so
 * this clears `HANDLE_FLAG_INHERIT` instead. A Windows handle is not
 * inheritable unless it was created that way, so the Windows call is
 * usually redundant — it exists so that callers do not have to know
 * which platform they are on.
 */
void closeOnExec(Descriptor fd);

#ifndef _WIN32 // Not needed on Windows, where we don't fork
namespace unix {

/**
 * Whether the file descriptor has data, end of file or an error pending.
 */
bool hasPendingInput(Descriptor fd);

/**
 * Close all file descriptors except stdio fds (ie 0, 1, 2).
 * Good practice in child processes.
 */
void closeExtraFDs();

/**
 * Close all file descriptors except stdio fds (ie 0, 1, 2) and
 * @p keepExtra.
 * Good practice in child processes.
 */
void closeExtraFDs(std::span<const Descriptor> keepExtra);

/**
 * A useful primitive for asynchronous poll() loops to notify about some work
 * completing that gets polled alongside other file descriptors.
 */
struct SelfPipe
{
    Pipe pipe;

    void create();

    /**
     * Write some data to the pipe in a non-blocking manner.
     */
    void notify();

    /**
     * Drain all data from the pipe.
     */
    void drain();
};

} // namespace unix
#else
namespace windows {

/**
 * Set whether `fd` is inherited by child processes spawned with
 * `bInheritHandles`.
 *
 * This is the primitive underlying `closeOnExec` on Windows; prefer that
 * when all you want is to stop a handle leaking into children.
 */
void setHandleInheritability(Descriptor fd, bool inherit);

} // namespace windows
#endif

MakeError(EndOfFile, Error);

/**
 * Like POSIX `lseek`, on every platform.
 *
 * @param whence Whence [from where] to apply the offset. This
 * position plus the offset is where to seek in the file. Must be one of
 * `SEEK_SET`, `SEEK_CUR` or `SEEK_END`.
 *
 * @return The new offset, or on failure the native error code, which
 * `NativeSysError` can be constructed from.
 */
Result<off_t, NativeError> seek(Descriptor fd, off_t offset, int whence);

} // namespace nix
