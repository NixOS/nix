///@file

#include "nix/cmd/unix-socket-server.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/file-system.hh"
#include "nix/util/logging.hh"
#include "nix/util/signals.hh"
#include "nix/util/strings.hh"
#include "nix/util/unix-domain-socket.hh"
#include "nix/util/util.hh"
#include "nix/util/system-error.hh"

#include <ranges>

#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>

#if defined(__APPLE__) || defined(__FreeBSD__)
#  include <sys/ucred.h>
#endif

namespace nix::unix {

void AbortServeSocket::anchor() {}

PeerInfo getPeerInfo(Descriptor remote)
{
    PeerInfo peer;

#if defined(SO_PEERCRED)

#  if defined(__OpenBSD__)
    struct sockpeercred cred;
#  else
    ucred cred;
#  endif
    socklen_t credLen = sizeof(cred);
    if (getsockopt(remote, SOL_SOCKET, SO_PEERCRED, &cred, &credLen) == 0) {
        peer.pid = cred.pid;
        peer.uid = cred.uid;
        peer.gid = cred.gid;
    }

#elif defined(LOCAL_PEERCRED)

#  if !defined(SOL_LOCAL)
#    define SOL_LOCAL 0
#  endif

    xucred cred;
    socklen_t credLen = sizeof(cred);
    if (getsockopt(remote, SOL_LOCAL, LOCAL_PEERCRED, &cred, &credLen) == 0) {
        peer.uid = cred.cr_uid;
        peer.gid = cred.cr_gid;
    }

#  if defined(LOCAL_PEERPID)
    pid_t pid;
    socklen_t pidLen = sizeof(pid);
    if (getsockopt(remote, SOL_LOCAL, LOCAL_PEERPID, &pid, &pidLen) == 0)
        peer.pid = pid;
#  endif

#endif

    return peer;
}

std::optional<ActivatedSockets> takeActivatedSockets(std::string_view activationName)
{
    static constexpr int SD_LISTEN_FDS_START = 3;

    auto listenFds = getEnv("LISTEN_FDS");
    if (!listenFds)
        return std::nullopt;

    if (getEnv("LISTEN_PID") != std::to_string(getpid()))
        throw Error("unexpected systemd environment variables");

    auto fdNames = tokenizeString<std::vector<std::string>>(getEnv("LISTEN_FDNAMES").value_or(""), ":");
    auto count = string2Int<unsigned>(*listenFds);
    if (!count)
        throw Error("unexpected systemd environment variables");

    ActivatedSockets activated;
    for (unsigned i = 0; i < count; ++i) {
        // Not all implementations of LISTEN_FDS will implement names,
        // listen anyway if we do not have enough names
        if (i < fdNames.size() && !activationName.empty() && fdNames[i] != activationName)
            continue;

        AutoCloseFD fdSocket(SD_LISTEN_FDS_START + i);
        closeOnExec(fdSocket.get());
        activated.sockets.push_back(std::move(fdSocket));
    }

    if (activated.sockets.empty()) {
        if (!activationName.empty())
            throw Error(
                "no sockets with the name '%1%' to listen on; set FileDescriptorName=%2% in the socket unit",
                activationName,
                Uncolored(activationName));

        throw Error("no sockets to listen on");
    }

    return activated;
}

[[noreturn]] void serveUnixSocket(const ServeUnixSocketOptions & options, UnixSocketHandler handler)
{
    /* Owns the socket if we create it; activated ones are owned by `options`. */
    AutoCloseFD createdSocket;
    std::vector<Descriptor> listeningSockets;

    if (auto * create = std::get_if<CreateSocket>(&options.listen)) {
        createDirs(create->path.parent_path());
        createdSocket = createUnixDomainSocket(create->path.string(), create->mode);
        listeningSockets.push_back(createdSocket.get());
    } else
        for (auto & fd : std::get<ActivatedSockets>(options.listen).sockets)
            listeningSockets.push_back(fd.get());

    std::vector<struct pollfd> fds;
    for (auto fd : listeningSockets)
        fds.push_back({.fd = fd, .events = POLLIN});

    if (options.auxiliaryFd != INVALID_DESCRIPTOR)
        fds.push_back({.fd = options.auxiliaryFd, .events = POLLIN});

    //  Loop accepting connections.
    while (1) {
        try {
            checkInterrupt();

            auto count = poll(fds.data(), fds.size(), -1);
            if (count == -1) {
                if (errno == EINTR)
                    continue;
                throw SysError("polling for incoming connections");
            }

            if (options.auxiliaryFd != INVALID_DESCRIPTOR && options.onAuxiliaryFdPollin && fds.back().revents & POLLIN)
                /* Useful for reaping children. */
                options.onAuxiliaryFdPollin();

            for (auto & fd : std::views::take(fds, listeningSockets.size())) {
                if (!fd.revents)
                    continue;

                // Accept a connection.
                struct sockaddr_un remoteAddr;
                socklen_t remoteAddrLen = sizeof(remoteAddr);

                AutoCloseFD remote = accept(fd.fd, (struct sockaddr *) &remoteAddr, &remoteAddrLen);
                if (!remote) {
                    if (errno == EINTR)
                        continue;
                    throw SysError("accepting connection");
                }

                handler(std::move(remote));
            }

        } catch (AbortServeSocket &) {
            /* Explicitly aborted, bail out. */
            throw;
        } catch (Error & error) {
            auto ei = error.info();
            // FIXME: add to trace?
            ei.msg = HintFmt("while processing connection: %1%", ei.msg.str());
            logError(ei);
        }
    }
}

} // namespace nix::unix
