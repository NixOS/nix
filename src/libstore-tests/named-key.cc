#include "nix/store/named-key.hh"
#include "nix/util/tests/characterization.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include <gtest/gtest.h>

namespace nix {

/**
 * `foo_1` → `foo-1`, for the file names.
 */
static std::string fileStem(std::string_view testName)
{
    std::string s{testName};
    std::ranges::replace(s, '_', '-');
    return s + ".txt";
}

/**
 * `<key-name>:<signature-in-Base64>`, as in a `.narinfo` `Sig:` line.
 */
class SignatureTest : public CharacterizationTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "signature";

public:
    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }
};

static const crypto::Signature zeroSig{
    .keyName = "cache.nixos.org-1",
    .sig = std::string(64, '\0'),
};

/* Just one, to pin down the format. */

TEST_F(SignatureTest, ascii_from_text)
{
    readTest(
        "ascii.txt", [](const std::string & encoded) { ASSERT_EQ(crypto::Signature::parse(chomp(encoded)), zeroSig); });
}

TEST_F(SignatureTest, ascii_to_text)
{
    writeTest("ascii.txt", [] { return zeroSig.to_string() + "\n"; });
}

/* Signatures that are bad other than in their key name. These files are
   written by hand, since they cannot be produced. */
#define BAD_SIGNATURE_TEST(STEM)                                                 \
    TEST_F(SignatureTest, bad_##STEM)                                            \
    {                                                                            \
        readTest(fileStem("bad_" #STEM), [](const std::string & encoded) {       \
            ASSERT_THROW(crypto::Signature::parse(chomp(encoded)), FormatError); \
        });                                                                      \
    }

BAD_SIGNATURE_TEST(base64)
BAD_SIGNATURE_TEST(no_data)

#undef BAD_SIGNATURE_TEST

} // namespace nix
