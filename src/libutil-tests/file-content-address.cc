#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "nix/util/file-content-address.hh"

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

} // namespace nix
