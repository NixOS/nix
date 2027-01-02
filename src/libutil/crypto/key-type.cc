#include "nix/util/crypto/key-type.hh"
#include "nix/util/error.hh"
#include "nix/util/strings.hh"

namespace nix::crypto {

std::optional<KeyType> key_type::parseOpt(std::string_view s)
{
    for (auto type : allKeyTypes)
        if (s == print(type))
            return type;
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
    case KeyType::MLDSA44:
        return "ml-dsa-44";
    case KeyType::MLDSA65:
        return "ml-dsa-65";
    case KeyType::MLDSA87:
        return "ml-dsa-87";
    case KeyType::ECDSAP384:
        return "ecdsa-p384";
    case KeyType::ECDSAP521:
        return "ecdsa-p521";
    default:
        unreachable();
    }
}

const StringSet & key_type::getAll()
{
    static const StringSet keyTypes = [] {
        StringSet res;
        for (auto type : allKeyTypes)
            res.emplace(print(type));
        return res;
    }();
    return keyTypes;
}

} // namespace nix::crypto
