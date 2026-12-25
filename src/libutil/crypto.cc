#include "nix/util/crypto/secret-key.hh"
#include "nix/util/base-n.hh"
#include "nix/util/error.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include "openssl-private.hh"

#include <openssl/asn1t.h>
#include <openssl/x509.h>

#include <algorithm>
#include <array>
#include <cassert>

#include <nlohmann/json.hpp>

namespace nix::crypto {

Signature Signature::fromEd25519(Bytes sig)
{
    return Signature{
        .algorithm = key_type::oid(KeyType::Ed25519),
        .sig = std::move(sig),
    };
}

namespace {

/**
 * The DER form of a signature: its X.509 `AlgorithmIdentifier` and
 * `signatureValue` together, in a `SEQUENCE`.
 */
struct Asn1Signature
{
    X509_ALGOR * algorithm;
    ASN1_BIT_STRING * value;
};

ASN1_SEQUENCE(Asn1Signature) =
    {
        ASN1_SIMPLE(Asn1Signature, algorithm, X509_ALGOR),
        ASN1_SIMPLE(Asn1Signature, value, ASN1_BIT_STRING),
} ASN1_SEQUENCE_END(Asn1Signature)

        IMPLEMENT_ASN1_FUNCTIONS(Asn1Signature)

            using OwnedAsn1Signature = std::unique_ptr<Asn1Signature, Deleter<Asn1Signature_free>>;

} // namespace

static Bytes encode(const Asn1Signature & s)
{
    unsigned char * der = nullptr;
    int len = i2d_Asn1Signature(&s, &der);
    if (len < 0)
        throw OpenSSLError("encoding a signature as DER: %s");
    Bytes res(reinterpret_cast<const std::byte *>(der), reinterpret_cast<const std::byte *>(der) + len);
    ::OPENSSL_free(der);
    return res;
}

static Oid toOid(const ASN1_OBJECT & obj)
{
    /* `1` means numeric form, never a name. */
    int len = ::OBJ_obj2txt(nullptr, 0, &obj, 1);
    if (len <= 0)
        throw FormatError("invalid OID in DER-encoded signature");
    std::string s(len, '\0');
    ::OBJ_obj2txt(s.data(), len + 1, &obj, 1);
    return Oid::parse(s);
}

Bytes Signature::toDER() const
{
    auto s = OwnedAsn1Signature(Asn1Signature_new());
    if (!s)
        throw OpenSSLError("allocating a signature: %s");

    /* `1` means numeric form, never a name. */
    auto oid = openssl::ASN1Object(::OBJ_txt2obj(algorithm.to_string().c_str(), 1));
    if (!oid)
        throw OpenSSLError("encoding OID '%s': %s", algorithm.to_string());
    /* No parameters. This takes ownership of the OID. */
    if (::X509_ALGOR_set0(s->algorithm, oid.get(), V_ASN1_UNDEF, nullptr) != 1)
        throw OpenSSLError("setting the signature algorithm: %s");
    oid.release();

    if (::ASN1_STRING_set(s->value, sig.data(), sig.size()) != 1)
        throw OpenSSLError("setting the signature value: %s");
    /* The value is whole bytes. Without saying so, OpenSSL would count
       the trailing zero bits of the last byte as unused. */
    s->value->flags = (s->value->flags & ~0x07) | ASN1_STRING_FLAG_BITS_LEFT;

    return encode(*s);
}

Signature Signature::parseDER(BytesView der)
{
    try {
        auto p = reinterpret_cast<const unsigned char *>(der.data());
        auto s = OwnedAsn1Signature(d2i_Asn1Signature(nullptr, &p, der.size()));
        if (!s) {
            ::ERR_clear_error();
            throw FormatError("not a DER-encoded signature");
        }
        /* `d2i` also accepts BER, and stops after the signature, so
           insist on exactly its DER encoding. */
        if (!std::ranges::equal(encode(*s), der))
            throw FormatError("not in DER form, or followed by other data");

        const ASN1_OBJECT * oid;
        int parametersType;
        ::X509_ALGOR_get0(&oid, &parametersType, nullptr, s->algorithm);
        if (parametersType != V_ASN1_UNDEF)
            throw FormatError("signature algorithm parameters are not supported");

        if (s->value->flags & 0x07)
            throw FormatError("signature value is not a whole number of bytes");

        return Signature{
            .algorithm = toOid(*oid),
            .sig = to_owned(
                BytesView{
                    reinterpret_cast<const std::byte *>(::ASN1_STRING_get0_data(s->value)),
                    static_cast<std::size_t>(::ASN1_STRING_length(s->value)),
                }),
        };
    } catch (Error & e) {
        e.addTrace({}, "while parsing a DER-encoded signature");
        throw;
    }
}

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

} // namespace nix::crypto

namespace nix::openssl {

using crypto::ed25519PublicKeyBytes;
using crypto::ed25519SeedBytes;
using crypto::ed25519SignatureBytes;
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
 * @return the type of `pkey`, or `std::nullopt` if it is not one we
 * support.
 */
static std::optional<KeyType> keyTypeOf(::EVP_PKEY & pkey)
{
    if (::EVP_PKEY_is_a(&pkey, "ED25519") == 1)
        return KeyType::Ed25519;
    return std::nullopt;
}

namespace {

/**
 * An Ed25519 public key, used through OpenSSL.
 */
struct PublicKey : crypto::PublicKey
{
    /**
     * Only ever a public key, never a key pair: a `PublicKey` is shared
     * freely, so it must not keep any private key alive.
     */
    openssl::EVPPKey publicKey;

    KeyType getKeyType() const override
    {
        return KeyType::Ed25519;
    }

    Bytes raw() const
    {
        return rawEd25519PublicKey(*publicKey);
    }

    Bytes render() const override
    {
        return getKeyType() == KeyType::Ed25519 ? raw() : toDER();
    }

    Bytes toDER() const override
    {
        return derEncode(::i2d_PUBKEY, *publicKey);
    }

    bool verifyDetached(std::string_view data, const Signature & sig) const override;

    explicit PublicKey(openssl::EVPPKey publicKey)
        : publicKey(std::move(publicKey))
    {
    }
};

bool PublicKey::verifyDetached(std::string_view data, const Signature & sig) const
{
    if (sig.algorithm != crypto::key_type::oid(getKeyType()))
        return false;
    if (sig.sig.size() != ed25519SignatureBytes)
        throw Error("signature is not valid");
    auto mdctx = openssl::EVPMdCtx(::EVP_MD_CTX_new());
    if (!mdctx)
        throw OpenSSLError("creating an EVP_MD_CTX: %s");
    if (::EVP_DigestVerifyInit(mdctx.get(), nullptr, nullptr, nullptr, publicKey.get()) != 1)
        throw OpenSSLError("initialising a signature verification context: %s");
    int res = ::EVP_DigestVerify(
        mdctx.get(),
        reinterpret_cast<const unsigned char *>(sig.sig.data()),
        sig.sig.size(),
        reinterpret_cast<const unsigned char *>(data.data()),
        data.size());
    /* 1 means the signature matches, 0 - doesn't match. -1 if something went seriously wrong.
       TODO: Reconsider whether returning false on non 0 or 1 results makes sense. */
    return res == 1;
}

/**
 * A signer whose Ed25519 secret key is held in this machine's RAM, and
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

    Bytes raw() const;

    Bytes render() const override
    {
        return getKeyType() == KeyType::Ed25519 ? raw() : toDER();
    }

    Bytes toDER() const override
    {
        return derEncode(::i2d_PrivateKey, *keyPair);
    }

    KeyType getKeyType() const override
    {
        return KeyType::Ed25519;
    }
};

Signature SecretKey::signDetached(std::string_view data) const
{
    auto mdctx = openssl::EVPMdCtx(::EVP_MD_CTX_new());
    if (!mdctx)
        throw OpenSSLError("creating an EVP_MD_CTX: %s");
    if (::EVP_DigestSignInit(mdctx.get(), nullptr, nullptr, nullptr, keyPair.get()) != 1)
        throw OpenSSLError("initialising a signing context: %s");
    std::array<unsigned char, ed25519SignatureBytes> sig;
    std::size_t sigLen = sig.size();
    if (::EVP_DigestSign(
            mdctx.get(), sig.data(), &sigLen, reinterpret_cast<const unsigned char *>(data.data()), data.size())
        != 1)
        throw OpenSSLError("failed to create ed25519 signature: %s");
    assert(sigLen == sig.size()); /* Sanity check. */
    return Signature::fromEd25519(to_owned(std::as_bytes(std::span{sig}).first(sigLen)));
}

Bytes SecretKey::raw() const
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
    std::size_t legacySize,
    auto && parseLegacy,
    auto && parseDER)
{
    /* Always try both, rather than going by the length: something in DER
       can happen to be as long as the legacy form. */
    T der = parseDER(bytes);
    T legacy{};
    if (bytes.size() == legacySize) {
        try {
            legacy = parseLegacy(bytes);
        } catch (Error &) {
            if (!der)
                throw;
        }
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
        ed25519PublicKeyBytes,
        [](BytesView key) -> Res { return make(KeyType::Ed25519, key); },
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
        "a DER PKCS#8 `PrivateKeyInfo`",
        secretKey,
        ed25519SecretKeyBytes,
        [](BytesView secretKey) -> Res { return make(KeyType::Ed25519, secretKey); },
        [](BytesView secretKey) -> Res {
            auto keyPair = openssl::parseDERKey("secret key", ::d2i_AutoPrivateKey, ::i2d_PrivateKey, secretKey);
            if (!keyPair)
                return nullptr;
            return std::make_unique<openssl::SecretKey>(std::move(keyPair));
        });
}

Signature Signature::parse(BytesView sig)
{
    using Res = std::optional<Signature>;

    return *parseEitherForm<Res>(
        "signature",
        "a raw Ed25519 signature",
        "DER",
        sig,
        ed25519SignatureBytes,
        [](BytesView sig) -> Res { return fromEd25519(to_owned(sig)); },
        [](BytesView sig) -> Res {
            try {
                return parseDER(sig);
            } catch (Error &) {
                return std::nullopt;
            }
        });
}

Bytes Signature::render() const
{
    return algorithm == key_type::oid(KeyType::Ed25519) ? sig : toDER();
}

std::unique_ptr<SecretKey> SecretKey::generate(KeyType type)
{
    switch (type) {
    case KeyType::Ed25519: {
        auto pctx = openssl::EVPPKeyCtx(::EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr));
        if (!pctx)
            throw OpenSSLError("creating an EVP_PKEY_CTX: %s");
        if (::EVP_PKEY_keygen_init(pctx.get()) != 1)
            throw OpenSSLError("setting up EVP_PKEY_CTX for key generation: %s");
        openssl::EVPPKey keyPair;
        if (::EVP_PKEY_keygen(pctx.get(), Setter(keyPair)) != 1)
            throw OpenSSLError("generating an ed25519 key pair: %s");
        assert(keyPair); /* Sanity check. */
        return std::make_unique<openssl::SecretKey>(std::move(keyPair));
    }
    default:
        unreachable();
    }
}

} // namespace nix::crypto

namespace nlohmann {

void adl_serializer<nix::crypto::Signature>::to_json(json & j, const nix::crypto::Signature & sig)
{
    j = nix::base64::encode(sig.toDER());
}

nix::crypto::Signature adl_serializer<nix::crypto::Signature>::from_json(const json & j)
{
    using namespace nix;
    using namespace nix::crypto;

    return Signature::parseDER(as_bytes(base64::decode(getString(j))));
}

} // namespace nlohmann
