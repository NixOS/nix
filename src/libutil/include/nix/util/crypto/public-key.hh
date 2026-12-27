#pragma once
///@file

#include "nix/util/crypto/key-type.hh"
#include "nix/util/crypto/signature.hh"
#include "nix/util/ref.hh"

#include <string>
#include <string_view>

namespace nix::crypto {

/**
 * A public key, for verifying signatures.
 *
 * It is split up the same way as an X.509 `SubjectPublicKeyInfo`, which
 * every algorithm uses
 * ([RFC 5280 §4.1.2.7](https://www.rfc-editor.org/rfc/rfc5280#section-4.1.2.7)):
 *
 * ```asn1
 * SubjectPublicKeyInfo ::= SEQUENCE {
 *     algorithm         AlgorithmIdentifier,  -- SEQUENCE { algorithm OID, parameters ANY OPTIONAL }
 *     subjectPublicKey  BIT STRING
 * }
 * ```
 *
 * That outer structure is universal. What goes inside it is defined for
 * each algorithm separately: which OID it has, whether it has
 * parameters, and what the contents of the BIT STRING are. For example:
 *
 * - Ed25519 and Ed448:
 *   [RFC 8410 §3](https://www.rfc-editor.org/rfc/rfc8410#section-3) for
 *   the OIDs and [§4](https://www.rfc-editor.org/rfc/rfc8410#section-4)
 *   for the key, which is the raw public key of
 *   [RFC 8032 §5.1.5](https://www.rfc-editor.org/rfc/rfc8032#section-5.1.5).
 *
 * - ECDSA: [RFC 5480 §2](https://www.rfc-editor.org/rfc/rfc5480#section-2),
 *   with the curve as a parameter, and the key as an uncompressed point.
 *
 * - ML-DSA: [RFC 9881 §4](https://www.rfc-editor.org/rfc/rfc9881#section-4),
 *   with the raw public key of
 *   [FIPS 204](https://doi.org/10.6028/NIST.FIPS.204) as the key.
 *
 * Legacy Ed25519 public keys are just the raw 32 bytes, without the
 * `SubjectPublicKeyInfo`.
 */
struct PublicKey
{
private:
    /* VTable anchor to avoid weak linkage of the vtable - it breaks
       dynamic_cast across shared libraries on Darwin. */
    virtual void anchor();

public:
    virtual ~PublicKey() = default;

    /**
     * @return which algorithm the key is for.
     */
    virtual KeyType getKeyType() const = 0;

    /**
     * @return the key as a DER `SubjectPublicKeyInfo`.
     */
    virtual Bytes toDER() const = 0;

    /**
     * @return true iff `sig` is a correct signature over `data` using
     * this key.
     */
    virtual bool verifyDetached(std::string_view data, const Signature & sig) const = 0;

    /**
     * @return whether `sig`, if it is correct, is the only correct one that
     * can be made from it without the secret key.
     *
     * This only matters for ECDSA, where one can negate `s`. The one with
     * the lower `s` is the normalised one, and the one we make. All
     * correct signatures of other algorithms are normalised.
     */
    virtual bool isNormalised(const Signature & sig) const = 0;

    /**
     * Public keys are equal when they are for the same algorithm, and
     * have the same key bits.
     */
    bool operator==(const PublicKey & other) const;

    /**
     * @param key the raw bytes of a public key of the given type.
     */
    static ref<const PublicKey> make(KeyType type, BytesView key);

    /**
     * Parse a public key in either of its forms: the raw bytes of an
     * Ed25519 key (the legacy form), or a DER `SubjectPublicKeyInfo`.
     *
     * Both forms are tried, and exactly one of them must parse correctly
     * for this function to succeed.
     */
    static ref<const PublicKey> parse(BytesView key);

    /**
     * The inverse of `parse`: the legacy form for Ed25519 keys, so that
     * anything that only knows that form can read them, and DER
     * otherwise.
     */
    virtual Bytes render() const = 0;
};

} // namespace nix::crypto
