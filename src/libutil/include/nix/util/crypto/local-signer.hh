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
struct LocalSigner : Signer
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
     * @param secretKey the raw bytes of a secret key of the given type.
     * For Ed25519, that is the 32-byte seed followed by the 32-byte
     * public key.
     */
    static std::unique_ptr<LocalSigner> make(KeyType type, std::string secretKey);

    /**
     * Generate a new secret key, held in this machine's RAM.
     */
    static std::unique_ptr<LocalSigner> generate(KeyType type);
};

} // namespace nix::crypto
