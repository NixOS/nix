#include "nix/store/named-key.hh"
#include "nix/store/tests/named-key.hh"
#include "nix/util/tests/characterization.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include <gtest/gtest.h>
#include <rapidcheck/gtest.h>

namespace nix {

TEST(key_name, valid)
{
    for (auto s : {"cache.nixos.org-1", "a", "été-1"})
        ASSERT_EQ(KeyName::parse(s).view(), s);
}

TEST(key_name, invalid)
{
    for (std::string_view s :
         std::initializer_list<std::string_view>{"", "a:b", "a b", "a\tb", "a\nb", "a\rb", {"a\0b", 3}, "a\x7f"})
        ASSERT_THROW(KeyName::parse(s), FormatError) << s;
}

TEST(key_name, literal)
{
    ASSERT_EQ("cache.nixos.org-1"_keyName, KeyName::parse("cache.nixos.org-1"));

    /* Invalid literals are rejected at compile time. */
    static_assert(KeyNameLiteral("cache.nixos.org-1").valid());
    static_assert(!KeyNameLiteral("").valid());
    static_assert(!KeyNameLiteral("a:b").valid());
    static_assert(!KeyNameLiteral("a b").valid());
    static_assert(!KeyNameLiteral("a\nb").valid());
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
        ASSERT_EQ(KeyName::parse(s).view(), s);
}

TEST(key_name, unicodeRoundTrip)
{
    auto keyName = "🔑-1"_keyName;
    Signature sig{.sig = std::string(64, 'a')};

    auto [parsedName, parsedSig] = parseNamedSignature(to_string(keyName, sig));
    ASSERT_EQ(parsedName, keyName);
    ASSERT_EQ(parsedSig, sig);
}

TEST(key_name, parsedKeysAndSignaturesAreChecked)
{
    auto sig = std::string(86, 'A') + "==";
    ASSERT_THROW(parseNamedSignature("a b:" + sig), FormatError);
    ASSERT_THROW(parseNamedPublicKey("a\tb:" + std::string(43, 'A') + "="), FormatError);
}

TEST(named_keys, verify)
{
    auto sk = SecretKey::generate();
    NamedPublicKeys publicKeys;
    publicKeys.emplace("test-key-1"_keyName, sk.toPublicKey());

    auto sig = sk.signDetached("hello world");
    ASSERT_TRUE(verifyDetached("hello world", "test-key-1"_keyName, sig, publicKeys));
    ASSERT_FALSE(verifyDetached("hello world", "test-key-2"_keyName, sig, publicKeys));
}

TEST(named_keys, roundTrip)
{
    auto sk = SecretKey::generate();
    auto pk = sk.toPublicKey();

    auto [skName, sk2] = parseNamedSecretKey(to_string("test-key-1"_keyName, sk));
    ASSERT_EQ(skName.view(), "test-key-1");
    ASSERT_EQ(sk2.key, sk.key);

    auto [pkName, pk2] = parseNamedPublicKey(to_string("test-key-1"_keyName, pk));
    ASSERT_EQ(pkName.view(), "test-key-1");
    ASSERT_EQ(pk2.key, pk.key);
}

TEST(signatures, insertDeduplicates)
{
    Signature a{.sig = std::string(64, 'a')};
    Signature b{.sig = std::string(64, 'b')};

    NamedSignatures sigs;
    ASSERT_TRUE(sigs.insert("key"_keyName, a));
    ASSERT_FALSE(sigs.insert("key"_keyName, a));
    ASSERT_TRUE(sigs.insert("key"_keyName, b));
    ASSERT_TRUE(sigs.insert("other-key"_keyName, a));

    ASSERT_EQ(sigs.total_size(), 3);
    ASSERT_TRUE(sigs.contains("key"_keyName, a));
    ASSERT_TRUE(sigs.contains("other-key"_keyName, a));
    ASSERT_FALSE(sigs.contains("other-key"_keyName, b));
}

TEST(signatures, equalityIgnoresInsertionOrder)
{
    Signature a{.sig = std::string(64, 'a')};
    Signature b{.sig = std::string(64, 'b')};

    ASSERT_EQ(
        (NamedSignatures{{"key"_keyName, a}, {"key"_keyName, b}}),
        (NamedSignatures{{"key"_keyName, b}, {"key"_keyName, a}}));
}

TEST(signatures, stringRoundTrip)
{
    NamedSignatures sigs{
        {"key"_keyName, {.sig = std::string(64, 'a')}},
        {"key"_keyName, {.sig = std::string(64, 'b')}},
        {"other-key"_keyName, {.sig = std::string(64, 'a')}},
    };

    ASSERT_EQ(NamedSignatures::parse(sigs.toStrings()), sigs);
}

} // namespace nix

namespace nix {

/* Space-separated, as in the `sigs` database columns and the key
   settings. */
RC_GTEST_PROP(named_signatures, spaceSeparatedRoundTrip, (const NamedSignatures & sigs))
{
    auto joined = concatStringsSep(" ", sigs.toStrings());
    RC_ASSERT(NamedSignatures::parse(tokenizeString<Strings>(joined, " ")) == sigs);
}

/* Newline-separated, as `Sig:` lines in a `.narinfo` are. */
RC_GTEST_PROP(named_signatures, newlineSeparatedRoundTrip, (const NamedSignatures & sigs))
{
    auto joined = concatStringsSep("\n", sigs.toStrings());
    RC_ASSERT(NamedSignatures::parse(tokenizeString<Strings>(joined, "\n")) == sigs);
}

/* So no separator can end up inside a key name. */
RC_GTEST_PROP(key_name, separatorsAreNeverValid, (const KeyName & a, const KeyName & b))
{
    for (std::string_view sep : {" ", "\n"})
        RC_ASSERT_THROWS_AS(KeyName::parse(concatStrings(a.view(), sep, b.view())), FormatError);
}

} // namespace nix

namespace nix {

class KeyNameTest : public CharacterizationTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "key-name";

public:
    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }
};

/* Key names are bytes: non-ASCII ones, and ones that are not valid
   UTF-8, are valid too. One per line. */
static const std::vector<KeyName> validKeyNames{
    "cache.nixos.org-1"_keyName,
    "été-1"_keyName,
    "鍵-1"_keyName,
    "🔑"_keyName,
    KeyName::parse(
        "a\x80"
        "b"),
    KeyName::parse(
        "a\xff"
        "b"),
};

TEST_F(KeyNameTest, valid_from_lines)
{
    readTest("valid.txt", [](const auto & encoded) {
        std::vector<KeyName> keyNames;
        for (auto & line : tokenizeString<Strings>(encoded, "\n"))
            keyNames.push_back(KeyName::parse(line));
        ASSERT_EQ(keyNames, validKeyNames);
    });
}

TEST_F(KeyNameTest, valid_to_lines)
{
    writeTest("valid.txt", [] {
        std::string s;
        for (auto & keyName : validKeyNames)
            s += concatStrings(keyName.view(), "\n");
        return s;
    });
}

/* Invalid key names, one per file (so that an empty name, or one with
   a `:`, can be written as is), are rejected. These files are written
   by hand, since `KeyName` cannot represent them. */
#define BAD_KEY_NAME_TEST(STEM)                                         \
    TEST_F(KeyNameTest, bad_##STEM)                                     \
    {                                                                   \
        readTest("bad-" #STEM ".txt", [](const std::string & encoded) { \
            ASSERT_THROW(KeyName::parse(chomp(encoded)), FormatError);  \
        });                                                             \
    }

BAD_KEY_NAME_TEST(space)
BAD_KEY_NAME_TEST(colon)
BAD_KEY_NAME_TEST(control)
BAD_KEY_NAME_TEST(empty)

#undef BAD_KEY_NAME_TEST

class SignatureTest : public CharacterizationTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "signature";

public:
    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }

    /**
     * Signatures as `<key-name>:<signature-in-Base64>` lines, as in a
     * `.narinfo`.
     */
    void writeLinesTest(std::string_view testStem, const NamedSignatures & sigs)
    {
        writeTest(std::string{testStem} + ".txt", [&] { return concatStringsSep("\n", sigs.toStrings()) + "\n"; });
    }

    void readLinesTest(std::string_view testStem, const NamedSignatures & expected)
    {
        readTest(std::string{testStem} + ".txt", [&](const auto & encoded) {
            ASSERT_EQ(NamedSignatures::parse(tokenizeString<Strings>(encoded, "\n")), expected);
        });
    }
};

static const Signature zeroSig{.sig = std::string(64, '\0')};

/* Non-ASCII key names, which are written as is. */
static const NamedSignatures unicodeSigs{
    {"cache.nixos.org-1"_keyName, zeroSig},
    {"été-1"_keyName, zeroSig},
    {"鍵-1"_keyName, zeroSig},
    {"🔑"_keyName, zeroSig},
};

TEST_F(SignatureTest, unicode_from_lines)
{
    readLinesTest("unicode", unicodeSigs);
}

TEST_F(SignatureTest, unicode_to_lines)
{
    writeLinesTest("unicode", unicodeSigs);
}

/* Key names are bytes, not necessarily valid UTF-8. */
static const NamedSignatures bytesSigs{
    {KeyName::parse(
         "a\x80"
         "b"),
     zeroSig},
    {KeyName::parse(
         "a\xff"
         "b"),
     zeroSig},
};

TEST_F(SignatureTest, bytes_from_lines)
{
    readLinesTest("bytes", bytesSigs);
}

TEST_F(SignatureTest, bytes_to_lines)
{
    writeLinesTest("bytes", bytesSigs);
}

/* Invalid key names are rejected when read. These files are written by
   hand, since `KeyName` cannot represent them. (A name with a newline
   cannot be written in this line-based format at all.) */
#define BAD_NAME_TEST(STEM)                                                                            \
    TEST_F(SignatureTest, bad_name_##STEM##_from_lines)                                                \
    {                                                                                                  \
        readTest("bad-name-" #STEM ".txt", [](const auto & encoded) {                                  \
            ASSERT_THROW(NamedSignatures::parse(tokenizeString<Strings>(encoded, "\n")), FormatError); \
        });                                                                                            \
    }

BAD_NAME_TEST(space)
BAD_NAME_TEST(control)
BAD_NAME_TEST(empty)

#undef BAD_NAME_TEST

} // namespace nix
