#include <nlohmann/json.hpp>
#include <gtest/gtest.h>
#include <rapidcheck/gtest.h>

#include "nix/store/store-api.hh"
#include "nix/util/json-utils.hh"
#include "nix/store/named-key.hh"

#include "nix/util/tests/json-characterization.hh"
#include "nix/store/tests/libstore.hh"

namespace nix {

using nlohmann::json;

/* ----------------------------------------------------------------------------
 * Test data
 * --------------------------------------------------------------------------*/

UnkeyedRealisation unkeyedSimple{
    .outPath = StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-foo"},
};

UnkeyedRealisation unkeyedWithSignature{
    .outPath = StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-foo.drv"},
    .signatures =
        {
            {"asdf", crypto::Signature{.sig = Bytes(64, std::byte{'\0'})}},
        },
};

UnkeyedRealisation unkeyedWithContentAddressedKey{
    .outPath = StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-foo.drv"},
    .signatures =
        {
            {"asdf", crypto::Signature{.sig = Bytes(64, std::byte{'\0'})}},
            {"sha256-BuP9j9opu2CrWVV95h7bCuzbIxE0vjDnW0Vfjht5L6k=",
             crypto::Signature{.sig = Bytes(64, std::byte{'\0'})}},
        },
};

DrvOutput testDrvOutput{
    .drvPath = StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-bar.drv"},
    .outputName = "foo",
};

const auto [testKeyName, testSecretKey] = named_secret_key::parse(
    "test-key:tU7tTvLcScf8pmz/eTV0BEtLmRsPpZfKaRcd0nCN+pysBZPHSeg61/u2oc7mIOewfuAY1V1BiX32homTaDJ2Jw==");

Realisation simple{
    unkeyedSimple,
    testDrvOutput,
};

Realisation withSignature{
    unkeyedWithSignature,
    testDrvOutput,
};

Realisation withContentAddressedKey{
    unkeyedWithContentAddressedKey,
    testDrvOutput,
};

/* ----------------------------------------------------------------------------
 * Realisation JSON
 * --------------------------------------------------------------------------*/

class RealisationTest : public JsonCharacterizationTest<Realisation>, public LibStoreTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "realisation";

public:

    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }
};

struct RealisationJsonTest : RealisationTest, ::testing::WithParamInterface<std::pair<std::string_view, Realisation>>
{};

TEST_P(RealisationJsonTest, from_json)
{
    const auto & [name, expected] = GetParam();
    readJsonTest(name, expected);
}

TEST_P(RealisationJsonTest, to_json)
{
    const auto & [name, value] = GetParam();
    writeJsonTest(name, value);
}

INSTANTIATE_TEST_SUITE_P(
    RealisationJSON,
    RealisationJsonTest,
    ::testing::Values(
        std::pair{
            "simple",
            simple,
        },
        std::pair{
            "with-signature",
            withSignature,
        },
        std::pair{
            "with-content-addressed-key",
            withContentAddressedKey,
        }));

/**
 * Old signature format (string) should still be parseable.
 */
TEST_F(RealisationTest, with_signature_from_json)
{
    readJsonTest("with-signature-unstructured", withSignature);
}

/* ----------------------------------------------------------------------------
 * UnkeyedRealisation JSON
 * --------------------------------------------------------------------------*/

class UnkeyedRealisationTest : public JsonCharacterizationTest<UnkeyedRealisation>, public LibStoreTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "realisation";

public:

    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }
};

struct UnkeyedRealisationJsonTest : UnkeyedRealisationTest,
                                    ::testing::WithParamInterface<std::pair<std::string_view, UnkeyedRealisation>>
{};

TEST_P(UnkeyedRealisationJsonTest, from_json)
{
    const auto & [name, expected] = GetParam();
    readJsonTest(name, expected);
}

TEST_P(UnkeyedRealisationJsonTest, to_json)
{
    const auto & [name, value] = GetParam();
    writeJsonTest(name, value);
}

INSTANTIATE_TEST_SUITE_P(
    UnkeyedRealisationJSON,
    UnkeyedRealisationJsonTest,
    ::testing::Values(
        std::pair{
            "unkeyed-simple",
            unkeyedSimple,
        },
        std::pair{
            "unkeyed-with-signature",
            unkeyedWithSignature,
        }));

/* ----------------------------------------------------------------------------
 * Signing and verification
 * --------------------------------------------------------------------------*/

/**
 * Ad-hoc pairing of a signature with its key name, just so the
 * signing tests can read and write a single signature as JSON.
 */
struct TestNamedSignature
{
    KeyName keyName;
    crypto::Signature sig;
};

static void to_json(json & j, const TestNamedSignature & s)
{
    j = {
        {"keyName", s.keyName},
        {"sig", s.sig},
    };
}

struct RealisationSigningTest : RealisationTest, ::testing::WithParamInterface<std::pair<std::string_view, Realisation>>
{};

TEST_P(RealisationSigningTest, fingerprint)
{
    const auto & [name, realisation] = GetParam();
    writeTest(std::string{name} + "-fingerprint.txt", [&]() -> std::string {
        return realisation.fingerprint(realisation.id);
    });
}

TEST_P(RealisationSigningTest, sign)
{
    const auto & [name, realisation] = GetParam();

    auto sig = testSecretKey->signDetached(realisation.fingerprint(realisation.id));

    nix::writeJsonTest(
        *this,
        std::string{name} + "-sig",
        TestNamedSignature{
            .keyName = testKeyName.to_string(),
            .sig = std::move(sig),
        });
}

TEST_P(RealisationSigningTest, verify)
{
    const auto & [name, realisation] = GetParam();

    PublicKeys publicKeys;
    publicKeys.insert(testKeyName, testSecretKey->getPublicKey());

    readTest(std::string{name} + "-sig.json", [&](const auto & encoded) {
        auto j = json::parse(encoded);
        TestNamedSignature sig{
            .keyName = j.at("keyName").template get<KeyName>(),
            .sig = j.at("sig").template get<crypto::Signature>(),
        };
        ASSERT_TRUE(realisation.checkSignature(realisation.id, publicKeys, sig.keyName, sig.sig));
    });
}

TEST_P(RealisationSigningTest, verify_rejects_wrong_key)
{
    using namespace nix::crypto;

    const auto & [name, realisation] = GetParam();

    PublicKeys publicKeys;
    publicKeys.insert("wrong-key", SecretKey::generate(KeyType::Ed25519)->getPublicKey());

    auto r = static_cast<const UnkeyedRealisation &>(realisation);
    std::vector<std::pair<KeyId, std::unique_ptr<Signer>>> signerList;
    signerList.emplace_back(testKeyName, SecretKey::make(KeyType::Ed25519, testSecretKey->render()));
    NamedSigners signers{std::move(signerList)};
    r.sign(realisation.id, signers);

    ASSERT_EQ(r.checkSignatures(realisation.id, publicKeys), 0);
}

TEST_P(RealisationSigningTest, verify_rejects_tampered_outpath)
{
    using namespace nix::crypto;

    const auto & [name, realisation] = GetParam();

    PublicKeys publicKeys;
    publicKeys.insert(testKeyName, testSecretKey->getPublicKey());

    auto r = static_cast<const UnkeyedRealisation &>(realisation);
    std::vector<std::pair<KeyId, std::unique_ptr<Signer>>> signerList;
    signerList.emplace_back(testKeyName, SecretKey::make(KeyType::Ed25519, testSecretKey->render()));
    NamedSigners signers{std::move(signerList)};
    r.sign(realisation.id, signers);

    // Tamper with the output path after signing.
    r.outPath = StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-bar"};

    ASSERT_EQ(r.checkSignatures(realisation.id, publicKeys), 0);
}

TEST_P(RealisationSigningTest, signatures_stripped_from_fingerprint)
{
    const auto & [name, realisation] = GetParam();

    auto fp = realisation.fingerprint(realisation.id);
    auto parsed = json::parse(fp);
    auto obj = getObject(parsed);
    auto * value = optionalValueAt(obj, "value");
    ASSERT_NE(value, nullptr);
    ASSERT_FALSE(getObject(*value).contains("signatures"));
}

INSTANTIATE_TEST_SUITE_P(
    RealisationSigning,
    RealisationSigningTest,
    ::testing::Values(
        std::pair{
            "simple",
            simple,
        },
        std::pair{
            "with-signature",
            withSignature,
        }));

TEST(Realisation_content_addressed_key, signaturesAreNotFingerprinted)
{
    using namespace nix::crypto;

    auto sk = SecretKey::generate(KeyType::Ed25519);
    auto name = KeyId::hashOf(*sk->getPublicKey());
    PublicKeys publicKeys;
    publicKeys.insert(name, sk->getPublicKey());
    std::vector<std::pair<KeyId, std::unique_ptr<Signer>>> signerList;
    signerList.emplace_back(name, std::move(sk));
    NamedSigners signers{std::move(signerList)};

    UnkeyedRealisation r = unkeyedSimple;
    auto before = r.fingerprint(testDrvOutput);
    r.sign(testDrvOutput, signers);
    EXPECT_EQ(r.fingerprint(testDrvOutput), before);
    EXPECT_EQ(r.checkSignatures(testDrvOutput, publicKeys), 1);
    /* So signing again makes the same signature, not a conflicting one. */
    EXPECT_NO_THROW(r.sign(testDrvOutput, signers));
}

} // namespace nix
