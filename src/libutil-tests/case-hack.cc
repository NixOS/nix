#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "nix/util/archive.hh"
#include "nix/util/case-hack.hh"
#include "nix/util/file-system.hh"
#include "nix/util/fs-sink.hh"
#include "nix/util/memory-source-accessor.hh"
#include "nix/util/tests/gmock-matchers.hh"

namespace nix {

namespace {

std::string withSuffix(std::string_view name, unsigned n)
{
    return std::string{name} + std::string{caseHackSuffix} + std::to_string(n);
}

std::string apply(CaseHacker & hacker, std::string_view name)
{
    return hacker.apply(FilenameView::fromStringThrowing(name)).str();
}

std::string toNar(SourceAccessor & accessor)
{
    StringSink sink;
    accessor.dumpPath(CanonPath::root, sink);
    return std::move(sink.s);
}

} // namespace

/* ----------------------------------------------------------------------------
 * Names
 * --------------------------------------------------------------------------*/

TEST(CaseHacker, numbersCollidingNames)
{
    CaseHacker hacker;
    EXPECT_EQ(apply(hacker, "FOO"), "FOO");
    EXPECT_EQ(apply(hacker, "Foo"), withSuffix("Foo", 1));
    EXPECT_EQ(apply(hacker, "bar"), "bar");
    EXPECT_EQ(apply(hacker, "foo"), withSuffix("foo", 2));
}

TEST(CaseHacker, sameNameAgain)
{
    /* Not a new entry, so creating it must still fail. */
    CaseHacker hacker;
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(apply(hacker, "Foo"), "Foo");
        EXPECT_EQ(apply(hacker, "foo"), withSuffix("foo", 1));
    }
}

TEST(CaseHacker, rejectsCollisionWithHackedName)
{
    CaseHacker hacker;
    apply(hacker, "Test");
    apply(hacker, withSuffix("Test", 1));
    EXPECT_THAT(
        [&] { apply(hacker, "test"); },
        ::testing::ThrowsMessage<Error>(testing::HasSubstrIgnoreANSIMatcher("collides with case-hacked file name")));
}

TEST(removeCaseHack, works)
{
    auto remove = [](std::string_view name) { return removeCaseHack(FilenameView::fromStringThrowing(name)).str(); };
    EXPECT_EQ(remove("foo"), "foo");
    EXPECT_EQ(remove(withSuffix("foo", 1)), "foo");
    /* Removing the suffix would leave an invalid name. */
    for (auto name : {"", ".", ".."})
        EXPECT_THROW(remove(withSuffix(name, 1)), BadFilename) << name;
}

/* ----------------------------------------------------------------------------
 * The host file system
 * --------------------------------------------------------------------------*/

class CaseHackTest : public ::testing::Test
{
protected:
    AutoDelete tempDir{createTempDir()};
    std::filesystem::path root = tempDir.path() / "out";

    void TearDown() override
    {
        /* Not just in the destructor, which would ignore any error. */
        tempDir.deletePath();
    }

    /**
     * Colliding files and directories, at more than one level.
     */
    ref<MemorySourceAccessor> makeTree()
    {
        auto accessor = make_ref<MemorySourceAccessor>();
        accessor->addDirectory(CanonPath::root);
        accessor->addFile(CanonPath("FOO"), "1");
        accessor->addDirectory(CanonPath("Foo"));
        accessor->addFile(CanonPath("Foo/x"), "2");
        accessor->addDirectory(CanonPath("foo"));
        accessor->addFile(CanonPath("foo/A"), "3");
        accessor->addDirectory(CanonPath("foo/a"));
        accessor->addFile(CanonPath("foo/a/x"), "4");
        return accessor;
    }

    void restoreTree()
    {
        auto sink = RestoreSink::forPath(root, /*startFsync=*/false, /*hooks=*/nullptr, /*useCaseHack=*/true);
        copyRecursive(*makeTree(), CanonPath::root, sink);
    }

    ref<SourceAccessor> open(bool useCaseHack)
    {
        return makeFSSourceAccessor(root, {.useCaseHack = useCaseHack});
    }
};

TEST_F(CaseHackTest, restoreSinkAppliesIt)
{
    restoreTree();
    auto raw = open(/*useCaseHack=*/false);
    EXPECT_THAT(
        raw,
        testing::HasDirectory(
            CanonPath::root, std::set<std::string>{"FOO", withSuffix("Foo", 1), withSuffix("foo", 2)}));
    EXPECT_THAT(
        raw, testing::HasDirectory(CanonPath(withSuffix("foo", 2)), std::set<std::string>{"A", withSuffix("a", 1)}));
}

TEST_F(CaseHackTest, accessorUndoesIt)
{
    restoreTree();
    auto accessor = open(/*useCaseHack=*/true);
    EXPECT_THAT(accessor, testing::HasDirectory(CanonPath::root, std::set<std::string>{"FOO", "Foo", "foo"}));
    EXPECT_EQ(toNar(*accessor), toNar(*makeTree()));

    /* Not just for NARs. */
    auto copy = make_ref<MemorySourceAccessor>();
    MemorySink sink{*copy};
    copyRecursive(*accessor, CanonPath::root, sink);
    EXPECT_EQ(toNar(*copy), toNar(*makeTree()));
}

TEST_F(CaseHackTest, accessorLooksUpRealNames)
{
    restoreTree();
    /* Each with a fresh accessor, and so nothing cached, and then all
       with the same one. */
    auto shared = open(/*useCaseHack=*/true);
    for (auto & [path, contents] : std::map<std::string, std::string>{
             {"FOO", "1"},
             {"Foo/x", "2"},
             {"foo/A", "3"},
             {"foo/a/x", "4"},
         }) {
        EXPECT_THAT(open(/*useCaseHack=*/true), testing::HasContents(CanonPath(path), contents));
        EXPECT_THAT(shared, testing::HasContents(CanonPath(path), contents));
    }

    EXPECT_FALSE(shared->pathExists(CanonPath("foo/x")));
    EXPECT_FALSE(shared->pathExists(CanonPath("missing")));
    EXPECT_FALSE(shared->pathExists(CanonPath("missing/x")));
    /* The suffix would make this too long for most file systems. */
    EXPECT_FALSE(shared->pathExists(CanonPath(std::string(250, 'x'))));

    /* Names on the host still work too. */
    EXPECT_THAT(shared, testing::HasContents(CanonPath(withSuffix("foo", 2) + "/A"), "3"));
}

TEST_F(CaseHackTest, accessorPhysicalPath)
{
    restoreTree();
    auto accessor = open(/*useCaseHack=*/true);
    auto expected = root / withSuffix("foo", 2) / withSuffix("a", 1) / "x";
    EXPECT_EQ(accessor->getPhysicalPath(CanonPath("foo/a/x")), expected);

    accessor->readDirectory(CanonPath("foo/a"), [&](SourceAccessor & subdir, const CanonPath & relPath) {
        EXPECT_EQ(subdir.getPhysicalPath(relPath / CanonPath("x")), expected);
    });

    EXPECT_EQ(accessor->getPhysicalPath(CanonPath("missing/x")), root / "missing" / "x");
}

TEST_F(CaseHackTest, accessorRejectsCollidingRealNames)
{
    createDirs(root);
    writeFile(root / "a", "");
    writeFile(root / withSuffix("a", 1), "");
    EXPECT_THAT(
        [&] { open(/*useCaseHack=*/true)->readDirectory(CanonPath::root); },
        ::testing::ThrowsMessage<Error>(testing::HasSubstrIgnoreANSIMatcher("file name collision")));
    EXPECT_NO_THROW(open(/*useCaseHack=*/false)->readDirectory(CanonPath::root));
}

} // namespace nix
