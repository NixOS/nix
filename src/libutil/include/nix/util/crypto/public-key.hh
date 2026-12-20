#pragma once
///@file

#include "nix/util/crypto/signature.hh"

#include <map>

namespace nix::crypto {

struct PublicKey
{
    std::string name;
    std::string key;

    /**
     * Parse a public key in the format `<name>:<key-in-Base64>`.
     */
    PublicKey(std::string_view data);

    std::string to_string() const;

    /**
     * @return true iff `sig` and this key's names match, and `sig` is a
     * correct signature over `data` using the given public key.
     */
    bool verifyDetached(std::string_view data, const Signature & sig) const;

    /**
     * @return true iff `sig` is a correct signature over `data` using the
     * given public key.
     *
     * @param sig the raw signature bytes (not Base64 encoded).
     */
    bool verifyDetachedAnon(std::string_view data, const Signature & sig) const;

private:
    PublicKey(std::string_view name, std::string && key)
        : name(name)
        , key(std::move(key))
    {
    }
    friend struct SecretKey;
};

/**
 * Map from key names to public keys
 */
typedef std::map<std::string, PublicKey> PublicKeys;

/**
 * @return true iff ‘sig’ is a correct signature over ‘data’ using one
 * of the given public keys.
 */
bool verifyDetached(std::string_view data, const Signature & sig, const PublicKeys & publicKeys);

} // namespace nix::crypto
