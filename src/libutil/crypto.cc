#include "nix/util/crypto/secret-key.hh"
#include "nix/util/base-n.hh"
#include "nix/util/error.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include "openssl-private.hh"

#include <openssl/core_names.h>
#include <openssl/x509.h>

#include <algorithm>
#include <array>
#include <cassert>

#include <nlohmann/json.hpp>

namespace nix::crypto {

void Signer::anchor() {}

void SecretKey::anchor() {}

void PublicKey::anchor() {}

bool PublicKey::operator==(const PublicKey & other) const
{
    return toDER() == other.toDER();
}

/* crypto_sign_SEEDBYTES, size of the private key. */
static constexpr std::size_t ed25519SeedBytes = 32;

/* crypto_sign_PUBLICKEYBYTES, size of the public key. */
static constexpr std::size_t ed25519PublicKeyBytes = 32;

/* crypto_sign_SECRETKEYBYTES, 32 bytes is the seed and 32 is the public key. */
static constexpr std::size_t ed25519SecretKeyBytes = ed25519SeedBytes + ed25519PublicKeyBytes;

/* crypto_sign_BYTES, size of the ed25519 signature. */
static constexpr std::size_t ed25519SignatureBytes = 64;

/**
 * @return the size of the signatures of the given type, or `std::nullopt`
 * if it varies.
 */
static constexpr std::optional<std::size_t> signatureBytes(KeyType type)
{
    switch (type) {
    case KeyType::Ed25519:
        return ed25519SignatureBytes;
    /* [FIPS 204](https://doi.org/10.6028/NIST.FIPS.204), table 2. */
    case KeyType::MLDSA44:
        return 2420;
    case KeyType::MLDSA65:
        return 3309;
    case KeyType::MLDSA87:
        return 4627;
    /* DER, with integers of varying length in it. */
    case KeyType::ECDSAP384:
    case KeyType::ECDSAP521:
        return std::nullopt;
    default:
        unreachable();
    }
}

} // namespace nix::crypto

namespace nix::openssl {

using crypto::allKeyTypes;
using crypto::ed25519PublicKeyBytes;
using crypto::ed25519SeedBytes;
using crypto::KeyType;
using crypto::Signature;

/**
 * Extract the raw bytes of the public key of `pkey`.
 */
static Bytes rawEd25519PublicKey(::EVP_PKEY & pkey)
{
    std::array<unsigned char, ed25519PublicKeyBytes> pk;
    std::size_t pkLen = pk.size();
    if (::EVP_PKEY_get_raw_public_key(&pkey, pk.data(), &pkLen) != 1)
        throw OpenSSLError("extracting the public ed25519 key: %s");
    assert(pkLen == pk.size()); /* Sanity check. */
    return to_owned(std::as_bytes(std::span{pk}).first(pkLen));
}

/**
 * Copy just the public part of `pkey`, which may be a key pair, into a
 * new key. This works for any type of key, unlike going through the raw
 * public key bytes.
 */
static openssl::EVPPKey publicPart(::EVP_PKEY & pkey)
{
    openssl::OSSLParams params;
    if (::EVP_PKEY_todata(&pkey, EVP_PKEY_PUBLIC_KEY, Setter(params)) != 1)
        throw OpenSSLError("exporting a public key: %s");
    auto ctx = openssl::EVPPKeyCtx(::EVP_PKEY_CTX_new_from_pkey(nullptr, &pkey, nullptr));
    if (!ctx)
        throw OpenSSLError("creating an EVP_PKEY_CTX: %s");
    if (::EVP_PKEY_fromdata_init(ctx.get()) != 1)
        throw OpenSSLError("setting up EVP_PKEY_CTX for importing a public key: %s");
    openssl::EVPPKey publicKey;
    if (::EVP_PKEY_fromdata(ctx.get(), Setter(publicKey), EVP_PKEY_PUBLIC_KEY, params.get()) != 1)
        throw OpenSSLError("importing a public key: %s");
    return publicKey;
}

/**
 * Encode `x` with an OpenSSL `i2d_*` function.
 */
template<typename T>
static Bytes derEncode(int (*i2d)(const T *, unsigned char **), const T & x)
{
    unsigned char * der = nullptr;
    int len = i2d(&x, &der);
    if (len < 0)
        throw OpenSSLError("encoding as DER: %s");
    Bytes res(reinterpret_cast<const std::byte *>(der), reinterpret_cast<const std::byte *>(der) + len);
    ::OPENSSL_free(der);
    return res;
}

/**
 * @return the name OpenSSL has for the given type of key.
 */
static const char * algorithmName(KeyType type)
{
    switch (type) {
    case KeyType::Ed25519:
        return "ED25519";
    case KeyType::MLDSA44:
        return "ML-DSA-44";
    case KeyType::MLDSA65:
        return "ML-DSA-65";
    case KeyType::MLDSA87:
        return "ML-DSA-87";
    /* For any curve. */
    case KeyType::ECDSAP384:
    case KeyType::ECDSAP521:
        return "EC";
    default:
        unreachable();
    }
}

/**
 * @return the digest to sign with the given type of key, or a null
 * pointer if the algorithm takes care of that itself.
 */
static const char * digestName(KeyType type)
{
    switch (type) {
    case KeyType::ECDSAP384:
        return "SHA384";
    case KeyType::ECDSAP521:
        return "SHA512";
    case KeyType::Ed25519:
    case KeyType::MLDSA44:
    case KeyType::MLDSA65:
    case KeyType::MLDSA87:
        return nullptr;
    default:
        unreachable();
    }
}

/**
 * @return the curve of the given type of ECDSA key, or a null pointer for
 * anything other than ECDSA.
 */
static const char * ecdsaCurveName(KeyType type)
{
    switch (type) {
    case KeyType::ECDSAP384:
        return SN_secp384r1;
    case KeyType::ECDSAP521:
        return SN_secp521r1;
    case KeyType::Ed25519:
    case KeyType::MLDSA44:
    case KeyType::MLDSA65:
    case KeyType::MLDSA87:
        return nullptr;
    default:
        unreachable();
    }
}

/**
 * @return whether `pkey` is on the given curve, and is written in the one
 * form that we accept: with the name of the curve, and uncompressed
 * points. There should only be one, so that a key has only one hash.
 */
static bool hasCurve(::EVP_PKEY & pkey, std::string_view curve)
{
    auto hasParam = [&](const char * param, std::string_view expected) {
        std::array<char, 64> value;
        std::size_t len;
        return ::EVP_PKEY_get_utf8_string_param(&pkey, param, value.data(), value.size(), &len) == 1
               && std::string_view{value.data(), len} == expected;
    };
    return hasParam(OSSL_PKEY_PARAM_GROUP_NAME, curve)
           && hasParam(OSSL_PKEY_PARAM_EC_ENCODING, OSSL_PKEY_EC_ENCODING_GROUP)
           && hasParam(OSSL_PKEY_PARAM_EC_POINT_CONVERSION_FORMAT, OSSL_PKEY_EC_POINT_CONVERSION_FORMAT_UNCOMPRESSED);
}

/**
 * If (r, s) is an ECDSA signature, then so is (r, n - s), where n is the
 * order of the curve. Anyone can thus make a second signature out of the
 * first, without the secret key. To rule that out, only the one with the
 * lower `s` counts as normalised.
 *
 * @param sig a DER `ECDSA-Sig-Value`
 * ([RFC 3279 §2.2.3](https://www.rfc-editor.org/rfc/rfc3279#section-2.2.3)).
 *
 * @return the normalised form of `sig`, or `std::nullopt` if it is not a
 * signature.
 */
static std::optional<Bytes> tryEcdsaLowS(::EVP_PKEY & pkey, BytesView sig)
{
    auto p = reinterpret_cast<const unsigned char *>(sig.data());
    auto parsed = ECDSASig(::d2i_ECDSA_SIG(nullptr, &p, sig.size()));
    if (!parsed) {
        ::ERR_clear_error();
        return std::nullopt;
    }

    BigNum order;
    if (::EVP_PKEY_get_bn_param(&pkey, OSSL_PKEY_PARAM_EC_ORDER, Setter(order)) != 1)
        throw OpenSSLError("getting the order of a curve: %s");
    auto s = ::ECDSA_SIG_get0_s(parsed.get());
    if (::BN_is_negative(s) || ::BN_cmp(s, order.get()) >= 0)
        return std::nullopt;
    auto negated = BigNum(::BN_new());
    if (!negated || ::BN_sub(negated.get(), order.get(), s) != 1)
        throw OpenSSLError("negating part of a signature: %s");

    if (::BN_cmp(s, negated.get()) > 0) {
        auto r = BigNum(::BN_dup(::ECDSA_SIG_get0_r(parsed.get())));
        /* This takes ownership of both numbers. */
        if (!r || ::ECDSA_SIG_set0(parsed.get(), r.get(), negated.get()) != 1)
            throw OpenSSLError("normalising a signature: %s");
        r.release();
        negated.release();
    }
    return derEncode(::i2d_ECDSA_SIG, *parsed);
}

static Bytes ecdsaLowS(::EVP_PKEY & pkey, Bytes sig)
{
    return tryEcdsaLowS(pkey, sig).value();
}

/**
 * @return the type of `pkey`, or `std::nullopt` if it is not one we
 * support.
 */
static std::optional<KeyType> keyTypeOf(::EVP_PKEY & pkey)
{
    for (auto type : allKeyTypes) {
        auto curve = ecdsaCurveName(type);
        if (::EVP_PKEY_is_a(&pkey, algorithmName(type)) == 1 && (!curve || hasCurve(pkey, curve)))
            return type;
    }
    return std::nullopt;
}

namespace {

/**
 * A public key, used through OpenSSL.
 */
struct PublicKey : crypto::PublicKey
{
    /**
     * Only ever a public key, never a key pair: a `PublicKey` is shared
     * freely, so it must not keep any private key alive.
     */
    openssl::EVPPKey publicKey;

    KeyType keyType;

    KeyType getKeyType() const override
    {
        return keyType;
    }

    Bytes render() const override
    {
        return getKeyType() == KeyType::Ed25519 ? rawEd25519PublicKey(*publicKey) : toDER();
    }

    Bytes toDER() const override
    {
        return derEncode(::i2d_PUBKEY, *publicKey);
    }

    bool verifyDetached(std::string_view data, const Signature & sig) const override;

    bool isNormalised(const Signature & sig) const override
    {
        return !ecdsaCurveName(keyType) || tryEcdsaLowS(*publicKey, sig.sig) == sig.sig;
    }

    explicit PublicKey(openssl::EVPPKey publicKey)
        : publicKey(std::move(publicKey))
        , keyType(keyTypeOf(*this->publicKey).value())
    {
    }
};

bool PublicKey::verifyDetached(std::string_view data, const Signature & sig) const
{
    using namespace nix::crypto;

    /* The signature may well be fine, but for some other type of key. */
    if (auto size = signatureBytes(keyType); size && sig.sig.size() != *size)
        return false;
    auto mdctx = openssl::EVPMdCtx(::EVP_MD_CTX_new());
    if (!mdctx)
        throw OpenSSLError("creating an EVP_MD_CTX: %s");
    if (::EVP_DigestVerifyInit_ex(mdctx.get(), nullptr, digestName(keyType), nullptr, nullptr, publicKey.get(), nullptr)
        != 1)
        throw OpenSSLError("initialising a signature verification context: %s");
    int res = ::EVP_DigestVerify(
        mdctx.get(),
        reinterpret_cast<const unsigned char *>(sig.sig.data()),
        sig.sig.size(),
        reinterpret_cast<const unsigned char *>(data.data()),
        data.size());
    /* 1 means the signature matches, 0 - doesn't match. -1 if something went seriously wrong.
       TODO: Reconsider whether returning false on non 0 or 1 results makes sense. */
    if (res == 1)
        return true;
    /* Do not leave behind what was wrong with it for some later, unrelated
       error to report. */
    ::ERR_clear_error();
    return false;
}

/**
 * A signer whose secret key is held in this machine's RAM, and
 * used through OpenSSL.
 */
struct SecretKey : crypto::SecretKey
{
    openssl::EVPPKey keyPair;

    /**
     * Separate from `keyPair`, so that it does not keep the private key
     * alive.
     */
    ref<const PublicKey> publicKey;

    SecretKey(openssl::EVPPKey keyPair)
        : keyPair(std::move(keyPair))
        , publicKey(make_ref<PublicKey>(publicPart(*this->keyPair)))
    {
    }

    Signature signDetached(std::string_view data) const override;

    ref<const crypto::PublicKey> getPublicKey() const override
    {
        return publicKey;
    }

    /**
     * Only for Ed25519.
     */
    Bytes rawEd25519() const;

    Bytes render() const override
    {
        return getKeyType() == KeyType::Ed25519 ? rawEd25519() : toDER();
    }

    Bytes toDER() const override
    {
        return derEncode(::i2d_PrivateKey, *keyPair);
    }

    KeyType getKeyType() const override
    {
        return publicKey->getKeyType();
    }
};

Signature SecretKey::signDetached(std::string_view data) const
{
    using namespace nix::crypto;

    auto mdctx = openssl::EVPMdCtx(::EVP_MD_CTX_new());
    if (!mdctx)
        throw OpenSSLError("creating an EVP_MD_CTX: %s");
    /* ML-DSA and ECDSA signatures are randomised by default. Ask for the
       deterministic variants (for ECDSA, that is
       [RFC 6979](https://www.rfc-editor.org/rfc/rfc6979)), since Ed25519
       is deterministic too, and signing something again should not add
       another signature to it. Ed25519 has neither parameter. */
    int deterministic = 1;
    unsigned int nonceType = 1;
    std::array params{
        ecdsaCurveName(getKeyType()) ? ::OSSL_PARAM_construct_uint(OSSL_SIGNATURE_PARAM_NONCE_TYPE, &nonceType)
                                     : ::OSSL_PARAM_construct_int(OSSL_SIGNATURE_PARAM_DETERMINISTIC, &deterministic),
        ::OSSL_PARAM_construct_end(),
    };
    if (::EVP_DigestSignInit_ex(
            mdctx.get(),
            nullptr,
            digestName(getKeyType()),
            nullptr,
            nullptr,
            keyPair.get(),
            getKeyType() == KeyType::Ed25519 ? nullptr : params.data())
        != 1)
        throw OpenSSLError("initialising a signing context: %s");
    /* The maximum size, for ECDSA. */
    Bytes sig(::EVP_PKEY_get_size(keyPair.get()));
    std::size_t sigLen = sig.size();
    if (::EVP_DigestSign(
            mdctx.get(),
            reinterpret_cast<unsigned char *>(sig.data()),
            &sigLen,
            reinterpret_cast<const unsigned char *>(data.data()),
            data.size())
        != 1)
        throw OpenSSLError("failed to create %s signature: %s", key_type::print(getKeyType()));
    sig.resize(sigLen);
    assert(sigLen == signatureBytes(getKeyType()).value_or(sigLen)); /* Sanity check. */
    if (ecdsaCurveName(getKeyType()))
        sig = ecdsaLowS(*keyPair, std::move(sig));
    return Signature{.sig = std::move(sig)};
}

Bytes SecretKey::rawEd25519() const
{
    std::array<unsigned char, ed25519SeedBytes> seed;
    std::size_t seedLen = seed.size();
    if (::EVP_PKEY_get_raw_private_key(keyPair.get(), seed.data(), &seedLen) != 1)
        throw OpenSSLError("extracting the secret ed25519 key: %s");
    assert(seedLen == seed.size()); /* Sanity check. */
    /* libsodium stored the public key in the second 32 byte chunk of the
       "secret" key, so that is the format we use too. */
    auto res = to_owned(std::as_bytes(std::span{seed}).first(seedLen));
    auto publicKey = rawEd25519PublicKey(*keyPair);
    res.insert(res.end(), publicKey.begin(), publicKey.end());
    return res;
}

} // namespace

/**
 * @return the key in `der`, or a null pointer if `der` is not a key in
 * the form that `d2i` and `i2d` read and write.
 *
 * @param what what sort of key it is, for error messages.
 */
static EVPPKey parseDERKey(
    std::string_view what,
    ::EVP_PKEY * (*d2i)(::EVP_PKEY **, const unsigned char **, long),
    int (*i2d)(const ::EVP_PKEY *, unsigned char **),
    BytesView der)
{
    auto p = reinterpret_cast<const unsigned char *>(der.data());
    auto key = EVPPKey(d2i(nullptr, &p, der.size()));
    /* `d2i` also accepts BER, and stops after the key, so insist on
       exactly its DER encoding. */
    if (!key || !std::ranges::equal(derEncode(i2d, *key), der)) {
        ::ERR_clear_error();
        return nullptr;
    }
    if (!keyTypeOf(*key))
        throw Error("%s is for an unsupported algorithm '%s'", Uncolored(what), ::EVP_PKEY_get0_type_name(key.get()));
    return key;
}

} // namespace nix::openssl

namespace nix::crypto {

ref<const PublicKey> PublicKey::make(KeyType type, BytesView key)
{
    switch (type) {
    case KeyType::Ed25519: {
        if (key.size() != ed25519PublicKeyBytes)
            throw Error("public key is not valid");
        auto publicKey = openssl::EVPPKey(
            ::EVP_PKEY_new_raw_public_key(
                EVP_PKEY_ED25519, nullptr, reinterpret_cast<const unsigned char *>(key.data()), key.size()));
        if (!publicKey)
            throw OpenSSLError("public key is not valid: %s");
        return make_ref<openssl::PublicKey>(std::move(publicKey));
    }
    case KeyType::MLDSA44:
    case KeyType::MLDSA65:
    case KeyType::MLDSA87: {
        auto publicKey = openssl::EVPPKey(
            ::EVP_PKEY_new_raw_public_key_ex(
                nullptr,
                openssl::algorithmName(type),
                nullptr,
                reinterpret_cast<const unsigned char *>(key.data()),
                key.size()));
        if (!publicKey)
            throw OpenSSLError("public key is not valid: %s");
        return make_ref<openssl::PublicKey>(std::move(publicKey));
    }
    case KeyType::ECDSAP384:
    case KeyType::ECDSAP521:
        throw Error("making %s keys from raw bytes is not supported", key_type::print(type));
    default:
        unreachable();
    }
}

std::unique_ptr<SecretKey> SecretKey::make(KeyType type, BytesView secretKey)
{
    switch (type) {
    case KeyType::Ed25519: {
        if (secretKey.size() != ed25519SecretKeyBytes)
            throw Error("secret key is not valid");
        auto keyPair = openssl::EVPPKey(
            ::EVP_PKEY_new_raw_private_key(
                EVP_PKEY_ED25519,
                nullptr,
                reinterpret_cast<const unsigned char *>(secretKey.data()),
                ed25519SeedBytes));
        if (!keyPair)
            throw OpenSSLError("secret key is not valid: %s");
        /* libsodium stored the public key in the second 32 byte chunk of the
           "secret" key. Check that it is the one belonging to the seed:
           signing with a mismatched public key can leak the private key, see
           https://arxiv.org/abs/2308.15009. */
        if (!std::ranges::equal(openssl::rawEd25519PublicKey(*keyPair), secretKey.subspan(ed25519SeedBytes)))
            throw Error("secret key is not valid: its public key part does not match its seed");
        return std::make_unique<openssl::SecretKey>(std::move(keyPair));
    }
    case KeyType::MLDSA44:
    case KeyType::MLDSA65:
    case KeyType::MLDSA87: {
        auto keyPair = openssl::EVPPKey(
            ::EVP_PKEY_new_raw_private_key_ex(
                nullptr,
                openssl::algorithmName(type),
                nullptr,
                reinterpret_cast<const unsigned char *>(secretKey.data()),
                secretKey.size()));
        if (!keyPair)
            throw OpenSSLError("secret key is not valid: %s");
        return std::make_unique<openssl::SecretKey>(std::move(keyPair));
    }
    case KeyType::ECDSAP384:
    case KeyType::ECDSAP521:
        throw Error("making %s keys from raw bytes is not supported", key_type::print(type));
    default:
        unreachable();
    }
}

/**
 * Parse `bytes` in either of its two forms: the legacy one, which only
 * holds Ed25519, or DER.
 *
 * @tparam T something nullable. `parseLegacy` and `parseDER` return
 * null if `bytes` is not in their form at all, and throw if it is but
 * there is something else wrong with it.
 *
 * @param what what is being parsed, for error messages, like the
 * descriptions of its two forms.
 *
 * @return never null: exactly one of the forms must parse.
 */
template<typename T>
static T parseEitherForm(
    std::string_view what,
    std::string_view legacyForm,
    std::string_view derForm,
    BytesView bytes,
    auto && parseLegacy,
    auto && parseDER)
{
    /* Always try both, rather than going by the length: something in DER
       can happen to be as long as the legacy form. */
    T der = parseDER(bytes);
    T legacy{};
    try {
        legacy = parseLegacy(bytes);
    } catch (Error &) {
        if (!der)
            throw;
    }
    if (legacy && der)
        throw Error(
            "%s is ambiguous: it is both %s and %s", Uncolored(what), Uncolored(legacyForm), Uncolored(derForm));
    if (legacy)
        return legacy;
    if (der)
        return der;
    throw Error("%s is not valid: it is neither %s nor %s", Uncolored(what), Uncolored(legacyForm), Uncolored(derForm));
}

ref<const PublicKey> PublicKey::parse(BytesView key)
{
    using Res = std::optional<ref<const PublicKey>>;

    return *parseEitherForm<Res>(
        "public key",
        "a raw Ed25519 key",
        "a DER `SubjectPublicKeyInfo`",
        key,
        [](BytesView key) -> Res {
            if (key.size() != ed25519PublicKeyBytes)
                return std::nullopt;
            return make(KeyType::Ed25519, key);
        },
        [](BytesView key) -> Res {
            auto publicKey = openssl::parseDERKey("public key", ::d2i_PUBKEY, ::i2d_PUBKEY, key);
            if (!publicKey)
                return std::nullopt;
            return make_ref<openssl::PublicKey>(std::move(publicKey));
        });
}

std::unique_ptr<SecretKey> SecretKey::parse(BytesView secretKey)
{
    using Res = std::unique_ptr<SecretKey>;

    return parseEitherForm<Res>(
        "secret key",
        "a raw Ed25519 key",
        "a DER private key",
        secretKey,
        [](BytesView secretKey) -> Res {
            if (secretKey.size() != ed25519SecretKeyBytes)
                return nullptr;
            return make(KeyType::Ed25519, secretKey);
        },
        [](BytesView secretKey) -> Res {
            auto keyPair = openssl::parseDERKey("secret key", ::d2i_AutoPrivateKey, ::i2d_PrivateKey, secretKey);
            if (!keyPair)
                return nullptr;
            return std::make_unique<openssl::SecretKey>(std::move(keyPair));
        });
}

std::unique_ptr<SecretKey> SecretKey::generate(KeyType type)
{
    auto name = openssl::algorithmName(type);
    auto pctx = openssl::EVPPKeyCtx(::EVP_PKEY_CTX_new_from_name(nullptr, name, nullptr));
    if (!pctx)
        throw OpenSSLError("creating an EVP_PKEY_CTX for '%s': %s", name);
    if (::EVP_PKEY_keygen_init(pctx.get()) != 1)
        throw OpenSSLError("setting up EVP_PKEY_CTX for key generation: %s");
    if (auto curve = openssl::ecdsaCurveName(type); curve && ::EVP_PKEY_CTX_set_group_name(pctx.get(), curve) != 1)
        throw OpenSSLError("choosing the curve for key generation: %s");
    openssl::EVPPKey keyPair;
    if (::EVP_PKEY_generate(pctx.get(), Setter(keyPair)) != 1)
        throw OpenSSLError("generating an %s key pair: %s", key_type::print(type));
    assert(keyPair); /* Sanity check. */
    return std::make_unique<openssl::SecretKey>(std::move(keyPair));
}

} // namespace nix::crypto

namespace nlohmann {

void adl_serializer<nix::crypto::Signature>::to_json(json & j, const nix::crypto::Signature & sig)
{
    j = nix::base64::encode(sig.sig);
}

nix::crypto::Signature adl_serializer<nix::crypto::Signature>::from_json(const json & j)
{
    using namespace nix;
    using namespace nix::crypto;

    return Signature{.sig = to_owned(as_bytes(base64::decode(getString(j))))};
}

} // namespace nlohmann
