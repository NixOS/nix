#pragma once
///@file

#include <variant>
#include "nix/util/hash.hh"
#include "nix/store/path.hh"
#include "nix/util/file-content-address.hh"
#include "nix/util/variant-wrapper.hh"
#include "nix/util/json-impls.hh"

namespace nix {

/*
 * Content addressing method
 */

/**
 * Compute the prefix to the hash algorithm which indicates how the
 * files were ingested.
 */
std::string_view makeFileIngestionPrefix(file::IngestionMethod m);

/**
 * Like the other `makeFileIngestionPrefix`, but for merkle methods also
 * includes a tag for the type of the root file, e.g. `git:dir:`.
 *
 * The three-letter tags are in the style of [Software Hash
 * Identifiers](https://www.swhid.org/) (SWHIDs), and `dir` is the same.
 * SWHIDs use `cnt` for the contents of any sort of file, leaving out
 * what distinguishes them, so we have `reg`, `exe`, and `sym` instead.
 */
std::string makeFileIngestionPrefix(const file::IngestionMethodWithTypeAsNeeded & m);

/**
 * Parse and remove a file type tag, as in the prefixes made by
 * `makeFileIngestionPrefix`, and the `:` after it.
 *
 * @return `std::nullopt` if there was no such prefix, in which case `s`
 * is unchanged.
 */
std::optional<merkle::Mode> parseFileTypePrefix(std::string_view & s);

/**
 * An enumeration of all the ways we can content-address store objects.
 *
 * Just the type of a content address. Combine with the hash itself, and
 * we have a `ContentAddress` as defined below. Combine that, in turn,
 * with info on references, and we have `ContentAddressWithReferences`,
 * as defined further below.
 */
struct ContentAddressMethod
{
    enum struct Raw {
        /**
         * Calculate a store path using the `file::IngestionMethod::Flat`
         * hash of the file system objects, and references.
         *
         * See `store-object/content-address.md#method-flat` in the
         * manual.
         */
        Flat,

        /**
         * Calculate a store path using the
         * `file::IngestionMethod::NixArchive` hash of the file system
         * objects, and references.
         *
         * See `store-object/content-address.md#method-flat` in the
         * manual.
         */
        NixArchive,

        /**
         * Calculate a store path using the `file::IngestionMethod::Git`
         * hash of the file system objects, and references.
         *
         * Part of `ExperimentalFeature::GitHashing`.
         *
         * See `store-object/content-address.md#method-git` in the
         * manual.
         */
        Git,

        /**
         * Calculate a store path using the `file::IngestionMethod::Flat`
         * hash of the file system objects, and references, but in a
         * different way than `ContentAddressMethod::Raw::Flat`.
         *
         * See `store-object/content-address.md#method-text` in the
         * manual.
         */
        Text,
    };

    Raw raw;

    bool operator==(const ContentAddressMethod &) const = default;
    auto operator<=>(const ContentAddressMethod &) const = default;

    MAKE_WRAPPER_CONSTRUCTOR(ContentAddressMethod);

    /**
     * Parse a content addressing method (name).
     *
     * The inverse of `render`.
     */
    static ContentAddressMethod parse(std::string_view rawCaMethod);

    /**
     * Render a content addressing method (name).
     *
     * The inverse of `parse`.
     */
    std::string_view render() const;

    /**
     * Parse the prefix tag which indicates how the files
     * were ingested, with the fixed output case not prefixed for back
     * compat.
     *
     * @param m A string that should begin with the
     * prefix. On return, the remainder of the string after the
     * prefix.
     */
    static ContentAddressMethod parsePrefix(std::string_view & m);

    /**
     * Render the prefix tag which indicates how the files were ingested.
     *
     * The rough inverse of `parsePrefix()`.
     */
    std::string_view renderPrefix() const;

    /**
     * Parse a content addressing method and hash algorithm.
     */
    static std::pair<ContentAddressMethod, HashAlgorithm> parseWithAlgo(std::string_view rawCaMethod);

    /**
     * Render a content addressing method and hash algorithm in a
     * nicer way, prefixing both cases.
     *
     * The rough inverse of `parse()`.
     */
    std::string renderWithAlgo(HashAlgorithm ha) const;

    /**
     * Get the underlying way to content-address file system objects.
     *
     * Different ways of hashing store objects may use the same method
     * for hashing file systeme objects.
     */
    file::IngestionMethod getFileIngestionMethod() const;

    /**
     * The file::SerialisationMethod that is recommended for this content addressing method.
     * In some circumstances, other methods are also valid.
     * Note that `Git` is mapped to `NixArchive`, even though it could represent a single file.
     * There is no support for flat serialisation of merkle objects; and even if there were,
     * it would be unable to represent executable files.
     */
    file::SerialisationMethod getFileSerialisationMethod() const;
};

/**
 * A `ContentAddressMethod`, along with whatever is needed besides the
 * hash (and references) to identify a store object addressed that way.
 *
 * This is to `ContentAddressMethod` as `file::IngestionMethodWithTypeAsNeeded` is to
 * `file::IngestionMethod`.
 */
struct ContentAddressMethodWithTypeAsNeeded
{
    /**
     * The methods which need nothing else. See the cases of
     * `ContentAddressMethod::Raw` with the same names.
     */
    enum struct NonMerkle {
        Flat,
        NixArchive,
        Text,
    };

    using enum NonMerkle;

    using Raw = std::variant<NonMerkle, file::TypedMerkleMethod>;

    Raw raw;

    bool operator==(const ContentAddressMethodWithTypeAsNeeded &) const = default;
    auto operator<=>(const ContentAddressMethodWithTypeAsNeeded &) const = default;

    MAKE_WRAPPER_CONSTRUCTOR(ContentAddressMethodWithTypeAsNeeded);

    /**
     * Combine a method and file type which come from somewhere that does
     * not guarantee they go together, e.g. because they were just
     * parsed.
     *
     * @throws UsageError if there is no file type but the method needs
     * one, or vice versa.
     */
    static ContentAddressMethodWithTypeAsNeeded make(ContentAddressMethod method, std::optional<merkle::Mode> fileType);

    /**
     * Combine a method with the type of an actual file, e.g. one that was
     * just hashed. The file type is dropped if the method does not need
     * it.
     */
    static ContentAddressMethodWithTypeAsNeeded forFile(ContentAddressMethod method, merkle::Mode fileType);

    /**
     * Forget the file type (if any).
     */
    ContentAddressMethod withoutFileType() const;

    /**
     * The type of the root file, just for merkle methods.
     */
    std::optional<merkle::Mode> getFileType() const;

    /**
     * Like `ContentAddressMethod::renderPrefix`, but including the file
     * type (if any).
     */
    std::string renderPrefix() const;

    /**
     * Like `ContentAddressMethod::getFileIngestionMethod`.
     */
    file::IngestionMethodWithTypeAsNeeded getFileIngestionMethod() const;
};

/*
 * Mini content address
 */

/**
 * We've accumulated several types of content-addressed paths over the
 * years; fixed-output derivations support multiple hash algorithms and
 * serialisation methods (flat file vs NAR). Thus, `ca` has one of the
 * following forms:
 *
 * - `TextIngestionMethod`:
 *   `text:sha256:<sha256 hash of file contents>`
 *
 * - `FixedIngestionMethod`:
 *   `fixed:<r?>:<hash algorithm>:<hash of file contents>`
 *
 * - `file::IngestionMethod::Git`:
 *   `fixed:git:<dir|reg|exe|sym>:<hash algorithm>:<hash of Git object>`
 */
struct ContentAddress
{
    /**
     * How the file system objects are serialized
     */
    ContentAddressMethodWithTypeAsNeeded method;

    /**
     * Hash of that serialization
     */
    Hash hash;

    bool operator==(const ContentAddress &) const = default;
    auto operator<=>(const ContentAddress &) const = default;

    /**
     * Compute the content-addressability assertion
     * (`ValidPathInfo::ca`) for paths created by
     * `Store::makeFixedOutputPath()` / `Store::addToStore()`.
     */
    std::string render() const;

    /**
     * Render the hash for humans, e.g. in error messages. The file type
     * (if any) is put in parentheses after it.
     */
    std::string renderHash(HashFormat hashFormat) const;

    static ContentAddress parse(std::string_view rawCa);

    static std::optional<ContentAddress> parseOpt(std::string_view rawCaOpt);

    std::string printMethodAlgo() const;
};

/**
 * Render the `ContentAddress` if it exists to a string, return empty
 * string otherwise.
 */
std::string renderContentAddress(std::optional<ContentAddress> ca);

/*
 * Full content address
 *
 * See the schema for store paths in store-api.cc
 */

/**
 * A set of references to other store objects.
 *
 * References to other store objects are tracked with store paths, self
 * references however are tracked with a boolean.
 */
struct StoreReferences
{
    /**
     * References to other store objects
     */
    StorePathSet others;

    /**
     * Reference to this store object
     */
    bool self = false;

    /**
     * @return true iff no references, i.e. others is empty and self is
     * false.
     */
    bool empty() const;

    /**
     * Returns the numbers of references, i.e. the size of others + 1
     * iff self is true.
     */
    size_t size() const;

    bool operator==(const StoreReferences &) const = default;
    // TODO libc++ 16 (used by darwin) missing `std::map::operator <=>`, can't do yet.
    // auto operator <=>(const StoreReferences &) const = default;
};

// This matches the additional info that we need for makeTextPath
struct TextInfo
{
    /**
     * Hash of the contents of the text/file.
     */
    Hash hash;

    /**
     * References to other store objects only; self references
     * disallowed
     */
    StorePathSet references;

    bool operator==(const TextInfo &) const = default;
    // TODO libc++ 16 (used by darwin) missing `std::map::operator <=>`, can't do yet.
    // auto operator <=>(const TextInfo &) const = default;
};

struct FixedOutputInfo
{
    /**
     * How the file system objects are serialized
     */
    file::IngestionMethodWithTypeAsNeeded method;

    /**
     * Hash of that serialization
     */
    Hash hash;

    /**
     * References to other store objects or this one.
     */
    StoreReferences references;

    bool operator==(const FixedOutputInfo &) const = default;
    // TODO libc++ 16 (used by darwin) missing `std::map::operator <=>`, can't do yet.
    // auto operator <=>(const FixedOutputInfo &) const = default;
};

/**
 * Ways of content addressing but not a complete ContentAddress.
 *
 * A ContentAddress without a Hash.
 */
struct ContentAddressWithReferences
{
    typedef std::variant<TextInfo, FixedOutputInfo> Raw;

    Raw raw;

    bool operator==(const ContentAddressWithReferences &) const = default;
    // TODO libc++ 16 (used by darwin) missing `std::map::operator <=>`, can't do yet.
    // auto operator <=>(const ContentAddressWithReferences &) const = default;

    MAKE_WRAPPER_CONSTRUCTOR(ContentAddressWithReferences);

    /**
     * Create a `ContentAddressWithReferences` from a mere
     * `ContentAddress`, by claiming no references.
     */
    static ContentAddressWithReferences withoutRefs(const ContentAddress &) noexcept;

    /**
     * Create a `ContentAddressWithReferences` from 3 parts:
     *
     * @param method Way ingesting the file system data.
     *
     * @param hash Hash of ingested file system data.
     *
     * @param refs References to other store objects or oneself.
     *
     * @note note that all combinations are supported. This is a
     * *partial function* and exceptions will be thrown for invalid
     * combinations.
     */
    static ContentAddressWithReferences
    fromParts(ContentAddressMethodWithTypeAsNeeded method, Hash hash, StoreReferences refs);

    ContentAddressMethodWithTypeAsNeeded getMethod() const;

    Hash getHash() const;
};

template<>
struct json_avoids_null<ContentAddressMethod> : std::true_type
{};

template<>
struct json_avoids_null<ContentAddress> : std::true_type
{};

} // namespace nix

JSON_IMPL(nix::ContentAddressMethod)
JSON_IMPL(nix::ContentAddress)
