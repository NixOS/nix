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

#include <sys/types.h>

#ifdef _WIN32
#  include "nix/util/os-string.hh"

#  include <array>
#  include <winsock2.h>
#  include <afunix.h>
#  include <windows.h>
#else
#  include <sys/socket.h>
#  include <sys/un.h>
#  include <poll.h>
#endif

#if defined(__APPLE__) || defined(__FreeBSD__)
#  include <sys/ucred.h>
#endif

namespace nix {

void AbortServeSocket::anchor() {}

#ifdef _WIN32
/* `DOMAIN\name` of an account, as `LookupAccountSidW` gives it. */
static std::optional<std::string> accountName(PSID sid)
{
    std::array<wchar_t, 256> name, domain;
    DWORD nameLen = name.size(), domainLen = domain.size();
    SID_NAME_USE use;
    if (!LookupAccountSidW(nullptr, sid, name.data(), &nameLen, domain.data(), &domainLen, &use))
        return std::nullopt;
    auto account = os_string_to_string(OsStringView{name.data(), nameLen});
    if (domainLen == 0)
        return account;
    return os_string_to_string(OsStringView{domain.data(), domainLen}) + "\\" + account;
}
#endif

PeerInfo getPeerInfo(Descriptor remote)
{
    PeerInfo peer;

#if defined(_WIN32)

    ULONG pid;
    DWORD bytes;
    if (WSAIoctl(toSocket(remote), SIO_AF_UNIX_GETPEERPID, nullptr, 0, &pid, sizeof(pid), &bytes, nullptr, nullptr)
        != 0)
        return peer;
    peer.pid = pid;

    /* A process that exited since it connected, its pid perhaps reused,
       is the same race as `LOCAL_PEERPID`'s. */
    AutoCloseFD process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return peer;
    HANDLE tokenHandle;
    if (!OpenProcessToken(process.get(), TOKEN_QUERY, &tokenHandle))
        return peer;
    AutoCloseFD token = tokenHandle;

    auto tokenInfo = [&](TOKEN_INFORMATION_CLASS what) {
        DWORD len = 0;
        GetTokenInformation(token.get(), what, nullptr, 0, &len);
        std::vector<std::byte> buf(len);
        if (len == 0 || !GetTokenInformation(token.get(), what, buf.data(), len, &len))
            buf.clear();
        return buf;
    };

    if (auto user = tokenInfo(TokenUser); !user.empty())
        peer.user = accountName(reinterpret_cast<TOKEN_USER *>(user.data())->User.Sid);

    if (auto groupsBuf = tokenInfo(TokenGroups); !groupsBuf.empty()) {
        auto * groups = reinterpret_cast<TOKEN_GROUPS *>(groupsBuf.data());
        for (DWORD i = 0; i < groups->GroupCount; ++i)
            if (groups->Groups[i].Attributes & SE_GROUP_ENABLED)
                if (auto name = accountName(groups->Groups[i].Sid))
                    peer.groups.push_back(std::move(*name));
    }

#elif defined(SO_PEERCRED)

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

[[noreturn]] void serveUnixSocket(const ServeUnixSocketOptions & options, UnixSocketHandler handler)
{
    std::vector<AutoCloseFD> listeningSockets;

#ifndef _WIN32
    static constexpr int SD_LISTEN_FDS_START = 3;

    //  Handle socket-based activation by systemd.
    auto listenFds = getEnv("LISTEN_FDS");
    if (listenFds) {
        if (getEnv("LISTEN_PID") != std::to_string(getpid()))
            throw Error("unexpected systemd environment variables");

        auto fdNames = tokenizeString<std::vector<std::string>>(getEnv("LISTEN_FDNAMES").value_or(""), ":");
        auto count = string2Int<unsigned>(*listenFds);
        if (!count)
            throw Error("unexpected systemd environment variables");

        for (unsigned i = 0; i < count; ++i) {
            // Not all implementations of LISTEN_FDS will implement names,
            // listen anyway if we do not have enough names
            if (i < fdNames.size() && options.activationName != "" && fdNames[i] != options.activationName)
                continue;

            AutoCloseFD fdSocket(SD_LISTEN_FDS_START + i);
            closeOnExec(fdSocket.get());
            listeningSockets.push_back(std::move(fdSocket));
        }

        if (listeningSockets.empty()) {
            if (!options.activationName.empty())
                throw Error(
                    "no sockets with the name '%1%' to listen on; set FileDescriptorName=%2% in the socket unit",
                    options.activationName,
                    Uncolored(options.activationName));

            throw Error("no sockets to listen on");
        }
    }

    //  Otherwise, create and bind to a Unix domain socket.
    else {
#else
    {
#endif
        createDirs(options.socketPath.parent_path());
        listeningSockets.push_back(createUnixDomainSocket(options.socketPath.string(), options.socketMode));
#ifdef _WIN32
        /* Children get every inheritable handle: like `CLOEXEC`, keep this one. */
        if (!SetHandleInformation(listeningSockets.back().get(), HANDLE_FLAG_INHERIT, 0))
            throw windows::WinError("making the listening socket not inheritable");
#endif
    }

#ifndef _WIN32
    std::vector<struct pollfd> fds;
    for (auto & i : listeningSockets)
        fds.push_back({.fd = i.get(), .events = POLLIN});

    if (options.auxiliaryFd != INVALID_DESCRIPTOR)
        fds.push_back({.fd = options.auxiliaryFd, .events = POLLIN});
#endif

    //  Loop accepting connections.
    while (1) {
        try {
            checkInterrupt();

#ifndef _WIN32
            auto count = poll(fds.data(), fds.size(), -1);
            if (count == -1) {
                if (errno == EINTR)
                    continue;
                throw SysError("polling for incoming connections");
            }

            if (options.auxiliaryFd != INVALID_DESCRIPTOR && options.onAuxiliaryFdPollin && fds.back().revents & POLLIN)
                /* Useful for reaping children. */
                options.onAuxiliaryFdPollin();

            for (auto & pollfd : std::views::take(fds, listeningSockets.size())) {
                if (!pollfd.revents)
                    continue;
                Socket fd = toSocket(pollfd.fd);
#else
            assert(listeningSockets.size() == 1);
            {
                Socket fd = toSocket(listeningSockets[0].get());
#endif

                // Accept a connection.
                struct sockaddr_un remoteAddr;
#ifndef _WIN32
                socklen_t
#else
                int
#endif
                    remoteAddrLen = sizeof(remoteAddr);

                AutoCloseFD remote = fromSocket(accept(fd, (struct sockaddr *) &remoteAddr, &remoteAddrLen));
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

} // namespace nix
