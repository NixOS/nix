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
     * Only known @ref KeyType and not arbitrary @ref Oid because no need at
     * this time to preserve arbitrary public keys we don't understand.
     */
    virtual KeyType getKeyType() const = 0;

    /**
     * The key in the form it is written in: for Ed25519, the raw key
     * bytes.
     */
    virtual Bytes render() const = 0;

    /**
     * @return true iff `sig` is a correct signature over `data` using
     * this key.
     */
    virtual bool verifyDetached(std::string_view data, const Signature & sig) const = 0;

    /**
     * Public keys are equal when they are for the same algorithm, and
     * have the same key bits.
     */
    bool operator==(const PublicKey & other) const;

    /**
     * @param key the raw bytes of a public key of the given type.
     */
    static ref<const PublicKey> make(KeyType type, BytesView key);
};

} // namespace nix::crypto
