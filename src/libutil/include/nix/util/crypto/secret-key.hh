#pragma once
///@file

#include "nix/util/crypto/key-type.hh"
#include "nix/util/crypto/signer.hh"

#include <memory>
#include <string>

namespace nix::crypto {

/**
 * A signer whose secret key is merely in memory, and thus can be imported and
 * exported from raw bytes to load and save it.
 */
struct SecretKey : Signer
{
private:
    /* VTable anchor to avoid weak linkage of the vtable - it breaks
       dynamic_cast across shared libraries on Darwin. */
    void anchor() override;

public:
    /**
     * @return the key in DER: an `ECPrivateKey`
     * ([RFC 5915](https://www.rfc-editor.org/rfc/rfc5915), also known as
     * SEC1) for ECDSA, and a PKCS#8 `PrivateKeyInfo` otherwise. This is
     * what OpenSSL writes, and also Determinate Nix.
     */
    virtual Bytes toDER() const = 0;

    /**
     * A signer whose secret key is held in this machine's RAM.
     *
     * @param secretKey the raw bytes of a secret key of the given type.
     * For Ed25519, that is the 32-byte seed followed by the 32-byte
     * public key. For ML-DSA, that is the expanded secret key of
     * [FIPS 204](https://doi.org/10.6028/NIST.FIPS.204), not the seed. Not
     * supported for ECDSA, which has several raw forms and no use for
     * them here: `parse` reads its DER form.
     */
    static std::unique_ptr<SecretKey> make(KeyType type, BytesView secretKey);

    /**
     * Parse a secret key in either of its forms: the libsodium-style
     * bytes of an Ed25519 key (the legacy form), or the DER form of
     * `toDER`.
     *
     * Both forms are tried, and exactly one of them must parse correctly
     * for this function to succeed.
     */
    static std::unique_ptr<SecretKey> parse(BytesView secretKey);

    /**
     * The inverse of `parse`: the legacy form for Ed25519 keys, so that
     * anything that only knows that form can read them, and DER
     * otherwise.
     */
    virtual Bytes render() const = 0;

    /**
     * Generate a new secret key, held in this machine's RAM.
     */
    static std::unique_ptr<SecretKey> generate(KeyType type);
};

} // namespace nix::crypto
