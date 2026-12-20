#include "nix/store/named-key.hh"
#include "nix/util/tests/characterization.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include <gtest/gtest.h>

namespace nix {

TEST(key_name, unicodeRoundTrip)
{
    auto keyName = "🔑-1";
    auto sig = crypto::Signature::fromEd25519(std::string(64, 'a'));

    auto [parsedName, parsedSig] = named_signature::parse(named_signature::render(keyName, sig));
    ASSERT_EQ(parsedName, keyName);
    ASSERT_EQ(parsedSig, sig);
}

TEST(named_keys, verify)
{
    auto signer = crypto::SecretKey::generate();
    NamedPublicKeys publicKeys;
    publicKeys.emplace("test-key-1", signer->getPublicKey());

    auto sig = signer->signDetached("hello world");
    ASSERT_TRUE(verifyDetached("hello world", "test-key-1", sig, publicKeys));
    ASSERT_FALSE(verifyDetached("hello world", "test-key-2", sig, publicKeys));
}

TEST(named_keys, roundTrip)
{
    auto sk = crypto::SecretKey::generate();
    auto pk = sk->getPublicKey();

    auto [skName, sk2] = named_secret_key::parse(named_secret_key::render("test-key-1", *sk));
    ASSERT_EQ(skName, "test-key-1");
    ASSERT_EQ(sk2->rawSecretKey(), sk->rawSecretKey());

    auto [pkName, pk2] = named_public_key::parse(named_public_key::render("test-key-1", *pk));
    ASSERT_EQ(pkName, "test-key-1");
    ASSERT_EQ(pk2->rawPublicKey(), pk->rawPublicKey());
}

TEST(signatures, insertDeduplicates)
{
    auto a = crypto::Signature::fromEd25519(std::string(64, 'a'));
    auto b = crypto::Signature::fromEd25519(std::string(64, 'b'));

    NamedSignatures sigs;
    ASSERT_TRUE(sigs.insert("key", a));
    ASSERT_FALSE(sigs.insert("key", a));
    ASSERT_TRUE(sigs.insert("key", b));
    ASSERT_TRUE(sigs.insert("other-key", a));

    ASSERT_EQ(sigs.total_size(), 3);
    ASSERT_TRUE(sigs.contains("key", a));
    ASSERT_TRUE(sigs.contains("other-key", a));
    ASSERT_FALSE(sigs.contains("other-key", b));
}

TEST(signatures, equalityIgnoresInsertionOrder)
{
    auto a = crypto::Signature::fromEd25519(std::string(64, 'a'));
    auto b = crypto::Signature::fromEd25519(std::string(64, 'b'));

    ASSERT_EQ((NamedSignatures{{"key", a}, {"key", b}}), (NamedSignatures{{"key", b}, {"key", a}}));
}

TEST(signatures, stringRoundTrip)
{
    NamedSignatures sigs{
        {"key", crypto::Signature::fromEd25519(std::string(64, 'a'))},
        {"key", crypto::Signature::fromEd25519(std::string(64, 'b'))},
        {"other-key", crypto::Signature::fromEd25519(std::string(64, 'a'))},
    };

    ASSERT_EQ(NamedSignatures::parse(sigs.toStrings()), sigs);
}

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

static const auto zeroSig = crypto::Signature::fromEd25519(std::string(64, '\0'));

/* Just one, to pin down the format. */

TEST_F(SignatureTest, ascii_from_text)
{
    readTest("ascii.txt", [](const std::string & encoded) {
        auto [keyName, sig] = named_signature::parse(chomp(encoded));
        ASSERT_EQ(keyName, "cache.nixos.org-1");
        ASSERT_EQ(sig, zeroSig);
    });
}

TEST_F(SignatureTest, ascii_to_text)
{
    writeTest("ascii.txt", [] { return named_signature::render("cache.nixos.org-1", zeroSig) + "\n"; });
}

/* Signatures that are bad other than in their key name. These files are
   written by hand, since they cannot be produced. */
#define BAD_SIGNATURE_TEST(STEM)                                               \
    TEST_F(SignatureTest, bad_##STEM)                                          \
    {                                                                          \
        readTest(fileStem("bad_" #STEM), [](const std::string & encoded) {     \
            ASSERT_THROW(named_signature::parse(chomp(encoded)), FormatError); \
        });                                                                    \
    }

BAD_SIGNATURE_TEST(base64)
BAD_SIGNATURE_TEST(no_data)

#undef BAD_SIGNATURE_TEST

} // namespace nix
