#include "nix/util/crypto/local-signer.hh"
#include "nix/util/base-n.hh"
#include "nix/util/util.hh"

#include <gtest/gtest.h>

namespace nix {

TEST(local_keys, signAndVerify)
{
    for (auto type : {crypto::KeyType::Ed25519}) {
        auto signer = crypto::LocalSigner::generate(type);
        auto pk = signer->getPublicKey();

        auto sig = signer->signDetached("hello world");
        auto sig2 = signer->signDetached("hello world");
        ASSERT_EQ(sig, sig2); // checks idempotence of signing

        ASSERT_TRUE(pk->verifyDetached("hello world", sig));
        ASSERT_FALSE(pk->verifyDetached("goodbye world", sig));
    }
}

TEST(local_keys, rfc8032TestVector)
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
    auto signer = crypto::LocalSigner::make(crypto::KeyType::Ed25519, seed + pubKeyBytes);
    auto sig = signer->signDetached(message);

    ASSERT_EQ(sig.sig, expectedSig);

    auto pk = signer->getPublicKey();
    ASSERT_EQ(pk->rawPublicKey(), pubKeyBytes);
    ASSERT_TRUE(pk->verifyDetached(message, sig));
}

} // namespace nix

namespace nix {

TEST(oid, roundTrip)
{
    auto oid = crypto::Oid::parse("1.3.101.112");
    ASSERT_EQ(oid, (crypto::Oid{{1, 3, 101, 112}}));
    ASSERT_EQ(oid.to_string(), "1.3.101.112");
    ASSERT_EQ(crypto::key_type::oid(crypto::KeyType::Ed25519), oid);
}

TEST(oid, invalid)
{
    for (std::string_view s :
         {"",
          "ed25519",
          "1",
          "3.1",
          "1.40",
          "1..3",
          "1.3.",
          ".1.3",
          "1.03",
          "1.-3",
          "1.+3",
          "1.3 ",
          "1.99999999999999999999"})
        ASSERT_THROW(crypto::Oid::parse(s), FormatError) << s;
}

} // namespace nix

namespace nix {

TEST(signature, ed25519Der)
{
    auto sig = crypto::Signature::fromEd25519(std::string(64, '\x2a'));
    auto der = sig.toDer();
    ASSERT_EQ(der, base16::decode("304a300506032b6570034100") + std::string(64, '\x2a'));
    ASSERT_EQ(crypto::Signature::parseDer(der), sig);
}

TEST(signature, otherAlgorithmDer)
{
    /* ML-DSA-87, whose OID has arcs that take several bytes. */
    crypto::Signature sig{
        .algorithm = crypto::Oid{{2, 16, 840, 1, 101, 3, 4, 3, 19}},
        .sig = std::string(200, '\x2a'),
    };
    auto der = sig.toDer();
    ASSERT_EQ(der.substr(0, 16), base16::decode("3081d9300b0609608648016503040313"));
    ASSERT_EQ(crypto::Signature::parseDer(der), sig);
}

TEST(signature, invalidDer)
{
    auto der = crypto::Signature::fromEd25519(std::string(64, '\x2a')).toDer();
    for (std::string bad : {
             std::string{},
             /* Truncated. */
             der.substr(0, der.size() - 1),
             /* Trailing data. */
             der + "x",
             /* The raw signature, not DER. */
             std::string(64, '\x2a'),
             /* Parameters in the `AlgorithmIdentifier`. */
             base16::decode("300c300706032b65700500030100"),
             /* Unused bits in the signature value. */
             base16::decode("300b300506032b657003020101"),
         })
        ASSERT_THROW(crypto::Signature::parseDer(bad), FormatError) << base16::encode(std::as_bytes(std::span{bad}));
}

} // namespace nix
