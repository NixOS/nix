#pragma once
///@file

#include "nix/util/hash.hh"
#include "nix/util/json-impls.hh"
#include "nix/util/crypto/public-key.hh"
#include "nix/util/crypto/secret-key.hh"
#include "nix/util/crypto/signer.hh"

#include <map>
#include <memory>
#include <set>
#include <variant>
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
 * This is just a string. See @ref KeyId for what it means.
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

/**
 * Says which key: either by an ordinary name, or, for a *content-addressed*
 * key, by its hash.
 *
 * Both are written as a key name. One that is a SHA-256 hash in SRI form
 * (`sha256-<Base64>`) always means the one key with that hash.
 */
struct KeyId
{
    using Raw = std::variant<KeyName, Hash>;

private:

    /**
     * Invariants: a `KeyName` is valid, and is not a hash that should be a
     * `Hash` instead. A `Hash` is SHA-256.
     */
    Raw raw;

public:

    /**
     * Tell from a key name which sort it is.
     *
     * Only SHA-256 in exactly the SRI form that we write counts as a hash,
     * so that no key has more than one.
     *
     * @throws FormatError if the name is not valid; see `KeyName`.
     */
    KeyId(std::string_view name);

    KeyId(const KeyName & name)
        : KeyId(std::string_view{name})
    {
    }

    KeyId(const char * name)
        : KeyId(std::string_view{name})
    {
    }

    /**
     * @param hash the SHA-256 hash of a content-addressed key.
     */
    explicit KeyId(const Hash & hash);

    /**
     * @return the ID of @p key as a content-addressed key: the SHA-256 of
     * its DER `SubjectPublicKeyInfo`.
     *
     * It is that and not the form in which the key is otherwise written,
     * even for Ed25519, because the hash should also cover what the
     * algorithm is.
     */
    static KeyId hashOf(const crypto::PublicKey & key);

    const Raw & get() const &
    {
        return raw;
    }

    /* Would refer into a temporary. */
    const Raw & get() && = delete;

    bool isContentAddressed() const
    {
        return std::holds_alternative<Hash>(raw);
    }

    /**
     * The inverse of the constructor.
     */
    KeyName to_string() const;

    /**
     * Check that this may refer to @p key: if this is a hash, it must be the
     * hash of the key.
     *
     * @throws Error if not.
     */
    void check(const crypto::PublicKey & key) const;

    auto operator<=>(const KeyId &) const = default;
};

namespace named_signature {

/**
 * Parse a signature in the format `<key-name>:<signature-in-Base64>`.
 */
std::pair<KeyId, crypto::Signature> parse(std::string_view s);

/**
 * Render a signature in the format `<key-name>:<signature-in-Base64>`.
 */
std::string render(const KeyId & keyId, const crypto::Signature & sig);

} // namespace named_signature

/**
 * A set of signatures, each along with which key produced it.
 *
 * The same signature under the same key name is only stored once.
 *
 * This is a "newtype" (wrapper) rather than a mere type alias in order to
 * more easily support custom serialisation schemes:
 *
 * - The worker and serve protocols, which send a flat list of
 *   `<key-name>:<signature-in-Base64>` strings.
 *
 * - JSON, which is an object with these fields:
 *
 *   - `signatures`, an array of the signatures by keys with ordinary names.
 *
 *   - `signaturesByKeyHash`, an object from the hashes of
 *     content-addressed keys to their signatures. It is left out if there
 *     are none.
 *
 *   This is meant to be flattened into the object for whatever is signed.
 *   So when reading it, both fields are optional, and others are ignored.
 *
 * @note Multiple different signatures under the same key name are
 * still accepted, to preserve existing behavior, but inserting one
 * emits a warning. Since only one public key per name is trusted, at
 * most one of them can ever be valid. In the future this may become an
 * error.
 *
 * For content-addressed keys, there is no existing behavior to preserve, so
 * it already is one. All our algorithms sign deterministically, so a key
 * has no reason to sign the same thing in two different ways.
 */
struct Signatures
{
    /**
     * Invariant: none of the sets on the inside are empty.
     */
    using Named = std::map<KeyName, std::set<crypto::Signature>, std::less<>>;

    using ContentAddressed = std::map<Hash, crypto::Signature>;

private:

    Named named;

    ContentAddressed contentAddressed;

public:

    Signatures() = default;

    Signatures(std::initializer_list<std::pair<KeyId, crypto::Signature>> sigs);

    /**
     * @return Whether the signature was not already present.
     *
     * @throws Error if the key is content-addressed, and there already is a
     * different signature by it.
     */
    bool insert(const KeyId & keyId, crypto::Signature sig);

    bool insert(std::pair<KeyId, crypto::Signature> sig)
    {
        return insert(sig.first, std::move(sig.second));
    }

    void insert(const Signatures & sigs);

    bool contains(const KeyId & keyId, const crypto::Signature & sig) const;

    bool empty() const
    {
        return named.empty() && contentAddressed.empty();
    }

    /**
     * @return The total number of signatures, across all keys.
     */
    size_t total_size() const;

    const Named & getNamed() const &
    {
        return named;
    }

    /* Would refer into a temporary. */
    const Named & getNamed() && = delete;

    const ContentAddressed & getContentAddressed() const &
    {
        return contentAddressed;
    }

    /* Would refer into a temporary. */
    const ContentAddressed & getContentAddressed() && = delete;

    /**
     * All the signatures, each along with its key.
     */
    std::vector<std::pair<KeyId, const crypto::Signature &>> entries() const &;

    /* Would refer into a temporary. */
    std::vector<std::pair<KeyId, const crypto::Signature &>> entries() && = delete;

    /**
     * Parse signatures from a container of strings.
     *
     * Each string must be in the format `<key-name>:<signature-in-Base64>`.
     */
    template<typename Container>
    static Signatures parse(const Container & sigStrs);

    Strings toStrings() const;

    auto operator<=>(const Signatures &) const = default;
};

extern template Signatures Signatures::parse(const Strings &);
extern template Signatures Signatures::parse(const StringSet &);

/**
 * Public keys, by name or, if they are content-addressed, by hash.
 */
struct PublicKeys
{
private:

    std::map<KeyName, ref<const crypto::PublicKey>, std::less<>> named;

    /**
     * Invariant: every key is under its own hash.
     */
    std::map<Hash, ref<const crypto::PublicKey>> contentAddressed;

public:

    /**
     * Add a key, unless there already is one with that ID.
     *
     * @return Whether @p key is now the key with that ID: `false` means
     * that there already was a different one.
     *
     * @throws Error if @p keyId is a hash, but not that of @p key.
     */
    bool insert(const KeyId & keyId, ref<const crypto::PublicKey> key);

    /**
     * @return a null pointer if there is no such key.
     */
    std::shared_ptr<const crypto::PublicKey> find(const KeyId & keyId) const;
};

/**
 * Signers, each along with the ID of its key.
 *
 * This is backed by a `std::multimap` rather than `std::map` to
 * preserve existing behavior.
 *
 * @warning In the future, we may switch this to `std::map`. Multiple signers with
 * the same name will be warned if they are encountered to prepare for this.
 */
struct NamedSigners
{
    using Map = std::multimap<KeyId, std::unique_ptr<crypto::Signer>, std::less<>>;

    NamedSigners() = default;

    /**
     * A signer with the same public key as an earlier one under the same
     * name is skipped. A signer with a different public key is kept, with
     * a warning, since verifiers only trust one key per name.
     */
    explicit NamedSigners(std::vector<std::pair<KeyId, std::unique_ptr<crypto::Signer>>> signers);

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
 * @throws Error if the name is a hash, but not that of the key.
 *
 * The raw Base64 is not displayed in error messages, to avoid
 * leaking private keys.
 */
std::pair<KeyId, std::unique_ptr<crypto::SecretKey>> parse(std::string_view s);

/**
 * Render the secret key of a signer in the format
 * `<name>:<key-in-Base64>`.
 */
std::string render(const KeyId & keyId, const crypto::SecretKey & signer);

} // namespace named_secret_key

namespace named_public_key {

/**
 * Parse a public key in the format `<name>:<key-in-Base64>`.
 *
 * @throws Error if the name is a hash, but not that of the key.
 */
std::pair<KeyId, ref<const crypto::PublicKey>> parse(std::string_view s);

/**
 * Render a public key in the format `<name>:<key-in-Base64>`.
 */
std::string render(const KeyId & keyId, const crypto::PublicKey & key);

} // namespace named_public_key

/**
 * @return true iff ‘sig’ is a correct signature over ‘data’ using the
 * public key that ‘keyId’ refers to.
 */
bool verifyDetached(
    std::string_view data, const KeyId & keyId, const crypto::Signature & sig, const PublicKeys & publicKeys);

PublicKeys getDefaultPublicKeys();

} // namespace nix

JSON_IMPL(nix::Signatures)
