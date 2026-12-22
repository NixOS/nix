#pragma once
///@file

#include <optional>
#include <string_view>
#include <utility>

#include "nix/util/types.hh"
#include "nix/util/filename.hh"
#include "nix/util/json-impls.hh"
#include "nix/util/json-non-null.hh"

namespace nix {

struct Hash;

MakeError(BadStorePath, Error);
MakeError(BadStorePathName, BadStorePath);

/**
 * Check whether a name is a valid store path name.
 *
 * @throws BadStorePathName if the name is invalid. The message is of the format "name %s is not valid, for this
 * specific reason".
 */
void checkName(std::string_view name);

/**
 * \ref StorePath "Store path" is the fundamental reference type of Nix.
 * A store paths refers to a Store object.
 *
 * See store/store-path.html for more information on a
 * conceptual level.
 *
 * A store path's base name is always a valid `Filename`, which is what
 * this wraps.
 */
class StorePath
{
    Filename baseName;

    struct Unchecked
    {};

    StorePath(Filename baseName, Unchecked) noexcept
        : baseName(std::move(baseName))
    {
    }

public:

    /**
     * Size of the hash part of store paths, in base-32 characters.
     */
    constexpr static size_t HashLen = 32; // i.e. 160 bits

    /**
     * @brief Maximum length of the name, i.e. everything after <hash part>-.
     *
     * It's chosen such that HashLen + MaxNameLen + 1 (dash) + len("/nix/store/") = 255
     */
    constexpr static size_t MaxNameLen = 211;

    /**
     * @brief Maximum length of the basename admitted by the constructor from a string.
     */
    constexpr static size_t MaxBasenameLen = HashLen + 1 + MaxNameLen;

    StorePath() = delete;

    /** @throws BadStorePath */
    StorePath(std::string_view baseName);

    /** Non-throwing variant of `StorePath(std::string_view)`. */
    static std::optional<StorePath> maybeParse(std::string_view baseName);

    /** @throws BadStorePath */
    StorePath(const Hash & hash, std::string_view name);

    std::string_view to_string() const & noexcept
    {
        return baseName.str();
    }

    /**
     * Unlike the other `to_string`, moves the name out, so that nothing
     * can refer into a temporary.
     *
     * @see Filename::str which works the same way.
     */
    std::string to_string() && noexcept
    {
        return std::move(baseName).str();
    }

    /**
     * The base name, as the name of the store object in the store
     * directory.
     */
    const Filename & filename() const & noexcept
    {
        return baseName;
    }

    /**
     * Unlike the other `filename`, moves the name out, so that nothing
     * can refer into a temporary.
     *
     * @see Filename::str which works the same way.
     */
    Filename filename() && noexcept
    {
        return std::move(baseName);
    }

    bool operator==(const StorePath & other) const noexcept = default;
    auto operator<=>(const StorePath & other) const noexcept = default;

    /**
     * Check whether a file name ends with the extension for derivations.
     */
    bool isDerivation() const noexcept;

    /**
     * Throw an exception if `isDerivation` is false.
     */
    void requireDerivation() const;

    std::string_view name() const
    {
        return to_string().substr(HashLen + 1);
    }

    std::string_view hashPart() const
    {
        return to_string().substr(0, HashLen);
    }

    static const StorePath dummy;

    static StorePath random(std::string_view name);
};

typedef std::set<StorePath> StorePathSet;
typedef std::vector<StorePath> StorePaths;

/**
 * The file extension of @ref nix::derivation::Derivation when serialized into store objects.
 */
constexpr std::string_view drvExtension = ".drv";

template<>
struct json_avoids_null<StorePath> : std::true_type
{};

} // namespace nix

namespace std {

template<>
struct hash<nix::StorePath>
{
    std::size_t operator()(const nix::StorePath & path) const noexcept
    {
        return *(std::size_t *) path.to_string().data();
    }
};

} // namespace std

namespace nix {

inline std::size_t hash_value(const StorePath & path)
{
    return std::hash<StorePath>{}(path);
}

} // namespace nix

JSON_IMPL(nix::StorePath)
