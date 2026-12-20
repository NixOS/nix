#include "nix/util/crypto/signer.hh"
#include "nix/util/base-n.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/split.hh"
#include "nix/util/util.hh"

#include "openssl-private.hh"

#include <nlohmann/json.hpp>

#include <ranges>

namespace nix::crypto {

/**
 * Parse a colon-separated string where the second part is Base64-encoded.
 *
 * @param s The string to parse in the format `<name>:<base64-data>`.
 * @param typeName Name of the type being parsed (for error messages).
 * @return A pair of (name, decoded-data).
 */
static std::pair<std::string, std::string> parseColonBase64(std::string_view s, std::string_view typeName)
{
    auto name = splitPrefixTo(s, ':');
    if (!name || name->empty())
        throw FormatError("%s is corrupt", Uncolored(typeName));

    auto data = base64::decode(s);
    if (s.empty() || data.empty())
        throw FormatError("%s is corrupt", Uncolored(typeName));

    return {std::string(*name), std::move(data)};
}

/**
 * Serialize a name and data to a colon-separated string with Base64 encoding.
 *
 * @param name The name part.
 * @param data The raw data to be Base64-encoded.
 * @return A string in the format `<name>:<base64-data>`.
 */
static std::string serializeColonBase64(std::string_view name, std::string_view data)
{
    return concatStrings(name, ":", base64::encode(std::as_bytes(std::span(data.data(), data.size()))));
}

Signature Signature::parse(std::string_view s)
{
    auto [keyName, sig] = parseColonBase64(s, "signature");
    return Signature{
        .keyName = std::move(keyName),
        .sig = std::move(sig),
    };
}

std::string Signature::to_string() const
{
    return serializeColonBase64(keyName, sig);
}

template<typename Container>
std::set<Signature> Signature::parseMany(const Container & sigStrs)
{
    auto parsed = sigStrs | std::views::transform([](const auto & s) { return Signature::parse(s); });
    return std::set<Signature>(parsed.begin(), parsed.end());
}

template std::set<Signature> Signature::parseMany(const Strings &);
template std::set<Signature> Signature::parseMany(const StringSet &);

Strings Signature::toStrings(const std::set<Signature> & sigs)
{
    Strings res;
    for (const auto & sig : sigs) {
        res.push_back(sig.to_string());
    }

    return res;
}

/**
 * Parse a key in the format `<name>:<key-in-base64>`.
 *
 * @param sensitiveValue Avoid displaying the raw Base64 in error
 * messages to avoid leaking private keys.
 */
static std::pair<std::string, std::string> parseKey(std::string_view s, bool sensitiveValue)
{
    std::string name;
    try {
        auto [parsedName, key] = parseColonBase64(s, "key");
        name = std::move(parsedName);
        return {name, std::move(key)};
    } catch (Error & e) {
        std::string extra;
        if (!sensitiveValue)
            extra = fmt(" with raw value '%s'", s);
        e.addTrace({}, "while decoding key named '%s'%s", name, extra);
        throw;
    }
}

std::string SecretKey::to_string() const
{
    return serializeColonBase64(name, key);
}

std::string PublicKey::to_string() const
{
    return serializeColonBase64(name, key);
}

/* crypto_sign_SEEDBYTES, size of the private key. */
static constexpr std::size_t ed25519SeedBytes = 32;

/* crypto_sign_PUBLICKEYBYTES, size of the public key. */
static constexpr std::size_t ed25519PublicKeyBytes = 32;

/* crypto_sign_SECRETKEYBYTES, 32 bytes is the seed and 32 is the public key. */
static constexpr std::size_t ed25519SecretKeyBytes = ed25519SeedBytes + ed25519PublicKeyBytes;

/* crypto_sign_BYTES, size of the ed25519 signature. */
static constexpr std::size_t ed25519SignatureBytes = 64;

SecretKey::SecretKey(std::string_view s)
{
    std::tie(name, key) = parseKey(s, true);
    /* TODO: Check that the public key part stored in the second 32 byte chunk actually corresponds
       to the private key. */
    if (key.size() != ed25519SecretKeyBytes)
        throw Error("secret key is not valid");
}

Signature SecretKey::signDetached(std::string_view data) const
{
    assert(key.size() == ed25519SecretKeyBytes); /* Sanity check. */
    /* TODO: Make the Secret/Public keys have virtual methods and store the PKEY in the derived
       class directly instead of creating the object anew each time. */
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
    return Signature{
        .keyName = name,
        .sig = std::string(reinterpret_cast<const char *>(sig.data()), sigLen),
    };
}

PublicKey SecretKey::toPublicKey() const
{
    /* libsodium stored the public key in the second 32 byte chunk of the "secret"
       key. Just grab it from there like libsodium used to do. */
    return PublicKey(name, key.substr(ed25519SeedBytes));
}

SecretKey SecretKey::generate(std::string_view name)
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
    return SecretKey(name, std::string(reinterpret_cast<const char *>(sk.data()), sk.size()));
}

PublicKey::PublicKey(std::string_view s)
{
    std::tie(name, key) = parseKey(s, false);
    if (key.size() != ed25519PublicKeyBytes)
        throw Error("public key is not valid");
}

bool PublicKey::verifyDetached(std::string_view data, const Signature & sig) const
{
    if (sig.keyName != name)
        return false;

    return verifyDetachedAnon(data, sig);
}

bool PublicKey::verifyDetachedAnon(std::string_view data, const Signature & sig) const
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

bool verifyDetached(std::string_view data, const Signature & sig, const PublicKeys & publicKeys)
{
    auto key = publicKeys.find(sig.keyName);
    if (key == publicKeys.end())
        return false;

    return key->second.verifyDetachedAnon(data, sig);
}

void Signer::anchor() {}

LocalSigner::LocalSigner(SecretKey && privateKey)
    : privateKey(privateKey)
    , publicKey(privateKey.toPublicKey())
{
}

Signature LocalSigner::signDetached(std::string_view s) const
{
    return privateKey.signDetached(s);
}

const PublicKey & LocalSigner::getPublicKey()
{
    return publicKey;
}
} // namespace nix::crypto

namespace nlohmann {
void adl_serializer<nix::crypto::Signature>::to_json(json & j, const nix::crypto::Signature & s)
{
    j = {
        {"keyName", s.keyName},
        {"sig", nix::base64::encode(std::as_bytes(std::span<const char>{s.sig}))},
    };
}

nix::crypto::Signature adl_serializer<nix::crypto::Signature>::from_json(const json & j)
{
    using namespace nix;
    if (j.is_string())
        return crypto::Signature::parse(getString(j));
    auto obj = getObject(j);
    return crypto::Signature{
        .keyName = getString(valueAt(obj, "keyName")),
        .sig = base64::decode(getString(valueAt(obj, "sig"))),
    };
}

} // namespace nlohmann
