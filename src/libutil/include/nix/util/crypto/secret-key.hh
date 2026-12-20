#pragma once
///@file

#include "nix/util/crypto/public-key.hh"

#include <string>
#include <string_view>

namespace nix::crypto {

struct SecretKey
{
    std::string name;
    std::string key;

    /**
     * Parse a secret key in the format `<name>:<key-in-Base64>`.
     *
     * The raw Base64 is not displayed in error messages, to avoid
     * leaking private keys.
     */
    SecretKey(std::string_view s);

    std::string to_string() const;

    /**
     * Return a detached signature of the given string.
     */
    Signature signDetached(std::string_view s) const;

    PublicKey toPublicKey() const;

    static SecretKey generate(std::string_view name);

private:
    SecretKey(std::string_view name, std::string && key)
        : name(name)
        , key(std::move(key))
    {
    }
};

} // namespace nix::crypto
