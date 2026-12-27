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

#include <algorithm>
#include <cassert>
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

KeyId::KeyId(std::string_view name)
{
    key_name::validate(name);

    auto hash = Hash::maybeParseSRI(name);
    /* Parsing is lenient, e.g. about padding. */
    if (hash && hash->algo == HashAlgorithm::SHA256 && hash->to_string(HashFormat::SRI, true) == name)
        raw = *hash;
    else
        raw = KeyName{name};
}

KeyId::KeyId(const Hash & hash)
    : raw(hash)
{
    assert(hash.algo == HashAlgorithm::SHA256);
}

KeyId KeyId::hashOf(const crypto::PublicKey & key)
{
    return KeyId{hashString(HashAlgorithm::SHA256, as_str(key.toDER()))};
}

KeyName KeyId::to_string() const
{
    return std::visit(
        overloaded{
            [](const KeyName & name) { return name; },
            [](const Hash & hash) { return hash.to_string(HashFormat::SRI, true); },
        },
        raw);
}

void KeyId::check(const crypto::PublicKey & key) const
{
    auto expected = hashOf(key);
    std::visit(
        overloaded{
            [&](const KeyName & name) {
                if (Hash::maybeParseSRI(name))
                    /* This would look like a content-addressed key, without
                       being one. */
                    throw Error(
                        "key name '%s' is a hash, but not a SHA-256 hash in the standard SRI form; that of the key is '%s'",
                        name,
                        expected.to_string());
                if (name.starts_with("sha256-"))
                    warn(
                        "key name '%s' looks like a hash, but is not a valid one, so it is not checked against the key",
                        name);
            },
            [&](const Hash &) {
                if (*this != expected)
                    throw Error(
                        "key name '%s' is a hash, but not that of the key, which is '%s'",
                        to_string(),
                        expected.to_string());
            },
        },
        raw);
}

/**
 * Parse a colon-separated string where the second part is Base64-encoded.
 *
 * @param s The string to parse in the format `<name>:<base64-data>`.
 * @param typeName Name of the type being parsed (for error messages).
 * @return A pair of (name, decoded-data).
 */
static std::pair<KeyId, std::string> parseColonBase64(std::string_view s, std::string_view typeName)
{
    auto name = splitPrefixTo(s, ':');
    if (!name)
        throw FormatError("%s is missing a key name (expected `<key-name>:<Base64>`)", Uncolored(typeName));
    if (name->empty())
        throw FormatError("%s has an empty key name", Uncolored(typeName));

    auto keyId = [&] {
        try {
            return KeyId{*name};
        } catch (Error & e) {
            e.addTrace({}, "while parsing the key name of %s", Uncolored(typeName));
            throw;
        }
    }();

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

    return {std::move(keyId), std::move(data)};
}

/**
 * Serialize a name and data to a colon-separated string with Base64 encoding.
 *
 * @param keyId The name part.
 * @param data The raw data to be Base64-encoded.
 * @return A string in the format `<name>:<base64-data>`.
 */
static std::string serializeColonBase64(const KeyId & keyId, BytesView data)
{
    return concatStrings(keyId.to_string(), ":", base64::encode(data));
}

std::pair<KeyId, crypto::Signature> named_signature::parse(std::string_view s)
{
    auto [keyId, sig] = parseColonBase64(s, "signature");
    return {std::move(keyId), crypto::Signature{.sig = to_owned(as_bytes(sig))}};
}

std::string named_signature::render(const KeyId & keyId, const crypto::Signature & sig)
{
    return serializeColonBase64(keyId, sig.sig);
}

Signatures::Signatures(std::initializer_list<std::pair<KeyId, crypto::Signature>> sigs)
{
    for (auto & [keyId, sig] : sigs)
        insert(keyId, sig);
}

bool Signatures::insert(const KeyId & keyId, crypto::Signature sig)
{
    return std::visit(
        overloaded{
            [&](const KeyName & keyName) {
                auto & keySigs = named[keyName];
                auto inserted = keySigs.insert(std::move(sig)).second;
                if (inserted && keySigs.size() > 1)
                    warn(
                        "encountered multiple different signatures with key name '%s'; "
                        "at most one of them can be valid, since only one key per name is trusted",
                        keyName);
                return inserted;
            },
            [&](const Hash & hash) {
                auto [existing, inserted] = contentAddressed.try_emplace(hash, sig);
                if (!inserted && existing->second != sig)
                    throw Error("there are two different signatures by the key with hash '%s'", keyId.to_string());
                return inserted;
            },
        },
        keyId.get());
}

void Signatures::insert(const Signatures & sigs)
{
    for (const auto & [keyId, sig] : sigs.entries())
        insert(keyId, sig);
}

bool Signatures::contains(const KeyId & keyId, const crypto::Signature & sig) const
{
    return std::visit(
        overloaded{
            [&](const KeyName & keyName) {
                auto keySigs = named.find(keyName);
                return keySigs != named.end() && keySigs->second.contains(sig);
            },
            [&](const Hash & hash) {
                auto existing = contentAddressed.find(hash);
                return existing != contentAddressed.end() && existing->second == sig;
            },
        },
        keyId.get());
}

size_t Signatures::total_size() const
{
    size_t n = contentAddressed.size();
    for (auto & [_, keySigs] : named)
        n += keySigs.size();
    return n;
}

std::vector<std::pair<KeyId, const crypto::Signature &>> Signatures::entries() const &
{
    std::vector<std::pair<KeyId, const crypto::Signature &>> res;
    res.reserve(total_size());
    for (const auto & [keyName, keySigs] : named)
        for (const auto & sig : keySigs)
            res.emplace_back(keyName, sig);
    for (const auto & [hash, sig] : contentAddressed)
        res.emplace_back(KeyId{hash}, sig);
    return res;
}

template<typename Container>
Signatures Signatures::parse(const Container & sigStrs)
{
    Signatures sigs;
    for (auto & s : sigStrs)
        sigs.insert(named_signature::parse(s));
    return sigs;
}

template Signatures Signatures::parse(const Strings &);
template Signatures Signatures::parse(const StringSet &);

Strings Signatures::toStrings() const
{
    Strings res;
    for (const auto & [keyId, sig] : entries())
        res.push_back(named_signature::render(keyId, sig));
    return res;
}

bool verifyDetached(
    std::string_view data, const KeyId & keyId, const crypto::Signature & sig, const PublicKeys & publicKeys)
{
    auto key = publicKeys.find(keyId);
    if (!key || !key->verifyDetached(data, sig))
        return false;
    /* There can only be one signature by each content-addressed key, so
       no one else should be able to make another. For ordinary names, be
       lenient, since Determinate Nix does not normalise its signatures. */
    return !keyId.isContentAddressed() || key->isNormalised(sig);
}

/**
 * Parse a key in the format `<name>:<key-in-base64>`.
 *
 * @tparam sensitiveValue Avoid displaying the raw Base64 in error
 * messages to avoid leaking private keys.
 */
template<bool sensitiveValue, typename F>
static auto parseNamedKey(std::string_view s, F fromRaw) -> std::pair<KeyId, std::invoke_result_t<F, BytesView>>
{
    auto [keyId, key] = parseColonBase64(s, "key");
    try {
        return {keyId, fromRaw(as_bytes(key))};
    } catch (Error & e) {
        std::string extra;
        if constexpr (!sensitiveValue)
            extra = fmt(" with raw value '%s'", s);
        e.addTrace({}, "while decoding key named '%s'%s", keyId.to_string(), Uncolored(extra));
        throw;
    }
}

std::pair<KeyId, std::unique_ptr<crypto::SecretKey>> named_secret_key::parse(std::string_view s)
{
    auto res = parseNamedKey<true>(s, crypto::SecretKey::parse);
    res.first.check(*res.second->getPublicKey());
    return res;
}

std::pair<KeyId, ref<const crypto::PublicKey>> named_public_key::parse(std::string_view s)
{
    auto res = parseNamedKey<false>(s, crypto::PublicKey::parse);
    res.first.check(*res.second);
    return res;
}

std::string named_secret_key::render(const KeyId & keyId, const crypto::SecretKey & signer)
{
    return serializeColonBase64(keyId, signer.render());
}

std::string named_public_key::render(const KeyId & keyId, const crypto::PublicKey & key)
{
    return serializeColonBase64(keyId, key.render());
}

NamedSigners::NamedSigners(std::vector<std::pair<KeyId, std::unique_ptr<crypto::Signer>>> signers)
{
    for (auto & [keyId, signer] : signers) {
        auto [begin, end] = map.equal_range(keyId);
        if (std::ranges::any_of(std::ranges::subrange(begin, end), [&](const auto & other) {
                /* The same key listed twice. */
                return *other.second->getPublicKey() == *signer->getPublicKey();
            }))
            continue;
        if (begin != end)
            warn(
                "multiple different signing keys are named '%s'; "
                "paths will be signed with all of them, but verifiers only trust one key per name",
                keyId.to_string());
        map.emplace(std::move(keyId), std::move(signer));
    }
}

bool PublicKeys::insert(const KeyId & keyId, ref<const crypto::PublicKey> key)
{
    return std::visit(
        overloaded{
            [&](const KeyName & name) { return *named.try_emplace(name, key).first->second == *key; },
            [&](const Hash & hash) {
                keyId.check(*key);
                contentAddressed.try_emplace(hash, key);
                return true;
            },
        },
        keyId.get());
}

std::shared_ptr<const crypto::PublicKey> PublicKeys::find(const KeyId & keyId) const
{
    auto findIn = [](const auto & keys, const auto & k) -> std::shared_ptr<const crypto::PublicKey> {
        auto key = keys.find(k);
        return key == keys.end() ? nullptr : key->second.get_ptr();
    };
    return std::visit(
        overloaded{
            [&](const KeyName & name) { return findIn(named, name); },
            [&](const Hash & hash) { return findIn(contentAddressed, hash); },
        },
        keyId.get());
}

PublicKeys getDefaultPublicKeys()
{
    PublicKeys publicKeys;

    auto addKey = [&](const KeyId & keyId, ref<const crypto::PublicKey> key) {
        /* The same key may be listed twice, e.g. in both
           `trusted-public-keys` and `secret-key-files`. */
        if (!publicKeys.insert(keyId, std::move(key)))
            warn(
                "ignoring public key named '%s', because a different key with that name was already given",
                keyId.to_string());
    };

    for (const auto & s : settings.trustedPublicKeys.get()) {
        try {
            auto [keyId, key] = named_public_key::parse(s);
            addKey(keyId, std::move(key));
        } catch (Error & e) {
            auto name = s.substr(0, s.find(':'));
            warn("ignoring unsupported or invalid trusted public key '%s': %s", name, Uncolored(e.message()));
        }
    }

    for (const auto & secretKeyFile : settings.secretKeyFiles.get()) {
        try {
            auto [keyId, signer] = named_secret_key::parse(readFile(secretKeyFile));
            addKey(keyId, signer->getPublicKey());
        } catch (SystemError & e) {
            /* Ignore unreadable key files. That's normal in a
               multi-user installation. */
        } catch (Error & e) {
            warn("ignoring unsupported or invalid secret key file '%s': %s", secretKeyFile, Uncolored(e.message()));
        }
    }

    return publicKeys;
}

} // namespace nix

namespace nlohmann {
void adl_serializer<nix::Signatures>::to_json(json & j, const nix::Signatures & sigs)
{
    auto & named = (j = json::object())["signatures"] = json::array();
    for (const auto & [keyName, keySigs] : sigs.getNamed())
        for (const auto & sig : keySigs)
            named.push_back({
                {"keyName", keyName},
                {"sig", sig},
            });

    if (!sigs.getContentAddressed().empty()) {
        auto & byHash = j["signaturesByKeyHash"] = json::object();
        for (const auto & [hash, sig] : sigs.getContentAddressed())
            byHash[nix::KeyId{hash}.to_string()] = sig;
    }
}

nix::Signatures adl_serializer<nix::Signatures>::from_json(const json & j)
{
    using namespace nix;

    auto & obj = getObject(j);
    Signatures res;

    if (auto * sigs = optionalValueAt(obj, "signatures"))
        for (auto & sig : getArray(*sigs)) {
            /* Either a JSON object with `keyName` and `sig` fields, or a string
               in the format `<key-name>:<signature-in-Base64>`. */
            if (sig.is_string()) {
                res.insert(named_signature::parse(getString(sig)));
            } else {
                auto & sigObj = getObject(sig);
                res.insert(getString(valueAt(sigObj, "keyName")), valueAt(sigObj, "sig").get<crypto::Signature>());
            }
        }

    if (auto * sigs = optionalValueAt(obj, "signaturesByKeyHash"))
        for (auto & [keyHash, sig] : getObject(*sigs)) {
            KeyId keyId{keyHash};
            if (!keyId.isContentAddressed())
                throw FormatError("'%s' is not a SHA-256 hash in SRI form", keyHash);
            res.insert(keyId, sig.get<crypto::Signature>());
        }

    return res;
}

} // namespace nlohmann
