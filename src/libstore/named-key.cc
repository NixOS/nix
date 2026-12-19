#include "nix/util/file-system.hh"
#include "nix/store/globals.hh"
#include "nix/store/named-key.hh"
#include "nix/util/system-error.hh"
#include "nix/util/logging.hh"
#include "nix/util/base-n.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/split.hh"
#include "nix/util/util.hh"

#include <nlohmann/json.hpp>

#include <ranges>

namespace nix {

/**
 * Whether @p s is a valid key name; see `KeyName`.
 */
static bool isValidKeyName(std::string_view s) noexcept
{
    if (s.empty())
        return false;
    for (unsigned char c : s)
        /* `:`, and space and the other ASCII control characters. */
        if (c == ':' || c <= ' ' || c == 0x7f)
            return false;
    return true;
}

void key_name::validate(std::string_view s)
{
    if (!isValidKeyName(s))
        throw FormatError(
            "invalid key name '%s': it must be non-empty, without ':', spaces, or other control characters", s);
}

/**
 * Parse a colon-separated string where the second part is Base64-encoded.
 *
 * @param s The string to parse in the format `<name>:<base64-data>`.
 * @param typeName Name of the type being parsed (for error messages).
 * @return A pair of (name, decoded-data).
 */
static std::pair<KeyName, std::string> parseColonBase64(std::string_view s, std::string_view typeName)
{
    auto name = splitPrefixTo(s, ':');
    if (!name)
        throw FormatError("%s is missing a key name (expected `<key-name>:<Base64>`)", Uncolored(typeName));
    if (name->empty())
        throw FormatError("%s has an empty key name", Uncolored(typeName));

    try {
        key_name::validate(*name);
    } catch (Error & e) {
        e.addTrace({}, "while parsing the key name of %s", Uncolored(typeName));
        throw;
    }
    KeyName keyName{*name};

    if (s.empty())
        throw FormatError("%s with key name '%s' has no base64-encoded data after the ':'", Uncolored(typeName), *name);

    std::string data;
    try {
        data = base64::decode(s);
    } catch (Error & e) {
        e.addTrace({}, "while decoding the Base64 part of %s with key name '%s'", Uncolored(typeName), *name);
        throw;
    }
    if (data.empty())
        throw FormatError(
            "%s with key name '%s' has data after the ':' that, once base64 decoded, is empty",
            Uncolored(typeName),
            *name);

    return {std::move(keyName), std::move(data)};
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

std::pair<KeyName, crypto::Signature> named_signature::parse(std::string_view s)
{
    auto [keyName, sig] = parseColonBase64(s, "signature");
    return {std::move(keyName), crypto::Signature::fromEd25519(std::move(sig))};
}

std::string named_signature::render(const KeyName & keyName, const crypto::Signature & sig)
{
    /* This format does not say what the signature algorithm is, so it can
       only hold the one there was before. */
    if (sig.algorithm != crypto::key_type::oid(crypto::KeyType::Ed25519))
        throw Error(
            "cannot write signature with key name '%s' for the algorithm with OID '%s' as `<key-name>:<signature-in-Base64>`",
            keyName,
            sig.algorithm.to_string());
    return serializeColonBase64(keyName, sig.sig);
}

NamedSignatures::NamedSignatures(std::initializer_list<std::pair<KeyName, crypto::Signature>> sigs)
{
    for (auto & [keyName, sig] : sigs)
        insert(keyName, sig);
}

bool NamedSignatures::insert(KeyName keyName, crypto::Signature sig)
{
    auto & keySigs = map[keyName];
    auto inserted = keySigs.insert(std::move(sig)).second;
    if (inserted && keySigs.size() > 1)
        warn(
            "encountered multiple different signatures with key name '%s'; "
            "at most one of them can be valid, since only one key per name is trusted",
            keyName);
    return inserted;
}

void NamedSignatures::insert(const NamedSignatures & sigs)
{
    for (const auto & [keyName, sig] : sigs.entries())
        insert(keyName, sig);
}

bool NamedSignatures::contains(const KeyName & keyName, const crypto::Signature & sig) const
{
    auto keySigs = map.find(keyName);
    return keySigs != map.end() && keySigs->second.contains(sig);
}

size_t NamedSignatures::total_size() const
{
    size_t n = 0;
    for (auto & [_, keySigs] : map)
        n += keySigs.size();
    return n;
}

template<typename Container>
NamedSignatures NamedSignatures::parse(const Container & sigStrs)
{
    NamedSignatures sigs;
    for (auto & s : sigStrs)
        sigs.insert(named_signature::parse(s));
    return sigs;
}

template NamedSignatures NamedSignatures::parse(const Strings &);
template NamedSignatures NamedSignatures::parse(const StringSet &);

Strings NamedSignatures::toStrings() const
{
    Strings res;
    for (const auto & [keyName, sig] : entries())
        res.push_back(named_signature::render(keyName, sig));
    return res;
}

bool verifyDetached(
    std::string_view data, const KeyName & keyName, const crypto::Signature & sig, const NamedPublicKeys & publicKeys)
{
    auto key = publicKeys.find(keyName);
    if (key == publicKeys.end())
        return false;

    return key->second->verifyDetached(data, sig);
}

/**
 * Parse a key in the format `<name>:<key-in-base64>`.
 *
 * @tparam sensitiveValue Avoid displaying the raw Base64 in error
 * messages to avoid leaking private keys.
 */
template<bool sensitiveValue, typename F>
static auto parseNamedKey(std::string_view s, F fromRaw) -> std::pair<KeyName, std::invoke_result_t<F, std::string>>
{
    auto [name, key] = parseColonBase64(s, "key");
    try {
        return {name, fromRaw(std::move(key))};
    } catch (Error & e) {
        std::string extra;
        if constexpr (!sensitiveValue)
            extra = fmt(" with raw value '%s'", s);
        e.addTrace({}, "while decoding key named '%s'%s", name, Uncolored(extra));
        throw;
    }
}

std::pair<KeyName, std::unique_ptr<crypto::LocalSigner>> named_secret_key::parse(std::string_view s)
{
    /* This format does not say what type the key is, so it can only
       hold the one there was before. */
    return parseNamedKey<true>(
        s, [](std::string key) { return crypto::LocalSigner::make(crypto::KeyType::Ed25519, std::move(key)); });
}

std::pair<KeyName, ref<const crypto::PublicKey>> named_public_key::parse(std::string_view s)
{
    /* This format does not say what type the key is, so it can only
       hold the one there was before. */
    return parseNamedKey<false>(s, crypto::PublicKey::makeEd25519);
}

std::string named_secret_key::render(const KeyName & name, const crypto::LocalSigner & signer)
{
    return serializeColonBase64(name, signer.rawSecretKey());
}

std::string named_public_key::render(const KeyName & name, const crypto::PublicKey & key)
{
    return serializeColonBase64(name, key.rawPublicKey());
}

NamedSigners::NamedSigners(std::vector<std::pair<KeyName, std::unique_ptr<crypto::Signer>>> signers)
{
    for (auto & [keyName, signer] : signers) {
        auto [begin, end] = map.equal_range(keyName);
        if (std::ranges::any_of(std::ranges::subrange(begin, end), [&](const auto & other) {
                /* The same key listed twice. */
                return other.second->getPublicKey()->rawPublicKey() == signer->getPublicKey()->rawPublicKey();
            }))
            continue;
        if (begin != end)
            warn(
                "multiple different signing keys are named '%s'; "
                "paths will be signed with all of them, but verifiers only trust one key per name",
                keyName);
        map.emplace(std::move(keyName), std::move(signer));
    }
}

NamedPublicKeys getDefaultPublicKeys()
{
    NamedPublicKeys publicKeys;

    auto addKey = [&](KeyName name, ref<const crypto::PublicKey> key) {
        auto [existing, inserted] = publicKeys.try_emplace(std::move(name), key);
        /* The same key may be listed twice, e.g. in both
           `trusted-public-keys` and `secret-key-files`. */
        if (!inserted && existing->second->rawPublicKey() != key->rawPublicKey())
            warn(
                "ignoring public key named '%s', because a different key with that name was already given",
                existing->first);
    };

    for (const auto & s : settings.trustedPublicKeys.get()) {
        try {
            auto [name, key] = named_public_key::parse(s);
            addKey(std::move(name), std::move(key));
        } catch (Error & e) {
            auto name = s.substr(0, s.find(':'));
            warn("ignoring unsupported or invalid trusted public key '%s'", name);
        }
    }

    for (const auto & secretKeyFile : settings.secretKeyFiles.get()) {
        try {
            auto [name, signer] = named_secret_key::parse(readFile(secretKeyFile));
            addKey(std::move(name), signer->getPublicKey());
        } catch (SystemError & e) {
            /* Ignore unreadable key files. That's normal in a
               multi-user installation. */
        } catch (Error & e) {
            warn("ignoring unsupported or invalid secret key file '%s'", secretKeyFile);
        }
    }

    return publicKeys;
}

} // namespace nix

namespace nlohmann {
void adl_serializer<nix::NamedSignatures>::to_json(json & j, const nix::NamedSignatures & sigs)
{
    j = json::array();
    for (const auto & [keyName, sig] : sigs.entries())
        j.push_back({
            {"keyName", keyName},
            {"sig", sig},
        });
}

nix::NamedSignatures adl_serializer<nix::NamedSignatures>::from_json(const json & j)
{
    using namespace nix;
    NamedSignatures sigs;
    for (auto & sig : getArray(j)) {
        /* Either a JSON object with `keyName` and `sig` fields, or a string
           in the format `<key-name>:<signature-in-Base64>`. */
        if (sig.is_string()) {
            sigs.insert(named_signature::parse(getString(sig)));
        } else {
            auto & obj = getObject(sig);
            auto keyName = getString(valueAt(obj, "keyName"));
            key_name::validate(keyName);
            sigs.insert(std::move(keyName), valueAt(obj, "sig").get<crypto::Signature>());
        }
    }
    return sigs;
}

} // namespace nlohmann
