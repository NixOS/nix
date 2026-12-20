#pragma once
///@file

#include "nix/util/crypto/public-key.hh"

#include <string>
#include <string_view>

namespace nix::crypto {

struct SecretKey
{
    /**
     * The raw secret key bytes: the 32-byte seed followed by the
     * 32-byte public key.
     */
    std::string key;

    /**
     * @param key the raw secret key bytes.
     */
    static SecretKey fromRaw(std::string key);

    /**
     * Return a detached signature of the given string.
     */
    Signature signDetached(std::string_view s) const;

    PublicKey toPublicKey() const;

    static SecretKey generate();

private:

    explicit SecretKey(std::string key)
        : key(std::move(key))
    {
    }
};

} // namespace nix::crypto
