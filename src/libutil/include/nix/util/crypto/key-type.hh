#pragma once
///@file

#include "nix/util/crypto/oid.hh"
#include "nix/util/json-impls.hh"
#include "nix/util/types.hh"

#include <optional>
#include <string_view>

namespace nix::crypto {

/**
 * A type of key, i.e. which signature algorithm it is for.
 */
enum struct KeyType {
    Ed25519,
};

namespace key_type {

/**
 * @return the key type with the given name, or `std::nullopt` if there
 * is none.
 */
std::optional<KeyType> parseOpt(std::string_view s);

/**
 * @throws UsageError if there is no key type with the given name.
 */
KeyType parse(std::string_view s);

std::string_view print(KeyType type);

/**
 * The names of all key types.
 */
const StringSet & getAll();

/**
 * @return the OID of the signature algorithm of the given key type, e.g.
 * `1.3.101.112` for Ed25519. This, rather than the name, is how the type
 * is written in data.
 */
const Oid & oid(KeyType type);

/**
 * @return the key type whose signature algorithm has the given OID, or
 * `std::nullopt` if there is none.
 */
std::optional<KeyType> fromOid(const Oid & oid);

} // namespace key_type

} // namespace nix::crypto

JSON_IMPL(nix::crypto::KeyType)
