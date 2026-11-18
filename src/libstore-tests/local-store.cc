#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "nix/store/local-store.hh"
#include "nix/util/file-system-at.hh"
#include "nix/store/globals.hh"

#include "nix/util/archive.hh"
#include "nix/util/memory-source-accessor.hh"
#include "nix/util/tests/gmock-matchers.hh"

#ifdef _WIN32
#  include "nix/util/tests/wine.hh"
#  include "nix/util/windows-environment.hh"
#endif

namespace nix {

TEST(LocalStore, storeDir_absolutePath)
{
    std::filesystem::path storeDir =
#ifdef _WIN32
        "C:\\";
#else
        "/";
#endif
    storeDir /= "nix";
    storeDir /= "store";
    LocalStoreConfig config{"", {{"store", storeDir.string()}}};
    EXPECT_EQ(config.storeDir, storeDir.string());
}

TEST(LocalStore, storeDir_relativePath_rejected)
{
    EXPECT_THROW(LocalStoreConfig("", {{"store", (std::filesystem::path{"nix"} / "store").string()}}), UsageError);
}

TEST(LocalStore, storeDir_empty_rejected)
{
    EXPECT_THROW(LocalStoreConfig("", {{"store", ""}}), UsageError);
}

TEST(LocalStore, storeDir_dotDot_rejected)
{
    /* Not removed lexically, as `store` could be a symlink. */
    std::filesystem::path storeDir =
#ifdef _WIN32
        "C:\\";
#else
        "/";
#endif
    storeDir = storeDir / "nix" / "store" / ".." / "store";
    EXPECT_THAT(
        [&] { LocalStoreConfig("", {{"store", storeDir.string()}}); },
        ::testing::ThrowsMessage<UsageError>(testing::HasSubstrIgnoreANSIMatcher("must not contain '..' components")));
}

TEST(LocalStore, constructConfig_rootQueryParam)
{
#ifdef _WIN32
    constexpr std::string_view root = "C:\\foo\\bar";
#else
    constexpr std::string_view root = "/foo/bar";
#endif
    LocalStoreConfig config{
        "",
        {
            {
                "root",
                std::string{root},
            },
        },
    };

    EXPECT_EQ(config.rootDir.get(), std::optional<AbsolutePath>{std::string{root}});
}

TEST(LocalStore, constructConfig_rootPath)
{
#ifdef _WIN32
    constexpr std::string_view root = "C:\\foo\\bar";
#else
    constexpr std::string_view root = "/foo/bar";
#endif
    LocalStoreConfig config{std::string{root}, {}};

    EXPECT_EQ(config.rootDir.get(), std::optional<AbsolutePath>{std::string{root}});
}

TEST(LocalStore, constructConfig_to_string)
{
    LocalStoreConfig config{"", {}};
    EXPECT_EQ(config.getReference().to_string(), "local");
}

#ifndef _WIN32 /* Windows doesn't exactly have a notion of canonicalation for now. */

class LocalStoreCanonicalisationTest : public ::testing::TestWithParam<std::tuple<HashAlgorithm>>
{
protected:
    AutoDelete tempStoreDir;
    std::shared_ptr<LocalStoreConfig> config;
    std::shared_ptr<LocalStore> store; // Inexplicably, ref doesn't have a .release() method.

    void SetUp() override
    {
        tempStoreDir = canonPath(createTempDir(), /*resolveSymlinks=*/true);
        config = std::make_shared<LocalStoreConfig>(tempStoreDir.path(), StoreConfig::Params{});
        store = std::make_shared<LocalStore>(ref{config});
    }

    void TearDown() override
    {
        tempStoreDir.deletePath();
        store.reset();
    }

    void assertCanonicalPermissions(const std::filesystem::path & path)
    {
        auto st = lstat(path);

        /* TODO: Figure out how to test xattrs properly. Maybe with posix ACLs?
           But xattrs are unavailable in the nix sandbox, so that would have to
           also run in NixOS tests? */

        auto modeTypeMaskedOut = st.st_mode & ~S_IFMT;

        /* Store mtime is always 1 sec into the epoch. */
        ASSERT_EQ(st.st_mtime, 1);

        if (S_ISLNK(st.st_mode)) {
            /* Linux e.g. always has 0777 permissions on proper symlinks (although not
               magiclinks, but those cannot appear in the store). Other OS-es (macOS, BSDs)
               do actually store the mode bits of a symlink and allow them to be modified.
               On Darwin, it even affects the behavior of readlink by requiring read bit,
               but does not require it for traversal. We match Linux's 0777 there. Write
               bit is irrelevant, because the only way to modify symlink is to unlink and recreate
               it. */
            ASSERT_EQ(modeTypeMaskedOut, 0777);
        } else if (S_ISREG(st.st_mode)) {
            ASSERT_TRUE(modeTypeMaskedOut == 0555 || modeTypeMaskedOut == 0444);
        } else if (S_ISDIR(st.st_mode)) {
            ASSERT_EQ(modeTypeMaskedOut, 0555);
            for (const auto & p : openDirectoryIterator(path))
                assertCanonicalPermissions(path / p.name.mkPath());
        } else {
            FAIL() << fmt("unknown file type at %1%", PathFmt(path));
        }
    }

    HashAlgorithm getHashAlgo() const
    {
        return std::get<HashAlgorithm>(GetParam());
    }
};

TEST_P(LocalStoreCanonicalisationTest, flatFitsInMemory)
{
    using namespace std::string_view_literals;
    StringSource source{"very simple file"sv};
    auto sp = store->addToStoreFromDump(
        source,
        "flat",
        FileSerialisationMethod::Flat,
        /* For the purposes of this test, it doesn't really matter to vary the hashing method. */
        ContentAddressMethod::Raw::NixArchive,
        getHashAlgo(),
        {},
        NoRepair);
    assertCanonicalPermissions(store->toRealPath(sp));
    StringSink narDump;
    dumpString(source.s, narDump);
    StringSource narSource{narDump.s};
    auto sp2 = store->addToStoreFromDump(
        narSource,
        "nar",
        FileSerialisationMethod::NixArchive,
        /* For the purposes of this test, it doesn't really matter to vary the hashing method. */
        ContentAddressMethod::Raw::NixArchive,
        getHashAlgo(),
        {},
        NoRepair);
    assertCanonicalPermissions(store->toRealPath(sp2));
}

TEST_P(LocalStoreCanonicalisationTest, simpleNar)
{
    auto accessor = make_ref<MemorySourceAccessor>();
    accessor->addDirectory(CanonPath::root);
    accessor->addFile("/regular"_canonPath, "test");
    accessor->addFile("/executable"_canonPath, "test", /*executable=*/true);
    accessor->addDirectory("/dir"_canonPath);
    accessor->addFile("/dir/regular"_canonPath, "test 2");
    accessor->addFile("/dir/executable"_canonPath, "test 2", /*executable=*/true);
    accessor->addSymlink("/dir/symlink"_canonPath, "..");
    accessor->addSymlink("/symlink"_canonPath, "some target");
    auto source = sinkToSource([&accessor](Sink & sink) { accessor->dumpPath(CanonPath::root, sink); });
    auto sp = store->addToStoreFromDump(
        *source,
        "nar-from-dump",
        FileSerialisationMethod::NixArchive,
        /* For the purposes of this test, it doesn't really matter to vary the hashing method. */
        ContentAddressMethod::Raw::NixArchive,
        getHashAlgo(),
        {},
        NoRepair);
    assertCanonicalPermissions(store->toRealPath(sp));

    accessor->addFile("/other"_canonPath, "");
    auto sp2 = store->addToStoreSlow("nar-slow", {accessor}, ContentAddressMethod::Raw::NixArchive, getHashAlgo()).path;
    assertCanonicalPermissions(store->toRealPath(sp2));

    Finally restoreNarBufferSize{[oldSize = settings.getLocalSettings().narBufferSize.get()]() {
        settings.getLocalSettings().narBufferSize.assign(oldSize);
    }};
    // So that we always spill to the file system.
    settings.getLocalSettings().narBufferSize = 0;

    accessor->addDirectory("/dir/entirely-something-else"_canonPath);
    StringSink narDump;
    accessor->dumpPath(CanonPath::root, narDump);
    StringSource narSource{narDump.s};
    auto sp3 = store->addToStoreFromDump(
        narSource,
        "nar-from-dump-spilled",
        FileSerialisationMethod::NixArchive,
        /* For the purposes of this test, it doesn't really matter to vary the hashing method. */
        ContentAddressMethod::Raw::NixArchive,
        getHashAlgo(),
        {},
        NoRepair);
    assertCanonicalPermissions(store->toRealPath(sp3));
}

INSTANTIATE_TEST_SUITE_P(
    LocalStoreCanonicalisation,
    LocalStoreCanonicalisationTest,
    ::testing::Combine(
        ::testing::Values(
            HashAlgorithm::SHA256,
            /* Other algorithms are included because SHA256 is special-cased in some places,
               to avoid computing narHash twice. */
            HashAlgorithm::SHA1,
            HashAlgorithm::SHA512,
            HashAlgorithm::MD5)),
    [](const ::testing::TestParamInfo<LocalStoreCanonicalisationTest::ParamType> & info) {
        return std::string(printHashAlgo(std::get<HashAlgorithm>(info.param)));
    });

#endif

/* Tests that the path info cache agrees with the database. */
class LocalStorePathInfoCacheTest : public ::testing::Test
{
protected:
    AutoDelete tempStoreDir;
    std::shared_ptr<LocalStore> store;

    void SetUp() override
    {
        tempStoreDir = canonPath(createTempDir(), /*resolveSymlinks=*/true);
        store = openStore();
    }

    void TearDown() override
    {
        store.reset();
        tempStoreDir.deletePath();
    }

    /* A fresh store object has an empty cache, so it sees what the
       database actually contains. */
    std::shared_ptr<LocalStore> openStore()
    {
        auto config = std::make_shared<LocalStoreConfig>(tempStoreDir.path(), StoreConfig::Params{});
        return std::make_shared<LocalStore>(ref{config});
    }

    ValidPathInfo makeInfo(const StorePath & path)
    {
        ValidPathInfo info{path, UnkeyedValidPathInfo(*store, Hash::dummy)};
        info.narSize = 1;
        return info;
    }

    const StorePath path{"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-foo"};
};

TEST_F(LocalStorePathInfoCacheTest, rollbackLeavesNoCachedHit)
{
    auto info = makeInfo(path);
    info.references.insert(StorePath{"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb-missing"});
    EXPECT_THROW(store->registerValidPaths({{path, info}}), InvalidPath);
    EXPECT_FALSE(openStore()->isValidPath(path));
    EXPECT_FALSE(store->isValidPath(path));
}

TEST_F(LocalStorePathInfoCacheTest, registrationClearsCachedMiss)
{
    EXPECT_THROW(store->queryPathInfo(path), InvalidPath);
    /* Registered by "another process", then re-registered by us. */
    openStore()->registerValidPaths({{path, makeInfo(path)}});
    store->registerValidPaths({{path, makeInfo(path)}});
    EXPECT_TRUE(store->isValidPath(path));
}

TEST_F(LocalStorePathInfoCacheTest, cachedInfoMatchesDatabase)
{
    store->registerValidPaths({{path, makeInfo(path)}});
    EXPECT_EQ(store->queryPathInfo(path)->registrationTime, openStore()->queryPathInfo(path)->registrationTime);
}

TEST_F(LocalStorePathInfoCacheTest, signatureUpdatesAreVisible)
{
    auto sig1 = Signature::parse(
        "key1:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==");
    auto sig2 = Signature::parse(
        "key2:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==");

    auto info = makeInfo(path);
    store->registerValidPaths({{path, info}});
    EXPECT_TRUE(store->queryPathInfo(path)->sigs.empty());

    info.sigs.insert(sig1);
    store->registerValidPaths({{path, info}});
    EXPECT_EQ(store->queryPathInfo(path)->sigs, std::set<Signature>{sig1});

    store->addSignatures(path, {sig2});
    EXPECT_EQ(store->queryPathInfo(path)->sigs, (std::set<Signature>{sig1, sig2}));
}

TEST_F(LocalStorePathInfoCacheTest, addSignaturesToInvalidPath)
{
    EXPECT_THROW(store->addSignatures(path, {}), InvalidPath);
    EXPECT_FALSE(store->isValidPath(path));
}

/* Same set up: a fresh store in a temporary directory. */
using LocalStoreGcRootTest = LocalStorePathInfoCacheTest;

TEST_F(LocalStoreGcRootTest, addPermRootReplacesRoot)
{
#ifdef _WIN32
    if (windows::isWine() && !windows::wineSymlinksSupported(tempStoreDir.path()))
        GTEST_SKIP() << "Wine doesn't seem to be able to create symlinks here";
#endif
    /* Like `result` from `nix-build`, which a second build replaces. */
    auto gcRoot = tempStoreDir.path() / OS_STR("result");
    store->addPermRoot(path, gcRoot);
    store->addPermRoot(StorePath{"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb-bar"}, gcRoot);
    EXPECT_EQ(readLink(gcRoot), store->printStorePath(StorePath{"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb-bar"}));
}

TEST_F(LocalStoreGcRootTest, addPermRootKeepsOtherFiles)
{
    /* Something that is not a symlink into the store is not clobbered. */
    auto gcRoot = tempStoreDir.path() / OS_STR("result");
    writeFile(gcRoot, "not a root");
    EXPECT_THROW(store->addPermRoot(path, gcRoot), Error);
    EXPECT_EQ(readFile(gcRoot), "not a root");
}

} // namespace nix
