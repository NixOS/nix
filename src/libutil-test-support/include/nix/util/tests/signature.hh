#pragma once
///@file

#include <rapidcheck/gen/Arbitrary.h>

#include "nix/util/signature/local-keys.hh"

namespace rc {

/**
 * Arbitrary non-empty signature bytes. Not necessarily a valid
 * signature by any key.
 */
template<>
struct Arbitrary<nix::Signature>
{
    static Gen<nix::Signature> arbitrary();
};

} // namespace rc
