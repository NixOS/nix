#pragma once
///@file

#include "nix/util/json-impls.hh"
#include "nix/util/crypto/public-key.hh"
#include "nix/util/crypto/secret-key.hh"
#include "nix/util/crypto/signer.hh"

#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <vector>

namespace nix {

/**
 * The name of a key, used to say which key produced a signature.
 *
 * Invariants:
 *
 * - It is non-empty.
 *
 * - It contains no `:`, because `<key-name>:<Base64>` is split at the
 *   first `:`.
 *
 * - It contains no whitespace or other ASCII control characters,
 *   because key names are stored in whitespace-separated lists (the
 *   `sigs` database column, the key settings) and line-based files
 *   (`.narinfo`), and are printed in messages.
 *
 * Other bytes, including non-ASCII ones, are allowed.
 *
 * @note These invariants are enforced at the byte, not character, level.
 * Decoding is not necessary. Like our `Filename` type (and Linux filenames in
 * general), key names are arbitrary byte strings subject to certain byte-level
 * rules; any human-readability of key names as ASCII or UTF-8 is only
 * "conventional" and not a formal criterion.
 */
using KeyName = std::string;

namespace key_name {

/**
 * Check that @p s is a valid key name; see `KeyName`.
 *
 * @throws FormatError if it is not.
 */
void validate(std::string_view s);

} // namespace key_name

namespace named_signature {

/**
 * Parse a signature in the format `<key-name>:<signature-in-Base64>`.
 */
std::pair<KeyName, crypto::Signature> parse(std::string_view s);

/**
 * Render a signature in the format `<key-name>:<signature-in-Base64>`.
 */
std::string render(const KeyName & keyName, const crypto::Signature & sig);

} // namespace named_signature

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
    /**
     * Invariant: none of the sets on the inside are empty.
     */
    using Map = std::map<KeyName, std::set<crypto::Signature>, std::less<>>;

private:

    Map map;

public:

    NamedSignatures() = default;

    NamedSignatures(std::initializer_list<std::pair<KeyName, crypto::Signature>> sigs);

    /**
     * @return Whether the signature was not already present.
     */
    bool insert(KeyName keyName, crypto::Signature sig);

    bool insert(std::pair<KeyName, crypto::Signature> sig)
    {
        return insert(std::move(sig.first), std::move(sig.second));
    }

    void insert(const NamedSignatures & sigs);

    bool contains(const KeyName & keyName, const crypto::Signature & sig) const;

    /**
     * @return The total number of signatures, across all key names.
     */
    size_t total_size() const;

    const Map & get() const &
    {
        return map;
    }

    /* Would refer into a temporary. */
    const Map & get() && = delete;

    /**
     * All the signatures, each along with its key name, as a flat range
     * of `std::pair<const KeyName &, const Signature &>`.
     */
    auto entries() const &
    {
        return map | std::views::transform([](const Map::value_type & entry) {
                   return entry.second | std::views::transform([&keyName = entry.first](const crypto::Signature & sig) {
                              return std::pair<const KeyName &, const crypto::Signature &>{keyName, sig};
                          });
               })
               | std::views::join;
    }

    /* Would refer into a temporary. */
    auto entries() && = delete;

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
using NamedPublicKeys = std::map<KeyName, ref<const crypto::PublicKey>, std::less<>>;

/**
 * Signers, keyed by the name of their key.
 *
 * This is backed by a `std::multimap` rather than `std::map` to
 * preserve existing behavior.
 *
 * @warning In the future, we may switch this to `std::map`. Multiple signers with
 * the same name will be warned if they are encountered to prepare for this.
 */
struct NamedSigners
{
    using Map = std::multimap<KeyName, std::unique_ptr<crypto::Signer>, std::less<>>;

    NamedSigners() = default;

    /**
     * A signer with the same public key as an earlier one under the same
     * name is skipped. A signer with a different public key is kept, with
     * a warning, since verifiers only trust one key per name.
     */
    explicit NamedSigners(std::vector<std::pair<KeyName, std::unique_ptr<crypto::Signer>>> signers);

    const Map & get() const &
    {
        return map;
    }

    /* Would refer into a temporary. */
    const Map & get() && = delete;

private:

    Map map;
};

namespace named_secret_key {

/**
 * Parse a secret key in the format `<name>:<key-in-Base64>`, as a
 * signer using it.
 *
 * The raw Base64 is not displayed in error messages, to avoid
 * leaking private keys.
 */
std::pair<KeyName, std::unique_ptr<crypto::SecretKey>> parse(std::string_view s);

/**
 * Render the secret key of a signer in the format
 * `<name>:<key-in-Base64>`.
 */
std::string render(const KeyName & name, const crypto::SecretKey & signer);

} // namespace named_secret_key

namespace named_public_key {

/**
 * Parse a public key in the format `<name>:<key-in-Base64>`.
 */
std::pair<KeyName, ref<const crypto::PublicKey>> parse(std::string_view s);

/**
 * Render a public key in the format `<name>:<key-in-Base64>`.
 */
std::string render(const KeyName & name, const crypto::PublicKey & key);

} // namespace named_public_key

/**
 * @return true iff ‘sig’ is a correct signature over ‘data’ using the
 * public key named ‘keyName’.
 */
bool verifyDetached(
    std::string_view data, const KeyName & keyName, const crypto::Signature & sig, const NamedPublicKeys & publicKeys);

NamedPublicKeys getDefaultPublicKeys();

} // namespace nix

JSON_IMPL(nix::NamedSignatures)
