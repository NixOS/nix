#include "nix/util/crypto/secret-key.hh"
#include "nix/util/base-n.hh"
#include "nix/util/error.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include "openssl-private.hh"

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

void Signer::anchor() {}

void SecretKey::anchor() {}

void PublicKey::anchor() {}

bool PublicKey::operator==(const PublicKey & other) const
{
    return getKeyType() == other.getKeyType() && render() == other.render();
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

    Bytes render() const override
    {
        return rawEd25519PublicKey(*publicKey);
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

    Bytes render() const override;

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

Bytes SecretKey::render() const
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
    /* This form does not say what the algorithm is, so it can only hold
       the one there was before. */
    if (sig.algorithm != nix::crypto::key_type::oid(nix::crypto::KeyType::Ed25519))
        throw nix::Error("cannot write a signature for the algorithm with OID '%s' as JSON", sig.algorithm.to_string());
    j = nix::base64::encode(sig.sig);
}

nix::crypto::Signature adl_serializer<nix::crypto::Signature>::from_json(const json & j)
{
    return nix::crypto::Signature::fromEd25519(nix::to_owned(nix::as_bytes(nix::base64::decode(nix::getString(j)))));
}

} // namespace nlohmann
