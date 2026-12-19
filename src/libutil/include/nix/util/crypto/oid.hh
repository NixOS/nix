#pragma once
///@file

#include "nix/util/json-impls.hh"

#include <compare>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace nix::crypto {

/**
 * An ASN.1 object identifier, e.g. `1.3.101.112` for Ed25519.
 *
 * OIDs, rather than names, are how algorithms are identified in data,
 * since even a version of Nix that does not know an algorithm can make
 * sense of its OID.
 */
struct Oid
{
    /**
     * The arcs, e.g. `{1, 3, 101, 112}`.
     *
     * Arcs that do not fit in 64 bits (such as the UUID arcs under
     * `2.25`) are not supported, as no signature algorithm uses them.
     */
    std::vector<std::uint64_t> arcs;

    /**
     * Parse an OID in dotted-decimal form, e.g. `1.3.101.112`.
     *
     * @throws FormatError if it is not one.
     */
    static Oid parse(std::string_view s);

    /**
     * @return the OID in dotted-decimal form.
     */
    std::string to_string() const;

    auto operator<=>(const Oid &) const = default;
};

} // namespace nix::crypto

JSON_IMPL(nix::crypto::Oid)
