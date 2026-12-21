#include <gtest/gtest.h>

#include "nix/store/pathlocks.hh"
#include "nix/util/file-system.hh"
#include "nix/util/tests/result.hh"

#ifndef _WIN32
#  include "nix/util/processes.hh"
#  include <unistd.h>
#endif

namespace nix {

namespace {

/**
 * Lock tests use two separately opened handles to the same file, since
 * locks belong to an open file (description), so those conflict even
 * within one process, on Unix (`flock`) and Windows (`LockFileEx`)
 * alike.
 */
class LockFileTest : public ::testing::Test
{
protected:
    std::filesystem::path tmpDir;
    std::unique_ptr<AutoDelete> delTmpDir;
    std::filesystem::path lockPath;

    void SetUp() override
    {
        tmpDir = createTempDir();
        delTmpDir = std::make_unique<AutoDelete>(tmpDir, true);
        lockPath = tmpDir / "lock";
    }

    AutoCloseFD open()
    {
        auto fd = openLockFile(lockPath, true);
        EXPECT_TRUE(fd);
        return fd;
    }
};

} // namespace

TEST_F(LockFileTest, exclusiveConflictsWithExclusive)
{
    auto a = open();
    auto b = open();
    ASSERT_TRUE(lockFile(a.get(), ltWrite, false));
    ASSERT_FALSE(lockFile(b.get(), ltWrite, false));
}

TEST_F(LockFileTest, sharedLocksCoexist)
{
    auto a = open();
    auto b = open();
    ASSERT_TRUE(lockFile(a.get(), ltRead, false));
    ASSERT_TRUE(lockFile(b.get(), ltRead, false));
}

TEST_F(LockFileTest, sharedConflictsWithExclusive)
{
    auto a = open();
    auto b = open();
    ASSERT_TRUE(lockFile(a.get(), ltRead, false));
    ASSERT_FALSE(lockFile(b.get(), ltWrite, false));
}

TEST_F(LockFileTest, exclusiveConflictsWithShared)
{
    auto a = open();
    auto b = open();
    ASSERT_TRUE(lockFile(a.get(), ltWrite, false));
    ASSERT_FALSE(lockFile(b.get(), ltRead, false));
}

TEST_F(LockFileTest, unlockReleases)
{
    auto a = open();
    auto b = open();
    ASSERT_TRUE(lockFile(a.get(), ltWrite, false));
    ASSERT_FALSE(lockFile(b.get(), ltWrite, false));
    ASSERT_TRUE(lockFile(a.get(), ltNone, false));
    ASSERT_TRUE(lockFile(b.get(), ltWrite, false));
}

TEST_F(LockFileTest, closingReleases)
{
    auto b = open();
    {
        auto a = open();
        ASSERT_TRUE(lockFile(a.get(), ltWrite, false));
        ASSERT_FALSE(lockFile(b.get(), ltWrite, false));
    }
    ASSERT_TRUE(lockFile(b.get(), ltWrite, false));
}

TEST_F(LockFileTest, downgradeAllowsShared)
{
    auto a = open();
    auto b = open();
    ASSERT_TRUE(lockFile(a.get(), ltWrite, false));
    ASSERT_TRUE(lockFile(a.get(), ltRead, false));
    ASSERT_TRUE(lockFile(b.get(), ltRead, false));
    ASSERT_FALSE(lockFile(b.get(), ltWrite, false));
}

/**
 * The garbage collector locks temporary directories in the store this
 * way (see `LocalStore::createTempDirInStore()`).
 */
TEST_F(LockFileTest, directory)
{
#ifdef _WIN32
    /* TODO: Byte-range locks are for files; Wine rejects them on a
       directory handle (`ERROR_INVALID_HANDLE`), and we believe Windows
       does too. So temporary directories in the store need some other way
       of being locked on Windows. */
    GTEST_SKIP() << "can't lock directories on Windows";
#endif
    auto dir = tmpDir / "dir";
    createDir(dir);
    auto a = testing::valueOrFail(openDirectory(dir, FinalSymlink::DontFollow));
    auto b = testing::valueOrFail(openDirectory(dir, FinalSymlink::DontFollow));
    ASSERT_TRUE(lockFile(a.get(), ltWrite, false));
    ASSERT_FALSE(lockFile(b.get(), ltWrite, false));
}

#ifndef _WIN32
TEST_F(LockFileTest, unlockWhileChildHoldsDescriptor)
{
    const std::set<std::filesystem::path> paths{lockPath};
    PathLocks owner(paths);

    Pipe done;
    done.create();
    Pid child = startProcess([&]() {
        done.writeSide.close();
        drainFD(done.readSide.get());
        _exit(0);
    });

    PathLocks contender;
    EXPECT_FALSE(contender.lockPaths(paths, "", false));
    owner.unlock();
    EXPECT_TRUE(contender.lockPaths(paths, "", false));

    done.writeSide.close();
    EXPECT_TRUE(statusOk(child.wait()));
}
#endif

} // namespace nix
