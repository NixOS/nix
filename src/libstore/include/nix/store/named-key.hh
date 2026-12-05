#pragma once
///@file

#include "nix/util/json-impls.hh"
#include "nix/util/signature/local-keys.hh"
#include "nix/util/signature/signer.hh"

#include <map>
#include <memory>
#include <ranges>
#include <set>

namespace nix {

/**
 * The name of a key, used to say which key produced a signature.
 */
using KeyName = std::string;

/**
 * A borrowed `KeyName`.
 */
using BorrowedKeyName = std::string_view;

/**
 * Parse a signature in the format `<key-name>:<signature-in-Base64>`.
 */
std::pair<KeyName, Signature> parseNamedSignature(std::string_view s);

/**
 * Render a signature in the format `<key-name>:<signature-in-Base64>`.
 */
std::string to_string(BorrowedKeyName keyName, const Signature & sig);

/**
 * A set of signatures, each along with the name of the key that
 * produced it.
 *
 * The same signature under the same key name is only stored once.
 *
 * This is a "newtype" (wrapper) rather than a mere type alias in order to
 * more easily support custom serialisation schemes: JSON (for `nix
 * path-info` back compat) and the worker and serve protocols, which send
 * a flat list of `<key-name>:<signature-in-Base64>` strings.
 *
 * @note Multiple different signatures under the same key name are
 * still accepted, to preserve existing behavior, but inserting one
 * emits a warning. Since only one public key per name is trusted, at
 * most one of them can ever be valid. In the future this may become an
 * error.
 */
struct NamedSignatures
{
    using Map = std::map<KeyName, std::set<Signature>, std::less<>>;

private:

    /**
     * Invariant: none of the sets are empty.
     */
    Map map;

public:

    NamedSignatures() = default;

    NamedSignatures(std::initializer_list<std::pair<KeyName, Signature>> sigs);

    /**
     * @return Whether the signature was not already present.
     */
    bool insert(KeyName keyName, Signature sig);

    bool insert(std::pair<KeyName, Signature> sig)
    {
        return insert(std::move(sig.first), std::move(sig.second));
    }

    void insert(const NamedSignatures & sigs);

    bool contains(BorrowedKeyName keyName, const Signature & sig) const;

    /**
     * @return The total number of signatures, across all key names.
     */
    size_t total_size() const;

    const Map & get() const
    {
        return map;
    }

    /**
     * All the signatures, each along with its key name, as a flat range
     * of `std::pair<const KeyName &, const Signature &>`.
     */
    auto entries() const
    {
        return map | std::views::transform([](const Map::value_type & entry) {
                   return entry.second | std::views::transform([&keyName = entry.first](const Signature & sig) {
                              return std::pair<const KeyName &, const Signature &>{keyName, sig};
                          });
               })
               | std::views::join;
    }

    /**
     * Parse signatures from a container of strings.
     *
     * Each string must be in the format `<key-name>:<signature-in-Base64>`.
     */
    template<typename Container>
    static NamedSignatures parse(const Container & sigStrs);

    Strings toStrings() const;

    auto operator<=>(const NamedSignatures &) const = default;
};

extern template NamedSignatures NamedSignatures::parse(const Strings &);
extern template NamedSignatures NamedSignatures::parse(const StringSet &);

/**
 * Map from key names to public keys
 */
using NamedPublicKeys = std::map<KeyName, PublicKey, std::less<>>;

/**
 * Map from key names to signers
 *
 * This is a `std::multimap` rather than `std::map` to preserve existing
 * behavior.
 *
 * @warning In the future, we may switch this to `std::map`. Multiple signers with
 * the same name will be warned if they are encountered to prepare for this.
 */
using NamedSigners = std::multimap<KeyName, std::unique_ptr<Signer>, std::less<>>;

/**
 * Add a signer under the given key name.
 *
 * A signer with the same public key as one already under that name is
 * skipped. A signer with a different public key is added, with a warning,
 * since verifiers only trust one key per name.
 */
void addSigner(NamedSigners & signers, KeyName keyName, std::unique_ptr<Signer> signer);

/**
 * Parse a secret key in the format `<name>:<key-in-Base64>`.
 *
 * The raw Base64 is not displayed in error messages, to avoid
 * leaking private keys.
 */
std::pair<KeyName, SecretKey> parseNamedSecretKey(std::string_view s);

/**
 * Parse a public key in the format `<name>:<key-in-Base64>`.
 */
std::pair<KeyName, PublicKey> parseNamedPublicKey(std::string_view s);

/**
 * Render a secret key in the format `<name>:<key-in-Base64>`.
 */
std::string to_string(BorrowedKeyName name, const SecretKey & key);

/**
 * Render a public key in the format `<name>:<key-in-Base64>`.
 */
std::string to_string(BorrowedKeyName name, const PublicKey & key);

/**
 * @return true iff ‘sig’ is a correct signature over ‘data’ using the
 * public key named ‘keyName’.
 */
bool verifyDetached(
    std::string_view data, BorrowedKeyName keyName, const Signature & sig, const NamedPublicKeys & publicKeys);

NamedPublicKeys getDefaultPublicKeys();

} // namespace nix

JSON_IMPL(nix::NamedSignatures)
