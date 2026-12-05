#include "nix/util/file-system.hh"
#include "nix/store/globals.hh"
#include "nix/store/named-key.hh"
#include "nix/util/system-error.hh"
#include "nix/util/base-n.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/split.hh"
#include "nix/util/util.hh"

#include <nlohmann/json.hpp>

#include <ranges>

namespace nix {

void BorrowedKeyName::throwInvalid(std::string_view s, KeyNameProblem problem)
{
    switch (problem) {
    case KeyNameProblem::Empty:
        throw FormatError("key name must not be empty");
    case KeyNameProblem::Colon:
        throw FormatError("key name '%s' must not contain ':'", s);
    case KeyNameProblem::Space:
        throw FormatError("key name '%s' must not contain spaces", s);
    case KeyNameProblem::Control:
        /* Don't print the name itself, since it would contain the
           control character. */
        for (unsigned char c : s)
            if (c < 0x20 || c == 0x7f)
                throw FormatError("key name must not contain control characters (found byte 0x%02x)", (unsigned int) c);
        break;
    }
    unreachable();
}

std::ostream & operator<<(std::ostream & str, BorrowedKeyName name)
{
    return str << name.view();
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

    auto keyName = [&] {
        try {
            return KeyName::parse(*name);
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

std::pair<KeyName, Signature> parseNamedSignature(std::string_view s)
{
    auto [keyName, sig] = parseColonBase64(s, "signature");
    return {std::move(keyName), Signature{.sig = std::move(sig)}};
}

std::string to_string(BorrowedKeyName keyName, const Signature & sig)
{
    return serializeColonBase64(keyName.view(), sig.sig);
}

NamedSignatures::NamedSignatures(std::initializer_list<std::pair<KeyName, Signature>> sigs)
{
    for (auto & [keyName, sig] : sigs)
        insert(keyName, sig);
}

bool NamedSignatures::insert(KeyName keyName, Signature sig)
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
    for (auto && [keyName, sig] : sigs.entries())
        insert(keyName, sig);
}

bool NamedSignatures::contains(BorrowedKeyName keyName, const Signature & sig) const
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
        sigs.insert(parseNamedSignature(s));
    return sigs;
}

template NamedSignatures NamedSignatures::parse(const Strings &);
template NamedSignatures NamedSignatures::parse(const StringSet &);

Strings NamedSignatures::toStrings() const
{
    Strings res;
    for (auto && [keyName, sig] : entries())
        res.push_back(to_string(keyName, sig));
    return res;
}

bool verifyDetached(
    std::string_view data, BorrowedKeyName keyName, const Signature & sig, const NamedPublicKeys & publicKeys)
{
    auto key = publicKeys.find(keyName);
    if (key == publicKeys.end())
        return false;

    return key->second.verifyDetached(data, sig);
}

/**
 * Parse a key in the format `<name>:<key-in-base64>`.
 *
 * @tparam sensitiveValue Avoid displaying the raw Base64 in error
 * messages to avoid leaking private keys.
 */
template<typename K, bool sensitiveValue>
static std::pair<KeyName, K> parseNamedKey(std::string_view s)
{
    auto [name, key] = parseColonBase64(s, "key");
    try {
        return {name, K::fromRaw(std::move(key))};
    } catch (Error & e) {
        std::string extra;
        if constexpr (!sensitiveValue)
            extra = fmt(" with raw value '%s'", s);
        e.addTrace({}, "while decoding key named '%s'%s", name, extra);
        throw;
    }
}

std::pair<KeyName, SecretKey> parseNamedSecretKey(std::string_view s)
{
    return parseNamedKey<SecretKey, true>(s);
}

std::pair<KeyName, PublicKey> parseNamedPublicKey(std::string_view s)
{
    return parseNamedKey<PublicKey, false>(s);
}

std::string to_string(BorrowedKeyName name, const SecretKey & key)
{
    return serializeColonBase64(name.view(), key.key);
}

std::string to_string(BorrowedKeyName name, const PublicKey & key)
{
    return serializeColonBase64(name.view(), key.key);
}

void addSigner(NamedSigners & signers, KeyName keyName, std::unique_ptr<Signer> signer)
{
    auto [begin, end] = signers.equal_range(keyName);
    for (auto other = begin; other != end; ++other) {
        /* The same key listed twice. */
        if (other->second->getPublicKey().key == signer->getPublicKey().key)
            return;
    }
    if (begin != end)
        warn(
            "multiple different signing keys are named '%s'; "
            "paths will be signed with all of them, but verifiers only trust one key per name",
            keyName);
    signers.emplace(std::move(keyName), std::move(signer));
}

NamedPublicKeys getDefaultPublicKeys()
{
    NamedPublicKeys publicKeys;

    auto addKey = [&](KeyName name, PublicKey key) {
        auto [existing, inserted] = publicKeys.try_emplace(std::move(name), std::move(key));
        /* The same key may be listed twice, e.g. in both
           `trusted-public-keys` and `secret-key-files`. */
        if (!inserted && existing->second.key != key.key)
            warn(
                "ignoring public key named '%s', because a different key with that name was already given",
                existing->first);
    };

    for (const auto & s : settings.trustedPublicKeys.get()) {
        auto [name, key] = parseNamedPublicKey(s);
        addKey(std::move(name), std::move(key));
    }

    for (const auto & secretKeyFile : settings.secretKeyFiles.get()) {
        try {
            auto [name, secretKey] = parseNamedSecretKey(readFile(secretKeyFile));
            addKey(std::move(name), secretKey.toPublicKey());
        } catch (SystemError & e) {
            /* Ignore unreadable key files. That's normal in a
               multi-user installation. */
        }
    }

    return publicKeys;
}

} // namespace nix

namespace nlohmann {
void adl_serializer<nix::KeyName>::to_json(json & j, const nix::KeyName & keyName)
{
    j = keyName.view();
}

nix::KeyName adl_serializer<nix::KeyName>::from_json(const json & j)
{
    return nix::KeyName::parse(nix::getString(j));
}

void adl_serializer<nix::NamedSignatures>::to_json(json & j, const nix::NamedSignatures & sigs)
{
    j = json::array();
    for (auto && [keyName, sig] : sigs.entries())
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
            sigs.insert(parseNamedSignature(getString(sig)));
        } else {
            auto & obj = getObject(sig);
            sigs.insert(valueAt(obj, "keyName").get<KeyName>(), valueAt(obj, "sig").get<Signature>());
        }
    }
    return sigs;
}

} // namespace nlohmann
