#include "nix/util/environment-variables.hh"

#include "fetchers-config-private.hh"
#include "nix/util/error.hh"
#include "nix/fetchers/fetchers.hh"
#include "nix/util/users.hh"
#include "nix/fetchers/cache.hh"
#include "nix/store/store-api.hh"
#include "nix/store/pathlocks.hh"
#include "nix/util/os-string.hh"
#include "nix/util/processes.hh"
#include "nix/util/git.hh"
#include "nix/fetchers/git-utils.hh"
#include "nix/util/logging.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/archive.hh"
#include "nix/util/memo.hh"
#include "nix/util/mounted-source-accessor.hh"

#include <sys/time.h>

#ifndef _WIN32
#  include <sys/wait.h>
#endif

namespace nix::fetchers {

namespace {

static bool isCacheFileWithinTtl(const Settings & settings, time_t now, const PosixStat & st)
{
    return st.st_mtime + static_cast<time_t>(settings.tarballTtl) > now;
}

std::filesystem::path getCachePath(std::string_view key, bool shallow)
{
    auto name =
        hashString(HashAlgorithm::SHA256, key).to_string(HashFormat::Nix32, false) + (shallow ? "-shallow" : "");
    return getCacheDir() / "gitv3" / std::move(name);
}

// Returns the name of the HEAD branch.
//
// Returns the head branch name as reported by git ls-remote --symref, e.g., if
// ls-remote returns the output below, "main" is returned based on the ref line.
//
//   ref: refs/heads/main       HEAD
//   ...
std::optional<std::string> readHead(const std::filesystem::path & path)
{
    auto [status, output] = runProgram(
        RunOptions{
            .spawnOptions =
                {
                    .program = GIT_PROGRAM,
                    // FIXME: use 'HEAD' to avoid returning all refs
                    .args = {OS_STR("ls-remote"), OS_STR("--symref"), path.native()},
                },
            .isInteractive = true,
        });
    if (status != 0)
        return std::nullopt;

    std::string_view line = output;
    line = line.substr(0, line.find("\n"));
    if (const auto parseResult = git::parseLsRemoteLine(line); parseResult && parseResult->reference == "HEAD") {
        switch (parseResult->kind) {
        case git::LsRemoteRefLine::Kind::Symbolic:
            debug("resolved HEAD ref '%s' for repo %s", parseResult->target, PathFmt(path));
            break;
        case git::LsRemoteRefLine::Kind::Object:
            debug("resolved HEAD rev '%s' for repo %s", parseResult->target, PathFmt(path));
            break;
        }
        return parseResult->target;
    }
    return std::nullopt;
}

// Persist the HEAD ref from the remote repo in the local cached repo.
bool storeCachedHead(const std::string & actualUrl, bool shallow, const std::string & headRef)
{
    std::filesystem::path cacheDir = getCachePath(actualUrl, shallow);
    try {
        runProgram(
            GIT_PROGRAM,
            true,
            {
                OS_STR("-C"),
                cacheDir.native(),
                OS_STR("--git-dir"),
                OS_STR("."),
                OS_STR("symbolic-ref"),
                OS_STR("--"),
                OS_STR("HEAD"),
                string_to_os_string(headRef),
            });
    } catch (ExecError & e) {
        if (
#ifndef WIN32 // TODO abstract over exit status handling on Windows
            !WIFEXITED(e.status)
#else
            e.status != 0
#endif
        )
            throw;

        return false;
    }
    /* No need to touch refs/HEAD, because `git symbolic-ref` updates the mtime. */
    return true;
}

static std::optional<std::string> readHeadCached(const Settings & settings, const std::string & actualUrl, bool shallow)
{
    // Create a cache path to store the branch of the HEAD ref. Append something
    // in front of the URL to prevent collision with the repository itself.
    std::filesystem::path cacheDir = getCachePath(actualUrl, shallow);
    std::filesystem::path headRefFile = cacheDir / "HEAD";

    time_t now = time(nullptr);
    auto st = maybeStat(headRefFile);
    std::optional<std::string> cachedRef;
    if (st) {
        cachedRef = readHead(cacheDir);
        if (cachedRef != std::nullopt && isCacheFileWithinTtl(settings, now, *st)) {
            debug("using cached HEAD ref '%s' for repo '%s'", *cachedRef, actualUrl);
            return cachedRef;
        }
    }

    auto ref = readHead(actualUrl);
    if (ref)
        return ref;

    if (cachedRef) {
        // If the cached git ref is expired in fetch() below, and the 'git fetch'
        // fails, it falls back to continuing with the most recent version.
        // This function must behave the same way, so we return the expired
        // cached ref here.
        warn("could not get HEAD ref for repository '%s'; using expired cached ref '%s'", actualUrl, *cachedRef);
        return *cachedRef;
    }

    return std::nullopt;
}

std::vector<PublicKey> getPublicKeys(const Attrs & attrs)
{
    std::vector<PublicKey> publicKeys;
    if (attrs.contains("publicKeys")) {
        auto pubKeysJson = nlohmann::json::parse(getStrAttr(attrs, "publicKeys"));
        auto & pubKeys = getArray(pubKeysJson);

        for (auto & key : pubKeys) {
            publicKeys.push_back(key);
        }
    }
    if (attrs.contains("publicKey"))
        publicKeys.push_back(
            PublicKey{maybeGetStrAttr(attrs, "keytype").value_or("ssh-ed25519"), getStrAttr(attrs, "publicKey")});
    return publicKeys;
}

} // end namespace

/**
 * Whether `rev` is the zero rev of the object format corresponding to `rev.algo`.
 */
static bool isZeroRev(const Hash & rev)
{
    return rev == Hash{rev.algo};
}

static LazyAttr makeLazyAttr(fun<ResolvedAttr()> compute)
{
    return make_ref<LazyAttrComputation>(memo<ResolvedAttr>(std::move(compute)));
}

struct GitInputScheme : InputScheme
{
    std::optional<Input> inputFromURL(const ParsedURL & url, bool requireTree) const override
    {
        if (url.scheme != "git" && parseUrlScheme(url.scheme).application != "git")
            return {};

        auto url2(url);
        url2.query.clear();

        Attrs attrs;
        attrs.emplace("type", "git");

        for (auto & [name, value] : url.query) {
            if (name == "rev" || name == "ref" || name == "keytype" || name == "publicKey" || name == "publicKeys")
                attrs.emplace(name, value);
            else if (
                name == "shallow" || name == "submodules" || name == "lfs" || name == "exportIgnore"
                || name == "allRefs" || name == "verifyCommit")
                attrs.emplace(name, Explicit<bool>{value == "1"});
            else
                url2.query.emplace(name, value);
        }

        attrs.emplace("url", url2.to_string());

        return inputFromAttrs(attrs);
    }

    std::string_view schemeName() const override
    {
        return "git";
    }

    std::optional<ParsedURL> localRepoURL(const std::filesystem::path & path) const override
    {
        if (!pathExists(path / ".git"))
            return std::nullopt;
        ParsedURL url{
            .scheme = "git+file",
            .authority = ParsedURL::Authority{},
            .path = pathToUrlPath(path),
        };
        if (pathExists(path / ".git" / "shallow"))
            url.query.insert_or_assign("shallow", "1");
        return url;
    }

    std::string schemeDescription() const override
    {
        return stripIndentation(R"(
          Fetch a Git tree and copy it to the Nix store.
          This is similar to [`builtins.fetchGit`](@docroot@/language/builtins.md#builtins-fetchGit).
        )");
    }

    const std::map<std::string, AttributeInfo> & allowedAttrs() const override
    {
        static const std::map<std::string, AttributeInfo> attrs = {
            {
                "url",
                {
                    .type = "String",
                    .required = true,
                    .doc = R"(
                      The URL formats supported are the same as for Git itself.

                      > **Example**
                      >
                      > ```nix
                      > fetchTree {
                      >   type = "git";
                      >   url = "git@github.com:NixOS/nixpkgs.git";
                      > }
                      > ```

                      > **Note**
                      >
                      > If the URL points to a local directory, and no `ref` or `rev` is given, Nix only considers files added to the Git index, as listed by `git ls-files` but uses the *current file contents* of the Git working directory.
                    )",
                },
            },
            {
                "ref",
                {
                    .type = "String",
                    .required = false,
                    .doc = R"(
                      By default, this has no effect. This becomes relevant only once `shallow` cloning is disabled.

                      A [Git reference](https://git-scm.com/book/en/v2/Git-Internals-Git-References), such as a branch or tag name.

                      Default: `"HEAD"`
                    )",
                },
            },
            {
                "rev",
                {
                    .type = "String",
                    .required = false,
                    .doc = R"(
                      A Git revision; a commit hash.

                      Default: the tip of `ref`
                    )",
                },
            },
            {
                "shallow",
                {
                    .type = "Bool",
                    .required = false,
                    .doc = R"(
                      Make a shallow clone when fetching the Git tree.
                      When this is enabled, the options `ref` and `allRefs` have no effect anymore.

                      Default: `true`
                    )",
                },
            },
            {
                "submodules",
                {
                    .type = "Bool",
                    .required = false,
                    .doc = R"(
                      Also fetch submodules if available.

                      Default: `false`
                    )",
                },
            },
            {
                "lfs",
                {
                    .type = "Bool",
                    .required = false,
                    .doc = R"(
                      Fetch any [Git LFS](https://git-lfs.com/) files.

                      Default: `false`
                    )",
                },
            },
            {
                "exportIgnore",
                {},
            },
            {
                "lastModified",
                {
                    .type = "Integer",
                    .required = false,
                    .doc = R"(
                      Unix timestamp of the fetched commit.

                      If set, pass through the value to the output attribute set.
                      Otherwise, generated from the fetched Git tree.
                    )",
                },
            },
            {
                "revCount",
                {
                    .type = "Integer",
                    .required = false,
                    .doc = R"(
                      Number of revisions in the history of the Git repository before the fetched commit.

                      If set, pass through the value to the output attribute set.
                      Otherwise, generated from the fetched Git tree.
                    )",
                },
            },
            {
                "narHash",
                {},
            },
            {
                "allRefs",
                {
                    .type = "Bool",
                    .required = false,
                    .doc = R"(
                      By default, this has no effect. This becomes relevant only once `shallow` cloning is disabled.

                      Whether to fetch all references (eg. branches and tags) of the repository.
                      With this argument being true, it's possible to load a `rev` from *any* `ref`.
                      (Without setting this option, only `rev`s from the specified `ref` are supported).

                      Default: `false`
                    )",
                },
            },
            {
                "name",
                {},
            },
            {
                "dirtyRev",
                {},
            },
            {
                "dirtyShortRev",
                {},
            },
            {
                "verifyCommit",
                {},
            },
            {
                "keytype",
                {},
            },
            {
                "publicKey",
                {},
            },
            {
                "publicKeys",
                {},
            },
        };
        return attrs;
    }

    std::optional<Input> inputFromAttrs(const Attrs & attrs) const override
    {
        for (auto & [name, _] : attrs)
            if (name == "verifyCommit" || name == "keytype" || name == "publicKey" || name == "publicKeys")
                experimentalFeatureSettings.require(Xp::VerifiedFetches);

        maybeGetBoolAttr(attrs, "verifyCommit");

        if (auto ref = maybeGetStrAttr(attrs, "ref"); ref && !isLegalRefName(*ref))
            throw BadURL("invalid Git branch/tag name '%s'", *ref);

        Input input{};
        input.attrs = attrs;
        input.attrs["url"] = fixGitURL(getStrAttr(attrs, "url")).to_string();
        getShallowAttr(input);
        getSubmodulesAttr(input);
        getAllRefsAttr(input);
        return input;
    }

    ParsedURL toURL(const Input & input) const override
    {
        auto url = parseURL(getStrAttr(input.attrs, "url"));
        if (url.scheme != "git")
            url.scheme = "git+" + url.scheme;
        if (auto rev = input.getRev())
            url.query.insert_or_assign("rev", rev->gitRev());
        if (auto ref = input.getRef())
            url.query.insert_or_assign("ref", *ref);
        if (getShallowAttr(input))
            url.query.insert_or_assign("shallow", "1");
        if (getLfsAttr(input))
            url.query.insert_or_assign("lfs", "1");
        if (getSubmodulesAttr(input))
            url.query.insert_or_assign("submodules", "1");
        if (maybeGetBoolAttr(input.attrs, "exportIgnore").value_or(false))
            url.query.insert_or_assign("exportIgnore", "1");
        if (maybeGetBoolAttr(input.attrs, "verifyCommit").value_or(false))
            url.query.insert_or_assign("verifyCommit", "1");
        auto publicKeys = getPublicKeys(input.attrs);
        if (publicKeys.size() == 1) {
            url.query.insert_or_assign("keytype", publicKeys.at(0).type);
            url.query.insert_or_assign("publicKey", publicKeys.at(0).key);
        } else if (publicKeys.size() > 1)
            url.query.insert_or_assign("publicKeys", publicKeys_to_string(publicKeys));
        return url;
    }

    Input applyOverrides(const Input & input, std::optional<std::string> ref, std::optional<Hash> rev) const override
    {
        auto res(input);
        if (rev)
            res.attrs.insert_or_assign("rev", rev->gitRev());
        if (ref)
            res.attrs.insert_or_assign("ref", *ref);
        if (!res.getRef() && res.getRev())
            throw Error("Git input '%s' has a commit hash but no branch/tag name", res.to_string());
        return res;
    }

    void clone(const Settings & settings, Store & store, const Input & input, const std::filesystem::path & destDir)
        const override
    {
        auto repoInfo = getRepoInfo(input);

        OsStrings args = {OS_STR("clone")};

        args.push_back(string_to_os_string(repoInfo.locationToArg()));

        if (auto ref = input.getRef()) {
            args.push_back(OS_STR("--branch"));
            args.push_back(string_to_os_string(*ref));
        }

        if (input.getRev())
            throw UnimplementedError("cloning a specific revision is not implemented");

        args.push_back(destDir.native());

        runProgram(GIT_PROGRAM, true, args, true);
    }

    std::optional<std::filesystem::path> getSourcePath(const Input & input) const override
    {
        return getRepoInfo(input).getPath();
    }

    void putFile(
        const Input & input,
        const CanonPath & path,
        std::string_view contents,
        std::optional<std::string> commitMsg) const override
    {
        auto repoInfo = getRepoInfo(input);
        auto repoPath = repoInfo.getPath();
        if (!repoPath)
            throw Error(
                "cannot commit '%s' to Git repository '%s' because it's not a working tree", path, input.to_string());

        writeFile(*repoPath / path.rel(), contents);

        auto result = runProgram(
            RunOptions{
                {.program = GIT_PROGRAM,
                 .args{
                     OS_STR("-C"),
                     repoPath->native(),
                     OS_STR("--git-dir"),
                     string_to_os_string(repoInfo.gitDir),
                     OS_STR("check-ignore"),
                     OS_STR("--quiet"),
                     string_to_os_string(std::string(path.rel())),
                 }},
            });
        auto exitCode =
#ifndef WIN32 // TODO abstract over exit status handling on Windows
            WEXITSTATUS(result.first)
#else
            result.first
#endif
            ;

        if (exitCode != 0) {
            // The path is not `.gitignore`d, we can add the file.
            runProgram(
                GIT_PROGRAM,
                true,
                {
                    OS_STR("-C"),
                    repoPath->native(),
                    OS_STR("--git-dir"),
                    string_to_os_string(repoInfo.gitDir),
                    OS_STR("add"),
                    OS_STR("--intent-to-add"),
                    OS_STR("--"),
                    string_to_os_string(std::string(path.rel())),
                });

            if (commitMsg) {
                auto [tempFd, tempPath] = createTempFile("nix-msg");
                AutoDelete delTemp(tempPath, /*recursive=*/false);
                writeFull(tempFd.get(), *commitMsg);

                // Pause the logger to allow for user input (such as a gpg passphrase) in `git commit`
                auto suspension = logger->suspend();
                runProgram(
                    GIT_PROGRAM,
                    true,
                    {
                        OS_STR("-C"),
                        repoPath->native(),
                        OS_STR("--git-dir"),
                        string_to_os_string(repoInfo.gitDir),
                        OS_STR("commit"),
                        string_to_os_string(std::string(path.rel())),
                        OS_STR("-F"),
                        tempPath.native(),
                    });

                delTemp.deletePath();
            }
        }
    }

    struct RepoInfo
    {
        /* Either the path of the repo (for local, non-bare repos), or
           the URL (which is never a `file` URL). */
        std::variant<std::filesystem::path, ParsedURL> location;

        /* Info about the Git working directory: the tracked files, and
           whether it is dirty (see `GitRepo::WorkdirInfo::isDirty`).
           Has a value if and only if the fetch reads the files of the
           Git working directory, and not a commit. getRepoInfo() decides
           that. */
        std::optional<GitRepo::WorkdirInfo> workdirInfo;

        std::string locationToArg() const
        {
            return std::visit(
                overloaded{
                    [&](const std::filesystem::path & path) { return path.string(); },
                    [&](const ParsedURL & url) { return url.to_string(); }},
                location);
        }

        std::optional<std::filesystem::path> getPath() const
        {
            if (auto path = std::get_if<std::filesystem::path>(&location))
                return *path;
            else
                return std::nullopt;
        }

        void warnDirty(const Settings & settings) const
        {
            if (workdirInfo && workdirInfo->isDirty) {
                if (!settings.allowDirty)
                    throw Error("Git tree '%s' is dirty", locationToArg());

                if (settings.warnDirty)
                    warn("Git tree '%s' is dirty", locationToArg());
            }
        }

        std::string gitDir = ".git";
    };

    bool getShallowAttr(const Input & input) const
    {
        return maybeGetBoolAttr(input.attrs, "shallow").value_or(false);
    }

    bool getSubmodulesAttr(const Input & input) const
    {
        return maybeGetBoolAttr(input.attrs, "submodules").value_or(false);
    }

    bool getLfsAttr(const Input & input) const
    {
        return maybeGetBoolAttr(input.attrs, "lfs").value_or(false);
    }

    bool getExportIgnoreAttr(const Input & input) const
    {
        return maybeGetBoolAttr(input.attrs, "exportIgnore").value_or(false);
    }

    bool getAllRefsAttr(const Input & input) const
    {
        return maybeGetBoolAttr(input.attrs, "allRefs").value_or(false);
    }

    RepoInfo getRepoInfo(const Input & input) const
    {
        auto checkHashAlgorithm = [&](const std::optional<Hash> & hash) {
            if (hash.has_value() && !(hash->algo == HashAlgorithm::SHA1 || hash->algo == HashAlgorithm::SHA256))
                throw Error(
                    "Hash '%s' is not supported by Git. Supported types are sha1 and sha256.",
                    hash->to_string(HashFormat::Base16, true));
        };

        if (auto rev = input.getRev())
            checkHashAlgorithm(rev);

        RepoInfo repoInfo;

        // file:// URIs are normally not cloned (but otherwise treated the
        // same as remote URIs, i.e. we don't use the working tree or
        // HEAD). Exception: If _NIX_FORCE_HTTP is set, or the repo is a bare git
        // repo, treat as a remote URI to force a clone.
        static bool forceHttp = getEnv("_NIX_FORCE_HTTP") == "1"; // for testing
        auto url = parseURL(getStrAttr(input.attrs, "url"));

        // Why are we checking for bare repository?
        // well if it's a bare repository we want to force a git fetch rather than copying the folder
        auto isBareRepository = [](const std::filesystem::path & path) {
            return pathExists(path) && !pathExists(path / ".git");
        };

        // FIXME: here we turn a possibly relative path into an absolute path.
        // This allows relative git flake inputs to be resolved against the
        // **current working directory** (as in POSIX), which tends to work out
        // ok in the context of flakes, but is the wrong behavior,
        // as it should resolve against the flake.nix base directory instead.
        //
        // See: https://discourse.nixos.org/t/57783 and #9708
        //
        auto maybeUrlFsPathForFileUrl =
            url.scheme == "file" ? std::make_optional(urlPathToPath(url.path)) : std::nullopt;
        if (maybeUrlFsPathForFileUrl && !forceHttp && !isBareRepository(*maybeUrlFsPathForFileUrl)) {
            auto & path = *maybeUrlFsPathForFileUrl;

            if (!path.is_absolute()) {
                warn(
                    "Fetching Git repository '%s', which uses a path relative to the current directory. "
                    "This is not supported and will stop working in a future release. "
                    "See https://github.com/NixOS/nix/issues/12281 for details.",
                    url);
            }

            repoInfo.location = std::filesystem::absolute(path);
        } else {
            if (maybeUrlFsPathForFileUrl)
                /* Query parameters are meaningless for file://, but
                   Git interprets them as part of the file name. So get
                   rid of them. */
                url.query.clear();
            /* Backward compatibility hack: In old versions of Nix, if you had
               a flake input like

                 inputs.foo.url = "git+https://foo/bar?dir=subdir";

               it would result in a lock file entry like

                 "original": {
                   "dir": "subdir",
                   "type": "git",
                   "url": "https://foo/bar?dir=subdir"
                 }

               New versions of Nix remove `?dir=subdir` from the `url` field,
               since the subdirectory is intended for `FlakeRef`, not the
               fetcher (and specifically the remote server), that is, the
               flakeref is parsed into

                 "original": {
                   "dir": "subdir",
                   "type": "git",
                   "url": "https://foo/bar"
                 }

               However, new versions of nix parsing old flake.lock files would pass the dir=
               query parameter in the "url" attribute to git, which will then complain.

               For this reason, we are filtering the `dir` query parameter from the URL
               before passing it to git. */
            url.query.erase("dir");
            repoInfo.location = url;
        }

        // If this is a local directory and no ref or revision is
        // given, then fetch the files of the Git working directory,
        // which may have uncommitted changes.
        if (auto repoPath = repoInfo.getPath(); !input.getRef() && !input.getRev() && repoPath)
            repoInfo.workdirInfo = GitRepo::getCachedWorkdirInfo(*repoPath);

        return repoInfo;
    }

    uint64_t getLastModified(
        const Settings & settings,
        const RepoInfo & repoInfo,
        const std::filesystem::path & repoDir,
        const Hash & rev) const
    {
        Cache::Key key{"gitLastModified", {{"rev", rev.gitRev()}}};

        auto cache = settings.getCache();

        if (auto res = cache->lookup(key))
            return getIntAttr(*res, "lastModified");

        auto lastModified = GitRepo::openRepo(repoDir, {})->getLastModified(rev);

        cache->upsert(key, {{"lastModified", lastModified}});

        return lastModified;
    }

    uint64_t getRevCount(
        ref<Cache> cache, const RepoInfo & repoInfo, const std::filesystem::path & repoDir, const Hash & rev) const
    {
        if (GitRepo::openRepo(repoDir, {})->isShallow())
            throw Error("'%s' is a shallow Git repository, so 'revCount' is not available", repoInfo.locationToArg());

        Cache::Key key{"gitRevCount", {{"rev", rev.gitRev()}}};

        if (auto revCountAttrs = cache->lookup(key))
            return getIntAttr(*revCountAttrs, "revCount");

        Activity act(
            *logger, lvlChatty, actUnknown, fmt("getting Git revision count of '%s'", repoInfo.locationToArg()));

        auto revCount = GitRepoPool::create(repoDir, {})->getRevCount(rev);

        cache->upsert(key, Attrs{{"revCount", revCount}});

        return revCount;
    }

    LazyAttr lazyRevCount(
        const Settings & settings,
        const RepoInfo & repoInfo,
        const std::filesystem::path & repoDir,
        const Hash & rev) const
    {
        auto cache = settings.getCache();
        return makeLazyAttr([this, cache, repoInfo, repoDir, rev]() -> ResolvedAttr {
            return getRevCount(cache, repoInfo, repoDir, rev);
        });
    }

    std::string getDefaultRef(const Settings & settings, const RepoInfo & repoInfo, bool shallow) const
    {
        auto head = std::visit(
            overloaded{
                [&](const std::filesystem::path & path) -> std::optional<std::string> {
                    /* A detached HEAD is still resolvable by libgit2. */
                    return GitRepo::openRepo(path, {})->getWorkdirRef().value_or("HEAD");
                },
                [&](const ParsedURL & url) { return readHeadCached(settings, url.to_string(), shallow); }},
            repoInfo.location);
        if (!head) {
            warn("could not read HEAD ref from repo at '%s', using 'master'", repoInfo.locationToArg());
            return "master";
        }
        return *head;
    }

    static MakeNotAllowedError makeNotAllowedError(ref<GitRepo> repo, std::filesystem::path repoPath)
    {
        return [repo, repoPath{std::move(repoPath)}](const CanonPath & path) -> RestrictedPathError {
            if (!pathExists(repoPath / path.rel()))
                return RestrictedPathError(
                    "Path '%s' does not exist in Git repository %s.", path.rel(), PathFmt(repoPath));
            if (repo->isIgnored(path))
                return RestrictedPathError(
                    "Path '%1%' in the repository %2% is ignored by Git.\n"
                    "\n"
                    "To find the rule that hides it from Nix, run:\n"
                    "\n"
                    "git -C %2% check-ignore -v \"%1%\"",
                    path.rel(),
                    PathFmt(repoPath));
            return RestrictedPathError(
                "Path '%1%' in the repository %2% is not tracked by Git.\n"
                "\n"
                "To make it visible to Nix, run:\n"
                "\n"
                "git -C %2% add -N \"%1%\"",
                path.rel(),
                PathFmt(repoPath));
        };
    }

    void verifyCommit(const Input & input, std::shared_ptr<GitRepo> repo) const
    {
        auto publicKeys = getPublicKeys(input.attrs);
        auto verifyCommit = maybeGetBoolAttr(input.attrs, "verifyCommit").value_or(!publicKeys.empty());

        if (verifyCommit) {
            if (input.getRev() && repo)
                repo->verifyCommit(*input.getRev(), publicKeys);
            else
                throw Error(
                    "commit verification is required for Git repository '%s', but it's dirty", input.to_string());
        }
    }

    std::pair<ref<SourceAccessor>, Input>
    getAccessorFromCommit(const Settings & settings, Store & store, RepoInfo & repoInfo, Input && input) const
    {
        assert(!repoInfo.workdirInfo);

        const auto origRev = input.getRev();
        const auto allRefs = getAllRefsAttr(input);

        auto originalRef = input.getRef();
        /* An exact revision can leave the default branch unresolved. With allRefs,
           fetching may make the cache's initial HEAD target resolvable. Preserve
           default-branch discovery and caching in that case, so later unpinned
           fetches do not mistake the initial HEAD for the remote default. */
        bool usesDefaultRef = !originalRef && (!origRev || allRefs);
        bool shallow = getShallowAttr(input);
        auto ref = originalRef ? *originalRef : usesDefaultRef ? getDefaultRef(settings, repoInfo, shallow) : "HEAD";
        input.attrs.insert_or_assign("ref", ref);

        std::filesystem::path repoDir;

        std::shared_ptr<GitRepo> repo;

        if (auto repoPath = repoInfo.getPath()) {
            repoDir = *repoPath;
            repo = GitRepo::openRepo(repoDir, {});
            if (!input.getRev())
                input.attrs.insert_or_assign("rev", repo->resolveRef(ref).gitRev());
        } else {
            const std::string url = std::get<ParsedURL>(repoInfo.location).to_string();
            std::filesystem::path cacheDir = getCachePath(url, shallow);
            repoDir = cacheDir;
            repoInfo.gitDir = ".";

            createDirs(cacheDir.parent_path());
            PathLocks cacheDirLock({cacheDir});

            /* This is a bit nuanced, since there are several cases:
             *
             * - We already have a local cache repo. Assume that it has the right object format.
             *   This does mean that we can't recover for remotes that changed their object format.
             *   In this case just open the repo.
             * - We know the expected object format from the `rev`. In that case we can do `git fetch`
             *   as always.
             * - In the most annoying case, we don't know the object format from the context and git doesn't
             *   expose an easy way to query which object format the remote advertises without expensive operations
             *   like ls-remote. In this case we want to do `git clone` instead.
             */

            if (pathExists(cacheDir) || origRev) {
                std::optional<GitObjectFormat> knownObjectFormat;
                if (origRev)
                    knownObjectFormat = static_cast<GitObjectFormat>(origRev->algo);
                repo = GitRepo::openRepo(cacheDir, {.createWithAlgo = knownObjectFormat, .bare = true});
                repo->setRemote("origin", url);
            }

            /* XXX: Are we absolutely sure operator/ won't do the nasty here? Maybe double check the ref. */
            auto localRefFile = ref.compare(0, 5, "refs/") == 0 ? cacheDir / ref : cacheDir / "refs/heads" / ref;

            bool doFetch = false;
            time_t now = time(nullptr);

            /* Figure out if we need to `git fetch` into an already initialised repository. */
            if (repo) {
                /* If a rev was specified, we need to fetch if it's not in the
                   repo. */
                if (origRev) {
                    doFetch = !repo->hasObject(*origRev);
                } else {
                    if (getAllRefsAttr(input)) {
                        doFetch = true;
                    } else {
                        /* If the local ref is older than 'tarball-ttl' seconds, do a
                           git fetch to update the local ref to the remote ref. */
                        auto st = maybeStat(localRefFile);
                        doFetch = !st || !isCacheFileWithinTtl(settings, now, *st);
                    }
                }
            }

            if (doFetch) {
                /* Fetch into an already initialised repository. */
                assert(repo);

                bool shallow = getShallowAttr(input);
                try {
                    static constexpr std::string_view reservedRefNamespace =
                        "__nix_internal_fetchers_48ae34d6b380c5ec__";
                    /* Fetch into a bucketed ref instead of leaving the rev
                       un-refed, so a later fetch of a nearby rev can
                       negotiate against it instead of re-downloading. */
                    auto rev = input.getRev();
                    auto revStr = rev ? rev->gitRev() : "";
                    auto fetchRef = getAllRefsAttr(input) ? "refs/*:refs/*"
                                    : rev ? fmt("%s:refs/%s/tip-%s", revStr, reservedRefNamespace, revStr.substr(0, 2))
                                    : ref.compare(0, 5, "refs/") == 0 ? fmt("%1%:%1%", ref)
                                    : ref == "HEAD"                   ? "HEAD:HEAD"
                                                                      : fmt("%1%:%1%", "refs/heads/" + ref);

                    repo->fetch(url, fetchRef, shallow);
                } catch (Error & e) {
                    if (!std::filesystem::exists(localRefFile))
                        throw;
                    logError(e.info());
                    warn(
                        "could not update local clone of Git repository '%s'; continuing with the most recent version",
                        repoInfo.locationToArg());
                }

                try {
                    if (!input.getRev())
                        setWriteTime(localRefFile, now, now);
                } catch (Error & e) {
                    warn("could not update mtime for file %s: %s", PathFmt(localRefFile), e.info().msg);
                }
                if (usesDefaultRef && !storeCachedHead(url, shallow, ref))
                    warn("could not update cached head '%s' for '%s'", ref, repoInfo.locationToArg());
            } else if (!repo) {
                /* Need to clone a repository from scratch. Note that the `git fetch` code path above is taken
                   unconditionally when the object format is known from `rev`. Again, we do this because we operate
                   under several constraints:
                   - We must use the gli cli lest we have to reimplement a gazillion credential flows.
                   - There's no git cli plumbing command to figure out the object-format that is not git ls-remote
                     (which is incredibly wasteful - we don't need all the refs - only the object format).
                   Using `git clone` seems like the option that goes the least against the flow. */

                assert(!origRev);
                bool shallow = getShallowAttr(input);

                GitRepo::CloneVariant howToClone;
                if (allRefs)
                    howToClone = GitRepo::AllRefs{};
                else if (ref.starts_with("refs/"))
                    howToClone = ref;
                else if (ref == "HEAD")
                    howToClone = GitRepo::HeadRef{};
                else
                    howToClone = fmt("refs/heads/" + ref);

                repo = GitRepo::cloneRepoInto(url, howToClone, shallow, cacheDir, {.bare = true});
            }

            /* By this point we should have initialised a repository in the cache. */
            assert(repo);

            if (auto rev = input.getRev()) {
                if (!repo->hasObject(*rev))
                    throw Error(
                        "Cannot find Git revision '%s' in ref '%s' of repository '%s'! "
                        "Please make sure that the " ANSI_BOLD "rev" ANSI_NORMAL " exists on the " ANSI_BOLD
                        "ref" ANSI_NORMAL " you've specified or add " ANSI_BOLD "allRefs = true;" ANSI_NORMAL
                        " to " ANSI_BOLD "fetchGit" ANSI_NORMAL ".",
                        rev->gitRev(),
                        ref,
                        repoInfo.locationToArg());
            } else
                input.attrs.insert_or_assign("rev", repo->resolveRef(ref).gitRev());

            // cache dir lock is removed at scope end; we will only use read-only operations on specific revisions in
            // the remainder
        }

        assert(repo);

        // FIXME: check whether rev is an ancestor of ref?

        auto rev = *input.getRev();

        /* Skip lastModified computation if it's already supplied by the caller.
           We don't care if they specify an incorrect value; it doesn't
           matter for security, unlike narHash. */
        if (!input.attrs.contains("lastModified"))
            input.attrs.insert_or_assign("lastModified", getLastModified(settings, repoInfo, repoDir, rev));

        if (!getShallowAttr(input)) {
            /* Like lastModified, skip revCount if supplied by the caller. */
            if (!input.attrs.contains("revCount"))
                input.attrs.insert_or_assign("revCount", lazyRevCount(settings, repoInfo, repoDir, rev));
        }

        printTalkative("using revision %s of repo '%s'", rev.gitRev(), repoInfo.locationToArg());

        verifyCommit(input, repo);

        bool exportIgnore = getExportIgnoreAttr(input);
        bool smudgeLfs = getLfsAttr(input);
        auto accessor = repo->getAccessor(
            rev, {.exportIgnore = exportIgnore, .smudgeLfs = smudgeLfs}, "«" + input.to_string() + "»");

        /* If the repo has submodules, fetch them and return a mounted
           input accessor consisting of the accessor for the top-level
           repo and the accessors for the submodules. */
        if (getSubmodulesAttr(input)) {
            std::map<CanonPath, nix::ref<SourceAccessor>> mounts;

            for (auto & [submodule, submoduleRev] : repo->getSubmodules(rev, exportIgnore)) {
                auto resolved = repo->resolveSubmoduleUrl(submodule.url);
                debug(
                    "Git submodule %s: %s %s %s -> %s",
                    submodule.path,
                    submodule.url,
                    submodule.branch,
                    submoduleRev.gitRev(),
                    resolved);
                fetchers::Attrs attrs;
                attrs.insert_or_assign("type", "git");
                attrs.insert_or_assign("url", resolved);
                if (submodule.branch != "") {
                    // A special value of . is used to indicate that the name of the branch in the submodule
                    // should be the same name as the current branch in the current repository.
                    // https://git-scm.com/docs/gitmodules
                    if (submodule.branch == ".") {
                        attrs.insert_or_assign("ref", ref);
                    } else {
                        attrs.insert_or_assign("ref", submodule.branch);
                    }
                }
                attrs.insert_or_assign("rev", submoduleRev.gitRev());
                attrs.insert_or_assign("exportIgnore", Explicit<bool>{exportIgnore});
                attrs.insert_or_assign("submodules", Explicit<bool>{true});
                attrs.insert_or_assign("lfs", Explicit<bool>{smudgeLfs});
                attrs.insert_or_assign("allRefs", Explicit<bool>{true});
                auto submoduleInput = fetchers::Input::fromAttrs(std::move(attrs));
                auto [submoduleAccessor, submoduleInput2] = submoduleInput.getAccessor(settings, store);
                submoduleAccessor->setPathDisplay("«" + submoduleInput.to_string() + "»");
                mounts.insert_or_assign(submodule.path, submoduleAccessor);
            }

            if (!mounts.empty()) {
                mounts.insert_or_assign(CanonPath::root, accessor);
                accessor = makeMountedSourceAccessor(std::move(mounts));
            }
        }

        assert(!origRev || origRev == rev);

        return {accessor, std::move(input)};
    }

    std::pair<ref<SourceAccessor>, Input>
    getAccessorFromWorkdir(const Settings & settings, Store & store, RepoInfo & repoInfo, Input && input) const
    {
        auto repoPath = repoInfo.getPath().value();

        assert(repoInfo.workdirInfo);
        auto & workdirInfo = *repoInfo.workdirInfo;

        /* Create mountpoints for the submodules. */
        for (auto & submodule : workdirInfo.submodules)
            workdirInfo.files.insert(submodule.path);

        auto repo = GitRepo::openRepo(repoPath, {});

        auto exportIgnore = getExportIgnoreAttr(input);

        ref<SourceAccessor> accessor =
            repo->getAccessor(workdirInfo, {.exportIgnore = exportIgnore}, makeNotAllowedError(repo, repoPath));

        /* If the repo has submodules, return a mounted input accessor
           consisting of the accessor for the top-level repo and, per
           submodule, either its workdir accessor or an empty directory
           where getAccessorFromCommit() would produce one (submodules
           disabled, or a gitlink without a .gitmodules entry). */
        if (!workdirInfo.submodules.empty()) {
            std::map<CanonPath, nix::ref<SourceAccessor>> mounts;

            for (auto & submodule : workdirInfo.submodules) {
                if (!getSubmodulesAttr(input) || submodule.url.empty()) {
                    mounts.insert_or_assign(submodule.path, makeEmptyDirectorySourceAccessor());
                    continue;
                }

                auto submodulePath = repoPath / submodule.path.rel();
                fetchers::Attrs attrs;
                attrs.insert_or_assign("type", "git");
                attrs.insert_or_assign("url", submodulePath.string());
                attrs.insert_or_assign("exportIgnore", Explicit<bool>{exportIgnore});
                attrs.insert_or_assign("submodules", Explicit<bool>{true});
                // TODO: fall back to getAccessorFromCommit-like fetch when submodules aren't checked out
                // attrs.insert_or_assign("allRefs", Explicit<bool>{ true });

                auto submoduleInput = fetchers::Input::fromAttrs(std::move(attrs));
                auto [submoduleAccessor, submoduleInput2] = submoduleInput.getAccessor(settings, store);
                submoduleAccessor->setPathDisplay("«" + submoduleInput.to_string() + "»");

                /* If the submodule is dirty, mark this repo dirty as
                   well. */
                if (!submoduleInput2.getRev())
                    workdirInfo.isDirty = true;

                mounts.insert_or_assign(submodule.path, submoduleAccessor);
            }

            mounts.insert_or_assign(CanonPath::root, accessor);
            accessor = makeMountedSourceAccessor(std::move(mounts));
        }

        if (!workdirInfo.isDirty) {
            auto repo = GitRepo::openRepo(repoPath, {});

            if (auto ref = repo->getWorkdirRef())
                input.attrs.insert_or_assign("ref", *ref);

            /* Return a rev of 000... if there are no commits yet. */
            auto rev = workdirInfo.headRev.value_or(gitZeroRev(workdirInfo.objectFormat));

            input.attrs.insert_or_assign("rev", rev.gitRev());
            if (!getShallowAttr(input)) {
                if (!workdirInfo.headRev) {
                    input.attrs.insert_or_assign("revCount", uint64_t(0));
                } else {
                    input.attrs.insert_or_assign("revCount", lazyRevCount(settings, repoInfo, repoPath, rev));
                }
            }

            verifyCommit(input, repo);
        } else {
            repoInfo.warnDirty(settings);

            if (workdirInfo.headRev) {
                input.attrs.insert_or_assign("dirtyRev", workdirInfo.headRev->gitRev() + "-dirty");
                input.attrs.insert_or_assign("dirtyShortRev", workdirInfo.headRev->gitShortRev() + "-dirty");
            }

            if (!getShallowAttr(input)) {
                if (!repoInfo.workdirInfo.headRev) {
                    input.attrs.insert_or_assign("revCount", uint64_t(0));
                } else {
                    input.attrs.insert_or_assign(
                        "revCount", lazyRevCount(settings, repoInfo, repoPath, *repoInfo.workdirInfo.headRev));
                }
            }

            verifyCommit(input, nullptr);
        }

        input.attrs.insert_or_assign(
            "lastModified",
            workdirInfo.headRev ? getLastModified(settings, repoInfo, repoPath, *workdirInfo.headRev) : 0);

        return {accessor, std::move(input)};
    }

    std::pair<ref<SourceAccessor>, Input>
    getAccessor(const Settings & settings, Store & store, const Input & _input) const override
    {
        Input input(_input);

        auto repoInfo = getRepoInfo(input);

        if (getExportIgnoreAttr(input) && getSubmodulesAttr(input)) {
            /* In this situation, we don't have a git CLI behavior that we can copy.
               `git archive` does not support submodules, so it is unclear whether
               rules from the parent should affect the submodule or not.
               When git may eventually implement this, we need Nix to match its
               behavior. */
            throw UnimplementedError("exportIgnore and submodules are not supported together yet");
        }

        auto [accessor, final] = repoInfo.workdirInfo
                                     ? getAccessorFromWorkdir(settings, store, repoInfo, std::move(input))
                                     : getAccessorFromCommit(settings, store, repoInfo, std::move(input));

        return {accessor, std::move(final)};
    }

    std::optional<std::string> getFingerprint(Store & store, const Input & input) const override
    {
        auto makeFingerprint = [&](const Hash & rev) {
            return rev.gitRev() + (getSubmodulesAttr(input) ? ";s" : "") + (getExportIgnoreAttr(input) ? ";e" : "")
                   + (getLfsAttr(input) ? ";l" : "");
        };

        if (auto rev = input.getRev())
            return makeFingerprint(*rev);
        else {
            auto repoInfo = getRepoInfo(input);
            auto & workdirInfo = repoInfo.workdirInfo;
            if (auto repoPath = repoInfo.getPath(); repoPath && workdirInfo && workdirInfo->submodules.empty()) {
                /* Calculate a fingerprint that takes into account the
                   deleted and modified/added files. */
                HashSink hashSink{HashAlgorithm::SHA512};
                for (auto & file : workdirInfo->dirtyFiles) {
                    writeString("modified:", hashSink);
                    writeString(file.abs(), hashSink);
                    dumpPath(*repoPath / file.rel(), hashSink);
                }
                for (auto & file : workdirInfo->deletedFiles) {
                    writeString("deleted:", hashSink);
                    writeString(file.abs(), hashSink);
                }
                return makeFingerprint(workdirInfo->headRev.value_or(gitZeroRev(workdirInfo->objectFormat)))
                       + ";d=" + hashSink.finish().hash.to_string(HashFormat::Base16, false);
            }
            return std::nullopt;
        }
    }

    bool isLocked(const Settings & settings, const Input & input) const override
    {
        auto rev = input.getRev();
        return rev && !isZeroRev(*rev);
    }
};

static auto rGitInputScheme = OnStartup([] { registerInputScheme(std::make_unique<GitInputScheme>()); });

} // namespace nix::fetchers
