#include "nix/util/users.hh"
#include "nix/util/logging.hh"
#include "nix/store/globals.hh"
#include "nix/store/profiles.hh"
#include "nix/expr/eval.hh"
#include "nix/expr/eval-settings.hh"
#include "nix/expr/search-path.hh"
#include "nix/util/config-impl.hh"
#include "nix/util/abstract-setting-to-json.hh"

#include <nlohmann/json.hpp>

namespace nix {

void EvalSettings::anchor() {}

template<>
LookupPath BaseSetting<LookupPath>::parse(const std::string & str) const
{
    return LookupPath::parse(tokenizeString<Strings>(str), [](std::string_view) { return false; });
}

template<>
std::string BaseSetting<LookupPath>::to_string() const
{
    return concatStringsSep(" ", value.elements | std::views::transform([](const auto & elem) {
                                     return elem.to_string();
                                 }) | std::ranges::to<Strings>());
}

template<>
void BaseSetting<LookupPath>::appendOrSet(LookupPath newValue, bool append)
{
    if (!append)
        value.elements.clear();
    value.elements.splice(value.elements.end(), newValue.elements);
}

static void to_json(nlohmann::json & json, const LookupPath & lookupPath)
{
    json = lookupPath.elements | std::views::transform([](const auto & elem) { return elem.to_string(); })
           | std::ranges::to<Strings>();
}

template class BaseSetting<LookupPath>;

LookupPath LookupPathSetting::parse(const std::string & str) const
{
    return LookupPath::parse(tokenizeString<Strings>(str), isHookScheme);
}

void DeprecatedWarnSetting::assign(const bool & v)
{
    value = v;
    warn("'%s' is deprecated, use '%s = %s' instead", name, targetName, v ? "warn" : "ignore");
    if (!target.overridden)
        target = v ? Diagnose::Warn : Diagnose::Ignore;
}

void DeprecatedWarnSetting::appendOrSet(bool newValue, bool append)
{
    assert(!append);
    assign(newValue);
}

void DeprecatedWarnSetting::override(const bool & v)
{
    overridden = true;
    assign(v);
}

/* Very hacky way to parse $NIX_PATH, which is colon-separated, but
   can contain URLs (e.g. "nixpkgs=https://bla...:foo=https://"). */
static Strings splitNixPath(const std::string & s, fun<bool(std::string_view)> isHookScheme)
{
    Strings res;

    auto p = s.begin();

    while (p != s.end()) {
        auto start = p;
        auto start2 = p;

        while (p != s.end() && *p != ':') {
            if (*p == '=')
                start2 = p + 1;
            ++p;
        }

        if (p == s.end()) {
            if (p != start)
                res.push_back(std::string(start, p));
            break;
        }

        if (*p == ':') {
            auto prefix = std::string(start2, s.end());
            if (!std::holds_alternative<LookupPath::Path::PlainPath>(
                    LookupPath::Path::parse(prefix, isHookScheme).raw)) {
                ++p;
                while (p != s.end() && *p != ':')
                    ++p;
            }
            res.push_back(std::string(start, p));
            if (p == s.end())
                break;
        }

        ++p;
    }

    return res;
}

Strings EvalSettings::parseNixPath(const std::string & s, std::initializer_list<std::string_view> hookSchemes)
{
    return splitNixPath(
        s, [&](std::string_view scheme) { return std::ranges::find(hookSchemes, scheme) != hookSchemes.end(); });
}

Strings EvalSettings::parseNixPath(const std::string & s) const
{
    return splitNixPath(s, [&](std::string_view scheme) { return isLookupPathHookScheme(scheme); });
}

bool EvalSettings::isLookupPathHookScheme(std::string_view scheme) const
{
    return lookupPathHooks.contains(scheme);
}

EvalSettings::EvalSettings(bool & readOnlyMode, EvalSettings::LookupPathHooks lookupPathHooks)
    : readOnlyMode{&readOnlyMode}
    , lookupPathHooks{lookupPathHooks}
{
    /* A scheme ends at the first `:`, and only counts if that comes
       before any `/`, so a scheme with either could never be used. */
    for (auto & [scheme, _] : this->lookupPathHooks)
        if (scheme.find_first_of(":/") != scheme.npos)
            throw Error("lookup path hook scheme '%s' must not contain ':' or '/'", scheme);

    auto var = getEnv("NIX_ABORT_ON_WARN");
    if (var && (var == "1" || var == "yes" || var == "true"))
        builtinsAbortOnWarn = true;
}

Strings EvalSettings::getDefaultNixPath()
{
    Strings res;
    auto add = [&](const std::filesystem::path & p, const std::string & s = std::string()) {
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) {
            if (s.empty()) {
                res.push_back(p.string());
            } else {
                res.push_back(s + "=" + p.string());
            }
        }
    };

    add(getNixDefExpr() / "channels");
    auto profilesDirOpts = settings.getProfileDirsOptions();
    add(rootChannelsDir(profilesDirOpts) / "nixpkgs", "nixpkgs");
    add(rootChannelsDir(profilesDirOpts));

    return res;
}

const std::string & EvalSettings::getCurrentSystem() const
{
    const auto & evalSystem = currentSystem.get();
    return evalSystem != "" ? evalSystem : settings.thisSystem.get();
}

std::filesystem::path getNixDefExpr()
{
    return settings.useXDGBaseDirectories ? getStateDir() / "defexpr" : getHome() / ".nix-defexpr";
}

} // namespace nix
