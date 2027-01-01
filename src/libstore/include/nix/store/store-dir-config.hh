#pragma once

#include "nix/store/path.hh"
#include "nix/util/canon-path.hh"
#include "nix/util/hash.hh"
#include "nix/store/content-address.hh"
#include "nix/util/configuration.hh"

#include <map>
#include <string>
#include <variant>

namespace nix {

struct SourcePath;

/**
 * @todo This should just be inherited by `StoreConfig`. However, it
 * would be a huge amount of churn if `Store` didn't have these methods
 * anymore, forcing a bunch of code to go from `store.method(...)` to
 * `store.config.method(...)`.
 *
 * @todo this should not have "config" in its name, because it no longer
 * uses the configuration system for `storeDir` --- in fact, `storeDir`
 * isn't even owned, but a mere reference. But doing that rename would
 * cause a bunch of churn.
 */
struct StoreDirConfig
{
    const std::string & storeDir;

    // pure methods

    StorePath parseStorePath(std::string_view path) const;

    /**
     * Parse a store path, requiring canonical form.
     * Rejects paths with trailing or excess path separators
     *
     * @todo Try to use this as much as possible, and then rename so we
     * have `parseStorePath` and `parseStorePathNonCanonical`.
     */
    StorePath parseStorePathCanonical(std::string_view path) const;

    std::optional<StorePath> maybeParseStorePath(std::string_view path) const;

    std::string printStorePath(const StorePath & path) const;

    StringSet printStorePathSet(const StorePathSet & path) const;

    std::size_t maxCanonicalStorePathLen() const noexcept
    {
        /* storeDir itself must be canonical + "/" + StorePath basename. */
        return storeDir.size() + 1 + StorePath::MaxBasenameLen;
    }

    /**
     * Display a set of paths in human-readable form (i.e., between quotes
     * and separated by commas).
     */
    /**
     * @return true if *path* is in the Nix store (but not the Nix
     * store itself).
     */
    bool isInStore(std::string_view path) const;

    /**
     * @return true if *path* is a store path, i.e. a direct child of the
     * Nix store.
     */
    bool isStorePath(std::string_view path) const;

    /**
     * Split a path like `/nix/store/<hash>-<name>/<bla>` into
     * `/nix/store/<hash>-<name>` and `/<bla>`.
     */
    std::pair<StorePath, CanonPath> toStorePath(std::string_view path) const;

    /**
     * Constructs a unique store path name.
     */
    StorePath makeStorePath(std::string_view type, std::string_view hash, std::string_view name) const;
    StorePath makeStorePath(std::string_view type, const Hash & hash, std::string_view name) const;

    StorePath makeOutputPath(std::string_view id, const Hash & hash, std::string_view name) const;

    StorePath makeFixedOutputPath(std::string_view name, const FixedOutputInfo & info) const;

    StorePath makeFixedOutputPathFromCA(std::string_view name, const ContentAddressWithReferences & ca) const;

    /**
     * Return value of `computeStorePath`.
     */
    struct ComputeStorePathResult
    {
        StorePath storePath;

        /**
         * The type of the root file. This is always returned, even
         * though only merkle methods need it to be kept alongside the
         * hash.
         */
        merkle::Mode fileType;

        /**
         * Hash of the file system object, according to the method and
         * algorithm that were asked for.
         */
        Hash hash;
    };

    /**
     * Read-only variant of addToStore(). It returns the store
     * path for the given file system object.
     */
    ComputeStorePathResult computeStorePath(
        std::string_view name,
        const SourcePath & path,
        ContentAddressMethod method = ContentAddressMethod::Raw::NixArchive,
        HashAlgorithm hashAlgo = HashAlgorithm::SHA256,
        const StorePathSet & references = {},
        PathFilter & filter = defaultPathFilter) const;
};

} // namespace nix
