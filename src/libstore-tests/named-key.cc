#include "nix/store/named-key.hh"
#include "nix/store/tests/named-key.hh"
#include "nix/util/tests/characterization.hh"
#include "nix/util/base-n.hh"
#include "nix/util/file-system.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include <nlohmann/json.hpp>

#include <gtest/gtest.h>
#include <rapidcheck/gtest.h>

namespace nix {

TEST(key_name, valid)
{
    for (auto s : {"cache.nixos.org-1", "a", "été-1"})
        ASSERT_NO_THROW(key_name::validate(s)) << s;
}

TEST(key_name, invalid)
{
    for (std::string_view s :
         std::initializer_list<std::string_view>{"", "a:b", "a b", "a\tb", "a\nb", "a\rb", {"a\0b", 3}, "a\x7f"})
        ASSERT_THROW(key_name::validate(s), FormatError) << s;
}

TEST(key_name, unicode)
{
    /* Only ASCII bytes are checked, so all of these are valid, even the
       ones that are not (valid) UTF-8, or that are whitespace or control
       characters outside ASCII. */
    for (std::string_view s : std::initializer_list<std::string_view>{
             "été-1", // U+00E9 LATIN SMALL LETTER E WITH ACUTE
             "鍵-1",  // U+9375, CJK for "key"
             "🔑",    // U+1F511 KEY (outside the BMP)
             "a\xc2\xa0"
             "b", // U+00A0 NO-BREAK SPACE
             "a\xe2\x80\xa8"
             "b", // U+2028 LINE SEPARATOR
             "a\xc2\x85"
             "b", // U+0085 NEXT LINE (a C1 control)
             "a\x80"
             "b", // a lone continuation byte
             "a\xff"
             "b", // never valid in UTF-8
         })
        ASSERT_NO_THROW(key_name::validate(s)) << s;
}

TEST(key_name, unicodeRoundTrip)
{
    auto keyName = "🔑-1";
    auto sig = crypto::Signature{.sig = Bytes(64, std::byte{'a'})};

    auto [parsedName, parsedSig] = named_signature::parse(named_signature::render(keyName, sig));
    ASSERT_EQ(parsedName, keyName);
    ASSERT_EQ(parsedSig, sig);
}

TEST(key_name, parsedKeysAndSignaturesAreChecked)
{
    auto sig = std::string(86, 'A') + "==";
    ASSERT_THROW(named_signature::parse("a b:" + sig), FormatError);
    ASSERT_THROW(named_public_key::parse("a\tb:" + std::string(43, 'A') + "="), FormatError);
}

TEST(named_keys, verify)
{
    using namespace nix::crypto;

    auto signer = SecretKey::generate(KeyType::Ed25519);
    PublicKeys publicKeys;
    publicKeys.insert("test-key-1", signer->getPublicKey());

    auto sig = signer->signDetached("hello world");
    ASSERT_TRUE(verifyDetached("hello world", "test-key-1", sig, publicKeys));
    ASSERT_FALSE(verifyDetached("hello world", "test-key-2", sig, publicKeys));
}

TEST(named_keys, roundTrip)
{
    using namespace nix::crypto;

    auto sk = SecretKey::generate(KeyType::Ed25519);
    auto pk = sk->getPublicKey();

    auto [skName, sk2] = named_secret_key::parse(named_secret_key::render("test-key-1", *sk));
    ASSERT_EQ(skName, "test-key-1");
    ASSERT_EQ(sk2->render(), sk->render());

    auto [pkName, pk2] = named_public_key::parse(named_public_key::render("test-key-1", *pk));
    ASSERT_EQ(pkName, "test-key-1");
    ASSERT_TRUE(*pk2 == *pk);
}

TEST(signatures, insertDeduplicates)
{
    using namespace nix::crypto;

    auto a = Signature{.sig = Bytes(64, std::byte{'a'})};
    auto b = Signature{.sig = Bytes(64, std::byte{'b'})};

    Signatures sigs;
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
    using namespace nix::crypto;

    auto a = Signature{.sig = Bytes(64, std::byte{'a'})};
    auto b = Signature{.sig = Bytes(64, std::byte{'b'})};

    ASSERT_EQ((Signatures{{"key", a}, {"key", b}}), (Signatures{{"key", b}, {"key", a}}));
}

TEST(signatures, stringRoundTrip)
{
    using namespace nix::crypto;

    Signatures sigs{
        {"key", Signature{.sig = Bytes(64, std::byte{'a'})}},
        {"key", Signature{.sig = Bytes(64, std::byte{'b'})}},
        {"other-key", Signature{.sig = Bytes(64, std::byte{'a'})}},
    };

    ASSERT_EQ(Signatures::parse(sigs.toStrings()), sigs);
}

TEST(signatures, anyLengthRoundTrips)
{
    using namespace nix::crypto;

    /* Not an Ed25519 signature, so perhaps for an algorithm this version
       does not support. It can still be passed on. */
    Signatures sigs{{"key", Signature{.sig = Bytes(3, std::byte{'x'})}}};
    ASSERT_EQ(Signatures::parse(sigs.toStrings()), sigs);
    ASSERT_EQ(nlohmann::json(sigs).get<Signatures>(), sigs);
}

TEST(signatures, wrongLengthDoesNotVerify)
{
    using namespace nix::crypto;

    auto signer = SecretKey::generate(KeyType::Ed25519);
    auto sig = signer->signDetached("hello world");
    ASSERT_TRUE(signer->getPublicKey()->verifyDetached("hello world", sig));
    sig.sig.push_back(std::byte{0});
    ASSERT_FALSE(signer->getPublicKey()->verifyDetached("hello world", sig));
}

/**
 * The public key of the first test vector in RFC 8032, section 7.1.
 */
static ref<const crypto::PublicKey> rfc8032PublicKey()
{
    using namespace nix::crypto;

    return PublicKey::make(
        KeyType::Ed25519, as_bytes(base16::decode("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")));
}

TEST(content_addressed_keys, hashIsOfSubjectPublicKeyInfo)
{
    /* The preimage starts with the OID, even though the key is written
       without it. */
    auto preimage = base16::decode(
        "302a300506032b6570032100"
        "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
    auto keyId = KeyId::hashOf(*rfc8032PublicKey());
    EXPECT_EQ(keyId.get(), KeyId::Raw{hashString(HashAlgorithm::SHA256, preimage)});
}

TEST(content_addressed_keys, keyId)
{
    auto hash = hashString(HashAlgorithm::SHA256, "foo");
    auto sri = hash.to_string(HashFormat::SRI, true);
    KeyId keyId{sri};
    EXPECT_EQ(keyId.get(), KeyId::Raw{hash});
    EXPECT_EQ(keyId.to_string(), sri);

    for (auto name : std::initializer_list<KeyName>{
             "cache.nixos.org-1",
             "sha256-1",
             /* Without its padding. */
             sri.substr(0, sri.size() - 1),
             /* Not SRI. */
             hash.to_string(HashFormat::Base16, false),
             /* Other algorithms. */
             hashString(HashAlgorithm::SHA1, "foo").to_string(HashFormat::SRI, true),
             hashString(HashAlgorithm::SHA512, "foo").to_string(HashFormat::SRI, true),
         }) {
        KeyId keyId{name};
        EXPECT_EQ(keyId.get(), KeyId::Raw{name});
        EXPECT_EQ(keyId.to_string(), name);
    }

    EXPECT_THROW(KeyId{"a b"}, FormatError);
}

TEST(content_addressed_keys, nameMustMatchKey)
{
    using namespace nix::crypto;

    auto sk = SecretKey::generate(KeyType::Ed25519);
    auto pk = sk->getPublicKey();
    auto name = KeyId::hashOf(*pk);

    EXPECT_EQ(named_public_key::parse(named_public_key::render(name, *pk)).first, name);
    EXPECT_EQ(named_secret_key::parse(named_secret_key::render(name, *sk)).first, name);

    for (auto bad : std::initializer_list<KeyId>{
             KeyId::hashOf(*rfc8032PublicKey()),
             /* The right key, but not the hash algorithm we use. */
             hashString(HashAlgorithm::SHA512, as_str(pk->toDER())).to_string(HashFormat::SRI, true),
         }) {
        EXPECT_THROW(named_public_key::parse(named_public_key::render(bad, *pk)), Error) << bad.to_string();
        EXPECT_THROW(named_secret_key::parse(named_secret_key::render(bad, *sk)), Error) << bad.to_string();
    }

    PublicKeys publicKeys;
    EXPECT_THROW(publicKeys.insert(KeyId::hashOf(*rfc8032PublicKey()), pk), Error);
}

TEST(content_addressed_keys, verify)
{
    using namespace nix::crypto;

    auto sk = SecretKey::generate(KeyType::Ed25519);
    auto name = KeyId::hashOf(*sk->getPublicKey());
    PublicKeys publicKeys;
    EXPECT_TRUE(publicKeys.insert(name, sk->getPublicKey()));
    EXPECT_TRUE(publicKeys.insert(name, sk->getPublicKey()));

    auto sig = sk->signDetached("hello world");
    EXPECT_TRUE(verifyDetached("hello world", name, sig, publicKeys));
    EXPECT_FALSE(verifyDetached("goodbye world", name, sig, publicKeys));
    /* Only trusted under the hash. */
    EXPECT_FALSE(verifyDetached("hello world", "key", sig, publicKeys));
}

TEST(content_addressed_keys, onlyNormalisedEcdsa)
{
    using namespace nix::crypto;

    auto sk = SecretKey::generate(KeyType::ECDSAP384);
    auto pk = sk->getPublicKey();
    auto name = KeyId::hashOf(*pk);
    PublicKeys publicKeys;
    publicKeys.insert(name, pk);
    publicKeys.insert("key", pk);

    auto sig = sk->signDetached("hello world");
    EXPECT_TRUE(verifyDetached("hello world", name, sig, publicKeys));

    /* Replace `s` with n - s, where n is the order of the curve. */
    auto order = base16::decode(
        "ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aecec196accc52973");
    std::size_t rSize = std::to_integer<std::size_t>(sig.sig[3]);
    Bytes s(sig.sig.begin() + 4 + rSize + 2, sig.sig.end());
    s.insert(s.begin(), 48 - s.size(), std::byte{0});
    int borrow = 0;
    for (int i = 47; i >= 0; i--) {
        int d = static_cast<unsigned char>(order[i]) - std::to_integer<int>(s[i]) - borrow;
        borrow = d < 0;
        s[i] = std::byte(d & 0xff);
    }
    Bytes other{std::byte{0x30}, std::byte(2 + rSize + 2 + 49)};
    other.insert(other.end(), sig.sig.begin() + 2, sig.sig.begin() + 4 + rSize);
    other.insert(other.end(), {std::byte{2}, std::byte{49}, std::byte{0}});
    other.insert(other.end(), s.begin(), s.end());

    EXPECT_TRUE(verifyDetached("hello world", "key", Signature{.sig = other}, publicKeys));
    EXPECT_FALSE(verifyDetached("hello world", name, Signature{.sig = other}, publicKeys));
}

TEST(content_addressed_keys, oneSignaturePerKey)
{
    using namespace nix::crypto;

    auto name = KeyId::hashOf(*rfc8032PublicKey());
    auto a = Signature{.sig = Bytes(64, std::byte{'a'})};
    auto b = Signature{.sig = Bytes(64, std::byte{'b'})};

    Signatures sigs{{"key", a}};
    EXPECT_TRUE(sigs.insert(name, a));
    EXPECT_FALSE(sigs.insert(name, a));
    EXPECT_THROW(sigs.insert(name, b), Error);
    EXPECT_THROW(sigs.insert(Signatures{{name, b}}), Error);

    EXPECT_TRUE(sigs.contains(name, a));
    EXPECT_FALSE(sigs.contains(name, b));
    EXPECT_EQ(sigs.total_size(), 2);
    EXPECT_EQ(sigs.getNamed().size(), 1);
    EXPECT_EQ(sigs.getContentAddressed().size(), 1);
    EXPECT_EQ(Signatures::parse(sigs.toStrings()), sigs);
}

TEST(content_addressed_keys, json)
{
    using namespace nix::crypto;
    using nlohmann::json;

    auto name = KeyId::hashOf(*rfc8032PublicKey());
    auto a = Signature{.sig = Bytes(64, std::byte{'a'})};
    auto b = Signature{.sig = Bytes(64, std::byte{'b'})};
    Signatures sigs{{"key", a}, {name, b}};

    json obj = sigs;
    EXPECT_EQ(
        obj,
        (json{
            {"signatures", json::array({{{"keyName", "key"}, {"sig", a}}})},
            {"signaturesByKeyHash", {{name.to_string(), b}}},
        }));
    EXPECT_EQ(obj.get<Signatures>(), sigs);

    /* It is flattened into other objects. */
    obj["narSize"] = 1;
    EXPECT_EQ(obj.get<Signatures>(), sigs);
    EXPECT_EQ(json::object().get<Signatures>(), Signatures{});

    /* The same key in both fields, but not with the same signature. */
    obj["signatures"].push_back({{"keyName", name.to_string()}, {"sig", a}});
    EXPECT_THROW(obj.get<Signatures>(), Error);

    /* Not a hash. */
    EXPECT_THROW((json{{"signaturesByKeyHash", {{"key", a}}}}.get<Signatures>()), Error);
}

} // namespace nix

namespace nix {

/* Space-separated, as in the `sigs` database columns and the key
   settings. */
RC_GTEST_PROP(named_signatures, spaceSeparatedRoundTrip, (const Signatures & sigs))
{
    auto joined = concatStringsSep(" ", sigs.toStrings());
    RC_ASSERT(Signatures::parse(tokenizeString<Strings>(joined, " ")) == sigs);
}

/* Newline-separated, as `Sig:` lines in a `.narinfo` are. */
RC_GTEST_PROP(named_signatures, newlineSeparatedRoundTrip, (const Signatures & sigs))
{
    auto joined = concatStringsSep("\n", sigs.toStrings());
    RC_ASSERT(Signatures::parse(tokenizeString<Strings>(joined, "\n")) == sigs);
}

/* So no separator can end up inside a key name. */
RC_GTEST_PROP(key_name, separatorsAreNeverValid, ())
{
    auto a = *genKeyName();
    auto b = *genKeyName();
    for (std::string_view sep : {" ", "\n"})
        RC_ASSERT_THROWS_AS(key_name::validate(concatStrings(a, sep, b)), FormatError);
}

} // namespace nix

namespace nix {

/* The valid key names the characterization tests below use, one per
   file. Key names are bytes: non-ASCII ones, and ones that are not
   valid UTF-8, are valid too. */
#define VALID_KEY_NAMES(X)        \
    X(ascii, "cache.nixos.org-1") \
    X(unicode_1, "été-1")         \
    X(unicode_2, "鍵-1")          \
    X(unicode_3, "🔑")            \
    X(bytes_1,                    \
      "a\x80"                     \
      "b")                        \
    X(bytes_2,                    \
      "a\xff"                     \
      "b")

/**
 * `foo_1` → `foo-1`, for the file names.
 */
static std::string fileStem(std::string_view testName)
{
    std::string s{testName};
    std::ranges::replace(s, '_', '-');
    return s + ".txt";
}

class KeyNameTest : public CharacterizationTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "key-name";

public:
    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }
};

#define KEY_NAME_TEST(STEM, VALUE)                                                      \
    TEST_F(KeyNameTest, STEM##_from_text)                                               \
    {                                                                                   \
        readTest(fileStem(#STEM), [](const std::string & encoded) {                     \
            auto keyName = chomp(encoded);                                              \
            ASSERT_NO_THROW(key_name::validate(keyName));                               \
            ASSERT_EQ(keyName, KeyName{VALUE});                                         \
        });                                                                             \
    }                                                                                   \
    TEST_F(KeyNameTest, STEM##_to_text)                                                 \
    {                                                                                   \
        writeTest(fileStem(#STEM), [] { return concatStrings(KeyName{VALUE}, "\n"); }); \
    }

VALID_KEY_NAMES(KEY_NAME_TEST)

#undef KEY_NAME_TEST

/* Invalid key names, one per file (so that an empty name, or one with
   a `:`, can be written as is), are rejected. These files are written
   by hand, since `KeyName` cannot represent them. */
#define BAD_KEY_NAME_TEST(STEM)                                            \
    TEST_F(KeyNameTest, bad_##STEM)                                        \
    {                                                                      \
        readTest("bad-" #STEM ".txt", [](const std::string & encoded) {    \
            ASSERT_THROW(key_name::validate(chomp(encoded)), FormatError); \
        });                                                                \
    }

BAD_KEY_NAME_TEST(space)
BAD_KEY_NAME_TEST(colon)
BAD_KEY_NAME_TEST(control)
BAD_KEY_NAME_TEST(empty)

#undef BAD_KEY_NAME_TEST

/**
 * `<key-name>:<signature-in-Base64>`, as in a `.narinfo` `Sig:` line, or
 * JSON.
 */
class SignatureTest : public CharacterizationTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "signature";

public:
    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }

    /* The files are one element of the `signatures` array,
       since that is what the JSON schema is for. */

    void readJsonTest(std::string_view testStem, const crypto::Signature & sig)
    {
        using namespace nlohmann;
        readTest(std::string{testStem} + ".json", [&](const std::string & encoded) {
            ASSERT_EQ(
                (json{{"signatures", json::array({json::parse(encoded)})}}.get<Signatures>()),
                (Signatures{{"cache.nixos.org-1", sig}}));
        });
    }

    void writeJsonTest(std::string_view testStem, const crypto::Signature & sig)
    {
        using namespace nlohmann;
        writeTest(
            std::string{testStem} + ".json",
            [&]() -> json { return json(Signatures{{"cache.nixos.org-1", sig}}).at("signatures").at(0); },
            [](const auto & file) { return json::parse(readFile(file)); },
            [](const auto & file, const auto & got) { return writeFile(file, got.dump(2) + "\n"); });
    }
};

static const auto zeroSig = crypto::Signature{.sig = Bytes(64, std::byte{'\0'})};

/* Just one, to pin down the format: key names on their own are covered
   above, and the property tests round-trip any of them through it. */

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

TEST_F(SignatureTest, simple_from_json)
{
    readJsonTest("simple", zeroSig);
}

TEST_F(SignatureTest, simple_to_json)
{
    writeJsonTest("simple", zeroSig);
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

#undef VALID_KEY_NAMES

} // namespace nix
