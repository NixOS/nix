#pragma once
///@file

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
     * The raw public key bytes.
     */
    virtual std::string rawPublicKey() const = 0;

    /**
     * @return true iff `sig` is a correct signature over `data` using
     * this key.
     */
    virtual bool verifyDetached(std::string_view data, const Signature & sig) const = 0;

    /**
     * @param key the raw bytes of an Ed25519 public key.
     */
    static ref<const PublicKey> make(std::string key);
};

} // namespace nix::crypto
