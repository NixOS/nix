#pragma once
///@file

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
     * The raw secret key bytes, suitable for `make`.
     */
    virtual std::string rawSecretKey() const = 0;

    /**
     * A signer whose secret key is held in this machine's RAM.
     *
     * @param secretKey the raw secret key bytes: the 32-byte Ed25519 seed
     * followed by the 32-byte public key.
     */
    static std::unique_ptr<SecretKey> make(std::string secretKey);

    /**
     * Generate a new Ed25519 secret key, held in this machine's RAM.
     */
    static std::unique_ptr<SecretKey> generate();
};

} // namespace nix::crypto
