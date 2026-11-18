#include "nix/util/serialise.hh"
#include "nix/util/file-system.hh"
#include "nix/util/file-system-at.hh"
#include "nix/util/system-error.hh"
#include "nix/util/tests/gmock-matchers.hh"
#include "nix/util/tests/result.hh"

#ifdef _WIN32
#  include "nix/util/tests/wine.hh"
#  include "nix/util/windows-environment.hh"
#endif

#include <limits.h>
#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include <rapidcheck/gtest.h>

#include <map>
#include <ranges>

#ifdef _WIN32
#  define FS_SEP L"\\"
#  define FS_ROOT_NO_TRAILING_SLASH L"C:" // Need a mounted one, C drive is likely
#  define FS_ROOT FS_ROOT_NO_TRAILING_SLASH FS_SEP
#else
#  define FS_SEP "/"
#  define FS_ROOT_NO_TRAILING_SLASH FS_SEP
#  define FS_ROOT FS_ROOT_NO_TRAILING_SLASH
#endif

#ifndef PATH_MAX
#  define PATH_MAX 4096
#endif

#ifdef _WIN32
#  define GET_CWD _wgetcwd
#else
#  define GET_CWD getcwd
#endif

namespace nix {

/* ----------- tests for file-system.hh -------------------------------------*/

/* ----------------------------------------------------------------------------
 * absPath
 * --------------------------------------------------------------------------*/

TEST(absPath, doesntChangeRoot)
{
    auto p = absPath(std::filesystem::path{FS_ROOT});

    ASSERT_EQ(p, FS_ROOT_NO_TRAILING_SLASH);
}

TEST(absPath, turnsEmptyPathIntoCWD)
{
    OsChar cwd[PATH_MAX + 1];
    auto p = absPath(std::filesystem::path{""});

    ASSERT_EQ(p, GET_CWD((OsChar *) &cwd, PATH_MAX));
}

TEST(absPath, usesOptionalBasePathWhenGiven)
{
    OsChar _cwd[PATH_MAX + 1];
    OsChar * cwd = GET_CWD((OsChar *) &_cwd, PATH_MAX);

    auto cwdPath = std::filesystem::path{cwd};
    auto p = absPath("", &cwdPath);

    ASSERT_EQ(p, cwdPath);
}

TEST(absPath, isIdempotent)
{
    OsChar _cwd[PATH_MAX + 1];
    OsChar * cwd = GET_CWD((OsChar *) &_cwd, PATH_MAX);
    auto p1 = absPath(std::filesystem::path{cwd});
    auto p2 = absPath(p1);

    ASSERT_EQ(p1, p2);
}

TEST(absPath, pathIsCanonicalised)
{
    auto path = FS_ROOT OS_STR("some/path/with/trailing/dot/.");
    auto p1 = absPath(std::filesystem::path{path});
    auto p2 = absPath(p1);

    ASSERT_EQ(p1, FS_ROOT "some" FS_SEP "path" FS_SEP "with" FS_SEP "trailing" FS_SEP "dot");
    ASSERT_EQ(p1, p2);
}

/* ----------------------------------------------------------------------------
 * canonPath
 * --------------------------------------------------------------------------*/

TEST(canonPath, removesTrailingSlashes)
{
    std::filesystem::path path = FS_ROOT "this/is/a/path//";
    auto p = canonPath(path.string());

    ASSERT_EQ(p, std::filesystem::path{FS_ROOT "this" FS_SEP "is" FS_SEP "a" FS_SEP "path"}.string());
}

TEST(canonPath, removesDots)
{
    std::filesystem::path path = FS_ROOT "this/./is/a/path/./";
    auto p = canonPath(path.string());

    ASSERT_EQ(p, std::filesystem::path{FS_ROOT "this" FS_SEP "is" FS_SEP "a" FS_SEP "path"}.string());
}

TEST(canonPath, removesDots2)
{
    std::filesystem::path path = FS_ROOT "this/a/../is/a////path/foo/..";
    auto p = canonPath(path.string());

    ASSERT_EQ(p, std::filesystem::path{FS_ROOT "this" FS_SEP "is" FS_SEP "a" FS_SEP "path"}.string());
}

TEST(canonPath, resolvesSymlinks)
{
    auto tmpDir = createTempDir();
    nix::AutoDelete delTmpDir(tmpDir, /*recursive=*/true);
#ifdef _WIN32
    if (windows::isWine() && !windows::wineSymlinksSupported(tmpDir))
        GTEST_SKIP() << "Wine doesn't seem to be able to create symlinks here";
#endif

    auto target = tmpDir / OS_STR("target");
    createDir(target);
    writeFile(target / OS_STR("file"), "contents");
    createSymlink(OS_STR("target"), tmpDir / OS_STR("relative"));
    /* On Windows, a target with a drive letter. */
    createSymlink(target, tmpDir / OS_STR("absolute"));

    auto expected = canonPath(target / OS_STR("file"), /*resolveSymlinks=*/true);
    ASSERT_EQ(canonPath(tmpDir / OS_STR("relative") / OS_STR("file"), /*resolveSymlinks=*/true), expected);
    ASSERT_EQ(canonPath(tmpDir / OS_STR("absolute") / OS_STR("file"), /*resolveSymlinks=*/true), expected);
    ASSERT_EQ(readFile(expected), "contents");

    /* Without resolving, the symlink is kept. */
    ASSERT_EQ(
        canonPath(tmpDir / OS_STR("relative") / OS_STR("file")),
        canonPath(tmpDir) / OS_STR("relative") / OS_STR("file"));
}

TEST(canonPath, requiresAbsolutePath)
{
    using namespace std::string_view_literals;

    ASSERT_ANY_THROW(canonPath("."sv));
    ASSERT_ANY_THROW(canonPath(".."sv));
    ASSERT_ANY_THROW(canonPath("../"sv));
    ASSERT_ANY_THROW(canonPath(""sv));
}

/* ----------------------------------------------------------------------------
 * baseNameOf
 * --------------------------------------------------------------------------*/

TEST(baseNameOf, emptyPath)
{
    auto p1 = baseNameOf("");
    ASSERT_EQ(p1, "");
}

TEST(baseNameOf, pathOnRoot)
{
    auto p1 = baseNameOf("/dir");
    ASSERT_EQ(p1, "dir");
}

TEST(baseNameOf, relativePath)
{
    auto p1 = baseNameOf("dir/foo");
    ASSERT_EQ(p1, "foo");
}

TEST(baseNameOf, pathWithTrailingSlashRoot)
{
    auto p1 = baseNameOf("/");
    ASSERT_EQ(p1, "");
}

TEST(baseNameOf, trailingSlash)
{
    auto p1 = baseNameOf("/dir/");
    ASSERT_EQ(p1, "dir");
}

TEST(baseNameOf, trailingSlashes)
{
    auto p1 = baseNameOf("/dir//");
    ASSERT_EQ(p1, "dir");
}

TEST(baseNameOf, absoluteNothingSlashNothing)
{
    auto p1 = baseNameOf("//");
    ASSERT_EQ(p1, "");
}

/* ----------------------------------------------------------------------------
 * isInDir
 * --------------------------------------------------------------------------*/

TEST(isInDir, trivialCase)
{
    EXPECT_TRUE(isInDir(FS_ROOT "foo" FS_SEP "bar", FS_ROOT "foo"));
}

TEST(isInDir, notInDir)
{
    EXPECT_FALSE(isInDir(FS_ROOT "zes" FS_SEP "foo" FS_SEP "bar", FS_ROOT "foo"));
}

TEST(isInDir, emptyDir)
{
    EXPECT_FALSE(isInDir(FS_ROOT "zes" FS_SEP "foo" FS_SEP "bar", ""));
}

TEST(isInDir, hiddenSubdirectory)
{
    EXPECT_TRUE(isInDir(FS_ROOT "foo" FS_SEP ".ssh", FS_ROOT "foo"));
}

TEST(isInDir, ellipsisEntry)
{
    EXPECT_TRUE(isInDir(FS_ROOT "foo" FS_SEP "...", FS_ROOT "foo"));
}

TEST(isInDir, sameDir)
{
    EXPECT_FALSE(isInDir(FS_ROOT "foo", FS_ROOT "foo"));
}

TEST(isInDir, sameDirDot)
{
    EXPECT_FALSE(isInDir(FS_ROOT "foo" FS_SEP ".", FS_ROOT "foo"));
}

TEST(isInDir, dotDotPrefix)
{
    EXPECT_FALSE(isInDir(FS_ROOT "foo" FS_SEP ".." FS_SEP "bar", FS_ROOT "foo"));
}

/* ----------------------------------------------------------------------------
 * isDirOrInDir
 * --------------------------------------------------------------------------*/

TEST(isDirOrInDir, trueForSameDirectory)
{
    ASSERT_EQ(isDirOrInDir(FS_ROOT "nix", FS_ROOT "nix"), true);
    ASSERT_EQ(isDirOrInDir(FS_ROOT, FS_ROOT), true);
}

TEST(isDirOrInDir, trueForEmptyPaths)
{
    ASSERT_EQ(isDirOrInDir("", ""), true);
}

TEST(isDirOrInDir, falseForDisjunctPaths)
{
    ASSERT_EQ(isDirOrInDir(FS_ROOT "foo", FS_ROOT "bar"), false);
}

TEST(isDirOrInDir, relativePaths)
{
    ASSERT_EQ(isDirOrInDir(FS_ROOT "foo" FS_SEP "..", FS_ROOT "foo"), false);
}

TEST(isDirOrInDir, relativePathsTwice)
{
    ASSERT_EQ(isDirOrInDir(FS_ROOT "foo" FS_SEP "..", FS_ROOT "foo" FS_SEP "."), false);
}

/* ----------------------------------------------------------------------------
 * pathExists
 * --------------------------------------------------------------------------*/

TEST(pathExists, rootExists)
{
    ASSERT_TRUE(pathExists(std::filesystem::path{FS_ROOT}.string()));
}

TEST(pathExists, cwdExists)
{
    ASSERT_TRUE(pathExists("."));
}

TEST(pathExists, bogusPathDoesNotExist)
{
    ASSERT_FALSE(pathExists("/schnitzel/darmstadt/pommes"));
}

/* ----------------------------------------------------------------------------
 * chmodIfNeeded
 * --------------------------------------------------------------------------*/

TEST(chmodIfNeeded, works)
{
#ifdef _WIN32
    // Windows doesn't support Unix-style permission bits - lstat always
    // returns the same mode regardless of what chmod sets.
    GTEST_SKIP() << "chmod on Windows not expected to work";
#endif
    auto [autoClose_, tmpFile] = nix::createTempFile();
    auto deleteTmpFile = AutoDelete(tmpFile);

    auto modes = std::vector<mode_t>{0755, 0644, 0422, 0600, 0777};
    for (mode_t oldMode : modes) {
        for (mode_t newMode : modes) {
            chmod(tmpFile.c_str(), oldMode);
            bool permissionsChanged = false;
            ASSERT_NO_THROW(permissionsChanged = chmodIfNeeded(tmpFile, newMode));
            ASSERT_EQ(permissionsChanged, oldMode != newMode);
        }
    }
}

TEST(chmodIfNeeded, nonexistent)
{
    ASSERT_THROW(chmodIfNeeded("/schnitzel/darmstadt/pommes", 0755), SystemError);
}

/* ----------------------------------------------------------------------------
 * DirectoryIterator
 * --------------------------------------------------------------------------*/

class DirectoryIteratorTest : public ::testing::Test
{
protected:
    std::filesystem::path tmpDir;
    std::unique_ptr<nix::AutoDelete> delTmpDir;

    void SetUp() override
    {
        tmpDir = nix::createTempDir();
        delTmpDir = std::make_unique<nix::AutoDelete>(tmpDir, true);
    }

    void TearDown() override
    {
        delTmpDir.reset();
    }
};

TEST_F(DirectoryIteratorTest, works)
{
    nix::writeFile(tmpDir / "somefile", "");

    for (const auto & entry : openDirectoryIterator(tmpDir)) {
        ASSERT_EQ(entry.name.mkPath(), "somefile");
    }
}

TEST_F(DirectoryIteratorTest, namesAndTypes)
{
    nix::writeFile(tmpDir / "file", "");
    nix::createDir(tmpDir / "dir");

    std::map<std::filesystem::path, std::filesystem::file_type> entries;
    for (const auto & entry : openDirectoryIterator(tmpDir))
        entries.emplace(entry.name.mkPath(), entry.type);

    /* No `.` or `..`. */
    ASSERT_EQ(entries.size(), 2);
    /* `none` means the directory read didn't say, which is allowed. */
    auto typeIs = [&](const std::filesystem::path & name, std::filesystem::file_type type) {
        auto t = entries.at(name);
        return t == type || t == std::filesystem::file_type::none;
    };
    ASSERT_TRUE(typeIs("file", std::filesystem::file_type::regular));
    ASSERT_TRUE(typeIs("dir", std::filesystem::file_type::directory));
}

TEST_F(DirectoryIteratorTest, fromDescriptor)
{
    nix::writeFile(tmpDir / "somefile", "");

    auto fd = testing::valueOrFail(openDirectory(tmpDir, FinalSymlink::Follow));
    std::vector<std::filesystem::path> names;
    for (const auto & entry : DirectoryIterator(std::move(fd)))
        names.push_back(entry.name.mkPath());
    ASSERT_EQ(names, std::vector<std::filesystem::path>{"somefile"});
}

TEST_F(DirectoryIteratorTest, empty)
{
    ASSERT_TRUE(openDirectoryIterator(tmpDir) == std::default_sentinel);
}

TEST_F(DirectoryIteratorTest, nonexistent)
{
    ASSERT_THROW(openDirectoryIterator("/schnitzel/darmstadt/pommes"), SystemError);
}

TEST_F(DirectoryIteratorTest, notADirectory)
{
    nix::writeFile(tmpDir / "file", "");

    ASSERT_THAT(
        [&] { openDirectoryIterator(tmpDir / "file"); }, testing::ThrowsSystemError(std::errc::not_a_directory));
}

/* ----------------------------------------------------------------------------
 * createAnonymousTempFile
 * --------------------------------------------------------------------------*/

TEST(createAnonymousTempFile, works)
{
    auto fd = createAnonymousTempFile();
    writeFull(fd.get(), "test");
    ASSERT_TRUE(seek(fd.get(), 0, SEEK_SET));
    FdSource source{fd.get()};
    EXPECT_EQ(source.drain(), "test");
    ASSERT_TRUE(seek(fd.get(), 0, SEEK_END));
    writeFull(fd.get(), "test");
    ASSERT_TRUE(seek(fd.get(), 0, SEEK_SET));
    EXPECT_EQ(source.drain(), "testtest");
}

/* ----------------------------------------------------------------------------
 * FdSource
 * --------------------------------------------------------------------------*/

TEST(FdSource, restartWorks)
{
    auto fd = createAnonymousTempFile();
    writeFull(fd.get(), "hello world");
    ASSERT_TRUE(seek(fd.get(), 0, SEEK_SET));
    FdSource source{fd.get()};
    EXPECT_EQ(source.drain(), "hello world");
    source.restart();
    EXPECT_EQ(source.drain(), "hello world");
    EXPECT_EQ(source.drain(), "");
}

TEST(createTempDir, works)
{
    auto tmpDir = createTempDir();
    nix::AutoDelete delTmpDir(tmpDir, /*recursive=*/true);
    ASSERT_TRUE(std::filesystem::is_directory(tmpDir));
}

/* ----------------------------------------------------------------------------
 * replaceSymlink
 * --------------------------------------------------------------------------*/

TEST(replaceSymlink, replacesSymlink)
{
    auto tmpDir = createTempDir();
    nix::AutoDelete delTmpDir(tmpDir, /*recursive=*/true);
#ifdef _WIN32
    if (windows::isWine() && !windows::wineSymlinksSupported(tmpDir))
        GTEST_SKIP() << "Wine doesn't seem to be able to create symlinks here";
#endif

    auto link = tmpDir / OS_STR("link");
    replaceSymlink(OS_STR("first"), link);
    ASSERT_EQ(readLink(link), OS_STR("first"));

    /* Replacing it again, and again, leaves just the link: no temporary
       links behind. */
    replaceSymlink(OS_STR("second"), link);
    replaceSymlink(OS_STR("third"), link);
    ASSERT_EQ(readLink(link), OS_STR("third"));
    std::vector<std::filesystem::path> files;
    for (const auto & entry : openDirectoryIterator(tmpDir))
        files.push_back(tmpDir / entry.name.mkPath());
    ASSERT_EQ(files, std::vector{link});
}

/* ----------------------------------------------------------------------------
 * movePath
 * --------------------------------------------------------------------------*/

class MovePathTest : public ::testing::Test
{
protected:
    std::filesystem::path tmpDir;
    nix::AutoDelete delTmpDir;

private:
    void SetUp() override
    {
        tmpDir = createTempDir();
        delTmpDir = {tmpDir, /*recursive=*/true};
    }

    void TearDown() override
    {
        delTmpDir.deletePath();
    }
};

TEST_F(MovePathTest, works)
{
    auto regSrc = tmpDir / OS_STR("reg1");
    auto regAnother = tmpDir / OS_STR("reg2");
    writeFile(regSrc, "hello1");
    writeFile(regAnother, "hello2");
    // Overwrite existing.
    movePath(regAnother, regSrc);

    auto dirSrc = tmpDir / OS_STR("dir");
    createDir(dirSrc);
    writeFile(dirSrc / OS_STR("reg"), "hello3");
    auto dst = tmpDir / OS_STR("renamed");
    movePath(regSrc, dst);
    ASSERT_FALSE(pathExists(regSrc));
    ASSERT_EQ(readFile(dst), "hello2");

    // Non-empty directory can't replace a regular file.
    unlink(dst);
    movePath(dirSrc, dst);
    std::vector<std::filesystem::path> files;
    for (const auto & entry : openDirectoryIterator(dst))
        files.push_back(dst / entry.name.mkPath());
    ASSERT_EQ(files, std::vector{dst / OS_STR("reg")});
}

#ifndef _WIN32

TEST_F(MovePathTest, nonWritableDirectories)
{
    // Non-writable source directory.
    auto srcDir = tmpDir / "src";
    auto dstDir = tmpDir / "dst";
    createDir(srcDir, 0500);
    movePath(srcDir, dstDir);
    ASSERT_FALSE(pathExists(srcDir));
    ASSERT_EQ(lstat(dstDir).st_mode & 0777, 0500);

    ASSERT_THROW(movePath(dstDir, tmpDir / "nonexistent" / "dir"), SysError);
    // Permissions are restored on rename errors.
    ASSERT_EQ(lstat(dstDir).st_mode & 0777, 0500);
}

TEST_F(MovePathTest, symlinkReplacesSymlink)
{
    auto srcLink = tmpDir / "link";
    auto dstLink = tmpDir / "dst";
    createSymlink("dangling", srcLink);
    createSymlink("other", dstLink);

    movePath(srcLink, dstLink);
    ASSERT_EQ(readLink(dstLink), "dangling");
}

TEST_F(MovePathTest, symlinkReplacesRegular)
{
    auto srcLink = tmpDir / "link";
    auto dst = tmpDir / "dst";
    createSymlink("hello", srcLink);
    writeFile(dst, "test");

    movePath(srcLink, dst);
    ASSERT_EQ(readLink(dst), "hello");
}

#endif

} // namespace nix
