#include "nix/util/current-process.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/executable-path.hh"
#include "nix/util/file-system-at.hh"
#include "nix/util/fmt.hh"
#include "nix/util/serialise.hh"
#include "nix/util/signals.hh"
#include "nix/util/processes.hh"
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
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>

#ifdef __APPLE__
#  include <sys/syscall.h>
#endif

#ifdef __linux__
#  include <sys/prctl.h>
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
    /* Cygwin only partially emulates process groups and trying to kill them
       gives errors. This only logs warnings during builds, but let's not even
       allow setting this value.
     */
#ifndef __CYGWIN__
    this->separatePG = separatePG;
#endif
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

void killUser(uid_t uid, gid_t gid)
{
    debug("killing all processes running under uid '%1%'", uid);

    assert(uid != 0); /* just to be safe... */
    assert(gid != 0);

    /* Using a libexec helper via spawnProgram (vfork or posix_spawn under the hood)
       for this because for the address space that the nix process usually has, plain fork() is much slower than
       spawning a tiny executable (even if it's dynamically linked with libc).
       The goal is to make building O(1) in the address space size and this function is called
       twice per derivation build.

       TODO: Make waitpid asynchronous here once this function becomes a coroutine and
       we have pidfd_open facilities and integration with the event loop.
       Also we should improve error reporting facilities for exec helpers. */

#if UTIL_EMBED_EXEC_HELPERS
    /* Embedding, useful for single-binary static installations. In this case we use fileless execution. */

#  ifndef __linux__
#    error "embedding exec helpers is only supported on Linux"
#  endif

    static const unsigned char helper[] = {
#  embed "kill-current-user"
    };

    /* Initialised once, but lazily on first use. */
    static AutoCloseFD fd = linux::makeExecutableMemfd(as_bytes(std::span(helper)), "kill-current-user");
    static const std::filesystem::path program = "/proc/self/fd/0";
    static const std::array<FdRedirection, 1> fdr = {
        /* Just need to avoid closing the fd before exec. stdin is never used. */
        FdRedirection{.from = fd.get(), .to = FdRedirection::stdInput},
    };
#else
    static const std::filesystem::path program = UTIL_LIBEXEC_DIR "/kill-current-user";
    static constexpr std::span<FdRedirection> fdr = {};
#endif

    static_assert(std::is_unsigned_v<uid_t> && std::is_unsigned_v<gid_t>);

    /* We have the child be spawned privileged to avoid ptrace potential nonsense.
       See PR_SET_DUMPABLE. The child will drop the capabilities and change uid to
       the user to be killed. */
    OsStringMap env = {
        {"UID", std::to_string(uid)},
        {"GID", std::to_string(gid)},
    };

    Pid pid = spawnProgram(
        {
            .program = program,
            .lookupPath = false,
            .environment = env,
        },
        fdr);
    int status = pid.wait();
    if (!statusOk(status))
        throw Error("cannot kill processes for uid '%1%': %2%", uid, statusToString(status));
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

void ProcessStack::Deleter::operator()(char * ptr) noexcept
{
    if (ptr)
        ::munmap(ptr, size);
}

ProcessStack::ProcessStack(std::size_t size)
    : stack([size] {
        static const std::size_t pageSize = ::sysconf(_SC_PAGESIZE);
        /* Align up. */
        std::size_t pages = (size + pageSize - 1) / pageSize;
        /* One more for a guard page at the bottom. */
        std::size_t allocatedSize = (pages + 1) * pageSize;
        int flags = MAP_PRIVATE;
#ifdef MAP_STACK
        /* On Linux, this is a no-op currently. */
        flags |= MAP_STACK;
#endif
#ifdef MAP_ANON
        flags |= MAP_ANON;
#else
        flags |= MAP_ANONYMOUS;
#endif
        void * stack_ = ::mmap(0, allocatedSize, PROT_WRITE | PROT_READ, flags, -1, 0);
        if (stack_ == MAP_FAILED)
            throw std::bad_alloc();
        auto ptr = decltype(ProcessStack::stack)(static_cast<char *>(stack_), Deleter(allocatedSize));
        /* Explicit guard page at the bottom. */
        if (::mprotect(stack_, pageSize, PROT_NONE) == -1)
            throw std::bad_alloc();
        return ptr;
    }())
{
}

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

#ifdef __linux__
    if (options.cloneFlags) {
        /* Sharing the address space with the parent is not possible, because:
           - We modify global state (e.g. replacing the logger above). Same goes
             for the file descriptor table.
           - The caller must ensure that the stack lives for as long as the process does.
             In practice it means only freeing it after waitpid().
           */
        assert(!(options.cloneFlags & CLONE_VM) && !(options.cloneFlags & CLONE_FILES));
        ProcessStack stack(/*1 MiB=*/1 * 1024 * 1024);
        pid = clone(childEntry, stack.top(), options.cloneFlags | SIGCHLD, &wrapper);
    } else
#endif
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
    /* Pipe that the child reports errors through. */
    Pipe childErrorPipe;
    childErrorPipe.create();

    Pid pid = startProcess(
        [&] {
            childErrorPipe.readSide.close();
            /* At all times this fd refers to the pipe that errors should be reported through. */
            Descriptor errorPipe = childErrorPipe.writeSide.get();

            try {
                if (options.environment)
                    replaceEnv(*options.environment);

                Descriptor maxTo = STDERR_FILENO;
                std::vector<Descriptor> keepExtraFDs;

                for (const auto & [from, to] : fdr) {
                    /* Move the pipe into an unoccupied slot if needed. We are the thread
                       group leader in this process so racy dup() is perfectly fine. */
                    if (to == errorPipe) {
                        AutoCloseFD newPipe = ::dup(errorPipe);
                        if (!newPipe)
                            throw SysError("moving the error pipe fd");
                        ::close(errorPipe);
                        errorPipe = newPipe.release();
                    }

                    /* dup2 does nothing when from == to, but we still need to clear the CLOEXEC flag. */
                    if (from == to) {
                        if (int prev = ::fcntl(from, F_GETFD);
                            prev == -1 || ::fcntl(from, F_SETFD, prev & ~FD_CLOEXEC) == -1)
                            throw SysError("clearing FD_CLOEXEC");
                    } else if (::dup2(from, to) == -1)
                        throw SysError("dupping fd %d -> %d", from, to);
                    keepExtraFDs.push_back(to);
                    maxTo = std::max(maxTo, to);
                }
                if (options.chdir && chdir((*options.chdir).c_str()) == -1)
                    throw SysError("chdir failed");
                if (options.gid && setgid(*options.gid) == -1)
                    throw SysError("setgid failed");
                /* Drop all other groups if we're setgid. */
                if (options.gid && setgroups(0, 0) == -1)
                    throw SysError("setgroups failed");
                if (options.uid && setuid(*options.uid) == -1)
                    throw SysError("setuid failed");

                Strings args_(options.args);
                /* Allow the caller to specify an alternative argv[0]. Useful for self-exec
                   trickery. */
                args_.push_front(options.argv0.value_or(options.program.native()));

                restoreProcessContext(options.restoreMounts);

                /* Move the error pipe as low as we can so close_range can do its thing
                   with least manual close() calls. */
                Descriptor relocatedErrorPipeFD = maxTo + 1;
                if (errorPipe != relocatedErrorPipeFD) {
                    if (::dup2(errorPipe, relocatedErrorPipeFD) == -1)
                        throw SysError("dupping error pipe");
                    errorPipe = relocatedErrorPipeFD;
                }

                /* Mark as CLOEXEC so that it's closed when exec completes, but don't
                   close it in the initial pass. */
                closeOnExec(errorPipe);
                keepExtraFDs.push_back(errorPipe);

                /* Unlike the Linux case, it doesn't matter much that we are closing
                   the FDs before or after restoreProcessContext(), but on Linux
                   it's crucial that it happens *after* restoreProcessContext() call
                   because that re-enters the saved mountns. */
                unix::closeExtraFDs(keepExtraFDs);

                if (options.setSid && ::setsid() == -1)
                    throw SysError("creating a new session");

                // This allows you to refer to a program with a pathname relative
                // to the PATH variable.
                if (options.lookupPath)
                    execvp(options.program.c_str(), stringsToCharPtrs(args_).data());
                else
                    execv(options.program.c_str(), stringsToCharPtrs(args_).data());

                throw SysError("executing %s", PathFmt(options.program));
            }
            /* TODO: Under error conditions, we should probably avoid allocations and failable operations and
               always write at least something to the error pipe. This will have to do for now. */
            catch (Error & e) {
                /* If this write fails, everything is FUBAR, so terminating is fine. */
                FdSink errorSink(errorPipe);
                errorSink << e;
                errorSink.flush();
                _exit(127);
            } catch (...) {
                FdSink errorSink(errorPipe);
                errorSink << Error("unexpected error in child house-keeping");
                errorSink.flush();
                _exit(127);
            }
        },
        {
            /* TODO: This isn't really implemented on non-Linux. */
            .dieWithParent = options.dieWithParent,
        });

    childErrorPipe.writeSide.close();
    StringSink childErrorSink;
    drainFD(childErrorPipe.readSide.get(), childErrorSink);

    /* We don't write anything to the pipe on success. */
    if (const auto & errorContent = childErrorSink.s; errorContent.size()) {
        int status = pid.wait();
        auto execErr = ExecError(status, "could not start program %1%", PathFmt(options.program));

        try {
            StringSource errorSource(childErrorSink.s);
            auto error = readError(errorSource);
            execErr.addTrace({}, HintFmt("spawn helper process failed: %1%", error.message()));
        } catch (const SerialisationError & e) {
            /* Ignore garbage. */
        }

        throw std::move(execErr);
    }

    /* If setSid is true, now we should be pretty sure that the child successfully called setsid(). */
    pid.setSeparatePG(options.setSid);

    return pid;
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
