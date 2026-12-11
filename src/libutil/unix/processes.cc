#include "nix/util/current-process.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/executable-path.hh"
#include "nix/util/fmt.hh"
#include "nix/util/signals.hh"
#include "nix/util/processes.hh"
#include "nix/util/finally.hh"
#include "nix/util/config.hh"
#include "nix/util/system-error.hh"
#include "nix/util/logging.hh"
#include "nix/util/util.hh"

#include <cerrno>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <atomic>

#include <grp.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>

#ifdef __APPLE__
#  include <sys/syscall.h>
#endif

#ifdef __linux__
#  include <sys/prctl.h>
#  include <sys/mman.h>
#  include <sys/syscall.h>
#endif

#include "util-unix-config-private.hh"

namespace nix {

Pid::Pid() {}

Pid::Pid(Pid && other) noexcept
    : pid(other.pid)
    , separatePG(other.separatePG)
    , killSignal(other.killSignal)
{
    other.release();
}

Pid::Pid(pid_t pid)
    : pid(pid)
{
}

Pid::~Pid()
{
    try {
        if (pid != unix::INVALID_PID)
            kill(/*allowInterrupts=*/false);
    } catch (...) {
        ignoreExceptionInDestructor();
    }
}

void Pid::operator=(pid_t pid)
{
    if (this->pid != unix::INVALID_PID && this->pid != pid)
        kill();
    this->pid = pid;
    killSignal = SIGKILL; // reset signal to default
}

Pid::operator pid_t() const
{
    return pid;
}

Pid::operator bool() const noexcept
{
    using namespace nix::unix;

    return pid != INVALID_PID;
}

int Pid::kill(bool allowInterrupts)
{
    assert(pid != unix::INVALID_PID);

    debug("killing process %1%", pid);

    std::atomic<bool> killed = false;

    using namespace std::chrono_literals;

    /* By value: `wait` sets `pid` to -1, and a late SIGKILL to -1 would hit every process. */
    if (killTimeout > 0ms && killSignal != SIGKILL)
        killThread = std::thread([&killed, pid = pid, separatePG = separatePG, killTimeout = killTimeout]() {
            auto elapsed = 0ms;
            while (elapsed < killTimeout) {
                std::this_thread::sleep_for(25ms);
                elapsed += 25ms;
                if (killed)
                    return;
            }
            if (!killed)
                ::kill(separatePG ? -pid : pid, SIGKILL);
        });

    /* Send the requested signal to the child.  If it has its own
       process group, send the signal to every process in the child
       process group (which hopefully includes *all* its children). */
    if (::kill(separatePG ? -pid : pid, killSignal) != 0) {
        /* On BSDs, killing a process group will return EPERM if all
           processes in the group are zombies (or something like
           that). So try to detect and ignore that situation. */
#if defined(__FreeBSD__) || defined(__APPLE__)
        if (errno != EPERM || ::kill(pid, 0) != 0)
#endif
            logError(SysError("killing process %d", pid).info());
    }

    int ret = wait(allowInterrupts);
    if (killThread.joinable()) {
        killed = true;
        killThread.join();
    }
    return ret;
}

int Pid::wait(bool allowInterrupts)
{
    using namespace nix::unix;

    assert(pid != INVALID_PID);
    while (1) {
        int status;
        int res = waitpid(pid, &status, 0);
        if (res == pid) {
            pid = INVALID_PID;
            return status;
        }
        if (errno != EINTR)
            throw SysError("cannot get exit status of PID %d", pid);
        if (allowInterrupts)
            checkInterrupt();
    }
}

void Pid::setSeparatePG(bool separatePG)
{
    this->separatePG = separatePG;
}

void Pid::setKillSignal(int signal)
{
    this->killSignal = signal;
}

void Pid::setKillTimeout(std::chrono::milliseconds duration)
{
    this->killTimeout = duration;
}

pid_t Pid::release()
{
    using namespace nix::unix;

    pid_t p = pid;
    /* We use the move assignment operator rather than setting the individual fields so we aren't duplicating the
       default values from the header, which would be hard to keep in sync. If we just used the assignment operator
       without manually resetting pid first it would kill that process, however, so we do manually reset that one field.
     */
    pid = INVALID_PID;
    *this = Pid();
    return p;
}

pid_t Pid::get()
{
    return pid;
}

void killUser(uid_t uid)
{
    debug("killing all processes running under uid '%1%'", uid);

    assert(uid != 0); /* just to be safe... */

    /* The system call kill(-1, sig) sends the signal `sig' to all
       users to which the current process can send signals.  So we
       fork a process, switch to uid, and send a mass kill. */

    Pid pid = startProcess([&] {
        if (setuid(uid) == -1)
            throw SysError("setting uid");

        while (true) {
#ifdef __APPLE__
            /* OSX's kill syscall takes a third parameter that, among
               other things, determines if kill(-1, signo) affects the
               calling process. In the OSX libc, it's set to true,
               which means "follow POSIX", which we don't want here
                 */
            if (syscall(SYS_kill, -1, SIGKILL, false) == 0)
                break;
#else
            if (kill(-1, SIGKILL) == 0)
                break;
#endif
            if (errno == ESRCH || errno == EPERM)
                break; /* no more processes */
            if (errno != EINTR)
                throw SysError("cannot kill processes for uid '%1%'", uid);
        }

        _exit(0);
    });

    int status = pid.wait();
    if (status != 0)
        throw Error("cannot kill processes for uid '%1%': %2%", uid, statusToString(status));

    /* !!! We should really do some check to make sure that there are
       no processes left running under `uid', but there is no portable
       way to do so (I think).  The most reliable way may be `ps -eo
       uid | grep -q $uid'. */
}

//////////////////////////////////////////////////////////////////////

using ChildWrapperFunction = fun<void()>;

static pid_t doFork(ChildWrapperFunction & fun)
{
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    fun();
    unreachable();
}

#ifdef __linux__
static int childEntry(void * arg)
{
    auto & fun = *reinterpret_cast<ChildWrapperFunction *>(arg);
    fun();
    return 1;
}
#endif

pid_t startProcess(fun<void()> processMain, const ProcessOptions & options)
{
    using namespace nix::unix;

    auto newLogger = makeSimpleLogger().release();
    ChildWrapperFunction wrapper = [&] {
        /* Set a simple logger, while leaking (not destroying)
           the parent logger. We don't want to run the parent
           logger's destructor since that will crash (e.g. when
           ~ProgressBar() tries to join a thread that doesn't
           exist. */
        logger = newLogger;

        unsigned int exitCode = 1;

        auto handleException = [&](const std::exception & e) {
            try {
                std::rethrow_exception(std::current_exception());
            } catch (const Error & error) {
                /* Fish out the exit code. This is used by spawnProgram to report
                   a 127 exit code for housekeeping errors to match posix_spawn. */
                exitCode = error.info().status;
                assert(exitCode); /* It really shouldn't be zero. */
                logError(error.info());
            } catch (const std::exception & e) {
                printError(ANSI_RED "error:" ANSI_NORMAL " %s", e.what());
            } catch (...) {
            }
        };

        try {
#ifdef __linux__
            /* Note that if the processMain changes credentials, this is too early
               to set parent-death signal. */
            if (options.dieWithParent && prctl(PR_SET_PDEATHSIG, SIGKILL) == -1)
                throw SysError("setting death signal");
#endif
            processMain();
        } catch (const std::exception & e) {
            auto ex = std::current_exception();
            handleException(e);
        } catch (...) {
        }

        _exit(exitCode);
    };

    pid_t pid = INVALID_PID;

    if (options.cloneFlags) {
#ifdef __linux__
        // Not supported, since then we don't know when to free the stack.
        assert(!(options.cloneFlags & CLONE_VM));

        size_t stackSize = 1 * 1024 * 1024;
        auto stack = static_cast<char *>(
            mmap(0, stackSize, PROT_WRITE | PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0));
        if (stack == MAP_FAILED)
            throw SysError("allocating stack");

        Finally freeStack([&] { munmap(stack, stackSize); });

        pid = clone(childEntry, stack + stackSize, options.cloneFlags | SIGCHLD, &wrapper);
#else
        throw Error("clone flags are only supported on Linux");
#endif
    } else
        pid = doFork(wrapper);

    if (pid == INVALID_PID)
        throw SysError("unable to fork");

    return pid;
}

/* On Linux, the vfork()-based spawnProgram in linux/processes.cc is used
   instead, except with ASan. See the comment there for why. */
#if (!defined(__linux__) || NIX_ASAN_ENABLED) && !defined(__APPLE__)

Pid spawnProgram(const SpawnOptions & options, std::span<const FdRedirection> fdr)
{
    return startProcess(
        [&] {
            try {
                if (options.environment)
                    replaceEnv(*options.environment);

                std::vector<Descriptor> keepExtraFDs;
                for (const auto & [from, to] : fdr) {
                    /* dup2 does nothing when from == to, but we still need to clear the CLOEXEC flag. */
                    if (from == to) {
                        if (int prev = ::fcntl(from, F_GETFD);
                            prev == -1 || ::fcntl(from, F_SETFD, prev & ~FD_CLOEXEC) == -1)
                            throw SysError("clearing FD_CLOEXEC");
                    } else if (::dup2(from, to) == -1)
                        throw SysError("dupping fd %d -> %d", from, to);
                    keepExtraFDs.push_back(to);
                }
                if (options.chdir && chdir((*options.chdir).c_str()) == -1)
                    throw SysError("chdir failed");
#ifdef __linux__
                if (!options.caps.empty() && prctl(PR_SET_KEEPCAPS, 1) < 0) {
                    throw SysError("setting keep-caps failed");
                }
#endif
                if (options.gid && setgid(*options.gid) == -1)
                    throw SysError("setgid failed");
                /* Drop all other groups if we're setgid. */
                if (options.gid && setgroups(0, 0) == -1)
                    throw SysError("setgroups failed");
                if (options.uid && setuid(*options.uid) == -1)
                    throw SysError("setuid failed");

#ifdef __linux__
                if (!options.caps.empty()) {
                    if (prctl(PR_SET_KEEPCAPS, 0)) {
                        throw SysError("clearing keep-caps failed");
                    }

                    // we do the capability dance like this to avoid a dependency
                    // on libcap, which has a rather large build closure and many
                    // more features that we need for now. maybe some other time.
                    static constexpr uint32_t LINUX_CAPABILITY_VERSION_3 = 0x20080522;
                    static constexpr uint32_t LINUX_CAPABILITY_U32S_3 = 2;
                    struct user_cap_header_struct
                    {
                        uint32_t version;
                        int pid;
                    } hdr = {LINUX_CAPABILITY_VERSION_3, 0};
                    struct user_cap_data_struct
                    {
                        uint32_t effective;
                        uint32_t permitted;
                        uint32_t inheritable;
                    } data[LINUX_CAPABILITY_U32S_3] = {};
                    for (auto cap : options.caps) {
                        assert(cap >= 0 && cap / 32 < LINUX_CAPABILITY_U32S_3);
                        data[cap / 32].permitted |= 1u << (cap % 32);
                        data[cap / 32].inheritable |= 1u << (cap % 32);
                    }
                    if (syscall(SYS_capset, &hdr, data)) {
                        throw SysError("couldn't set capabilities");
                    }

                    for (auto cap : options.caps) {
                        if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, cap, 0, 0) < 0) {
                            throw SysError("couldn't set ambient caps");
                        }
                    }
                }
#endif

                Strings args_(options.args);
                /* Allow the caller to specify an alternative argv[0]. Useful for self-exec
                   trickery. */
                args_.push_front(options.argv0.value_or(options.program.native()));

                restoreProcessContext(options.restoreMounts);

                /* Unlike the Linux case, it doesn't matter much that we are closing
                   the FDs before or after restoreProcessContext(), but on Linux
                   it's crucial that it happens *after* restoreProcessContext() call
                   because that re-enters the saved mountns. */
                unix::closeExtraFDs(keepExtraFDs);

                if (options.setSid && ::setsid() == -1)
                    throw SysError("creating a new session");

                if (options.lookupPath)
                    execvp(options.program.c_str(), stringsToCharPtrs(args_).data());
                // This allows you to refer to a program with a pathname relative
                // to the PATH variable.
                else
                    execv(options.program.c_str(), stringsToCharPtrs(args_).data());

                throw SysError("executing %s", PathFmt(options.program));
            } catch (Error & e) {
                e.withExitStatus(127); /* Like posix_spawn. */
                throw;
            }
        },
        {
            /* TODO: This isn't really implemented on non-Linux. */
            .dieWithParent = options.dieWithParent,
        });
}

#endif

//////////////////////////////////////////////////////////////////////

std::string statusToString(int status)
{
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (WIFEXITED(status))
            return fmt("failed with exit code %1%", WEXITSTATUS(status));
        else if (WIFSIGNALED(status)) {
            int sig = WTERMSIG(status);
#if HAVE_STRSIGNAL
            const char * description = strsignal(sig);
            return fmt("failed due to signal %1% (%2%)", sig, description);
#else
            return fmt("failed due to signal %1%", sig);
#endif
        } else
            return "died abnormally";
    } else
        return "succeeded";
}

bool statusOk(int status)
{
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int execvpe(const char * file0, const char * const argv[], const char * const envp[])
{
    auto file = ExecutablePath::load().findPath(file0);
    // `const_cast` is safe. See the note in
    // https://pubs.opengroup.org/onlinepubs/9799919799/functions/exec.html
    return execve(file.c_str(), const_cast<char * const *>(argv), const_cast<char * const *>(envp));
}

} // namespace nix
