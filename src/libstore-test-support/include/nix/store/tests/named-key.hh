#pragma once
///@file

#include <rapidcheck/gen/Arbitrary.h>

#include "nix/store/named-key.hh"

namespace nix {

/**
 * Any valid key name: non-empty, and made of bytes that are neither
 * `:`, a space, nor an ASCII control character. This includes
 * non-ASCII bytes, and so invalid UTF-8 too.
 *
 * A generator rather than an `Arbitrary` specialization, since
 * `KeyName` is just `std::string`.
 */
rc::Gen<KeyName> genKeyName();

} // namespace nix

namespace rc {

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
