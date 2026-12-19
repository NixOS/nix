#pragma once
///@file

#include "nix/util/crypto/signature.hh"

#include <string>
#include <string_view>

namespace nix::crypto {

struct PublicKey
{
    /**
     * The raw public key bytes.
     */
    std::string key;

    /**
     * @param key the raw public key bytes.
     */
    static PublicKey fromRaw(std::string key);

    /**
     * @return true iff `sig` is a correct signature over `data` using
     * this key.
     */
    bool verifyDetached(std::string_view data, const Signature & sig) const;

private:

    explicit PublicKey(std::string key)
        : key(std::move(key))
    {
    }
};

} // namespace nix::crypto
