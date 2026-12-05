#pragma once
///@file

#include "nix/util/json-impls.hh"
#include "nix/util/signature/local-keys.hh"
#include "nix/util/signature/signer.hh"

#include <algorithm>
#include <compare>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>

namespace nix {

struct KeyName;

/**
 * Why a string is not a valid key name; see `KeyName`.
 */
enum class KeyNameProblem {
    Empty,
    Colon,
    Space,
    Control,
};

/**
 * Why @p s is not a valid key name, or `std::nullopt` if it is.
 *
 * In the header and `constexpr` so that `operator""_keyName` can check
 * literals at compile time.
 */
constexpr std::optional<KeyNameProblem> whyKeyNameInvalid(std::string_view s) noexcept
{
    if (s.empty())
        return KeyNameProblem::Empty;
    for (unsigned char c : s) {
        if (c == ':')
            return KeyNameProblem::Colon;
        if (c == ' ')
            return KeyNameProblem::Space;
        if (c < 0x20 || c == 0x7f)
            return KeyNameProblem::Control;
    }
    return std::nullopt;
}

/**
 * A borrowed `KeyName`: a view of a valid key name.
 *
 * See `KeyName` for what makes a key name valid.
 */
struct BorrowedKeyName
{
    /**
     * The owning counterpart of this view.
     */
    using Owned = KeyName;

    /**
     * @throws FormatError if `s` is not a valid key name.
     *
     * `constexpr` so that `operator""_keyName` can use it.
     */
    static constexpr BorrowedKeyName parse(std::string_view s)
    {
        if (auto problem = whyKeyNameInvalid(s))
            throwInvalid(s, *problem);
        return BorrowedKeyName{s};
    }

    constexpr std::string_view view() const
    {
        return name;
    }

    auto operator<=>(const BorrowedKeyName &) const = default;

private:

    explicit constexpr BorrowedKeyName(std::string_view name)
        : name(name)
    {
    }

    /**
     * The branch of `parse` which doesn't need to go in the header.
     */
    [[noreturn]] static void throwInvalid(std::string_view s, KeyNameProblem problem);

    std::string_view name;

    friend struct KeyName;
};

std::ostream & operator<<(std::ostream & str, BorrowedKeyName name);

/**
 * A string literal for `operator""_keyName`.
 */
template<size_t N>
struct KeyNameLiteral
{
    char data[N];

    consteval KeyNameLiteral(const char (&s)[N])
    {
        static_assert(N > 0);
        std::copy_n(s, N, data);
    }

    constexpr std::string_view view() const
    {
        return {data, N - 1};
    }

    /**
     * Whether this is a valid key name.
     */
    constexpr bool valid() const
    {
        return !whyKeyNameInvalid(view());
    }
};

/**
 * A `BorrowedKeyName` of a string literal, checked at compile time. For
 * example, `"cache.nixos.org-1"_keyName`. It refers to the literal
 * itself, so needs no copying or allocation; it converts to a `KeyName`
 * where one is needed.
 */
template<KeyNameLiteral L>
    requires(L.valid())
consteval BorrowedKeyName operator""_keyName()
{
    /* Checked by a constraint, like `operator""_filename`, so that the
       compiler reports the unsatisfied `L.valid()`. */
    return BorrowedKeyName::parse(L.view());
}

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
struct KeyName
{
    /**
     * The borrowed counterpart of this type.
     */
    using Borrowed = BorrowedKeyName;

    /**
     * @throws FormatError if `s` is not a valid key name.
     */
    static KeyName parse(std::string_view s)
    {
        return KeyName(BorrowedKeyName::parse(s));
    }

    KeyName(BorrowedKeyName name)
        : name(name.view())
    {
    }

    operator BorrowedKeyName() const
    {
        return BorrowedKeyName(name);
    }

    std::string_view view() const
    {
        return name;
    }

    auto operator<=>(const KeyName &) const = default;

    /* Needed explicitly, since declaring the `BorrowedKeyName` overload
       below stops this from being implicitly declared. */
    bool operator==(const KeyName &) const = default;

    friend bool operator==(const KeyName & a, BorrowedKeyName b)
    {
        return a.view() == b.view();
    }

    friend std::strong_ordering operator<=>(const KeyName & a, BorrowedKeyName b)
    {
        return a.view() <=> b.view();
    }

private:

    std::string name;
};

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

JSON_IMPL(nix::KeyName)
JSON_IMPL(nix::NamedSignatures)
