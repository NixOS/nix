#include "nix/util/crypto/oid.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include <charconv>

#include <nlohmann/json.hpp>

namespace nix::crypto {

Oid Oid::parse(std::string_view s)
{
    Oid oid;
    for (auto & arc : splitString<std::vector<std::string>>(s, ".")) {
        std::uint64_t n;
        auto [end, ec] = std::from_chars(arc.data(), arc.data() + arc.size(), n);
        if (arc.empty() || ec != std::errc{} || end != arc.data() + arc.size() || (arc.size() > 1 && arc[0] == '0'))
            throw FormatError("'%s' is not an OID in dotted-decimal form", s);
        oid.arcs.push_back(n);
    }
    /* See X.660: the first arc is 0, 1, or 2, and under the first two the
       second arc is at most 39. */
    if (oid.arcs.size() < 2 || oid.arcs[0] > 2 || (oid.arcs[0] < 2 && oid.arcs[1] > 39))
        throw FormatError("'%s' is not a valid OID", s);
    return oid;
}

std::string Oid::to_string() const
{
    return concatMapStringsSep(".", arcs, [](std::uint64_t arc) { return std::to_string(arc); });
}
} // namespace nix::crypto

namespace nlohmann {

void adl_serializer<nix::crypto::Oid>::to_json(json & j, const nix::crypto::Oid & oid)
{
    j = oid.to_string();
}

nix::crypto::Oid adl_serializer<nix::crypto::Oid>::from_json(const json & j)
{
    return nix::crypto::Oid::parse(nix::getString(j));
}

} // namespace nlohmann
