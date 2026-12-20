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
     * The key in the form it is written in, suitable for `make`: for
     * Ed25519, the 32-byte seed followed by the 32-byte public key.
     */
    virtual Bytes render() const = 0;

    /**
     * A signer whose secret key is held in this machine's RAM.
     *
     * @param secretKey the raw bytes of a secret key of the given type.
     * For Ed25519, that is the 32-byte seed followed by the 32-byte
     * public key.
     */
    static std::unique_ptr<SecretKey> make(KeyType type, BytesView secretKey);

    /**
     * Generate a new secret key, held in this machine's RAM.
     */
    static std::unique_ptr<SecretKey> generate(KeyType type);
};

} // namespace nix::crypto
