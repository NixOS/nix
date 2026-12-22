#include "nix/util/crypto/key-type.hh"
#include "nix/util/error.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/strings.hh"

#include <nlohmann/json.hpp>

namespace nix::crypto {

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

} // namespace nix::crypto

namespace nlohmann {

void adl_serializer<nix::crypto::KeyType>::to_json(json & j, const nix::crypto::KeyType & type)
{
    j = nix::crypto::key_type::oid(type);
}

nix::crypto::KeyType adl_serializer<nix::crypto::KeyType>::from_json(const json & j)
{
    using namespace nix;
    using namespace nix::crypto;

    auto oid = j.get<Oid>();
    if (auto type = key_type::fromOid(oid))
        return *type;
    throw Error("unknown key type with OID '%s'", oid.to_string());
}

} // namespace nlohmann
