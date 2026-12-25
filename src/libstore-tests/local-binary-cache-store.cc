#include <gtest/gtest.h>

#include "nix/store/local-binary-cache-store.hh"

namespace nix {

TEST(LocalBinaryCacheStore, storeDir_absolutePath)
{
    LocalBinaryCacheStoreConfig config{std::filesystem::path("/foo/bar/baz"), {{"store", "/my/store"}}};
    EXPECT_EQ(config.storeDir, "/my/store");
}

TEST(LocalBinaryCacheStore, storeDir_relativePath_rejected)
{
    EXPECT_THROW(
        LocalBinaryCacheStoreConfig(std::filesystem::path("/foo/bar/baz"), {{"store", "my/store"}}), UsageError);
}

TEST(LocalBinaryCacheStore, constructConfig)
{
    LocalBinaryCacheStoreConfig config{std::filesystem::path("/foo/bar/baz"), {}};
    EXPECT_EQ(config.binaryCacheDir, "/foo/bar/baz");
}

TEST(LocalBinaryCacheStore, zstdLongRaisesDefaultFrameSize)
{
    LocalBinaryCacheStoreConfig config{
        std::filesystem::path("/foo/bar/baz"),
        {{"compression", "zstd"}, {"zstd-long", "27"}},
    };
    EXPECT_EQ(config.zstdLong.get(), 27u);
    EXPECT_EQ(config.zstdFrameSize.get(), uint64_t{1} << 27);
}

TEST(LocalBinaryCacheStore, zstdDefaultsUnchanged)
{
    LocalBinaryCacheStoreConfig config{
        std::filesystem::path("/foo/bar/baz"),
        {{"compression", "zstd"}},
    };
    EXPECT_EQ(config.zstdLong.get(), 0u);
    EXPECT_EQ(config.zstdFrameSize.get(), zstdDefaultFrameSize);
}

TEST(LocalBinaryCacheStore, zstdLongPreservesExplicitFrameSize)
{
    LocalBinaryCacheStoreConfig config{
        std::filesystem::path("/foo/bar/baz"),
        {{"compression", "zstd"}, {"zstd-long", "27"}, {"zstd-frame-size", "1024"}},
    };
    EXPECT_EQ(config.zstdFrameSize.get(), uint64_t{1024});
}

TEST(LocalBinaryCacheStore, zstdLongClampsWindowLog)
{
    LocalBinaryCacheStoreConfig config{
        std::filesystem::path("/foo/bar/baz"),
        {{"compression", "zstd"}, {"zstd-long", "30"}},
    };
    EXPECT_EQ(config.zstdLong.get(), zstdMaxWindowLog);
    EXPECT_EQ(config.zstdFrameSize.get(), uint64_t{1} << zstdMaxWindowLog);
}

TEST(LocalBinaryCacheStore, zstdLongInvalidWindowLogRejected)
{
    EXPECT_THROW(
        LocalBinaryCacheStoreConfig(
            std::filesystem::path("/foo/bar/baz"), {{"compression", "zstd"}, {"zstd-long", "5"}}),
        UsageError);
}

TEST(LocalBinaryCacheStore, zstdSettingsIgnoredWithoutZstdCompression)
{
    LocalBinaryCacheStoreConfig config{
        std::filesystem::path("/foo/bar/baz"),
        {{"compression", "xz"}, {"zstd-long", "27"}, {"zstd-frame-size", "1024"}},
    };
    EXPECT_EQ(config.zstdFrameSize.get(), uint64_t{1024});
}

} // namespace nix
