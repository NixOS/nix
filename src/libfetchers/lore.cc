#include "nix/fetchers/fetchers.hh"
#include "nix/fetchers/cache.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/store/store-api.hh"
#include "nix/util/file-system.hh"
#include "nix/util/logging.hh"
#include "nix/util/os-string.hh"
#include "nix/util/processes.hh"
#include "nix/util/url-parts.hh"
#include "nix/util/util.hh"

#include <nlohmann/json.hpp>

namespace nix::fetchers {

static std::string runLore(OsStrings args)
{
    auto res = runProgram(
        RunOptions{{
            .program = "lore",
            .lookupPath = true,
            .args = std::move(args),
        }});

    if (!statusOk(res.first))
        throw ExecError(res.first, "lore %s: %s", statusToString(res.first), chomp(res.second));

    return res.second;
}

/**
 * Run a `lore --json` command, which prints one event per line, and
 * return the data of the events named `tagName`.
 */
static std::vector<nlohmann::json> runLoreEvents(OsStrings args, std::string_view tagName)
{
    std::vector<nlohmann::json> events;

    for (auto & line : tokenizeString<std::vector<std::string>>(runLore(std::move(args)), "\n")) {
        auto event = nlohmann::json::parse(line);
        if (event.at("tagName") == tagName)
            events.push_back(event.at("data"));
    }

    return events;
}

struct LoreInputScheme : InputScheme
{
    std::optional<Input> inputFromURL(const ParsedURL & url, bool requireTree) const override
    {
        if (url.scheme != "lore" && url.scheme != "lores")
            return {};

        auto url2(url);
        url2.query.clear();

        Attrs attrs;
        attrs.emplace("type", "lore");

        for (auto & [name, value] : url.query) {
            if (name == "rev" || name == "ref")
                attrs.emplace(name, value);
            else
                url2.query.emplace(name, value);
        }

        attrs.emplace("url", url2.to_string());

        return inputFromAttrs(attrs);
    }

    std::string_view schemeName() const override
    {
        return "lore";
    }

    std::string schemeDescription() const override
    {
        return stripIndentation(R"(
          Fetch a revision of a remote [Lore](https://github.com/EpicGames/lore) repository and copy it to the Nix store.
          This runs the `lore` program, which must be in `PATH`.
          Local Lore working copies are not detected; they are treated as ordinary directories.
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
                      The URL of the repository, starting with `lore://` or `lores://`.
                    )",
                },
            },
            {
                "ref",
                {
                    .type = "String",
                    .required = false,
                    .doc = R"(
                      A branch name. Ignored when fetching if `rev` is set.
                    )",
                },
            },
            {
                "rev",
                {
                    .type = "String",
                    .required = false,
                    .doc = R"(
                      The full revision hash, as 64 hexadecimal digits.
                    )",
                },
            },
            {
                "revCount",
                {},
            },
            {
                "lastModified",
                {},
            },
            {
                "narHash",
                {},
            },
            {
                "name",
                {},
            },
        };
        return attrs;
    }

    std::optional<Input> inputFromAttrs(const Attrs & attrs) const override
    {
        auto url = parseURL(getStrAttr(attrs, "url"));
        if (url.scheme != "lore" && url.scheme != "lores")
            throw BadURL("Lore URL '%s' must start with 'lore://' or 'lores://'", url);

        if (auto ref = maybeGetStrAttr(attrs, "ref")) {
            if (!std::regex_match(*ref, refRegex))
                throw BadURL("invalid Lore branch name '%s'", *ref);
        }

        if (auto rev = maybeGetStrAttr(attrs, "rev")) {
            static const std::regex loreRevRegex("[0-9a-f]{64}");
            if (!std::regex_match(*rev, loreRevRegex))
                throw BadURL("invalid Lore revision '%s': expected 64 hexadecimal digits", *rev);
        }

        Input input{};
        input.attrs = attrs;
        return input;
    }

    ParsedURL toURL(const Input & input) const override
    {
        auto url = parseURL(getStrAttr(input.attrs, "url"));
        if (auto rev = maybeGetStrAttr(input.attrs, "rev"))
            url.query.insert_or_assign("rev", *rev);
        if (auto ref = input.getRef())
            url.query.insert_or_assign("ref", *ref);
        return url;
    }

    Input applyOverrides(const Input & input, std::optional<std::string> ref, std::optional<Hash> rev) const override
    {
        auto res(input);
        if (rev)
            res.attrs.insert_or_assign("rev", rev->gitRev());
        if (ref)
            res.attrs.insert_or_assign("ref", *ref);
        return res;
    }

    StorePath fetchToStore(const Settings & settings, Store & store, Input & input) const
    {
        experimentalFeatureSettings.require(Xp::BLAKE3Hashes);

        auto url = getStrAttr(input.attrs, "url");
        auto name = input.getName();
        auto ref = input.getRef();
        auto origRev = input.getRev();

        auto revInfoKey = [&](const Hash & rev) {
            return Cache::Key{"loreRev", {{"store", store.storeDir}, {"name", name}, {"rev", rev.gitRev()}}};
        };

        auto makeResult = [&](const Attrs & infoAttrs, StorePath storePath) {
            input.attrs.insert_or_assign("revCount", getIntAttr(infoAttrs, "revCount"));
            input.attrs.insert_or_assign("lastModified", getIntAttr(infoAttrs, "lastModified"));
            return storePath;
        };

        Cache::Key refToRevKey{"loreRefToRev", {{"url", url}, {"ref", ref.value_or("")}}};

        if (!origRev) {
            if (auto res = settings.getCache()->lookupWithTTL(refToRevKey))
                input.attrs.insert_or_assign("rev", getStrAttr(*res, "rev"));
        }

        if (auto rev = input.getRev()) {
            if (auto res = settings.getCache()->lookupStorePath(revInfoKey(*rev), store))
                return makeResult(res->value, res->storePath);
        }

        Activity act(*logger, lvlTalkative, actUnknown, fmt("fetching Lore repository '%s'", url));

        auto tmpDir = createTempDir();
        AutoDelete delTmpDir(tmpDir, true);
        auto repoDir = tmpDir / "source";

        OsStrings cloneArgs{OS_STR("--non-interactive"), OS_STR("clone")};
        if (auto rev = input.getRev()) {
            cloneArgs.push_back(OS_STR("--revision"));
            cloneArgs.push_back(string_to_os_string(rev->gitRev()));
        } else if (ref) {
            cloneArgs.push_back(OS_STR("--branch"));
            cloneArgs.push_back(string_to_os_string(*ref));
        }
        cloneArgs.push_back(OS_STR("--"));
        cloneArgs.push_back(string_to_os_string(url));
        cloneArgs.push_back(repoDir.native());
        runLore(std::move(cloneArgs));

        auto status = runLoreEvents(
            {OS_STR("--repository"),
             repoDir.native(),
             OS_STR("--offline"),
             OS_STR("--json"),
             OS_STR("status"),
             OS_STR("--revision-only")},
            "repositoryStatusRevision");
        if (status.size() != 1)
            throw Error("'lore status' did not report the revision of '%s'", url);

        auto revS = status[0].at("revision").get<std::string>();
        auto rev = Hash::parseAny(revS, HashAlgorithm::BLAKE3);
        if (input.getRev() && *input.getRev() != rev)
            throw Error("Lore checked out revision '%s' of '%s' instead of '%s'", revS, url, input.getRev()->gitRev());

        std::optional<uint64_t> lastModified;
        for (auto & entry : runLoreEvents(
                 {OS_STR("--repository"),
                  repoDir.native(),
                  OS_STR("--json"),
                  OS_STR("revision"),
                  OS_STR("info"),
                  string_to_os_string(revS)},
                 "metadata")) {
            /* Lore records timestamps in milliseconds. */
            if (entry.at("key") == "timestamp")
                lastModified = entry.at("value").at("data").get<uint64_t>() / 1000;
        }
        if (!lastModified)
            throw Error("Lore revision '%s' of '%s' has no timestamp", revS, url);

        Attrs infoAttrs({
            {"revCount", status[0].at("revisionNumber").get<uint64_t>()},
            {"lastModified", *lastModified},
        });

        deletePath(repoDir / ".lore");

        auto storePath = store.addToStore(name, {makeFSSourceAccessor(repoDir), CanonPath::root});

        input.attrs.insert_or_assign("rev", revS);

        if (!origRev)
            settings.getCache()->upsert(refToRevKey, {{"rev", revS}});

        settings.getCache()->upsert(revInfoKey(rev), store, infoAttrs, storePath);

        return makeResult(infoAttrs, std::move(storePath));
    }

    std::pair<ref<SourceAccessor>, Input>
    getAccessor(const Settings & settings, Store & store, const Input & _input) const override
    {
        Input input(_input);

        auto storePath = fetchToStore(settings, store, input);
        auto accessor = store.requireStoreObjectAccessor(storePath);

        accessor->setPathDisplay("«" + input.to_string() + "»");

        return {accessor, input};
    }

    bool isLocked(const Settings & settings, const Input & input) const override
    {
        return (bool) input.getRev();
    }

    std::optional<std::string> getFingerprint(Store & store, const Input & input) const override
    {
        if (auto rev = input.getRev())
            return rev->gitRev();
        else
            return std::nullopt;
    }

    std::optional<ExperimentalFeature> experimentalFeature() const override
    {
        return Xp::LoreInputs;
    }

    HashAlgorithm revAlgorithm() const override
    {
        return HashAlgorithm::BLAKE3;
    }
};

static auto rLoreInputScheme = OnStartup([] { registerInputScheme(std::make_unique<LoreInputScheme>()); });

} // namespace nix::fetchers
