#include "nix/util/crypto/secret-key.hh"
#include "nix/util/base-n.hh"

#include <gtest/gtest.h>

namespace nix {

TEST(secret_key, signAndVerify)
{
    auto signer = crypto::SecretKey::generate();
    auto pk = signer->getPublicKey();

    auto sig = signer->signDetached("hello world");
    auto sig2 = signer->signDetached("hello world");
    ASSERT_EQ(sig, sig2); // checks idempotence of signing

    ASSERT_TRUE(pk->verifyDetached("hello world", sig));
    ASSERT_FALSE(pk->verifyDetached("goodbye world", sig));
}

TEST(secret_key, rfc8032TestVector)
{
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
    auto signer = crypto::SecretKey::make(as_bytes(seed + pubKeyBytes));
    auto sig = signer->signDetached(message);

    ASSERT_EQ(sig.sig, to_owned(as_bytes(expectedSig)));

    auto pk = signer->getPublicKey();
    ASSERT_EQ(pk->rawPublicKey(), to_owned(as_bytes(pubKeyBytes)));
    ASSERT_TRUE(pk->verifyDetached(message, sig));
}

} // namespace nix
