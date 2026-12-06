#pragma once
///@file

#include <rapidcheck/gen/Arbitrary.h>

#include "nix/store/named-key.hh"

namespace rc {

/**
 * Any valid key name: non-empty, and made of bytes that are neither
 * `:`, a space, nor an ASCII control character. This includes
 * non-ASCII bytes, and so invalid UTF-8 too.
 */
template<>
struct Arbitrary<nix::KeyName>
{
    static Gen<nix::KeyName> arbitrary();
};

/**
 * Signatures with distinct key names, so as not to warn about several
 * under one name.
 */
template<>
struct Arbitrary<nix::NamedSignatures>
{
    static Gen<nix::NamedSignatures> arbitrary();
};

} // namespace rc
