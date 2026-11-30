#pragma once
///@file

#include <filesystem>
#include <optional>
#include <variant>

#include "nix/util/types.hh"
#include "nix/util/comparator.hh"
#include "nix/util/fun.hh"
#include "nix/util/url.hh"

namespace nix {

/**
 * A "search path" is a list of ways look for something, used with
 * `builtins.findFile` and `< >` lookup expressions.
 */
struct LookupPath
{
    /**
     * A single element of a `LookupPath`.
     *
     * Each element is tried in succession when looking up a path. The first
     * element to completely match wins.
     */
    struct Elem;

    /**
     * The first part of a `LookupPath::Elem` pair.
     *
     * Called a "prefix" because it takes the form of a prefix of a file
     * path (first `n` path components). When looking up a path, to use
     * a `LookupPath::Elem`, its `Prefix` must match the path.
     */
    struct Prefix;

    /**
     * The second part of a `LookupPath::Elem` pair.
     *
     * It is either a path or a URL (with certain restrictions / extra
     * structure).
     *
     * If the prefix of the path we are looking up matches, we then
     * check if the rest of the path points to something that exists
     * within the directory denoted by this. If so, the
     * `LookupPath::Elem` as a whole matches, and that *something* being
     * pointed to by the rest of the path we are looking up is the
     * result.
     */
    struct Path;

    /**
     * The list of search path elements. Each one is checked for a path
     * when looking up. (The actual lookup entry point is in `EvalState`
     * not in this class.)
     */
    std::list<LookupPath::Elem> elements;

    /**
     * Parse a string into a `LookupPath`
     */
    static LookupPath parse(const Strings & rawElems, const fun<bool(std::string_view)> & isHookScheme);
};

struct LookupPath::Prefix
{
    /**
     * Underlying string
     *
     * @todo Should we normalize this when constructing a `LookupPath::Prefix`?
     */
    std::string s;

    GENERATE_CMP(LookupPath::Prefix, me->s);

    /**
     * If the path possibly matches this search path element, return the
     * suffix that we should look for inside the resolved value of the
     * element
     * Note the double optionality in the name. While we might have a matching prefix, the suffix may not exist.
     */
    std::optional<std::string_view> suffixIfPotentialMatch(std::string_view path) const;
};

struct LookupPath::Path
{
    /**
     * Anything not of the other kinds: a path on the host file system.
     */
    struct PlainPath
    {
        std::filesystem::path path;

        GENERATE_CMP(PlainPath, me->path);
    };

    /**
     * A `channel:` entry or URL, to download as a tarball.
     */
    struct PseudoUrl
    {
        std::string scheme;
        std::string rest;

        /**
         * The URL to download: `channel:` entries map to the channel's
         * tarball, other URLs are already one and are kept verbatim.
         */
        VerbatimURL url() const;

        GENERATE_CMP(PseudoUrl, me->scheme, me->rest);
    };

    /**
     * An entry whose scheme has a lookup path hook (see
     * `EvalSettings::LookupPathHooks`), to look up when resolving it.
     */
    struct Hooked
    {
        std::string scheme;
        std::string rest;

        GENERATE_CMP(Hooked, me->scheme, me->rest);
    };

    /**
     * The location of a search path item: a path or URL, parsed.
     */
    std::variant<PlainPath, PseudoUrl, Hooked> raw;

    /**
     * Parse `s`. It has a scheme if it has a `:` before any `/`.
     *
     * @param isHookScheme Whether a scheme has a lookup path hook.
     */
    static Path parse(std::string_view s, const fun<bool(std::string_view)> & isHookScheme);

    /**
     * The inverse of `parse()`: the path or URL as written.
     */
    std::string to_string() const;

    GENERATE_CMP(LookupPath::Path, me->raw);
};

struct LookupPath::Elem
{

    Prefix prefix;
    Path path;

    GENERATE_CMP(LookupPath::Elem, me->prefix, me->path);

    /**
     * Parse a string into a `LookupPath::Elem`
     */
    static LookupPath::Elem parse(std::string_view rawElem, const fun<bool(std::string_view)> & isHookScheme);

    /**
     * The inverse of `parse()`: `prefix=path`, or just `path` if the
     * prefix is empty.
     */
    std::string to_string() const;
};

} // namespace nix

template<>
struct std::hash<nix::LookupPath::Path>
{
    std::size_t operator()(const nix::LookupPath::Path & path) const noexcept;
};
