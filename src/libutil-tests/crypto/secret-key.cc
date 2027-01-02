#include "nix/util/crypto/secret-key.hh"
#include "nix/util/base-n.hh"
#include "nix/util/file-system.hh"
#include "nix/util/tests/test-data.hh"

#include <algorithm>

#include <gtest/gtest.h>

namespace nix {

struct SecretKeyTest : ::testing::TestWithParam<crypto::KeyType>
{};

TEST_P(SecretKeyTest, signAndVerify)
{
    using namespace nix::crypto;

    auto signer = SecretKey::generate(GetParam());
    auto pk = signer->getPublicKey();

    auto sig = signer->signDetached("hello world");
    auto sig2 = signer->signDetached("hello world");
    ASSERT_EQ(sig, sig2); // checks idempotence of signing

    ASSERT_TRUE(pk->verifyDetached("hello world", sig));
    ASSERT_FALSE(pk->verifyDetached("goodbye world", sig));
}

TEST_P(SecretKeyTest, parseBothForms)
{
    using namespace nix::crypto;

    auto sk = SecretKey::generate(GetParam());
    auto der = sk->toDER();
    EXPECT_EQ(SecretKey::parse(der)->toDER(), der);
    EXPECT_EQ(SecretKey::parse(sk->render())->toDER(), der);

    auto pk = sk->getPublicKey();
    EXPECT_TRUE(*PublicKey::parse(pk->toDER()) == *pk);
    EXPECT_TRUE(*PublicKey::parse(pk->render()) == *pk);
}

INSTANTIATE_TEST_SUITE_P(
    secret_key,
    SecretKeyTest,
    ::testing::ValuesIn(crypto::allKeyTypes),
    [](const ::testing::TestParamInfo<crypto::KeyType> & info) {
        std::string name{crypto::key_type::print(info.param)};
        std::ranges::replace(name, '-', '_');
        return name;
    });

TEST(secret_key, rfc8032TestVector)
{
    using namespace nix::crypto;

    // Test vector from RFC-8032, section 7.1.
    auto seed = base16::decode(
        "833fe62409237b9d62ec77587520911e"
        "9a759cec1d19755b7da901b96dca3d42");
    auto pubKeyBytes = base16::decode(
        "ec172b93ad5e563bf4932c70e1245034"
        "c35467ef2efd4d64ebf819683467e2bf");
    auto message = base16::decode(
        "ddaf35a193617abacc417349ae204131"
        "12e6fa4e89a97ea20a9eeee64b55d39a"
        "2192992a274fc1a836ba3c23a3feebbd"
        "454d4423643ce80e2a9ac94fa54ca49f");
    auto expectedSig = base16::decode(
        "dc2a4459e7369633a52b1bf277839a00"
        "201009a3efbf3ecb69bea2186c26b589"
        "09351fc9ac90b3ecfdfbc7c66431e030"
        "3dca179c138ac17ad9bef1177331a704");

    // libsodium's 64-byte secret key format is: seed (32) || public key (32).
    auto signer = SecretKey::make(KeyType::Ed25519, as_bytes(seed + pubKeyBytes));
    auto sig = signer->signDetached(message);

    ASSERT_EQ(sig.sig, to_owned(as_bytes(expectedSig)));

    auto pk = signer->getPublicKey();
    ASSERT_EQ(pk->render(), to_owned(as_bytes(pubKeyBytes)));
    ASSERT_TRUE(pk->verifyDetached(message, sig));
}

} // namespace nix

namespace nix {

TEST(secret_key, ed25519Forms)
{
    using namespace nix::crypto;

    auto sk = SecretKey::generate(KeyType::Ed25519);
    /* Ed25519 keys are written in the legacy form. */
    EXPECT_EQ(sk->render().size(), 64);
    EXPECT_EQ(sk->getPublicKey()->render().size(), 32);
    /* PKCS#8 and `SubjectPublicKeyInfo` for Ed25519, up to the key. */
    auto skDer = sk->toDER();
    EXPECT_EQ(
        Bytes(skDer.begin(), skDer.begin() + 16),
        to_owned(as_bytes(base16::decode("302e020100300506032b657004220420"))));
    auto pkDer = sk->getPublicKey()->toDER();
    EXPECT_EQ(Bytes(pkDer.begin(), pkDer.begin() + 12), to_owned(as_bytes(base16::decode("302a300506032b6570032100"))));
}

static std::string readTestVector(crypto::KeyType type, std::string_view part)
{
    return base16::decode(
        chomp(readFile(getUnitTestData() / "crypto" / fmt("%s-%s.hex", crypto::key_type::print(type), part))));
}

/**
 * Test vectors from NIST's
 * [ACVP](https://github.com/usnistgov/ACVP-Server/blob/15c0f3deeefbfa8cb6cd32a99e1ca3b738c66bf0/gen-val/json-files/ML-DSA-sigGen-FIPS204/internalProjection.json),
 * for the external interface with pure, deterministic signing and an
 * empty context.
 */
struct MlDsaTestVector : ::testing::TestWithParam<crypto::KeyType>
{
    std::string read(std::string_view part)
    {
        return readTestVector(GetParam(), part);
    }
};

TEST_P(MlDsaTestVector, sign)
{
    using namespace nix::crypto;

    auto message = read("message");
    auto sk = SecretKey::make(GetParam(), as_bytes(read("sk")));
    auto sig = sk->signDetached(message);
    EXPECT_EQ(sig.sig, to_owned(as_bytes(read("signature"))));
    EXPECT_TRUE(sk->getPublicKey()->verifyDetached(message, sig));

    /* Only the expanded key is known here, and not its seed. */
    EXPECT_EQ(SecretKey::parse(sk->toDER())->signDetached(message), sig);
}

INSTANTIATE_TEST_SUITE_P(
    secret_key,
    MlDsaTestVector,
    ::testing::Values(crypto::KeyType::MLDSA44, crypto::KeyType::MLDSA65, crypto::KeyType::MLDSA87),
    [](const ::testing::TestParamInfo<crypto::KeyType> & info) {
        std::string name{crypto::key_type::print(info.param)};
        std::ranges::replace(name, '-', '_');
        return name;
    });

/**
 * Test vectors from [RFC 6979 §A.2](https://www.rfc-editor.org/rfc/rfc6979#appendix-A.2),
 * with the message "sample", and SHA-384 for P-384 or SHA-512 for P-521.
 */
struct EcdsaTestVector : ::testing::TestWithParam<crypto::KeyType>
{
    std::string read(std::string_view part)
    {
        return readTestVector(GetParam(), part);
    }
};

TEST_P(EcdsaTestVector, sign)
{
    using namespace nix::crypto;

    /* `ECPrivateKey`, which is how Determinate Nix writes P-384 ones too. */
    auto der = to_owned(as_bytes(read("sk")));
    auto sk = SecretKey::parse(der);
    EXPECT_EQ(sk->getKeyType(), GetParam());
    EXPECT_EQ(sk->render(), der);

    auto message = read("message");
    auto pk = sk->getPublicKey();
    auto sig = sk->signDetached(message);
    EXPECT_TRUE(pk->verifyDetached(message, sig));
    EXPECT_TRUE(pk->isNormalised(sig));

    auto fromRFC = Signature{.sig = to_owned(as_bytes(read("signature")))};
    EXPECT_TRUE(pk->verifyDetached(message, fromRFC));
    if (GetParam() == KeyType::ECDSAP384) {
        /* This one happens to have a high `s`. */
        EXPECT_FALSE(pk->isNormalised(fromRFC));
        EXPECT_EQ(sig.sig, to_owned(as_bytes(read("signature-low-s"))));
    } else
        EXPECT_EQ(sig, fromRFC);

    /* Not a signature at all. */
    Signature bad{.sig = Bytes(10, std::byte{0x2a})};
    EXPECT_FALSE(pk->verifyDetached(message, bad));
    EXPECT_FALSE(pk->isNormalised(bad));
}

INSTANTIATE_TEST_SUITE_P(
    secret_key,
    EcdsaTestVector,
    ::testing::Values(crypto::KeyType::ECDSAP384, crypto::KeyType::ECDSAP521),
    [](const ::testing::TestParamInfo<crypto::KeyType> & info) {
        std::string name{crypto::key_type::print(info.param)};
        std::ranges::replace(name, '-', '_');
        return name;
    });

TEST_P(EcdsaTestVector, compressedPoint)
{
    using namespace nix::crypto;

    /* The same key with a compressed point would have another hash, so it
       is not accepted. */
    auto der = SecretKey::parse(as_bytes(read("sk")))->getPublicKey()->toDER();
    ASSERT_NO_THROW(PublicKey::parse(der));

    /* The `AlgorithmIdentifier` is followed by the BIT STRING, whose
       contents are 0x04 and then both coordinates. */
    std::size_t coordinate = GetParam() == KeyType::ECDSAP384 ? 48 : 66;
    auto point = der.end() - (1 + 2 * coordinate);
    ASSERT_EQ(*point, std::byte{4});
    Bytes algorithm(
        der.begin() + (GetParam() == KeyType::ECDSAP384 ? 2 : 3),
        der.begin() + (GetParam() == KeyType::ECDSAP384 ? 20 : 21));
    Bytes compressed{std::byte{0x30}, std::byte(algorithm.size() + 2 + 1 + 1 + coordinate)};
    compressed.insert(compressed.end(), algorithm.begin(), algorithm.end());
    compressed.insert(compressed.end(), {std::byte{3}, std::byte(1 + 1 + coordinate), std::byte{0}});
    compressed.push_back((der.back() & std::byte{1}) == std::byte{0} ? std::byte{2} : std::byte{3});
    compressed.insert(compressed.end(), point + 1, point + 1 + coordinate);
    EXPECT_THROW(PublicKey::parse(compressed), Error);
}

TEST(secret_key, invalid)
{
    using namespace nix::crypto;

    EXPECT_THROW(SecretKey::parse(as_bytes("not a key")), Error);
    EXPECT_THROW(PublicKey::parse(as_bytes("not a key")), Error);
}

} // namespace nix
