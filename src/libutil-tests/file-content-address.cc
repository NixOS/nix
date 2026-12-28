#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "nix/util/file-content-address.hh"
#include "nix/util/memory-source-accessor.hh"

namespace nix {

/* ----------------------------------------------------------------------------
 * file::parseSerialisationMethod, file::renderSerialisationMethod
 * --------------------------------------------------------------------------*/

TEST(FileSerialisationMethod, testRoundTripPrintParse_1)
{
    for (const file::SerialisationMethod fim : {
             file::SerialisationMethod::Flat,
             file::SerialisationMethod::NixArchive,
         }) {
        EXPECT_EQ(file::parseSerialisationMethod(file::renderSerialisationMethod(fim)), fim);
    }
}

TEST(FileSerialisationMethod, testRoundTripPrintParse_2)
{
    for (const std::string_view fimS : {
             "flat",
             "nar",
         }) {
        EXPECT_EQ(file::renderSerialisationMethod(file::parseSerialisationMethod(fimS)), fimS);
    }
}

TEST(FileSerialisationMethod, testParseFileSerialisationMethodOptException)
{
    EXPECT_THAT(
        []() { file::parseSerialisationMethod("narwhal"); },
        ::testing::ThrowsMessage<UsageError>(::testing::HasSubstr("narwhal")));
}

/* ----------------------------------------------------------------------------
 * file::parseIngestionMethod, file::renderIngestionMethod
 * --------------------------------------------------------------------------*/

TEST(FileIngestionMethod, testRoundTripPrintParse_1)
{
    for (const file::IngestionMethod fim : {
             file::IngestionMethod::Flat,
             file::IngestionMethod::NixArchive,
             file::IngestionMethod::Git,
         }) {
        EXPECT_EQ(file::parseIngestionMethod(file::renderIngestionMethod(fim)), fim);
    }
}

TEST(FileIngestionMethod, testRoundTripPrintParse_2)
{
    for (const std::string_view fimS : {
             "flat",
             "nar",
             "git",
         }) {
        EXPECT_EQ(file::renderIngestionMethod(file::parseIngestionMethod(fimS)), fimS);
    }
}

TEST(FileIngestionMethod, testParseFileIngestionMethodOptException)
{
    EXPECT_THAT(
        []() { file::parseIngestionMethod("narwhal"); },
        ::testing::ThrowsMessage<UsageError>(::testing::HasSubstr("narwhal")));
}

/* ----------------------------------------------------------------------------
 * hashPath, file::IngestionResult
 * --------------------------------------------------------------------------*/

TEST(FileIngestionResult, gitTellsFileTypesApart)
{
    using File = MemorySourceAccessor::File;

    auto ingest = [](File file) {
        auto accessor = make_ref<MemorySourceAccessor>();
        accessor->root = std::move(file);
        return hashPath({accessor, CanonPath::root}, file::IngestionMethod::Git, HashAlgorithm::SHA1);
    };

    auto regular = ingest(File::Regular{.executable = false, .contents = "asdf"});
    auto executable = ingest(File::Regular{.executable = true, .contents = "asdf"});
    auto symlink = ingest(File::Symlink{.target = "asdf"});
    auto directory = ingest(File::Directory{});

    EXPECT_EQ(regular.fileType, merkle::Mode::Regular);
    EXPECT_EQ(executable.fileType, merkle::Mode::Executable);
    EXPECT_EQ(symlink.fileType, merkle::Mode::Symlink);
    EXPECT_EQ(directory.fileType, merkle::Mode::Directory);

    /* These are all the same Git blob, */
    EXPECT_EQ(regular.hash, executable.hash);
    EXPECT_EQ(regular.hash, symlink.hash);

    /* but not the same type of file. */
    EXPECT_NE(regular.fileType, executable.fileType);
    EXPECT_NE(regular.fileType, symlink.fileType);
    EXPECT_NE(executable.fileType, symlink.fileType);
}

TEST(FileIngestionResult, fileTypeForAllMethods)
{
    using File = MemorySourceAccessor::File;

    auto fileType = [](File file, file::IngestionMethod method) {
        auto accessor = make_ref<MemorySourceAccessor>();
        accessor->root = std::move(file);
        return hashPath({accessor, CanonPath::root}, method, HashAlgorithm::SHA256).fileType;
    };

    for (auto method : {file::IngestionMethod::Flat, file::IngestionMethod::NixArchive, file::IngestionMethod::Git}) {
        EXPECT_EQ(fileType(File::Regular{.contents = "asdf"}, method), merkle::Mode::Regular);
        EXPECT_EQ(fileType(File::Regular{.executable = true, .contents = "asdf"}, method), merkle::Mode::Executable);
    }

    for (auto method : {file::IngestionMethod::NixArchive, file::IngestionMethod::Git}) {
        EXPECT_EQ(fileType(File::Symlink{.target = "asdf"}, method), merkle::Mode::Symlink);
        EXPECT_EQ(fileType(File::Directory{}, method), merkle::Mode::Directory);
    }
}

} // namespace nix
