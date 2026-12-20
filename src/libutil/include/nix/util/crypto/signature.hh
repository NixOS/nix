#pragma once
///@file

#include "nix/util/bytes.hh"
#include "nix/util/crypto/oid.hh"
#include "nix/util/json-impls.hh"

#include <string>
#include <string_view>

namespace nix::crypto {

/**
 * A cryptographic signature, without saying which key produced
 * it: the OID of its algorithm, and its bytes.
 *
 * @note An important design constraint is that we must support `Signature`s for
 * algorithms we don't support, for future compatibility. This is why we use
 * the open-ended @ref Oid here rather than the closed @ref KeyType enum. For
 * @ref PublicKey and @ref SecretKey we don't have that problem, so we can use
 * @ref KeyType for them.
 */
struct Signature
{
    /**
     * The OID of the signature algorithm, e.g. `1.3.101.112` for
     * Ed25519.
     *
     * The future compat mentioned above is why this is an `Oid` and not, say,
     * an enum.
     */
    Oid algorithm;

    /**
     * The raw signature bytes, as the algorithm defines them. For
     * Ed25519, these are the 64 bytes of the signature.
     */
    Bytes sig;

    /**
     * @param sig the raw bytes of an Ed25519 signature.
     */
    static Signature fromEd25519(Bytes sig);

    auto operator<=>(const Signature &) const = default;
};

} // namespace nix::crypto

JSON_IMPL(nix::crypto::Signature)
