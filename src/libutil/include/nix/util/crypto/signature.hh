#pragma once
///@file

#include "nix/util/json-impls.hh"
#include "nix/util/types.hh"

#include <set>
#include <string>

namespace nix::crypto {

/**
 * A cryptographic signature along with the name of the key that produced it.
 *
 * Serialized as `<key-name>:<signature-in-Base64>`.
 */
struct Signature
{
    std::string keyName;

    /**
     * The raw decoded signature bytes.
     */
    std::string sig;

    /**
     * Parse a signature in the format `<key-name>:<signature-in-Base64>`.
     */
    static Signature parse(std::string_view);

    /**
     * Parse multiple signatures from a container of strings.
     *
     * Each string must be in the format `<key-name>:<signature-in-Base64>`.
     */
    template<typename Container>
    static std::set<Signature> parseMany(const Container & sigStrs);

    std::string to_string() const;

    static Strings toStrings(const std::set<Signature> & sigs);

    auto operator<=>(const Signature &) const = default;
};

extern template std::set<Signature> Signature::parseMany(const Strings &);
extern template std::set<Signature> Signature::parseMany(const StringSet &);

} // namespace nix::crypto

JSON_IMPL(nix::crypto::Signature)
