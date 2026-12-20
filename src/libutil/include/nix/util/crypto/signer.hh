#pragma once

#include "nix/util/types.hh"
#include "nix/util/crypto/public-key.hh"

namespace nix::crypto {

/**
 * An abstract signer
 *
 * Derive from this class to implement a custom signature scheme.
 *
 * It is only necessary to implement signature of bytes and provide a
 * public key.
 */
struct Signer
{
private:
    /* VTable anchor to avoid weak linkage of the vtable - it breaks
       dynamic_cast across shared libraries on Darwin. */
    virtual void anchor();

public:
    virtual ~Signer() = default;

    /**
     * Only known @ref KeyType and not arbitrary @ref Oid because no need at
     * this time to preserve arbitrary secret keys we don't understand.
     */
    virtual KeyType getKeyType() const = 0;

    /**
     * Sign the given data, creating a (detached) signature.
     *
     * @param data data to be signed.
     *
     * @return the [detached
     * signature](https://en.wikipedia.org/wiki/Detached_signature),
     * i.e. just the signature itself without a copy of the signed data.
     */
    virtual Signature signDetached(std::string_view data) const = 0;

    /**
     * View the public key associated with this `Signer`.
     */
    virtual ref<const PublicKey> getPublicKey() const = 0;
};

} // namespace nix::crypto
