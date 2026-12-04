#pragma once

#include <filesystem>
#include <variant>

#include "nix/util/canon-path.hh"
#include "nix/util/filename.hh"
#include "nix/util/fmt.hh"
#include "nix/util/os-canon-path.hh"
#include "nix/util/fun.hh"
#include "nix/util/hash.hh"
#include "nix/util/ref.hh"

namespace nix {

struct Sink;

/**
 * Note there is a decent chance this type soon goes away because the problem is solved another way.
 * See the discussion in https://github.com/NixOS/nix/pull/9985.
 */
enum class SymlinkResolution {
    /**
     * Resolve symlinks in the ancestors only.
     *
     * Only the last component of the result is possibly a symlink.
     */
    Ancestors,

    /**
     * Resolve symlinks fully, realpath(3)-style.
     *
     * No component of the result will be a symlink.
     */
    Full,
};

MakeError(SourceAccessorError, Error);
MakeError(FileNotFound, SourceAccessorError);
MakeError(NotASymlink, SourceAccessorError);
MakeError(NotADirectory, SourceAccessorError);
MakeError(NotARegularFile, SourceAccessorError);

/**
 * A read-only filesystem abstraction. This is used by the Nix
 * evaluator and elsewhere for accessing sources in various
 * filesystem-like entities (such as the real filesystem, tarballs or
 * Git repositories).
 */
struct SourceAccessor : std::enable_shared_from_this<SourceAccessor>
{
private:
    /* VTable anchor to avoid weak linkage of the vtable - it breaks
     * dynamic_cast across shared libraries on Darwin. */
    virtual void anchor() = 0;
public:
    const size_t number;

    std::string displayPrefix, displaySuffix;

    SourceAccessor();

    virtual ~SourceAccessor() {}

    /**
     * Return the contents of a file as a string.
     *
     * @note Unlike Unix, this method should *not* follow symlinks. Nix
     * by default wants to manipulate symlinks explicitly, and not
     * implicitly follow them, as they are frequently untrusted user data
     * and thus may point to arbitrary locations. Acting on the targets
     * targets of symlinks should only occasionally be done, and only
     * with care.
     */
    std::string readFile(const CanonPath & path);

    /**
     * Write the contents of a file as a sink. `sizeCallback` must be
     * called with the size of the file before any data is written to
     * the sink.
     *
     * @note Like the other `readFile`, this method should *not* follow
     * symlinks.
     *
     * @note subclasses of `SourceAccessor` need to implement at least
     * one of the `readFile()` variants.
     */
    virtual void
    readFile(const CanonPath & path, Sink & sink, fun<void(uint64_t)> sizeCallback = [](uint64_t size) {}) = 0;

    /**
     * @brief Check whether a file exists at @p path.
     *
     * @todo Consider making this non-virtual, since the evaluator uses
     * maybeLstat as an indication that a file exists always (for positive
     * caching purposes).
     */
    virtual bool pathExists(const CanonPath & path);

    enum Type {
        tRegular,
        tSymlink,
        tDirectory,
        /**
          Any other node types that may be encountered on the file system, such as device nodes, sockets, named pipe,
          and possibly even more exotic things.

          Responsible for `"unknown"` from `builtins.readFileType "/dev/null"`.

          Unlike `DT_UNKNOWN`, this must not be used for deferring the lookup of types.
        */
        tChar,
        tBlock,
        tSocket,
        tFifo,
        tUnknown
    };

    struct Stat
    {
        Type type = tUnknown;

        /**
         * For regular files only: the size of the file. Not all
         * accessors return this since it may be too expensive to
         * compute.
         */
        std::optional<uint64_t> fileSize;

        /**
         * For regular files only: whether this is an executable.
         */
        bool isExecutable = false;

        /**
         * For regular files only: the position of the contents of this
         * file in the NAR. Only returned by NAR accessors.
         */
        std::optional<uint64_t> narOffset;

        bool isNotNARSerialisable();
        std::string typeString();
    };

    virtual Stat lstat(const CanonPath & path);

    virtual std::optional<Stat> maybeLstat(const CanonPath & path) = 0;

    typedef std::optional<Type> DirEntry;

    typedef std::map<Filename, DirEntry, std::less<>> DirEntries;

    /**
     * @note Like `readFile`, this method should *not* follow symlinks.
     */
    virtual DirEntries readDirectory(const CanonPath & path) = 0;

    /**
     * Variation of readDirectory that receives a SourceAccessor possibly scoped to @p dirPath.
     * Primary meant for recursive traversal functions that would benefit from *at-style syscalls
     * relative to a particular directory.
     *
     * @note Like `readFile`, this method should *not* follow symlinks.
     * @param callback Caller-provided function invoked with a maximally deeply scoped SourceAccessor and the path that
     * would have to be prepended to each path relative to dirPath to access a particular file with it.
     */
    virtual void readDirectory(
        const CanonPath & dirPath,
        std::function<void(SourceAccessor & subdirAccessor, const CanonPath & subdirRelPath)> callback)
    {
        callback(*this, dirPath);
    }

    virtual std::string readLink(const CanonPath & path) = 0;

    /**
     * Dump @p path as a NAR, using the `use-case-hack` setting.
     */
    void dumpPath(const CanonPath & path, Sink & sink, PathFilter & filter = defaultPathFilter);

    /**
     * Like the other `dumpPath`, but saying whether to undo the case
     * hack, removing its suffixes from file names, rather than using the
     * `use-case-hack` setting.
     */
    virtual void dumpPath(const CanonPath & path, Sink & sink, PathFilter & filter, bool useCaseHack);

    Hash
    hashPath(const CanonPath & path, PathFilter & filter = defaultPathFilter, HashAlgorithm ha = HashAlgorithm::SHA256);

    /**
     * Return a corresponding path in the root filesystem, if
     * possible. This is only possible for filesystems that are
     * materialized in the root filesystem.
     */
    virtual std::optional<std::filesystem::path> getPhysicalPath(const CanonPath & path)
    {
        return std::nullopt;
    }

    bool operator==(const SourceAccessor & x) const
    {
        return number == x.number;
    }

    auto operator<=>(const SourceAccessor & x) const
    {
        return number <=> x.number;
    }

    void setPathDisplay(std::string displayPrefix, std::string displaySuffix = "");

    /**
     * @brief Render a human-readable representation of the accessor + path beneath it.
     *
     * @warning The output from this function is not considered stable and
     * is primarily useful for error messages. In libexpr, we still have a single
     * filesystem root (modulo builtin <nix/...> filesystem root). Prefer to render
     * paths there directly from CanonPath when paths reside in the global root filesystem.
     */
    virtual std::string showPath(const CanonPath & path);

    /**
     * Like the other `showPath`, but for a path that may have `..` in it.
     * Without any, it is that `showPath`, so that the rendering of the
     * accessor in question applies; with some, which part of the accessor
     * it is in is not known until it is resolved, so this just shows it
     * with the display prefix and suffix.
     */
    std::string showPath(const UnresolvedPath & path);

    /**
     * Resolve any symlinks in `path` according to the given
     * resolution mode.
     *
     * A `CanonPath` has no `..`; for a path that may, first make it one
     * with `resolvePath`, rather than removing them lexically.
     *
     * @param mode might only be a temporary solution for this.
     * See the discussion in https://github.com/NixOS/nix/pull/9985.
     */
    CanonPath resolveSymlinks(const CanonPath & path, SymlinkResolution mode = SymlinkResolution::Full);

    /**
     * Resolve @p path into a `CanonPath`, safely and efficiently.
     *
     * This performs the minimal amount of symlink resolution needed to convert
     * an `UnresolvedPath` into a `CanonPath` without resorting to any
     * likely-improper lexical canonicalisations that just cancel-out `foo/..`.
     * (When `foo` is not a symlink those are fine, but when `foo` is one, the
     * expected path traversal semantics are to resolve `foo`'s *target's*
     * parent directory, not `foo`'s *own*. And in general, we do not know
     * whether `foo` is a symlink.)
     *
     * We say "minimal" because not all symlinks are resolved. Once we have
     * resolved enough that no `..` is left, we have no problem: remaining
     * symlinks in the path are fine, and do not get in the way of us having a
     * valid `CanonPath`.
     *
     * In particular, this function resolves only the symlinks that the `..`
     * components of @p path need: those up to the last `..`. The components
     * after it are kept as given, symlinks or not. Without any `..`, @p path
     * is kept as it is, without looking at anything.
     *
     * For example, `link/../foo` is `foo` in the parent of the link's target,
     * but `dir/link` stays `dir/link`.
     *
     * Therefore resolving the symlinks of the resulting `CanonPath` is sound:
     * `resolveSymlinks(resolvePath(p), mode)` resolves `p`, `..` and all, as
     * if it had been resolved one component at a time.
     *
     * (As with any path resolution, this only holds as long as the file system
     * objects involved do not change in the meantime.)
     */
    CanonPath resolvePath(const UnresolvedPath & path);

    /**
     * A string that uniquely represents the contents of this
     * accessor. This is used for caching lookups (see `fetchToStore()`).
     */
    std::optional<std::string> fingerprint;

    /**
     * Return the fingerprint for `path`. This is usually the
     * fingerprint of the current accessor, but for composite
     * accessors (like `MountedSourceAccessor`), we want to return the
     * fingerprint of the "inner" accessor if the current one lacks a
     * fingerprint.
     *
     * So this method is intended to return the most-outer accessor
     * that has a fingerprint for `path`. It also returns the path that `path`
     * corresponds to in that accessor.
     *
     * For example: in a `MountedSourceAccessor` that has
     * `/nix/store/foo` mounted,
     * `getFingerprint("/nix/store/foo/bar")` will return the path
     * `/bar` and the fingerprint of the `/nix/store/foo` accessor.
     */
    virtual std::pair<CanonPath, std::optional<std::string>> getFingerprint(const CanonPath & path)
    {
        return {path, fingerprint};
    }

    /**
     * Return the maximum last-modified time of the files in this
     * tree, if available.
     */
    virtual std::optional<time_t> getLastModified()
    {
        return std::nullopt;
    }

    /**
     * Drop any cached state that could go stale across external filesystem
     * mutation (e.g. cached directory fds).
     */
    virtual void invalidateCache() {}
};

/**
 * Return a source accessor that contains only an empty root directory.
 */
ref<SourceAccessor> makeEmptyDirectorySourceAccessor();

/**
 * Exception thrown when accessing a filtered path (see
 * `FilteringSourceAccessor`).
 */
MakeError(RestrictedPathError, Error);

class SymlinkNotAllowed final : public CloneableError<SymlinkNotAllowed, Error>
{
    void anchor() override;

public:
    /**
     * Either a portable path, or an OS-native canonical *relative* path
     * (relative to whichever directory handle the operation started from).
     */
    std::variant<CanonPath, OsCanonPath> path;

    SymlinkNotAllowed(CanonPath path)
        : CloneableError("relative path '%s' points to a symlink, which is not allowed", path.rel())
        , path(std::move(path))
    {
    }

    template<typename... Args>
    SymlinkNotAllowed(CanonPath path, FormatString<sizeof...(Args)> fs, const Args &... args)
        : CloneableError(fs, args...)
        , path(std::move(path))
    {
    }

    SymlinkNotAllowed(OsCanonPath path)
        : CloneableError("relative path %s points to a symlink, which is not allowed", PathFmt(path.path()))
        , path(std::move(path))
    {
    }

    template<typename... Args>
    SymlinkNotAllowed(OsCanonPath path, FormatString<sizeof...(Args)> fs, const Args &... args)
        : CloneableError(fs, args...)
        , path(std::move(path))
    {
    }
};

/**
 * Thrown when symlink resolution exceeds the maximum depth, indicating
 * either infinite recursion or an excessively long symlink chain.
 */
class SymlinkResolutionTooDeep final : public CloneableError<SymlinkResolutionTooDeep, Error>
{
    void anchor() override;

public:
    /**
     * Either a portable path, or an OS-native path on the host file
     * system, depending on what was being resolved.
     */
    std::variant<CanonPath, std::filesystem::path> path;

    template<typename... Args>
    SymlinkResolutionTooDeep(CanonPath path, FormatString<sizeof...(Args)> fs, const Args &... args)
        : CloneableError(fs, args...)
        , path(std::move(path))
    {
    }

    template<typename... Args>
    SymlinkResolutionTooDeep(std::filesystem::path path, FormatString<sizeof...(Args)> fs, const Args &... args)
        : CloneableError(fs, args...)
        , path(std::move(path))
    {
    }
};

/**
 * Optional parameters for `makeFSSourceAccessor`.
 */
struct MakeFSSourceAccessorParams
{
    /**
     * Whether to keep track of the latest modification time of the
     * files read, for `SourceAccessor::getLastModified`.
     */
    bool trackLastModified = false;

    /**
     * Whether the final symlink path component is resolved or opened
     * itself. Note that regular POSIX semantics of trailing `/` applies
     * regardless of this parameter.
     */
    FinalSymlink finalSymlink = FinalSymlink::DontFollow;

    /**
     * Whether the root must be an absolute path. If not, a relative one
     * is made absolute against the current directory, once, when the
     * accessor is made.
     */
    bool requireAbsolute = true;
};

/**
 * @brief Construct an accessor for the filesystem rooted at @p root.
 *
 * Note that it is not possible to escape @p root by appending `..` path
 * elements, and that absolute symlinks are resolved relative to
 * @p root.
 *
 * Symlinks in parents of `root` are always resolved.
 *
 * @param root Path to file/tree to open.
 */
ref<SourceAccessor> makeFSSourceAccessor(std::filesystem::path root, MakeFSSourceAccessorParams params = {});

/**
 * Like `makeFSSourceAccessor`, but if opening @p root fails with an
 * `Error`, return an accessor that rethrows that error on use, rather
 * than throwing now.
 *
 * This is especially useful when trying to retrofit better TOCTOU
 * discipline on code that expects to do the file IO at the last moment,
 * and only handle the errors then.
 *
 * If there is nothing at @p root (including when one of its parents is
 * not a directory), its root does not exist: `pathExists` is false and
 * `maybeLstat` is `std::nullopt`. Any other use rethrows the error, as
 * does every use for any other error.
 *
 * Making @p root absolute (when `requireAbsolute` is false) still throws
 * now.
 */
ref<SourceAccessor> makeFSSourceAccessorOrError(std::filesystem::path root, MakeFSSourceAccessorParams params = {});

/**
 * Construct an accessor that presents a "union" view of a vector of
 * underlying accessors. Earlier accessors take precedence over later.
 */
ref<SourceAccessor> makeUnionSourceAccessor(std::vector<ref<SourceAccessor>> && accessors);

/**
 * Make a wrapper source accessor that caches positive lookup results.
 * Useful for the evaluator which already assumes a mostly immutable view of the filesystem.
 */
ref<SourceAccessor> makeCachingSourceAccessor(ref<SourceAccessor> next);

} // namespace nix
