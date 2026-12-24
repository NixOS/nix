#include "nix/util/processes.hh"
#include "nix/util/current-process.hh"
#include "nix/util/file-system.hh"
#include "nix/util/system-error.hh"
#include "nix/util/signals.hh"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#ifdef __linux__
#  include <cerrno>
#  include <sys/syscall.h>
#  include <unistd.h>
#endif

#ifndef _WIN32
#  include <sys/wait.h>
#endif

namespace nix {

/* ----------------------------------------------------------------------------
 * statusOk
 * --------------------------------------------------------------------------*/

TEST(statusOk, zeroIsOk)
{
    ASSERT_EQ(statusOk(0), true);
    ASSERT_EQ(statusOk(1), false);
}

/* ----------------------------------------------------------------------------
 * runProgram
 * --------------------------------------------------------------------------*/

TEST(runProgram, worksTrivial)
{
    auto self = getSelfExe();
    ASSERT_TRUE(self);

    for (bool isInteractive : {false, true}) {
        std::string output;
        ASSERT_NO_THROW({
            output = runProgram(
                *self,
                /*lookupPath=*/false,
                {
                    OS_STR("__util_test_spawn_trivial"),
                },
                /*isInteractive=*/isInteractive);
        });
        ASSERT_EQ(output, "hello");
    }
}

TEST(runProgram2, mergeStderrToStdout)
{
    auto self = getSelfExe();
    ASSERT_TRUE(self);

    for (bool mergeStdoutToStderr : {false, true}) {
        ::testing::internal::CaptureStdout();
        ::testing::internal::CaptureStderr();

        auto [status, output] = runProgram({
            .spawnOptions =
                {
                    .program = *self,
                    .args = {OS_STR("__util_test_spawn_write_to_stdout_and_stderr")},
                },
            .mergeStderrToStdout = mergeStdoutToStderr,
        });

        ASSERT_TRUE(statusOk(status));
        ASSERT_THAT(output, ::testing::HasSubstr("hi"));
        ASSERT_EQ(::testing::internal::GetCapturedStdout(), "");
        auto capturedErr = ::testing::internal::GetCapturedStderr();
        if (mergeStdoutToStderr)
            ASSERT_THAT(output, ::testing::HasSubstr("there"));
        else
            /* Otherwise stderr is inherited. */
            ASSERT_THAT(capturedErr, ::testing::HasSubstr("there"));
    }
}

#ifdef _WIN32
#  define NIX_EXECUTABLE_EXTENSION ".exe"
/* FIXME: runProgram reports spawn errors as WinError, while other
   platforms conflate everything into ExecError. */
#  define NIX_SPAWN_EXCEPTION windows::WinError
#else
#  define NIX_EXECUTABLE_EXTENSION ""
#  define NIX_SPAWN_EXCEPTION ExecError
#endif

TEST(runProgram, nonexistent)
{
    /* For now spawn failures get reported as ExecError. TODO: Report the proper error that's less
       confusing. */
    ASSERT_THROW(
        runProgram("/this/path/really/should/not/exist/for/real" NIX_EXECUTABLE_EXTENSION), NIX_SPAWN_EXCEPTION);
}

TEST(runProgram2, nonexistent)
{
    ASSERT_THROW(
        {
            runProgram2({{
                .program = "/this/path/really/should/not/exist/for/real" NIX_EXECUTABLE_EXTENSION,
            }});
        },
        NIX_SPAWN_EXCEPTION);
}

#ifndef _WIN32 /* Leaking file descriptors into the child isn't a concern on windows. */

TEST(runProgram2, leakedFDsAreClosed)
{
#  if defined(__linux__) && !defined(__GLIBC__)
    /* Without glibc's closefrom(), doExecChild() only closes leaked FDs via
       close_range, which is best-effort. Skip when it's unavailable, e.g. under
       the enosys test run. */
    if (::syscall(SYS_close_range, ~0u, ~0u, 0) == -1 && errno == ENOSYS)
        GTEST_SKIP() << "close_range is unavailable and there is no closefrom()";
#  endif

    auto self = getSelfExe();
    ASSERT_TRUE(self);
    int fds[2];
    ASSERT_NE(::pipe(fds), -1);

    AutoCloseFD readSide = fds[0];
    AutoCloseFD writeSide = fds[1];

    /* Test that both fds are closed in the child. Just the one isn't always
       enough if the read side is assigned to 3 (also the fd of the relocated pipe in
       the child on linux that gets dup3-ed into). */
    ASSERT_NO_THROW(runProgram2({
        {.program = *self,
         .args = {"__util_test_spawn_leaked_fds"},
         .environment = OsStringMap{{
             "NIX_CHILD_FDS_SHOULD_BE_CLOSED",
             fmt("%d,%d", readSide.get(), writeSide.get()),
         }}},
    }));
}

TEST(spawnProgram, chdirAndArgv0)
{
    auto self = getSelfExe();
    ASSERT_TRUE(self);
    auto tempDir = createTempDir();

    Pid pid = spawnProgram(
        {
            .program = *self,
            .args = {"__util_test_spawn_chdir_and_argv0", tempDir.native()},
            .argv0 = "test",
            .chdir = tempDir,
        },
        {});

    auto status = pid.wait();
    ASSERT_TRUE(statusOk(status)) << "status: " << WEXITSTATUS(status);
}

TEST(spawnProgram, nonexistent)
{
    std::exception_ptr ex;
    Pid pid;

    try {
        pid = spawnProgram(
            {
                .program = "/this/path/really/should/not/exist/for/real",
            },
            {});
    } catch (...) {
        ex = std::current_exception();
    }

    /* Due to platform differences, we either fail with ExecError or actually successfully spawn
       the process but fail later. */
    if (ex) {
        ASSERT_FALSE(pid);
        try {
            std::rethrow_exception(ex);
        } catch (const ExecError & e) {
            ASSERT_TRUE(WIFEXITED(e.status));
            ASSERT_EQ(WEXITSTATUS(e.status), 127);
        } catch (...) {
            FAIL();
        }
    } else if (pid) {
        ASSERT_FALSE(ex);
        int status = pid.wait();
        ASSERT_TRUE(WIFEXITED(status));
        ASSERT_EQ(WEXITSTATUS(status), 127);
    }
}

TEST(spawnProgram, restoresSignalMask)
{
    auto self = getSelfExe();
    ASSERT_TRUE(self);

    /* Do the modifications in the child to not affect the primary test runner process. */

    Pid child = startProcess([&]() {
        /* We usually ignore SIGPIPE, but let's unblock it here and check that the child
           also has it unblocked and does not inherit it from the process after it's modified
           by startSignalHandlerThread. */

        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGPIPE);
        sigprocmask(SIG_UNBLOCK, &set, nullptr);

        startSignalHandlerThread();

        Pid spawned = spawnProgram(
            {
                .program = *self,
                .args = {"__util_test_spawn_sigmask"},
            },
            {});

        if (!spawned)
            _exit(1);

        if (!statusOk(spawned.wait()))
            _exit(2);

        _exit(0);
    });

    ASSERT_TRUE(child);
    ASSERT_TRUE(statusOk(child.wait()));
}

TEST(RootSpawnProgram, setuidAndSetgid)
{
    auto self = getSelfExe();
    ASSERT_TRUE(self);

    Pid spawned = spawnProgram(
        {
            .program = *self,
            .args = {"__util_test_spawn_setuid_setgid"},
            /* Some dummy uid/gid. */
            .uid = uid_t(1),
            .gid = gid_t(1),
            .chdir = "/",
        },
        {});

    ASSERT_TRUE(spawned);
    ASSERT_TRUE(statusOk(spawned.wait()));
}

TEST(spawnProgram, setSid)
{
    auto self = getSelfExe();
    ASSERT_TRUE(self);

    Pid spawned = spawnProgram(
        {
            .program = *self,
            .args = {"__util_test_spawn_hang"},
            .setSid = true,
        },
        {});

    ASSERT_TRUE(spawned);
    ASSERT_TRUE(spawned.isSeparatePG());
    int status = spawned.kill();
    ASSERT_TRUE(WIFSIGNALED(status));
    ASSERT_EQ(WTERMSIG(status), SIGKILL);
}

#endif

/* TODO: Test a bunch more things. */

#undef NIX_EXECUTABLE_EXTENSION
#undef NIX_SPAWN_EXCEPTION

} // namespace nix
