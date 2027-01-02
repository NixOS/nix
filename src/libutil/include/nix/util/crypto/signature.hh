#pragma once
///@file

#include "nix/util/bytes.hh"
#include "nix/util/json-impls.hh"

#include <string>
#include <string_view>

namespace nix::crypto {

/**
 * A cryptographic signature, without saying which key produced it, or
 * even which algorithm it is for.
 *
 * To make any use of a signature one needs the public key, and that does
 * say what the algorithm is.
 */
struct Signature
{
    /**
     * The signature bytes, as the algorithm of the key defines them:
     *
     * - For Ed25519, the 64 bytes of
     *   [RFC 8032 §5.1.6](https://www.rfc-editor.org/rfc/rfc8032#section-5.1.6).
     *
     * - For ML-DSA, the bytes of
     *   [FIPS 204](https://doi.org/10.6028/NIST.FIPS.204), `c̃ || z || h`.
     *
     * - For ECDSA, the DER `ECDSA-Sig-Value` of
     *   [RFC 3279 §2.2.3](https://www.rfc-editor.org/rfc/rfc3279#section-2.2.3),
     *   `SEQUENCE { r, s }`.
     *
     * This is what an X.509 `signatureValue` would contain, for all of them.
     *
     * Not checked: a malformed signature just fails to verify.
     */
    Bytes sig;

    auto operator<=>(const Signature &) const = default;
};

} // namespace nix::crypto

JSON_IMPL(nix::crypto::Signature)
