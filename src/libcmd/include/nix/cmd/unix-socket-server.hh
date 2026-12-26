#pragma once
///@file

#include "nix/util/file-descriptor.hh"

#include <filesystem>
#include <functional>
#include <optional>
#include <string_view>
#include <variant>
#include <vector>
#include <sys/types.h>

namespace nix::unix {

/**
 * Information about the identity of the peer on a Unix domain socket connection.
 */
struct PeerInfo
{
    std::optional<pid_t> pid;
    std::optional<uid_t> uid;
    std::optional<gid_t> gid;
};

/**
 * Get the identity of the caller, if possible.
 */
PeerInfo getPeerInfo(Descriptor remote);

/**
 * Callback type for handling new connections.
 *
 * The callback receives ownership of the connection and is responsible
 * for handling it (e.g., forking a child process, spawning a thread, etc.).
 *
 * @param socket The accepted connection file descriptor.
 */
using UnixSocketHandler = fun<void(AutoCloseFD socket)>;

/**
 * Listening sockets handed to this process by systemd socket activation.
 */
struct ActivatedSockets
{
    std::vector<AutoCloseFD> sockets;
};

/**
 * Take the listening sockets handed to this process by systemd socket
 * activation (`LISTEN_FDS`, with `LISTEN_PID` naming this process), if any.
 * They are marked close-on-exec.
 *
 * Call this at most once, as the result owns the sockets.
 *
 * @param activationName Name of the socket, as included in
 * `LISTEN_FDNAMES`, ordinarily the name of the socket unit, e.g.
 * `nix-daemon.socket`. If empty, no name filtering is performed.
 *
 * @return `std::nullopt` if this process was not socket-activated.
 * Throws if it was, but none of the sockets match `activationName`.
 */
std::optional<ActivatedSockets> takeActivatedSockets(std::string_view activationName);

/**
 * A Unix domain socket for the serve loop to create and listen on.
 */
struct CreateSocket
{
    /**
     * The Unix domain socket path to create and listen on.
     */
    std::filesystem::path path;

    /**
     * Mode for the created socket file.
     */
    mode_t mode = 0666;
};

/**
 * Where the serve loop listens: a socket to create, or sockets already
 * handed over by socket activation (see `takeActivatedSockets()`).
 */
using ListenSockets = std::variant<CreateSocket, ActivatedSockets>;

/**
 * Options for the serve loop.
 */
struct ServeUnixSocketOptions
{
    ListenSockets listen;

#ifndef _WIN32
    /**
     * Additional file descriptor to poll. Useful for doing a self-pipe trick
     * https://cr.yp.to/docs/selfpipe.html.
     */
    Descriptor auxiliaryFd = INVALID_DESCRIPTOR;

    /**
     * Optional callback invoked on POLLIN event for auxiliaryFd.
     */
    std::function<void()> onAuxiliaryFdPollin = nullptr;
#endif
};

MakeError(AbortServeSocket, BaseError);

/**
 * Run a server loop that accepts connections and calls the handler for each.
 *
 * This function handles:
 * - Creating and binding a Unix domain socket, unless given activated ones
 * - Polling for incoming connections
 * - Accepting connections
 *
 * For each accepted connection, the handler is called with the connection
 * file descriptor. The handler takes ownership of the file descriptor and
 * is responsible for closing it when done.
 *
 * This function never returns normally. It runs until interrupted
 * (e.g., via SIGINT), at which point it throws `Interrupted`.
 * Can be explicitly exited by throwing AbortServeSocket.
 *
 * @param options Configuration for the server.
 * @param handler Callback invoked for each accepted connection.
 */
[[noreturn]] void serveUnixSocket(const ServeUnixSocketOptions & options, UnixSocketHandler handler);

} // namespace nix::unix
