#pragma once
///@file

#include "nix/util/types.hh"

#include <array>
#include <optional>
#include <string_view>

namespace nix::crypto {

/**
 * A type of key, i.e. which signature algorithm it is for.
 */
enum struct KeyType {
    Ed25519,
};

/**
 * Every @ref KeyType.
 */
inline constexpr std::array allKeyTypes{
    KeyType::Ed25519,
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

} // namespace key_type

} // namespace nix::crypto
