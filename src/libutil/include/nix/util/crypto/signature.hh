#pragma once
///@file

#include "nix/util/crypto/oid.hh"
#include "nix/util/json-impls.hh"

#include <string>
#include <string_view>

namespace nix::crypto {

/**
 * A cryptographic signature, without saying which key produced
 * it.
 *
 * It is split up the same way as a signature in X.509, which every
 * algorithm uses ([RFC 5280 §4.1.1.2](https://www.rfc-editor.org/rfc/rfc5280#section-4.1.1.2)
 * and [§4.1.1.3](https://www.rfc-editor.org/rfc/rfc5280#section-4.1.1.3)):
 *
 * ```asn1
 * signatureAlgorithm  AlgorithmIdentifier,  -- SEQUENCE { algorithm OID, parameters ANY OPTIONAL }
 * signatureValue      BIT STRING
 * ```
 *
 * That outer structure is universal. What goes inside it is defined for
 * each algorithm separately: which OID it has, and what the contents of
 * the BIT STRING are, which may be raw bytes or a further DER encoding.
 * For example:
 *
 * - Ed25519 and Ed448:
 *   [RFC 8410 §3](https://www.rfc-editor.org/rfc/rfc8410#section-3) for
 *   the OIDs and [§6](https://www.rfc-editor.org/rfc/rfc8410#section-6)
 *   for the signature value, which is the raw signature of
 *   [RFC 8032 §5.1.6](https://www.rfc-editor.org/rfc/rfc8032#section-5.1.6).
 *
 * - ECDSA: the DER `Ecdsa-Sig-Value` of
 *   [RFC 3279 §2.2.3](https://www.rfc-editor.org/rfc/rfc3279#section-2.2.3).
 *
 * @note An important design constraint is that we must support `Signature`s for
 * algorithms we don't support, for future compatibility.
 */
struct Signature
{
    /**
     * The OID of `signatureAlgorithm`, e.g. `1.3.101.112` for Ed25519.
     * The algorithms we support have no parameters.
     *
     * The future compat mentioned above is why this is an `Oid` and not, say,
     * an enum.
     */
    Oid algorithm;

    /**
     * The contents of `signatureValue`, without the BIT STRING's own
     * DER header.
     *
     * - for ECDSA it would be the DER `ECDSA-Sig-Value`.
     *
     * - For Ed25519, this is just the 64 raw signature bytes.
     *
     *   This is a marvelous happy coincidence --- the legacy encoding of
     *   Ed25519 back when that was the only encoding we suporte,d and the DER
     *   one (unwrapped), are the same.
     *
     *   If, on the other hand, Ed25519 was encoded with nested DER like ECDSA,
     *   this would differ from what we did before, and t that could cause some
     *   human confusion.
     */
    std::string sig;

    /**
     * @param sig the raw bytes of an Ed25519 signature.
     */
    static Signature fromEd25519(std::string sig);

    /**
     * @return the DER encoding of the whole signature, as
     *
     * ```asn1
     * SEQUENCE {
     *     signatureAlgorithm  AlgorithmIdentifier,
     *     signatureValue      BIT STRING
     * }
     * ```
     *
     * (the same shape as an X.509 `SubjectPublicKeyInfo`), with no
     * parameters in the `AlgorithmIdentifier`.
     */
    std::string toDer() const;

    /**
     * Parse the DER encoding written by `toDer`. Any algorithm is
     * accepted, including ones we do not support.
     *
     * @throws FormatError if it is not such an encoding.
     */
    static Signature parseDer(std::string_view der);

    auto operator<=>(const Signature &) const = default;
};

} // namespace nix::crypto

JSON_IMPL(nix::crypto::Signature)
