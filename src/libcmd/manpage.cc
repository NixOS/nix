#include "nix/cmd/manpage.hh"

#include <algorithm>
#include <optional>
#include <string_view>
#include <vector>

namespace nix {

namespace {

/* Replace all occurrences of `from` with `to`, left to right and
   non-overlapping, matching Nix's `builtins.replaceStrings`. */
std::string replaceAll(std::string_view s, std::string_view from, std::string_view to)
{
    if (from.empty())
        return std::string(s);

    std::string res;
    size_t pos = 0;
    while (true) {
        auto idx = s.find(from, pos);
        if (idx == std::string_view::npos) {
            res.append(s.substr(pos));
            break;
        }
        res.append(s.substr(pos, idx - pos));
        res.append(to);
        pos = idx + from.size();
    }
    return res;
}

std::string replaceStringsRec(std::string_view from, std::string_view to, std::string s)
{
    while (true) {
        auto replaced = replaceAll(s, from, to);
        if (replaced == s)
            return s;
        s = std::move(replaced);
    }
}

/* Collapse runs of three or more newlines to two. */
std::string squash(std::string_view s)
{
    return replaceStringsRec("\n\n\n", "\n\n", std::string(s));
}

std::vector<std::string> splitLines(std::string_view s)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (true) {
        auto pos = s.find('\n', start);
        if (pos == std::string_view::npos) {
            lines.emplace_back(s.substr(start));
            break;
        }
        lines.emplace_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return lines;
}

std::string concatLines(const std::vector<std::string> & lines)
{
    std::string res;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i)
            res += '\n';
        res += lines[i];
    }
    return res;
}

/* Port of `trim` in doc/manual/utils.nix: drop trailing spaces and
   collapse runs of internal spaces on each line, preserving leading
   indentation. */
std::string trimHelp(std::string_view s)
{
    auto lines = splitLines(s);
    for (auto & line : lines) {
        size_t leading = 0;
        while (leading < line.size() && line[leading] == ' ')
            leading++;

        std::string body = line.substr(leading);
        while (!body.empty() && body.back() == ' ')
            body.pop_back();
        body = replaceStringsRec("  ", " ", std::move(body));

        line = line.substr(0, leading) + body;
    }
    return concatLines(lines);
}

std::string indentLines(std::string_view prefix, std::string_view s)
{
    auto lines = splitLines(s);
    for (auto & line : lines)
        if (!line.empty())
            line = std::string(prefix) + line;
    return concatLines(lines);
}

std::string getStringOr(const nlohmann::json & j, std::string_view key, std::string_view def = "")
{
    auto it = j.find(std::string(key));
    if (it == j.end() || it->is_null())
        return std::string(def);
    return it->get<std::string>();
}

std::optional<std::string> getOptionalString(const nlohmann::json & j, std::string_view key)
{
    auto it = j.find(std::string(key));
    if (it == j.end() || it->is_null())
        return std::nullopt;
    return it->get<std::string>();
}

bool getBoolOr(const nlohmann::json & j, std::string_view key, bool def = false)
{
    auto it = j.find(std::string(key));
    if (it == j.end() || it->is_null())
        return def;
    return it->get<bool>();
}

std::string toLowerASCII(std::string s)
{
    for (auto & c : s)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return s;
}

std::string showExperimentalStoreNote(const std::string & xp)
{
    return "> **Warning**\n"
           ">\n"
           "> This store is part of an\n"
           "> [experimental feature](@docroot@/development/experimental-features.md).\n"
           ">\n"
           "> To use this store, make sure the\n"
           "> [`"
        + xp
        + "` experimental feature](@docroot@/development/experimental-features.md#xp-feature-" + xp
        + ")\n"
          "> is enabled.\n"
          "> For example, include the following in [`nix.conf`](@docroot@/command-ref/conf-file.md):\n"
          ">\n"
          "> ```\n"
          "> extra-experimental-features = "
        + xp
        + "\n"
          "> ```\n";
}

std::string showExperimentalSettingNote(const std::string & xp, const std::string & setting)
{
    return "> **Warning**\n"
           ">\n"
           "> This setting is part of an\n"
           "> [experimental feature](@docroot@/development/experimental-features.md).\n"
           ">\n"
           "> To change this setting, make sure the\n"
           "> [`"
        + xp
        + "` experimental feature](@docroot@/development/experimental-features.md#xp-feature-" + xp
        + ")\n"
          "> is enabled.\n"
          "> For example, include the following in [`nix.conf`](@docroot@/command-ref/conf-file.md):\n"
          ">\n"
          "> ```\n"
          "> extra-experimental-features = "
        + xp + "\n> " + setting
        + " = ...\n"
          "> ```\n";
}

/* Approximates Nix's `toString` on values produced by `builtins.fromJSON`. */
std::string nixToString(const nlohmann::json & value)
{
    if (value.is_null())
        return "";
    if (value.is_boolean())
        return value.get<bool>() ? "1" : "";
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_number_integer())
        return std::to_string(value.get<long long>());
    if (value.is_number_unsigned())
        return std::to_string(value.get<unsigned long long>());
    if (value.is_number_float())
        return std::to_string(value.get<double>());
    if (value.is_array()) {
        std::string res;
        bool first = true;
        for (const auto & element : value) {
            if (!first)
                res += ' ';
            first = false;
            res += nixToString(element);
        }
        return res;
    }
    return "";
}

std::string showDefault(bool documentDefault, const nlohmann::json & defaultValue)
{
    if (!documentDefault)
        return "*machine-specific*";
    if (defaultValue.is_null())
        return "``";
    if (defaultValue.is_string() && defaultValue.get<std::string>().empty())
        return "*empty*";
    if (defaultValue.is_array() && defaultValue.empty())
        return "*empty*";
    if (defaultValue.is_object())
        return "*empty*";
    if (defaultValue.is_boolean())
        return defaultValue.get<bool>() ? "`true`" : "`false`";
    return "`" + nixToString(defaultValue) + "`";
}

std::string showSetting(
    const nlohmann::json & settingsInfo,
    const std::string & prefix,
    const std::string & setting,
    bool inlineHTML)
{
    auto & info = settingsInfo.at(setting);
    auto description = getStringOr(info, "description");
    auto documentDefault = getBoolOr(info, "documentDefault", false);
    auto defaultValue = info.contains("defaultValue") ? info.at("defaultValue") : nlohmann::json(nullptr);
    auto aliases = info.contains("aliases") ? info.at("aliases") : nlohmann::json::array();
    auto experimentalFeature = getOptionalString(info, "experimentalFeature");

    std::string item;
    if (inlineHTML)
        item = "<span id=\"" + prefix + "-" + setting + "\">[`" + setting + "`](#" + prefix + "-" + setting
            + ")</span>";
    else
        item = "`" + setting + "`";

    std::string experimentalFeatureNote =
        experimentalFeature ? showExperimentalSettingNote(*experimentalFeature, setting) : "";

    std::string aliasesNote;
    if (!aliases.empty()) {
        aliasesNote = "**Deprecated alias:** ";
        bool first = true;
        for (const auto & alias : aliases) {
            if (!first)
                aliasesNote += ", ";
            first = false;
            aliasesNote += "`" + alias.get<std::string>() + "`";
        }
    }

    std::string body = experimentalFeatureNote + "\n\n" + description + "\n\n**Default:** "
        + showDefault(documentDefault, defaultValue) + "\n\n" + aliasesNote + "\n";

    return squash("- " + item + "\n\n" + indentLines("  ", body) + "\n");
}

std::string showSettings(
    const nlohmann::json & settingsInfo, const std::string & prefix, bool inlineHTML)
{
    std::string result;
    for (const auto & [setting, info] : settingsInfo.items())
        result += showSetting(settingsInfo, prefix, setting, inlineHTML);
    return result;
}

std::string showStore(
    const std::string & name,
    const std::string & slug,
    const nlohmann::json & storeInfo,
    bool inlineHTML)
{
    auto doc = getStringOr(storeInfo, "doc");
    auto experimentalFeature = getOptionalString(storeInfo, "experimentalFeature");
    auto settings = storeInfo.contains("settings") ? storeInfo.at("settings") : nlohmann::json::object();

    auto experimentalFeatureNote =
        experimentalFeature ? showExperimentalStoreNote(*experimentalFeature) : "";

    auto settingsText = showSettings(settings, "store-" + slug, inlineHTML);
    settingsText = replaceAll(settingsText, "@store-slug@", "store-" + slug);

    auto result = squash(
        "# " + name + "\n\n" + experimentalFeatureNote + "\n\n" + doc + "\n\n## Settings\n\n"
        + settingsText + "\n");
    return result;
}

std::string showOption(const std::string & name, const nlohmann::json & option, bool inlineHTML)
{
    std::string item;
    if (inlineHTML)
        item = "<span id=\"opt-" + name + "\">[`--" + name + "`](#opt-" + name + ")</span>";
    else
        item = "`--" + name + "`";

    if (auto shortName = getOptionalString(option, "shortName"))
        item += " / `-" + *shortName + "`";

    if (option.contains("labels") && !option.at("labels").is_null())
        for (const auto & label : option.at("labels"))
            item += " *" + label.get<std::string>() + "*";

    auto description = getStringOr(option, "description");

    return trimHelp("- " + item + "\n\n  " + description + "\n");
}

std::string showOptions(const nlohmann::json & allOptions, bool inlineHTML)
{
    /* Group by category; both categories and options are sorted
       lexicographically, matching Nix's attribute set ordering. */
    std::map<std::string, std::vector<std::string>> categories;
    for (const auto & [name, option] : allOptions.items()) {
        if (getBoolOr(option, "hiddenCategory", false))
            continue;
        auto category = getStringOr(option, "category");
        categories[category].push_back(name);
    }

    std::string result;
    for (const auto & [category, names] : categories) {
        if (category.empty()) {
            result += "\n\n";
        } else {
            result += "## " + category + "\n\n";
        }
        bool first = true;
        for (const auto & name : names) {
            if (!first)
                result += "\n";
            first = false;
            result += showOption(name, allOptions.at(name), inlineHTML);
        }
        result += "\n";
    }
    return result;
}

struct Category
{
    long long id;
    std::string description;
    std::optional<std::string> experimentalFeature;

    bool operator==(const Category & other) const = default;
};

Category getCategory(const nlohmann::json & command)
{
    auto & cat = command.at("category");
    return Category{
        .id = cat.at("id").get<long long>(),
        .description = getStringOr(cat, "description"),
        .experimentalFeature = getOptionalString(cat, "experimental-feature"),
    };
}

std::string appendName(const std::string & filename, const std::string & name)
{
    return (filename == "nix" ? std::string("nix3") : filename) + "-" + name;
}

std::string showSubcommand(
    const std::string & command,
    const std::string & name,
    const nlohmann::json & subcommand,
    const std::string & filename)
{
    return "* [`" + command + " " + name + "`](./" + appendName(filename, name) + ".md) - "
        + getStringOr(subcommand, "description") + "\n";
}

std::string listSubcommands(
    const std::string & command,
    const nlohmann::json & commands,
    const std::string & filename)
{
    std::string result;
    for (const auto & [name, subcommand] : commands.items())
        result += showSubcommand(command, name, subcommand, filename);
    return result;
}

std::string showSynopsis(const std::string & command, const nlohmann::json & args)
{
    std::string arguments;
    bool first = true;
    for (const auto & arg : args) {
        if (!first)
            arguments += ' ';
        first = false;
        arguments += "*" + getStringOr(arg, "label") + "*";
        if (!arg.contains("arity"))
            arguments += "...";
    }
    return "`" + command + "` [*option*...] " + arguments;
}

struct Page
{
    std::string command;
    std::string name;
    std::string value;
};

class ManpageRenderer
{
    const nlohmann::json & commandInfo;
    const nlohmann::json & stores;
    bool inlineHTML;

    std::string showHelpStoresProse(const std::string & doc)
    {
        struct StoreEntry
        {
            std::string name;
            std::string slug;
            std::string filename;
            std::string page;
        };

        std::vector<StoreEntry> storesList;
        for (const auto & [name, storeInfo] : stores.items()) {
            auto slug = replaceAll(toLowerASCII(name), " ", "-");
            storesList.push_back(StoreEntry{
                name,
                slug,
                slug + ".md",
                showStore(name, slug, storeInfo, inlineHTML),
            });
        }

        std::string storesOverview;
        for (const auto & store : storesList)
            storesOverview += "- [" + store.name + "](#" + store.slug + ")\n";

        std::map<std::string, std::string> storePages;
        for (const auto & store : storesList)
            storePages.insert_or_assign(store.filename, store.page);

        std::string allStores;
        bool firstStore = true;
        for (const auto & [filename, page] : storePages) {
            if (!firstStore)
                allStores += "\n";
            firstStore = false;
            allStores += page;
        }

        auto index = replaceAll(doc, "@store-types@", storesOverview);
        index = replaceAll(index, "./local-store.md", "#local-store");
        index = replaceAll(index, "./local-daemon-store.md", "#local-daemon-store");

        return index + "\n\n" + allStores + "\n";
    }

    std::string showCommand(
        const std::string & command,
        const nlohmann::json & details,
        const std::string & filename,
        const nlohmann::json & toplevel)
    {
        auto description = getStringOr(details, "description");
        auto doc = getStringOr(details, "doc");
        auto & flags = details.at("flags");
        auto & args = details.at("args");

        std::string maybeSubcommands;
        if (details.contains("commands") && !details.at("commands").empty()) {
            auto & commands = details.at("commands");

            std::vector<Category> categories;
            for (const auto & [name, subcommand] : commands.items()) {
                auto cat = getCategory(subcommand);
                if (std::find(categories.begin(), categories.end(), cat) == categories.end())
                    categories.push_back(cat);
            }
            std::stable_sort(
                categories.begin(), categories.end(), [](const Category & a, const Category & b) {
                    return a.id < b.id;
                });

            std::string subcommands;
            if (categories.size() > 1) {
                for (const auto & cat : categories) {
                    subcommands += "**" + cat.description + ":**\n\n";
                    for (const auto & [name, subcommand] : commands.items())
                        if (getCategory(subcommand) == cat)
                            subcommands += showSubcommand(command, name, subcommand, filename);
                    subcommands += "\n";
                }
            } else {
                subcommands = listSubcommands(command, commands, filename);
            }

            maybeSubcommands = "where *subcommand* is one of the following:\n\n" + subcommands + "\n";
        }

        std::string maybeProse;
        if (details.contains("doc")) {
            if (doc.find("@store-types@") != std::string::npos)
                maybeProse = showHelpStoresProse(doc);
            else
                maybeProse = doc;
        }

        /* `details.flags // toplevel.flags`: top-level flags take precedence. */
        std::map<std::string, nlohmann::json> allOptions;
        for (const auto & [name, option] : flags.items())
            allOptions[name] = option;
        for (const auto & [name, option] : toplevel.at("flags").items())
            allOptions[name] = option;

        nlohmann::json visibleOptions = nlohmann::json::object();
        for (const auto & [name, option] : allOptions)
            if (!getBoolOr(option, "hiddenCategory", false))
                visibleOptions[name] = option;

        std::string maybeOptions;
        if (!visibleOptions.empty()) {
            maybeOptions =
                "# Options\n\n"
                + showOptions(visibleOptions, inlineHTML)
                + "\n> **Note**\n"
                  ">\n"
                  "> See [`man nix.conf`](@docroot@/command-ref/conf-file.md#command-line-flags) for overriding "
                  "configuration settings with command line flags.\n";
        }

        auto result = "> **Warning** \\\n"
                      "> This program is\n"
                      "> [**experimental**](@docroot@/development/experimental-features.md#xp-feature-nix-command)\n"
                      "> and its interface is subject to change.\n\n"
                      "# Name\n\n`"
            + command + "` - " + description
            + "\n\n# Synopsis\n\n"
            + showSynopsis(command, args)
            + "\n\n"
            + maybeSubcommands
            + "\n\n"
            + maybeProse
            + "\n\n"
            + maybeOptions
            + "\n";

        return squash(result);
    }

    std::vector<Page> processCommand(
        const std::string & command,
        const nlohmann::json & details,
        const std::string & filename,
        const nlohmann::json & toplevel)
    {
        std::vector<Page> pages;
        pages.push_back(Page{
            command,
            filename + ".md",
            showCommand(command, details, filename, toplevel),
        });

        if (details.contains("commands")) {
            for (const auto & [name, subcommand] : details.at("commands").items()) {
                auto subPages = processCommand(
                    command + " " + name, subcommand, appendName(filename, name), toplevel);
                pages.insert(pages.end(), subPages.begin(), subPages.end());
            }
        }
        return pages;
    }

public:
    ManpageRenderer(const nlohmann::json & commandInfo, const nlohmann::json & stores, bool inlineHTML)
        : commandInfo(commandInfo)
        , stores(stores)
        , inlineHTML(inlineHTML)
    {
    }

    std::map<std::string, std::string> render()
    {
        auto & details = commandInfo.at("args");
        auto pages = processCommand("nix", details, "nix", details);

        std::map<std::string, std::string> result;
        for (auto & page : pages)
            result.emplace(page.name, std::move(page.value));

        std::string tableOfContents;
        for (const auto & page : pages)
            tableOfContents += "    - [" + page.command + "](command-ref/new-cli/" + page.name + ")\n";
        result.emplace("SUMMARY.md", std::move(tableOfContents));

        return result;
    }
};

} // namespace

std::map<std::string, std::string> renderCommandManpages(const nlohmann::json & commandDump, bool inlineHTML)
{
    static const nlohmann::json emptyStores = nlohmann::json::object();
    auto & stores = commandDump.contains("stores") ? commandDump.at("stores") : emptyStores;
    ManpageRenderer renderer(commandDump, stores, inlineHTML);
    return renderer.render();
}

} // namespace nix
