#include "nix/cmd/command-installable-value.hh"
#include "nix/store/globals.hh"
#include "nix/expr/eval.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/expr/eval-settings.hh"
#include "nix/store/names.hh"
#include "nix/main/common-args.hh"
#include "nix/main/shared.hh"
#include "nix/expr/eval-cache.hh"
#include "nix/expr/attr-path.hh"
#include "nix/util/finally.hh"
#include "nix/util/hilite.hh"
#include "nix/util/strings-inline.hh"

#include <algorithm>
#include <boost/regex.hpp>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace nix {

static std::string wrap(std::string_view prefix, std::string_view s)
{
    return concatStrings(prefix, s, ANSI_NORMAL);
}

struct CmdSearch : InstallableValueCommand, MixJSON
{
    std::vector<std::string> res;
    std::vector<std::string> excludeRes;

    CmdSearch()
    {
        expectArgs("regex", &res);
        addFlag(
            Flag{
                .longName = "exclude",
                .shortName = 'e',
                .description = "Hide packages whose attribute path, name or description contain *regex*.",
                .labels = {"regex"},
                .handler = {[this](std::string s) { excludeRes.push_back(s); }},
            });
    }

    std::string description() override
    {
        return "search for packages";
    }

    std::string doc() override
    {
        return
#include "search.md"
            ;
    }

    Strings getDefaultFlakeAttrPaths() override
    {
        return {"packages." + settings.thisSystem.get(), "legacyPackages." + settings.thisSystem.get()};
    }

    void run(ref<Store> store, ref<InstallableValue> installable) override
    {
        settings.readOnlyMode = true;
        evalSettings.enableImportFromDerivation.setDefault(false);

        // Recommend "^" here instead of ".*" due to differences in resulting highlighting
        if (res.empty())
            throw UsageError(
                "Must provide at least one regex! To match all packages, use '%s'.", "nix search <installable> ^");

        std::vector<boost::regex> regexes;
        std::vector<boost::regex> excludeRegexes;
        regexes.reserve(res.size());
        excludeRegexes.reserve(excludeRes.size());

        for (auto & re : res)
            regexes.emplace_back(re, boost::regex::extended | boost::regex::icase);

        for (auto & re : excludeRes)
            excludeRegexes.emplace_back(re, boost::regex::extended | boost::regex::icase);

        auto state = getEvalState();

        std::optional<nlohmann::json> jsonOut;
        if (json)
            jsonOut = json::object();

        uint64_t results = 0;

        const Symbol sLegacyPackages = state->symbols.create("legacyPackages");
        const Symbol sPackages = state->symbols.create("packages");

        std::string attrPathStr;
        auto pushAttr = [&](Symbol attr) {
            const auto prevLen = attrPathStr.size();
            if (!attrPathStr.empty())
                attrPathStr += '.';
            attrPathStr += state->symbols[attr];
            return Finally([&attrPathStr, prevLen]() noexcept { attrPathStr.resize(prevLen); });
        };

        auto checkDerivation = [&](eval_cache::AttrCursor & cursor) {
            DrvName name(cursor.getAttr(state->s.name)->getString());

            auto aMeta = cursor.maybeGetAttr(state->s.meta);
            auto aDescription = aMeta ? aMeta->maybeGetAttr(state->s.description) : nullptr;
            auto description = aDescription ? aDescription->getString() : "";
            std::replace(description.begin(), description.end(), '\n', ' ');

            auto matches = [&](const boost::regex & regex) {
                return boost::regex_search(attrPathStr, regex) || boost::regex_search(name.name, regex)
                       || boost::regex_search(description, regex);
            };
            if (std::ranges::any_of(excludeRegexes, matches) || !std::ranges::all_of(regexes, matches))
                return;

            results++;
            if (json) {
                (*jsonOut)[attrPathStr] = {
                    {"pname", name.name},
                    {"version", name.version},
                    {"description", description},
                };
                return;
            }

            std::vector<boost::smatch> attrPathMatches;
            std::vector<boost::smatch> descriptionMatches;
            auto addAll = [](boost::sregex_iterator it, std::vector<boost::smatch> & vec) {
                const auto end = boost::sregex_iterator();
                while (it != end)
                    vec.push_back(*it++);
            };
            for (const auto & regex : regexes) {
                addAll(boost::sregex_iterator(attrPathStr.begin(), attrPathStr.end(), regex), attrPathMatches);
                if (!description.empty())
                    addAll(boost::sregex_iterator(description.begin(), description.end(), regex), descriptionMatches);
            }

            if (results > 1)
                logger->cout("");
            logger->coutStyled(
                "* %s%s",
                wrap("\e[0;1m", hiliteMatches(attrPathStr, attrPathMatches, ANSI_GREEN, "\e[0;1m")),
                optionalBracket(" (", name.version, ")"));
            if (!description.empty())
                logger->coutStyled("  %s", hiliteMatches(description, descriptionMatches, ANSI_GREEN, ANSI_NORMAL));
        };

        auto visit = [&](this auto & visit,
                         eval_cache::AttrCursor & cursor,
                         size_t depth,
                         Symbol topAttr,
                         bool initialRecurse) -> void {
            Activity act(*logger, lvlTalkative, actUnknown, concatStrings("evaluating '", attrPathStr, "'"));
            try {
                auto recurse = [&]() {
                    for (const auto & attr : cursor.getAttrs()) {
                        auto cursor2 = cursor.getAttr(attr);
                        auto guard = pushAttr(attr);
                        visit(*cursor2, depth + 1, depth == 0 ? attr : topAttr, false);
                    }
                };

                if (cursor.isDerivation())
                    checkDerivation(cursor);

                else if (
                    depth == 0 || (depth <= 2 && (topAttr == sLegacyPackages || topAttr == sPackages))
                    || initialRecurse)
                    recurse();

                else if (depth > 2 && topAttr == sLegacyPackages) {
                    auto attr = cursor.maybeGetAttr(state->s.recurseForDerivations);
                    if (attr && attr->getBool())
                        recurse();
                }

            } catch (EvalError & e) {
                if (depth == 0 || topAttr != sLegacyPackages)
                    throw;
            }
        };

        for (auto & cursor : installable->getCursors(*state, AutoCall::Yes)) {
            auto attrPath = cursor->getAttrPath();
            attrPathStr = attrPath.to_string(*state);
            visit(*cursor, attrPath.size(), attrPath.empty() ? Symbol{} : attrPath[0], true);
        }

        if (json)
            printJSON(*jsonOut);

        if (!json && !results)
            throw Error("no results for the given search term(s)!");
    }
};

static auto rCmdSearch = registerCommand<CmdSearch>("search");

} // namespace nix
