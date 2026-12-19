#pragma once
///@file

#include <rapidcheck/gen/Arbitrary.h>

#include "nix/util/crypto/signature.hh"

namespace rc {

/**
 * Arbitrary non-empty signature bytes. Not necessarily a valid
 * signature by any key.
 */
template<>
struct Arbitrary<nix::crypto::Signature>
{
    static Gen<nix::crypto::Signature> arbitrary();
};

} // namespace rc
