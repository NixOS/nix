#include "nix/util/crypto/signature.hh"
#include "nix/util/base-n.hh"
#include "nix/util/util.hh"

#include <gtest/gtest.h>

namespace nix {

/**
 * The bytes written in Base16 as @p s.
 */
static Bytes hex(std::string_view s)
{
    return to_owned(as_bytes(base16::decode(s)));
}

static Bytes concat(Bytes a, const Bytes & b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

TEST(signature, ed25519Der)
{
    auto sig = crypto::Signature::fromEd25519(Bytes(64, std::byte{0x2a}));
    auto der = sig.toDER();
    EXPECT_EQ(der, concat(hex("304a300506032b6570034100"), Bytes(64, std::byte{0x2a})));
    EXPECT_EQ(crypto::Signature::parseDER(der), sig);
}

TEST(signature, otherAlgorithmDER)
{
    using namespace nix::crypto;

    /* ML-DSA-87, whose OID has arcs that take several bytes. */
    Signature sig{
        .algorithm = Oid{{2, 16, 840, 1, 101, 3, 4, 3, 19}},
        .sig = Bytes(200, std::byte{0x2a}),
    };
    auto der = sig.toDER();
    EXPECT_EQ(Bytes(der.begin(), der.begin() + 16), hex("3081d9300b0609608648016503040313"));
    EXPECT_EQ(Signature::parseDER(der), sig);
}

TEST(signature, invalidDER)
{
    auto der = crypto::Signature::fromEd25519(Bytes(64, std::byte{0x2a})).toDER();
    for (const Bytes & bad : {
             Bytes{},
             /* Truncated. */
             Bytes(der.begin(), der.end() - 1),
             /* Trailing data. */
             concat(der, {std::byte{'x'}}),
             /* The raw signature, not DER. */
             Bytes(64, std::byte{0x2a}),
             /* Parameters in the `AlgorithmIdentifier`. */
             hex("300c300706032b65700500030100"),
             /* Unused bits in the signature value. */
             hex("300b300506032b657003020101"),
         })
        EXPECT_THROW(crypto::Signature::parseDER(bad), FormatError) << base16::encode(bad);
}

} // namespace nix

namespace nix {

TEST(signature, parseBothForms)
{
    using namespace nix::crypto;

    auto sig = Signature::fromEd25519(Bytes(64, std::byte{0x2a}));
    EXPECT_EQ(Signature::parse(sig.sig), sig);
    EXPECT_EQ(Signature::parse(sig.toDER()), sig);
    /* Ed25519 signatures are written in the legacy form. */
    EXPECT_EQ(sig.render(), sig.sig);
}

TEST(signature, parseAmbiguous)
{
    /* 64 bytes, so a legacy Ed25519 signature, but also DER: a signature
       for OID 1.2.3. */
    auto bytes = concat(hex("303e300406022a03033600"), Bytes(53, std::byte{0x2a}));
    ASSERT_EQ(bytes.size(), 64);
    ASSERT_NO_THROW(crypto::Signature::parseDER(bytes));
    EXPECT_THROW(crypto::Signature::parse(bytes), Error);
}

TEST(signature, parseNeither)
{
    EXPECT_THROW(crypto::Signature::parse(Bytes(10, std::byte{0x2a})), Error);
}

} // namespace nix
