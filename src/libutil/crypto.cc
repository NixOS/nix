#include "nix/util/crypto/local-signer.hh"
#include "nix/util/error.hh"
#include "nix/util/base-n.hh"
#include "nix/util/json-utils.hh"

#include "openssl-private.hh"

#include <array>
#include <cassert>

#include <nlohmann/json.hpp>

namespace nix::crypto {

void Signer::anchor() {}

void LocalSigner::anchor() {}

/* crypto_sign_SEEDBYTES, size of the private key. */
static constexpr std::size_t ed25519SeedBytes = 32;

/* crypto_sign_PUBLICKEYBYTES, size of the public key. */
static constexpr std::size_t ed25519PublicKeyBytes = 32;

/* crypto_sign_SECRETKEYBYTES, 32 bytes is the seed and 32 is the public key. */
static constexpr std::size_t ed25519SecretKeyBytes = ed25519SeedBytes + ed25519PublicKeyBytes;

/* crypto_sign_BYTES, size of the ed25519 signature. */
static constexpr std::size_t ed25519SignatureBytes = 64;

namespace {

/**
 * A signer whose Ed25519 secret key is held in this machine's RAM, and
 * used through OpenSSL.
 */
struct OpenSSLSigner : LocalSigner
{
    /**
     * The raw secret key bytes: the 32-byte seed followed by the
     * 32-byte public key.
     */
    std::string key;

    PublicKey publicKey;

    OpenSSLSigner(std::string key)
        : key(std::move(key))
        /* libsodium stored the public key in the second 32 byte chunk of the "secret"
           key. Just grab it from there like libsodium used to do. */
        , publicKey(PublicKey::fromRaw(this->key.substr(ed25519SeedBytes)))
    {
    }

    Signature signDetached(std::string_view data) const override;

    const PublicKey & getPublicKey() const override
    {
        return publicKey;
    }

    std::string rawSecretKey() const override
    {
        return key;
    }
};

Signature OpenSSLSigner::signDetached(std::string_view data) const
{
    assert(key.size() == ed25519SecretKeyBytes); /* Sanity check. */
    /* TODO: Store the PKEY in the signer instead of creating the object anew
       each time. */
    auto pkey = openssl::EVPPKey(
        ::EVP_PKEY_new_raw_private_key(
            EVP_PKEY_ED25519, nullptr, reinterpret_cast<const unsigned char *>(key.data()), ed25519SeedBytes));
    if (!pkey)
        throw OpenSSLError("secret key is not valid: %s");
    auto mdctx = openssl::EVPMdCtx(::EVP_MD_CTX_new());
    if (!mdctx)
        throw OpenSSLError("creating an EVP_MD_CTX: %s");
    if (::EVP_DigestSignInit(mdctx.get(), nullptr, nullptr, nullptr, pkey.get()) != 1)
        throw OpenSSLError("initialising a signing context: %s");
    std::array<unsigned char, ed25519SignatureBytes> sig;
    std::size_t sigLen = sig.size();
    if (::EVP_DigestSign(
            mdctx.get(), sig.data(), &sigLen, reinterpret_cast<const unsigned char *>(data.data()), data.size())
        != 1)
        throw OpenSSLError("failed to create ed25519 signature: %s");
    assert(sigLen == sig.size()); /* Sanity check. */
    return Signature::fromEd25519(std::string(reinterpret_cast<const char *>(sig.data()), sigLen));
}

} // namespace

std::unique_ptr<LocalSigner> LocalSigner::make(std::string secretKey)
{
    /* TODO: Check that the public key part stored in the second 32 byte chunk actually corresponds
       to the private key. */
    if (secretKey.size() != ed25519SecretKeyBytes)
        throw Error("secret key is not valid");
    return std::make_unique<OpenSSLSigner>(std::move(secretKey));
}

std::unique_ptr<LocalSigner> LocalSigner::generate()
{
    auto pctx = openssl::EVPPKeyCtx(::EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr));
    if (!pctx)
        throw OpenSSLError("creating an EVP_PKEY_CTX: %s");
    if (::EVP_PKEY_keygen_init(pctx.get()) != 1)
        throw OpenSSLError("setting up EVP_PKEY_CTX for key generation: %s");
    openssl::EVPPKey pkey;
    if (::EVP_PKEY_keygen(pctx.get(), Setter(pkey)) != 1)
        throw OpenSSLError("generating an ed25519 key pair: %s");
    assert(pkey); /* Sanity check. */
    std::array<unsigned char, ed25519SecretKeyBytes> sk;
    std::size_t skLen = ed25519SeedBytes;
    if (::EVP_PKEY_get_raw_private_key(pkey.get(), sk.data(), &skLen) != 1)
        throw OpenSSLError("extracting the secret ed25519 key: %s");
    assert(skLen == ed25519SeedBytes); /* Sanity check. */
    std::size_t pkLen = ed25519PublicKeyBytes;
    if (::EVP_PKEY_get_raw_public_key(pkey.get(), sk.data() + skLen, &pkLen) != 1)
        throw OpenSSLError("extracting the public ed25519 key: %s");
    assert(pkLen == ed25519PublicKeyBytes); /* Sanity check. */
    return make(std::string(reinterpret_cast<const char *>(sk.data()), sk.size()));
}

PublicKey PublicKey::fromRaw(std::string key)
{
    if (key.size() != ed25519PublicKeyBytes)
        throw Error("public key is not valid");
    return PublicKey(std::move(key));
}

bool PublicKey::verifyDetached(std::string_view data, const Signature & sig) const
{
    if (sig.sig.size() != ed25519SignatureBytes)
        throw Error("signature is not valid");
    /* TODO: Make the Secret/Public keys have virtual methods and store the PKEY in the derived
       class directly instead of creating the object anew each time. */
    auto pkey = openssl::EVPPKey(
        ::EVP_PKEY_new_raw_public_key(
            EVP_PKEY_ED25519, nullptr, reinterpret_cast<const unsigned char *>(key.data()), ed25519PublicKeyBytes));
    assert(pkey); /* Sanity check. */
    auto mdctx = openssl::EVPMdCtx(::EVP_MD_CTX_new());
    if (!mdctx)
        throw OpenSSLError("creating an EVP_MD_CTX: %s");
    if (::EVP_DigestVerifyInit(mdctx.get(), nullptr, nullptr, nullptr, pkey.get()) != 1)
        throw OpenSSLError("initialising a signature verification context: %s");
    int res = ::EVP_DigestVerify(
        mdctx.get(),
        reinterpret_cast<const unsigned char *>(sig.sig.data()),
        ed25519SignatureBytes,
        reinterpret_cast<const unsigned char *>(data.data()),
        data.size());
    /* 1 means the signature matches, 0 - doesn't match. -1 if something went seriously wrong.
       TODO: Reconsider whether returning false on non 0 or 1 results makes sense. */
    return res == 1;
}

} // namespace nix::crypto

namespace nlohmann {

void adl_serializer<nix::crypto::Signature>::to_json(json & j, const nix::crypto::Signature & sig)
{
    j = nix::base64::encode(std::as_bytes(std::span<const char>{sig.sig}));
}

nix::crypto::Signature adl_serializer<nix::crypto::Signature>::from_json(const json & j)
{
    return nix::crypto::Signature::fromEd25519(nix::base64::decode(nix::getString(j)));
}

} // namespace nlohmann
