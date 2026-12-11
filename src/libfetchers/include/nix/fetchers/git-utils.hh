#pragma once

#include "nix/fetchers/filtering-source-accessor.hh"
#include "nix/fetchers/merkle-tar-adapter.hh"

namespace nix {

/**
 * The git program used for all git invocations (build-time configurable
 * via the `git-program` option; either a name resolved via PATH or an
 * absolute path).
 */
const std::filesystem::path & gitProgram();

namespace fetchers {
struct PublicKey;
struct Settings;
} // namespace fetchers

struct GitAccessorOptions
{
    bool exportIgnore = false;
    bool smudgeLfs = false;
};

enum class GitObjectFormat : std::underlying_type_t<HashAlgorithm> {
    SHA1 = std::to_underlying(HashAlgorithm::SHA1),
    SHA256 = std::to_underlying(HashAlgorithm::SHA256),
};

/**
 * @brief Detect which object format the remote adversises.
 *
 * @param url URL of the remote.
 */
GitObjectFormat detectRemoteObjectFormat(const std::string & url);

struct GitRepo
{
    virtual ~GitRepo() = default;

    struct Options
    {
        /**
         * @brief Which algorithm to initialise the repository with.
         * Use nullopt to indicate that an existing repository is to be used.
         */
        std::optional<GitObjectFormat> createWithAlgo = std::nullopt;
        bool bare = false;
        bool packfilesOnly = false;
        /**
         * Whether to avoid finding deltas when writing packfiles. It's an
         * expensive operation, which should be avoided if no benefit is
         * expected from possible deduplication in the same packfile.
         */
        bool dontFindDeltas = false;
    };

    static ref<GitRepo> openRepo(const std::filesystem::path & path, Options options);

    virtual uint64_t getLastModified(const Hash & rev) = 0;

    virtual bool isShallow() = 0;

    virtual GitObjectFormat getObjectFormat() const = 0;

    /* Return the commit hash to which a ref points. */
    virtual Hash resolveRef(std::string ref) = 0;

    virtual void setRemote(const std::string & name, const std::string & url) = 0;

    /**
     * Info about a submodule.
     */
    struct Submodule
    {
        CanonPath path;
        std::string url;
        std::string branch;
    };

    struct WorkdirInfo
    {
        bool isDirty = false;

        /* The checked out commit, or nullopt if there are no commits
           in the repo yet. */
        std::optional<Hash> headRev;

        /* All files in the working directory that are unchanged,
           modified or added, but excluding deleted files. */
        std::set<CanonPath> files;

        /* All modified or added files. */
        std::set<CanonPath> dirtyFiles;

        /* The deleted files. */
        std::set<CanonPath> deletedFiles;

        /* The submodules listed in .gitmodules of this workdir. */
        std::vector<Submodule> submodules;
    };

    virtual WorkdirInfo getWorkdirInfo() = 0;

    static WorkdirInfo getCachedWorkdirInfo(const std::filesystem::path & path);

    /* Drop all entries from the getCachedWorkdirInfo() cache. */
    static void invalidateWorkdirInfoCache();

    /* Get the ref that HEAD points to. */
    virtual std::optional<std::string> getWorkdirRef() = 0;

    virtual bool isIgnored(const CanonPath & path) = 0;

    /**
     * Return the submodules of this repo at the indicated revision,
     * along with the revision of each submodule.
     */
    virtual std::vector<std::tuple<Submodule, Hash>> getSubmodules(const Hash & rev, bool exportIgnore) = 0;

    virtual std::string resolveSubmoduleUrl(const std::string & url) = 0;

    virtual bool hasObject(const Hash & oid) = 0;

    virtual ref<SourceAccessor>
    getAccessor(const Hash & rev, const GitAccessorOptions & options, std::string displayPrefix) = 0;

    virtual ref<SourceAccessor> getAccessor(
        const WorkdirInfo & wd, const GitAccessorOptions & options, MakeNotAllowedError makeNotAllowedError) = 0;

    virtual void flush() = 0;

    virtual std::unique_ptr<merkle::DirectorySinkWithFinalize> makeDirectorySink() = 0;
    virtual std::unique_ptr<merkle::RegularFileSinkWithFinalize> makeRegularFileSink() = 0;

    virtual void fetch(const std::string & url, const std::string & refspec, bool shallow) = 0;

    /**
     * Verify that commit `rev` is signed by one of the keys in
     * `publicKeys`. Throw an error if it isn't.
     */
    virtual void verifyCommit(const Hash & rev, const std::vector<fetchers::PublicKey> & publicKeys) = 0;

    /**
     * Given a Git tree hash, compute the hash of its NAR
     * serialisation. This is memoised on-disk.
     */
    virtual Hash treeHashToNarHash(const fetchers::Settings & settings, const Hash & treeHash) = 0;

    /**
     * If the specified Git object is a directory with a single entry
     * that is a directory, return the ID of that object.
     * Otherwise, return the passed ID unchanged.
     */
    virtual Hash dereferenceSingletonDirectory(const Hash & oid) = 0;
};

struct GitRepoPool : merkle::FileSinkBuilder
{
    virtual ~GitRepoPool() = default;

    static ref<GitRepoPool> create(const std::filesystem::path & path, GitRepo::Options options);

    virtual uint64_t getRevCount(const Hash & rev) = 0;
};

/**
 * Checks that the string can be a valid git reference, branch or tag name.
 * Accepts shorthand references (one-level refnames are allowed), pseudorefs
 * like `HEAD`.
 *
 * @note This is a coarse test to make sure that the refname is at least something
 * that Git can make sense of.
 */
bool isLegalRefName(const std::string & refName);

/**
 * @brief Parse a base16-encoded git hash (sha1 or sha256 oid).
 *
 * Both lowercase and uppercase encoding are accepted.
 */
Hash parseGitOid(std::string_view hashStr);

} // namespace nix
