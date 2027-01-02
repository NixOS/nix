#include "nix/util/crypto/secret-key.hh"
#include "nix/util/base-n.hh"

#include <algorithm>

#include <gtest/gtest.h>

namespace nix {

struct SecretKeyTest : ::testing::TestWithParam<crypto::KeyType>
{};

TEST_P(SecretKeyTest, signAndVerify)
{
    auto signer = crypto::SecretKey::generate(GetParam());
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

TEST(secret_key, invalid)
{
    using namespace nix::crypto;

    EXPECT_THROW(SecretKey::parse(as_bytes("not a key")), Error);
    EXPECT_THROW(PublicKey::parse(as_bytes("not a key")), Error);
}

} // namespace nix
