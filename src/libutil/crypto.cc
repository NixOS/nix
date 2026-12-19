#include "nix/util/crypto/local-signer.hh"
#include "nix/util/base-n.hh"
#include "nix/util/error.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include "openssl-private.hh"

#include <array>
#include <cassert>
#include <charconv>
#include <limits>

#include <nlohmann/json.hpp>

namespace nix::crypto {

Oid Oid::parse(std::string_view s)
{
    Oid oid;
    for (auto & arc : splitString<std::vector<std::string>>(s, ".")) {
        std::uint64_t n;
        auto [end, ec] = std::from_chars(arc.data(), arc.data() + arc.size(), n);
        if (arc.empty() || ec != std::errc{} || end != arc.data() + arc.size() || (arc.size() > 1 && arc[0] == '0'))
            throw FormatError("'%s' is not an OID in dotted-decimal form", s);
        oid.arcs.push_back(n);
    }
    /* See X.660: the first arc is 0, 1, or 2, and under the first two the
       second arc is at most 39. */
    if (oid.arcs.size() < 2 || oid.arcs[0] > 2 || (oid.arcs[0] < 2 && oid.arcs[1] > 39))
        throw FormatError("'%s' is not a valid OID", s);
    return oid;
}

std::string Oid::to_string() const
{
    return concatMapStringsSep(".", arcs, [](std::uint64_t arc) { return std::to_string(arc); });
}

std::optional<KeyType> key_type::parseOpt(std::string_view s)
{
    if (s == "ed25519")
        return KeyType::Ed25519;
    return std::nullopt;
}

KeyType key_type::parse(std::string_view s)
{
    if (auto type = parseOpt(s))
        return *type;
    throw UsageError("unknown key type '%s'; valid key types are %s", s, concatStringsSep(", ", getAll()));
}

std::string_view key_type::print(KeyType type)
{
    switch (type) {
    case KeyType::Ed25519:
        return "ed25519";
    default:
        unreachable();
    }
}

const StringSet & key_type::getAll()
{
    static const StringSet keyTypes = {"ed25519"};
    return keyTypes;
}

const Oid & key_type::oid(KeyType type)
{
    switch (type) {
    case KeyType::Ed25519: {
        static const Oid ed25519{{1, 3, 101, 112}};
        return ed25519;
    }
    default:
        unreachable();
    }
}

std::optional<KeyType> key_type::fromOid(const Oid & oid)
{
    if (oid == key_type::oid(KeyType::Ed25519))
        return KeyType::Ed25519;
    return std::nullopt;
}

Signature Signature::fromEd25519(std::string sig)
{
    return Signature{
        .algorithm = key_type::oid(KeyType::Ed25519),
        .sig = std::move(sig),
    };
}

namespace {

/* A minimal, strict DER encoder and decoder, for just the few ASN.1
   types needed here. */

constexpr unsigned char derSequence = 0x30;
constexpr unsigned char derOid = 0x06;
constexpr unsigned char derBitString = 0x03;

std::string derElement(unsigned char tag, std::string_view contents)
{
    std::string out(1, char(tag));
    if (contents.size() < 0x80)
        out.push_back(char(contents.size()));
    else {
        std::string lengthBytes;
        for (auto len = contents.size(); len; len >>= 8)
            lengthBytes.insert(lengthBytes.begin(), char(len & 0xff));
        out.push_back(char(0x80 | lengthBytes.size()));
        out += lengthBytes;
    }
    out += contents;
    return out;
}

struct DerReader
{
    std::string_view rest;

    /**
     * Read the next element, which must have the given tag.
     *
     * @return its contents.
     */
    std::string_view read(unsigned char tag)
    {
        if (rest.size() < 2 || (unsigned char) rest[0] != tag)
            throw FormatError("expected a DER element with tag 0x%02x", (unsigned int) tag);
        std::size_t len = (unsigned char) rest[1];
        std::size_t headerSize = 2;
        if (len & 0x80) {
            std::size_t n = len & 0x7f;
            if (n == 0 || n > sizeof(std::size_t) || rest.size() < headerSize + n)
                throw FormatError("invalid DER length");
            /* DER requires the shortest form. */
            if ((unsigned char) rest[headerSize] == 0)
                throw FormatError("non-minimal DER length");
            len = 0;
            for (std::size_t i = 0; i < n; ++i)
                len = (len << 8) | (unsigned char) rest[headerSize + i];
            if (len < 0x80)
                throw FormatError("non-minimal DER length");
            headerSize += n;
        }
        if (rest.size() - headerSize < len)
            throw FormatError("truncated DER element");
        auto contents = rest.substr(headerSize, len);
        rest.remove_prefix(headerSize + len);
        return contents;
    }

    void expectEnd() const
    {
        if (!rest.empty())
            throw FormatError("unexpected data after DER element");
    }
};

std::string oidToDer(const Oid & oid)
{
    std::string out;
    auto appendArc = [&](std::uint64_t arc) {
        std::string bytes(1, char(arc & 0x7f));
        for (arc >>= 7; arc; arc >>= 7)
            bytes.insert(bytes.begin(), char(0x80 | (arc & 0x7f)));
        out += bytes;
    };
    /* The first two arcs share one subidentifier. */
    assert(oid.arcs.size() >= 2);
    if (oid.arcs[1] > std::numeric_limits<std::uint64_t>::max() - 80)
        throw Error("OID '%s' is too large to encode", oid.to_string());
    appendArc(oid.arcs[0] * 40 + oid.arcs[1]);
    for (std::size_t i = 2; i < oid.arcs.size(); ++i)
        appendArc(oid.arcs[i]);
    return derElement(derOid, out);
}

Oid oidFromDerContents(std::string_view s)
{
    if (s.empty())
        throw FormatError("empty DER OID");
    Oid oid;
    std::uint64_t value = 0;
    bool inArc = false;
    for (unsigned char b : s) {
        /* Each subidentifier must be in its shortest form. */
        if (!inArc && b == 0x80)
            throw FormatError("non-minimal DER OID");
        if (value > (std::numeric_limits<std::uint64_t>::max() >> 7))
            throw FormatError("DER OID arc is too large");
        value = (value << 7) | (b & 0x7f);
        inArc = b & 0x80;
        if (inArc)
            continue;
        if (oid.arcs.empty()) {
            /* The first two arcs share one subidentifier. */
            auto first = std::min<std::uint64_t>(value / 40, 2);
            oid.arcs = {first, value - first * 40};
        } else
            oid.arcs.push_back(value);
        value = 0;
    }
    if (inArc)
        throw FormatError("truncated DER OID");
    return oid;
}

} // namespace

std::string Signature::toDer() const
{
    auto algorithmIdentifier = derElement(derSequence, oidToDer(algorithm));
    /* The leading 0 says that no bits of the last byte are unused. */
    auto signatureValue = derElement(derBitString, std::string(1, '\0') + sig);
    return derElement(derSequence, algorithmIdentifier + signatureValue);
}

Signature Signature::parseDer(std::string_view der)
{
    try {
        DerReader outer{der};
        DerReader signature{outer.read(derSequence)};
        outer.expectEnd();

        DerReader algorithmIdentifier{signature.read(derSequence)};
        auto algorithm = oidFromDerContents(algorithmIdentifier.read(derOid));
        if (!algorithmIdentifier.rest.empty())
            throw FormatError("signature algorithm parameters are not supported");

        auto bits = signature.read(derBitString);
        signature.expectEnd();
        if (bits.empty() || bits[0] != 0)
            throw FormatError("signature value is not a whole number of bytes");

        return Signature{
            .algorithm = std::move(algorithm),
            .sig = std::string(bits.substr(1)),
        };
    } catch (Error & e) {
        e.addTrace({}, "while parsing a DER-encoded signature");
        throw;
    }
}

void Signer::anchor() {}

void LocalSigner::anchor() {}

void PublicKey::anchor() {}

namespace {

/* crypto_sign_SEEDBYTES, size of the private key. */
constexpr std::size_t ed25519SeedBytes = 32;

/* crypto_sign_PUBLICKEYBYTES, size of the public key. */
constexpr std::size_t ed25519PublicKeyBytes = 32;

/* crypto_sign_SECRETKEYBYTES, 32 bytes is the seed and 32 is the public key. */
constexpr std::size_t ed25519SecretKeyBytes = ed25519SeedBytes + ed25519PublicKeyBytes;

/* crypto_sign_BYTES, size of the ed25519 signature. */
constexpr std::size_t ed25519SignatureBytes = 64;

} // namespace

} // namespace nix::crypto

namespace nix::openssl {

namespace {

using crypto::ed25519PublicKeyBytes;
using crypto::ed25519SeedBytes;
using crypto::ed25519SignatureBytes;
using crypto::KeyType;
using crypto::Signature;

/**
 * Extract the raw bytes of the public key of `pkey`.
 */
std::string rawEd25519PublicKey(::EVP_PKEY & pkey)
{
    std::array<unsigned char, ed25519PublicKeyBytes> pk;
    std::size_t pkLen = pk.size();
    if (::EVP_PKEY_get_raw_public_key(&pkey, pk.data(), &pkLen) != 1)
        throw OpenSSLError("extracting the public ed25519 key: %s");
    assert(pkLen == pk.size()); /* Sanity check. */
    return std::string(reinterpret_cast<const char *>(pk.data()), pkLen);
}

/**
 * Copy just the public part of `pkey`, which may be a key pair, into a
 * new key. This works for any type of key, unlike going through the raw
 * public key bytes.
 */
openssl::EVPPKey publicPart(::EVP_PKEY & pkey)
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
 * An Ed25519 public key, used through OpenSSL.
 */
struct PublicKey : crypto::PublicKey
{
    /**
     * Only ever a public key, never a key pair: a `PublicKey` is shared
     * freely, so it must not keep any private key alive.
     */
    openssl::EVPPKey publicKey;

    /**
     * @param key the raw bytes of an Ed25519 public key.
     */
    static ref<const PublicKey> make(std::string_view key);

    KeyType getKeyType() const override
    {
        return KeyType::Ed25519;
    }

    std::string rawPublicKey() const override
    {
        return rawEd25519PublicKey(*publicKey);
    }

    bool verifyDetached(std::string_view data, const Signature & sig) const override;

    explicit PublicKey(openssl::EVPPKey publicKey)
        : publicKey(std::move(publicKey))
    {
    }
};

ref<const PublicKey> PublicKey::make(std::string_view key)
{
    if (key.size() != ed25519PublicKeyBytes)
        throw Error("public key is not valid");
    auto publicKey = openssl::EVPPKey(
        ::EVP_PKEY_new_raw_public_key(
            EVP_PKEY_ED25519, nullptr, reinterpret_cast<const unsigned char *>(key.data()), key.size()));
    if (!publicKey)
        throw OpenSSLError("public key is not valid: %s");
    return make_ref<PublicKey>(std::move(publicKey));
}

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
struct LocalSigner : crypto::LocalSigner
{
    openssl::EVPPKey keyPair;

    /**
     * Separate from `keyPair`, so that it does not keep the private key
     * alive.
     */
    ref<const PublicKey> publicKey;

    LocalSigner(openssl::EVPPKey keyPair)
        : keyPair(std::move(keyPair))
        , publicKey(make_ref<PublicKey>(publicPart(*this->keyPair)))
    {
    }

    Signature signDetached(std::string_view data) const override;

    ref<const crypto::PublicKey> getPublicKey() const override
    {
        return publicKey;
    }

    std::string rawSecretKey() const override;

    KeyType getKeyType() const override
    {
        return KeyType::Ed25519;
    }
};

Signature LocalSigner::signDetached(std::string_view data) const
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
    return Signature::fromEd25519(std::string(reinterpret_cast<const char *>(sig.data()), sigLen));
}

std::string LocalSigner::rawSecretKey() const
{
    std::array<unsigned char, ed25519SeedBytes> seed;
    std::size_t seedLen = seed.size();
    if (::EVP_PKEY_get_raw_private_key(keyPair.get(), seed.data(), &seedLen) != 1)
        throw OpenSSLError("extracting the secret ed25519 key: %s");
    assert(seedLen == seed.size()); /* Sanity check. */
    /* libsodium stored the public key in the second 32 byte chunk of the
       "secret" key, so that is the format we use too. */
    return std::string(reinterpret_cast<const char *>(seed.data()), seedLen) + rawEd25519PublicKey(*keyPair);
}

} // namespace

} // namespace nix::openssl

namespace nix::crypto {

ref<const PublicKey> PublicKey::make(KeyType type, std::string key)
{
    switch (type) {
    case KeyType::Ed25519:
        return openssl::PublicKey::make(key);
    default:
        unreachable();
    }
}

ref<const PublicKey> PublicKey::makeEd25519(std::string key)
{
    return make(KeyType::Ed25519, std::move(key));
}

static std::unique_ptr<LocalSigner> makeEd25519Signer(std::string secretKey)
{
    if (secretKey.size() != ed25519SecretKeyBytes)
        throw Error("secret key is not valid");
    auto keyPair = openssl::EVPPKey(
        ::EVP_PKEY_new_raw_private_key(
            EVP_PKEY_ED25519, nullptr, reinterpret_cast<const unsigned char *>(secretKey.data()), ed25519SeedBytes));
    if (!keyPair)
        throw OpenSSLError("secret key is not valid: %s");
    /* libsodium stored the public key in the second 32 byte chunk of the
       "secret" key. Check that it is the one belonging to the seed. */
    if (openssl::rawEd25519PublicKey(*keyPair) != std::string_view(secretKey).substr(ed25519SeedBytes))
        throw Error("secret key is not valid: its public key part does not match its seed");
    return std::make_unique<openssl::LocalSigner>(std::move(keyPair));
}

std::unique_ptr<LocalSigner> LocalSigner::make(KeyType type, std::string secretKey)
{
    switch (type) {
    case KeyType::Ed25519:
        return makeEd25519Signer(std::move(secretKey));
    default:
        unreachable();
    }
}

static std::unique_ptr<LocalSigner> generateEd25519()
{
    auto pctx = openssl::EVPPKeyCtx(::EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr));
    if (!pctx)
        throw OpenSSLError("creating an EVP_PKEY_CTX: %s");
    if (::EVP_PKEY_keygen_init(pctx.get()) != 1)
        throw OpenSSLError("setting up EVP_PKEY_CTX for key generation: %s");
    openssl::EVPPKey keyPair;
    if (::EVP_PKEY_keygen(pctx.get(), Setter(keyPair)) != 1)
        throw OpenSSLError("generating an ed25519 key pair: %s");
    assert(keyPair); /* Sanity check. */
    return std::make_unique<openssl::LocalSigner>(std::move(keyPair));
}

std::unique_ptr<LocalSigner> LocalSigner::generate(KeyType type)
{
    switch (type) {
    case KeyType::Ed25519:
        return generateEd25519();
    default:
        unreachable();
    }
}

} // namespace nix::crypto

namespace nlohmann {

void adl_serializer<nix::crypto::Signature>::to_json(json & j, const nix::crypto::Signature & sig)
{
    auto der = sig.toDer();
    j = nix::base64::encode(std::as_bytes(std::span<const char>{der}));
}

nix::crypto::Signature adl_serializer<nix::crypto::Signature>::from_json(const json & j)
{
    return nix::crypto::Signature::parseDer(nix::base64::decode(nix::getString(j)));
}

void adl_serializer<nix::crypto::Oid>::to_json(json & j, const nix::crypto::Oid & oid)
{
    j = oid.to_string();
}

nix::crypto::Oid adl_serializer<nix::crypto::Oid>::from_json(const json & j)
{
    return nix::crypto::Oid::parse(nix::getString(j));
}

void adl_serializer<nix::crypto::KeyType>::to_json(json & j, const nix::crypto::KeyType & type)
{
    j = nix::crypto::key_type::oid(type);
}

nix::crypto::KeyType adl_serializer<nix::crypto::KeyType>::from_json(const json & j)
{
    auto oid = j.get<nix::crypto::Oid>();
    if (auto type = nix::crypto::key_type::fromOid(oid))
        return *type;
    throw nix::Error("unknown key type with OID '%s'", oid.to_string());
}

} // namespace nlohmann
