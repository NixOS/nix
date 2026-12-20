#pragma once
///@file

#include "nix/util/json-impls.hh"

#include <map>

namespace nix {

/**
 * A cryptographic signature along with the name of the key that produced it.
 *
 * Serialized as `<key-name>:<signature-in-Base64>`.
 */
struct Signature
{
    std::string keyName;

    /**
     * The raw decoded signature bytes.
     */
    std::string sig;

    /**
     * Parse a signature in the format `<key-name>:<signature-in-Base64>`.
     */
    static Signature parse(std::string_view);

    /**
     * Parse multiple signatures from a container of strings.
     *
     * Each string must be in the format `<key-name>:<signature-in-Base64>`.
     */
    template<typename Container>
    static std::set<Signature> parseMany(const Container & sigStrs);

    std::string to_string() const;

    static Strings toStrings(const std::set<Signature> & sigs);

    auto operator<=>(const Signature &) const = default;
};

extern template std::set<Signature> Signature::parseMany(const Strings &);
extern template std::set<Signature> Signature::parseMany(const StringSet &);

struct PublicKey;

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

} // namespace nix

JSON_IMPL(nix::Signature)
