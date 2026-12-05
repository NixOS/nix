#pragma once
///@file

#include "nix/util/canon-path.hh"
#include "nix/util/os-filename.hh"

#include <filesystem>
#include <optional>

namespace nix {

/**
 * A newtype around `std::filesystem::path` that asserts at construction
 * time that the path is a canonical relative path suitable for use with
 * `openat` and Windows NT equivalents.
 *
 * A valid `OsCanonPath`:
 * - Has no root path or root name (no drive letter on Windows, no leading `/`)
 * - Has no `.` or `..` components
 * - Never ends with a directory separator (except the empty path)
 * - Has no empty components (no `//`)
 * - The empty path `""` is valid and represents the identity
 *
 * It is the OS-native counterpart of the portable `CanonPath`, as
 * `OsFilename` is of `Filename`; see `PathView` for how all the path
 * types relate.
 *
 * Like `CanonPath`, which only normalises its input when asked to with
 * `CanonPath::improperlyResolveLexicallyFrom`, `OsCanonPath` asserts that the input is
 * already canonical. Unlike `CanonPath` which is a virtual Unix-style
 * path wrapping `std::string`, `OsCanonPath` wraps
 * `std::filesystem::path` and respects OS-native directory separators.
 *
 * The biggest difference between `OsCanonPath` and `CanonPath` beyond the
 * expected OS-specific vs portability differences is that `OsCanonPath` is
 * always a relative path, while `CanonPath` is an absolute path, starting with
 * `/`. But in practice the difference is small, as `CanonPath::rel` returns a
 * relative path merely by advancing the starting position one character.
 *
 * The reason for this discrepancy is that OS absolute paths (on Windows) do
 * not, in fact, start with `/` (or `\`), so we would be incurring a lot more
 * complexity to support the absolute path case in addition. Also, we simply
 * don't need it, as we try to work file-descriptor-relative wherever possible.
 */
class OsCanonPath
{
    std::filesystem::path p;

    void validate() const;

    /**
     * Does not validate; only for callers that already know the
     * invariants hold.
     */
    OsCanonPath(std::filesystem::path p)
        : p(std::move(p))
    {
    }

public:
    /**
     * Construct the empty `OsCanonPath`, representing the identity path `""`.
     */
    OsCanonPath() = default;

    /**
     * Construct an `OsCanonPath` from a path, asserting that it is
     * already in canonical relative form. Fails with an assertion
     * otherwise.
     */
    static OsCanonPath fromPathAsserting(std::filesystem::path p)
    {
        auto ret = OsCanonPath{std::move(p)};
        ret.validate();
        return ret;
    }

    /**
     * Construct an `OsCanonPath` from an `OsFilename`.
     *
     * This is always valid since a single filename component is
     * trivially a canonical relative path.
     */
    OsCanonPath(OsFilename name)
        : p(name.path())
    {
    }

    /**
     * Like the constructor from an `OsFilename`, copying the name
     * @p name refers to.
     */
    OsCanonPath(OsFilenameView name)
        : p(name.native())
    {
    }

    /**
     * Construct an `OsCanonPath` from a `CanonPath`.
     *
     * Builds the path component-by-component using
     * `std::filesystem::path::operator/`, which produces the correct
     * OS-native directory separator.
     */
    OsCanonPath(const CanonPath & canonPath);

    /**
     * Convert back to the portable `CanonPath`, the inverse of the
     * constructor above.
     *
     * Structurally this round-trips: `OsCanonPath` invariants mean every
     * component is a plain filename, which is exactly what `CanonPath`
     * accepts, so no component is dropped or renormalized.
     *
     * @todo The *encoding* does not round-trip on Windows, where this
     * narrows each `wchar_t` component. Names that are not valid Unicode
     * (e.g. unpaired surrogates) will not survive until we represent
     * `CanonPath` as WTF-8.
     */
    CanonPath toPortable() const;

    const std::filesystem::path & path() const noexcept
    {
        return p;
    }

    /**
     * The most specific view of this path, which must not outlive it.
     *
     * That is a `PathView`, since there is no `OsCanonPathView` yet.
     *
     * @todo Return an `OsCanonPathView` once there is one.
     */
    PathView view() const noexcept
    {
        return p;
    }

    const std::filesystem::path::value_type * c_str() const noexcept
    {
        return p.c_str();
    }

    /**
     * Whether this is the empty path.
     */
    bool empty() const noexcept
    {
        return p.empty();
    }

    /**
     * Remove the last component. Panics if this path is empty.
     */
    void pop();

    /**
     * Everything but the last component, or `std::nullopt` if this path
     * is empty.
     */
    std::optional<OsCanonPath> parent() const;

    /**
     * Whether `prefix` is this path or an ancestor of it.
     */
    bool isWithin(const OsCanonPath & prefix) const;

    /**
     * Reinterpret this path as relative to `prefix` rather than to
     * whatever it was relative to before.
     *
     * @pre `isWithin(prefix)` is true.
     */
    OsCanonPath removePrefix(const OsCanonPath & prefix) const;

    /**
     * Iterator that yields an `OsFilename` for each path component.
     *
     * Safe because `OsCanonPath` invariants guarantee every component
     * is a valid `OsFilename` (no empty, `.`, `..`, or root components).
     *
     * This is a "stashing" iterator: the reference returned by
     * `operator*` may point into the iterator itself, so it is only
     * valid until that iterator is advanced or destroyed. Do not hold
     * it across `++`/`--`, take it from a temporary iterator (`*it++`),
     * or use `std::reverse_iterator` / `std::views::reverse`, which
     * dereference a temporary copy. Copy the `OsFilename` if it must
     * outlive the iterator.
     */
    class Iterator
    {
        std::filesystem::path::const_iterator it;

        explicit Iterator(std::filesystem::path::const_iterator it)
            : it(std::move(it))
        {
        }

        friend class OsCanonPath;

    public:
        using value_type = OsFilename;
        using reference = const OsFilename &;
        using pointer = const OsFilename *;
        using difference_type = std::ptrdiff_t;
        /* Stashed references rule out `LegacyForwardIterator`, which
           requires references to outlive the iterator. */
        using iterator_concept = std::bidirectional_iterator_tag;
        using iterator_category = std::input_iterator_tag;

        Iterator() = default;

        const OsFilename & operator*() const
        {
            /* Go through `operator->` rather than `operator*` of the
               underlying iterator: libc++'s `operator*` returns the
               component by value, so a reference to it would dangle as soon
               as this function returns. `operator->` points at the component
               stored in the iterator (libc++) or in the path itself
               (libstdc++), which lives at least as long as `it`. */
            return OsFilename::refFromPathUnchecked(*it.operator->());
        }

        const OsFilename * operator->() const
        {
            return &**this;
        }

        Iterator & operator++()
        {
            ++it;
            return *this;
        }

        Iterator operator++(int)
        {
            auto tmp = *this;
            ++it;
            return tmp;
        }

        Iterator & operator--()
        {
            --it;
            return *this;
        }

        Iterator operator--(int)
        {
            auto tmp = *this;
            --it;
            return tmp;
        }

        bool operator==(const Iterator &) const = default;
    };

    Iterator begin() const
    {
        return Iterator{p.begin()};
    }

    Iterator end() const
    {
        return Iterator{p.end()};
    }

    auto operator<=>(const OsCanonPath &) const = default;

    /**
     * Concatenate two `OsCanonPath`s.
     */
    OsCanonPath operator/(const OsCanonPath & other) const;

    /**
     * Append an `OsFilename` to an `OsCanonPath`.
     */
    OsCanonPath operator/(const OsFilename & name) const;

    /**
     * Prepend: `OsFilename / OsCanonPath`.
     */
    friend OsCanonPath operator/(const OsFilename & name, const OsCanonPath & path);

    /**
     * Concatenate two `OsFilename`s into an `OsCanonPath`.
     *
     * This explicit overload is needed because `OsFilename / OsFilename`
     * would otherwise be ambiguous between converting the LHS or RHS.
     */
    friend OsCanonPath operator/(const OsFilename & a, const OsFilename & b);
};

OsCanonPath operator/(const OsFilename & a, const OsFilename & b);

} // namespace nix
