#include <variant>

#include <nlohmann/json.hpp>

#include "nix/store/store-dir-config.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/result.hh"
#include "nix/util/util.hh"

namespace nix {

void BadStorePathName::anchor() {}

void BadStorePath::anchor() {}

namespace {

struct NameError
{
    struct Empty
    {};

    struct TooLong
    {};

    struct DotOrDotDot
    {};

    struct DotDashPrefix
    {};

    struct IllegalChar
    {
        char c;
    };

    using Raw = std::variant<Empty, TooLong, DotOrDotDot, DotDashPrefix, IllegalChar>;
    Raw raw;

    HintFmt message(std::string_view name) const
    {
        return std::visit(
            overloaded{
                [&](Empty) { return HintFmt("name must not be empty"); },
                [&](TooLong) {
                    return HintFmt("name '%s' must be no longer than %d characters", name, StorePath::MaxNameLen);
                },
                [&](DotOrDotDot) { return HintFmt("name '%s' is not valid", name); },
                [&](DotDashPrefix) {
                    return HintFmt(
                        "name '%s' is not valid: first dash-separated component must not be '%s'",
                        name,
                        name.starts_with("..") ? ".." : ".");
                },
                [&](IllegalChar e) { return HintFmt("name '%s' contains illegal character '%s'", name, e.c); },
            },
            raw);
    }

    BadStorePath badStorePath(std::string_view path, std::string_view name) const
    {
        return BadStorePath("path '%s' is not a valid store path: %s", path, message(name));
    }
};

} // namespace

static Result<void, NameError> validateName(std::string_view name) noexcept
{
    using namespace std::string_view_literals;

    if (name.empty())
        return outcome::failure(NameError::Empty{});
    if (name.size() > StorePath::MaxNameLen)
        return outcome::failure(NameError::TooLong{});
    // See nameRegexStr for the definition
    if (name[0] == '.') {
        // check against "." and "..", followed by end or dash
        if (name == "."sv || name == ".."sv)
            return outcome::failure(NameError::DotOrDotDot{});
        if (name.starts_with(".-"sv) || name.starts_with("..-"sv))
            return outcome::failure(NameError::DotDashPrefix{});
    }

    for (char c : name) {
        switch (c) {
        case 'a' ... 'z':
        case 'A' ... 'Z':
        case '0' ... '9':
        case '+':
        case '-':
        case '.':
        case '_':
        case '?':
        case '=':
            continue;
        default:
            return outcome::failure(NameError::IllegalChar{c});
        }
    }

    return outcome::success();
}

void checkName(std::string_view name)
{
    valueOr(validateName(name), [&](NameError e) { throw BadStorePathName(e.message(name)); });
}

static void checkPathName(std::string_view path, std::string_view name)
{
    valueOr(validateName(name), [&](NameError e) { throw e.badStorePath(path, name); });
}

/**
 * A checked store path base name is always a valid `Filename`: it
 * starts with the hash part, so it is not empty, `.` or `..`, and the
 * characters allowed in it don't include `/` or NUL.
 */
static Filename checkedStorePathBaseName(std::string baseName)
{
    return Filename::fromStringUnchecked(std::move(baseName));
}

namespace {

struct BaseNameError
{
    struct TooShort
    {};

    struct IllegalBase32Char
    {
        char c;
    };

    struct MissingDash
    {};

    using Raw = std::variant<TooShort, IllegalBase32Char, MissingDash, NameError>;
    Raw raw;

    BadStorePath toException(std::string_view baseName) const
    {
        return std::visit(
            overloaded{
                [&](TooShort) { return BadStorePath("'%s' is too short to be a valid store path basename", baseName); },
                [&](IllegalBase32Char e) {
                    return BadStorePath(
                        "store path basename '%s' contains illegal base-32 character '%s'", baseName, e.c);
                },
                [&](MissingDash) {
                    return BadStorePath(
                        "'%s' can't name a store path because the hash part is not followed by a '-'", baseName);
                },
                [&](NameError e) { return e.badStorePath(baseName, baseName.substr(StorePath::HashLen + 1)); },
            },
            raw);
    }
};

} // namespace

static Result<void, BaseNameError> validateStorePathBaseName(std::string_view baseName) noexcept
{
    if (baseName.size() < StorePath::HashLen + 1)
        return outcome::failure(BaseNameError::TooShort{});
    for (auto c : baseName.substr(0, StorePath::HashLen))
        if (c == 'e' || c == 'o' || c == 'u' || c == 't' || !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')))
            return outcome::failure(BaseNameError::IllegalBase32Char{c});
    if (baseName[StorePath::HashLen] != '-')
        return outcome::failure(BaseNameError::MissingDash{});
    if (auto res = validateName(baseName.substr(StorePath::HashLen + 1)); !res)
        return outcome::failure(BaseNameError{res.error()});
    return outcome::success();
}

static Filename checkStorePathBaseName(std::string_view baseName)
{
    valueOr(validateStorePathBaseName(baseName), [&](BaseNameError e) { throw e.toException(baseName); });
    return checkedStorePathBaseName(std::string{baseName});
}

StorePath::StorePath(std::string_view _baseName)
    : baseName(checkStorePathBaseName(_baseName))
{
}

std::optional<StorePath> StorePath::maybeParse(std::string_view baseName)
{
    if (!validateStorePathBaseName(baseName))
        return std::nullopt;
    return StorePath(checkedStorePathBaseName(std::string{baseName}), Unchecked{});
}

static Filename checkStorePathBaseName(const Hash & hash, std::string_view name)
{
    auto baseName = (hash.to_string(HashFormat::Nix32, false) + "-").append(std::string(name));
    checkPathName(baseName, name);
    return checkedStorePathBaseName(std::move(baseName));
}

StorePath::StorePath(const Hash & hash, std::string_view _name)
    : baseName(checkStorePathBaseName(hash, _name))
{
}

bool StorePath::isDerivation() const noexcept
{
    return hasSuffix(name(), drvExtension);
}

void StorePath::requireDerivation() const
{
    if (!isDerivation())
        throw FormatError("store path '%s' is not a valid derivation path", to_string());
}

const StorePath StorePath::dummy("ffffffffffffffffffffffffffffffff-x");

StorePath StorePath::random(std::string_view name)
{
    return StorePath(Hash::random(HashAlgorithm::SHA1), name);
}

} // namespace nix

namespace nlohmann {

nix::StorePath adl_serializer<nix::StorePath>::from_json(const json & json)
{
    return nix::StorePath{nix::getString(json)};
}

void adl_serializer<nix::StorePath>::to_json(json & json, const nix::StorePath & storePath)
{
    json = storePath.to_string();
}

} // namespace nlohmann
