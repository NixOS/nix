#include "nix/util/case-hack.hh"
#include "nix/util/config-global.hh"
#include "nix/util/logging.hh"

#include <strings.h> // for strcasecmp

namespace nix {

namespace {

struct CaseHackSettings : Config
{
private:
    void anchor() override;

public:
    Setting<bool> useCaseHack{
        this,
#ifdef __APPLE__
        true,
#else
        false,
#endif
        "use-case-hack",
        "Whether to enable a macOS-specific hack for dealing with file name case collisions."};
};

void CaseHackSettings::anchor() {}

CaseHackSettings caseHackSettings;

GlobalConfig::Register rCaseHackSettings(&caseHackSettings);

} // namespace

bool useCaseHackByDefault()
{
    return caseHackSettings.useCaseHack;
}

Filename removeCaseHack(FilenameView name)
{
    auto pos = name.str().find(caseHackSuffix);
    if (pos == std::string_view::npos)
        return name;
    debug("removing case hack suffix from '%s'", name);
    /* Only removing the suffix can make the name invalid: empty, `.` or
       `..`. */
    return Filename::fromStringThrowing(std::string{name.str().substr(0, pos)});
}

bool CaseHacker::CaseInsensitiveCompare::operator()(const std::string & a, const std::string & b) const
{
    return strcasecmp(a.c_str(), b.c_str()) < 0;
}

Filename CaseHacker::apply(FilenameView name)
{
    auto [i, isNew] = names.try_emplace(std::string{name.str()}, 0);
    if (isNew || i->first == name.str())
        return name;

    if (auto j = hacked.find(name); j != hacked.end())
        return j->second;

    debug("case collision between '%1%' and '%2%'", i->first, name);
    /* The suffix cannot make a valid name invalid. */
    auto hackedName = Filename::fromStringUnchecked(
        std::string{name.str()} + std::string{caseHackSuffix} + std::to_string(++i->second));
    if (auto j = names.find(hackedName.str()); j != names.end())
        throw Error("file name '%s' collides with case-hacked file name '%s'", name, j->first);
    hacked.emplace(name, hackedName);
    return hackedName;
}

} // namespace nix
