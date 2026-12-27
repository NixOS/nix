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
    ///@{
    /**
     * ML-DSA, a post-quantum signature algorithm
     * ([FIPS 204](https://doi.org/10.6028/NIST.FIPS.204)), with its
     * three parameter sets.
     */
    MLDSA44,
    MLDSA65,
    MLDSA87,
    ///@}
    ///@{
    /**
     * ECDSA ([FIPS 186-5](https://doi.org/10.6028/NIST.FIPS.186-5)), with
     * the P-384 curve and SHA-384, or the P-521 curve and SHA-512.
     */
    ECDSAP384,
    ECDSAP521,
    ///@}
};

/**
 * Every @ref KeyType.
 */
inline constexpr std::array allKeyTypes{
    KeyType::Ed25519,
    KeyType::MLDSA44,
    KeyType::MLDSA65,
    KeyType::MLDSA87,
    KeyType::ECDSAP384,
    KeyType::ECDSAP521,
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
