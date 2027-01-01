#include <gtest/gtest.h>

#include "nix/store/content-address.hh"
#include "nix/store/store-dir-config.hh"
#include "nix/store/tests/libstore.hh"
#include "nix/util/tests/json-characterization.hh"

namespace nix {

/* ----------------------------------------------------------------------------
 * ContentAddressMethod::parse, ContentAddressMethod::render
 * --------------------------------------------------------------------------*/

static auto methods = ::testing::Values(
    std::pair{ContentAddressMethod::Raw::Text, "text"},
    std::pair{ContentAddressMethod::Raw::Flat, "flat"},
    std::pair{ContentAddressMethod::Raw::NixArchive, "nar"},
    std::pair{ContentAddressMethod::Raw::Git, "git"});

struct ContentAddressMethodTest : ::testing::Test,
                                  ::testing::WithParamInterface<std::pair<ContentAddressMethod, std::string_view>>
{};

TEST_P(ContentAddressMethodTest, testRoundTripPrintParse_1)
{
    auto & [cam, _] = GetParam();
    EXPECT_EQ(ContentAddressMethod::parse(cam.render()), cam);
}

TEST_P(ContentAddressMethodTest, testRoundTripPrintParse_2)
{
    auto & [cam, camS] = GetParam();
    EXPECT_EQ(ContentAddressMethod::parse(camS).render(), camS);
}

INSTANTIATE_TEST_SUITE_P(ContentAddressMethod, ContentAddressMethodTest, methods);

TEST(ContentAddressMethod, testParseContentAddressMethodOptException)
{
    EXPECT_THROW(ContentAddressMethod::parse("narwhal"), UsageError);
}

/* ----------------------------------------------------------------------------
 * JSON
 * --------------------------------------------------------------------------*/

class ContentAddressTest : public virtual CharacterizationTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "content-address";

public:
    ExperimentalFeatureSettings mockXpSettings;

    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }
};

using nlohmann::json;

struct ContentAddressJsonTest : ContentAddressTest,
                                JsonCharacterizationTest<ContentAddress>,
                                ::testing::WithParamInterface<std::pair<std::string_view, ContentAddress>>
{};

TEST_P(ContentAddressJsonTest, from_json)
{
    auto & [name, expected] = GetParam();
    readJsonTest(name, expected);
}

TEST_P(ContentAddressJsonTest, to_json)
{
    auto & [name, value] = GetParam();
    writeJsonTest(name, value);
}

INSTANTIATE_TEST_SUITE_P(
    ContentAddressJSON,
    ContentAddressJsonTest,
    ::testing::Values(
        std::pair{
            "text",
            ContentAddress{
                .method = ContentAddressMethodWithTypeAsNeeded::Text,
                .hash = hashString(HashAlgorithm::SHA256, "asdf"),
            },
        },
        std::pair{
            "nar",
            ContentAddress{
                .method = ContentAddressMethodWithTypeAsNeeded::NixArchive,
                .hash = hashString(HashAlgorithm::SHA256, "qwer"),
            },
        },
        std::pair{
            "git-directory",
            ContentAddress{
                .method =
                    file::TypedMerkleMethod{.method = file::MerkleMethod::Git, .fileType = merkle::Mode::Directory},
                .hash = hashString(HashAlgorithm::SHA1, "zxcv"),
            },
        },
        std::pair{
            "git-executable",
            ContentAddress{
                .method =
                    file::TypedMerkleMethod{.method = file::MerkleMethod::Git, .fileType = merkle::Mode::Executable},
                .hash = hashString(HashAlgorithm::SHA1, "zxcv"),
            },
        }));

TEST(ContentAddressJSON, fileTypeJustForGit)
{
    auto hash = hashString(HashAlgorithm::SHA256, "asdf");
    EXPECT_THROW((json{{"method", "git"}, {"hash", hash}}.get<ContentAddress>()), Error);
    EXPECT_THROW((json{{"method", "nar"}, {"hash", hash}, {"fileType", "directory"}}.get<ContentAddress>()), Error);
}

/* ----------------------------------------------------------------------------
 * ContentAddress::parse, ContentAddress::render, for Git
 * --------------------------------------------------------------------------*/

struct GitContentAddressTest : ::testing::Test, ::testing::WithParamInterface<std::pair<merkle::Mode, std::string_view>>
{
    EnableExperimentalFeature enableGitHashing{"git-hashing"};
};

TEST_P(GitContentAddressTest, renderAndParse)
{
    auto & [mode, tag] = GetParam();
    auto hash = hashString(HashAlgorithm::SHA1, "asdf");
    ContentAddress ca{
        .method = file::TypedMerkleMethod{.method = file::MerkleMethod::Git, .fileType = mode}, .hash = hash};
    auto rendered = "fixed:git:" + std::string{tag} + ":" + hash.to_string(HashFormat::Nix32, true);
    EXPECT_EQ(ca.render(), rendered);
    EXPECT_EQ(ContentAddress::parse(rendered), ca);
}

INSTANTIATE_TEST_SUITE_P(
    ContentAddress,
    GitContentAddressTest,
    ::testing::Values(
        std::pair{merkle::Mode::Directory, "dir"},
        std::pair{merkle::Mode::Regular, "reg"},
        std::pair{merkle::Mode::Executable, "exe"},
        std::pair{merkle::Mode::Symlink, "sym"}));

TEST(ContentAddressMethodWithTypeAsNeeded, fileTypeJustForGit)
{
    using Raw = ContentAddressMethod::Raw;
    EXPECT_THROW(ContentAddressMethodWithTypeAsNeeded::make(Raw::Git, std::nullopt), UsageError);
    for (auto method : {Raw::Text, Raw::Flat, Raw::NixArchive}) {
        EXPECT_EQ(ContentAddressMethodWithTypeAsNeeded::make(method, std::nullopt).withoutFileType(), method);
        EXPECT_THROW(ContentAddressMethodWithTypeAsNeeded::make(method, merkle::Mode::Regular), UsageError);
    }
}

TEST(ContentAddressMethodWithTypeAsNeeded, forFileKeepsTypeJustForGit)
{
    using Raw = ContentAddressMethod::Raw;
    auto fileType = [](Raw method) {
        return ContentAddressMethodWithTypeAsNeeded::forFile(method, merkle::Mode::Executable).getFileType();
    };
    EXPECT_EQ(fileType(Raw::Git), merkle::Mode::Executable);
    for (auto method : {Raw::Text, Raw::Flat, Raw::NixArchive})
        EXPECT_EQ(fileType(method), std::nullopt);
}

TEST(ContentAddress, gitWithoutFileTypeRejected)
{
    EnableExperimentalFeature enableGitHashing{"git-hashing"};
    auto hash = hashString(HashAlgorithm::SHA1, "asdf").to_string(HashFormat::Nix32, true);
    EXPECT_THROW(ContentAddress::parse("fixed:git:" + hash), UsageError);
    /* The file type is only for Git. */
    EXPECT_THROW(ContentAddress::parse("fixed:r:dir:" + hash), UsageError);
}

TEST(ContentAddress, gitStorePathDependsOnFileType)
{
    EnableExperimentalFeature enableGitHashing{"git-hashing"};
    std::string storeDir = "/nix/store";
    StoreDirConfig store{storeDir};
    auto hash = hashString(HashAlgorithm::SHA1, "asdf");

    auto path = [&](file::IngestionMethodWithTypeAsNeeded method) {
        return store.makeFixedOutputPath(
            "foo",
            FixedOutputInfo{
                .method = std::move(method),
                .hash = hash,
                .references = {},
            });
    };

    std::set<StorePath> paths;
    for (auto mode : {
             merkle::Mode::Directory,
             merkle::Mode::Regular,
             merkle::Mode::Executable,
             merkle::Mode::Symlink,
         })
        paths.insert(path(file::TypedMerkleMethod{.method = file::MerkleMethod::Git, .fileType = mode}));
    EXPECT_EQ(paths.size(), 4);
}

} // namespace nix
