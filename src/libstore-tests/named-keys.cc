#include "nix/store/named-keys.hh"

#include <gtest/gtest.h>

namespace nix {

TEST(named_keys, verify)
{
    auto sk = SecretKey::generate();
    NamedPublicKeys publicKeys;
    publicKeys.emplace("test-key-1", sk.toPublicKey());

    auto sig = sk.signDetached("hello world");
    ASSERT_TRUE(verifyDetached("hello world", "test-key-1", sig, publicKeys));
    ASSERT_FALSE(verifyDetached("hello world", "test-key-2", sig, publicKeys));
}

TEST(named_keys, roundTrip)
{
    auto sk = SecretKey::generate();
    auto pk = sk.toPublicKey();

    auto [skName, sk2] = parseNamedSecretKey(to_string("test-key-1", sk));
    ASSERT_EQ(skName, "test-key-1");
    ASSERT_EQ(sk2.key, sk.key);

    auto [pkName, pk2] = parseNamedPublicKey(to_string("test-key-1", pk));
    ASSERT_EQ(pkName, "test-key-1");
    ASSERT_EQ(pk2.key, pk.key);
}

TEST(signatures, insertDeduplicates)
{
    Signature a{.sig = std::string(64, 'a')};
    Signature b{.sig = std::string(64, 'b')};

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
    Signature a{.sig = std::string(64, 'a')};
    Signature b{.sig = std::string(64, 'b')};

    ASSERT_EQ((NamedSignatures{{"key", a}, {"key", b}}), (NamedSignatures{{"key", b}, {"key", a}}));
}

TEST(signatures, stringRoundTrip)
{
    NamedSignatures sigs{
        {"key", {.sig = std::string(64, 'a')}},
        {"key", {.sig = std::string(64, 'b')}},
        {"other-key", {.sig = std::string(64, 'a')}},
    };

    ASSERT_EQ(NamedSignatures::parse(sigs.toStrings()), sigs);
}

} // namespace nix
