#include "nix/expr/search-path.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"
#include "nix/util/std-hash.hh"

namespace nix {

std::optional<std::string_view> LookupPath::Prefix::suffixIfPotentialMatch(std::string_view path) const
{
    auto n = s.size();

    /* Non-empty prefix and suffix must be separated by a /, or the
       prefix is not a valid path prefix. */
    bool needSeparator = n > 0 && n < path.size();

    if (needSeparator && path[n] != '/') {
        return std::nullopt;
    }

    /* Prefix must be prefix of this path. */
    if (path.compare(0, n, s) != 0) {
        return std::nullopt;
    }

    /* Skip next path separator. */
    return {path.substr(needSeparator ? n + 1 : n)};
}

VerbatimURL LookupPath::Path::PseudoUrl::url() const
{
    if (scheme == "channel") {
        /* Each `/`-separated part of the channel name is its own path
           segment, so it isn't percent-encoded as part of one. */
        auto path = splitString<std::vector<std::string>>(rest, "/");
        path.insert(path.begin(), "");
        path.push_back("nixexprs.tar.xz");
        return ParsedURL{
            .scheme = "https",
            .authority = ParsedURL::Authority{.host = "channels.nixos.org"},
            .path = std::move(path),
        };
    }
    return VerbatimURL{scheme + ":" + rest};
}

LookupPath::Path LookupPath::Path::parse(std::string_view s, const fun<bool(std::string_view)> & isHookScheme)
{
    auto raw = [&]() -> decltype(Path::raw) {
        auto colPos = s.find_first_of(":/");
        if (colPos == s.npos || s[colPos] != ':')
            return PlainPath{.path = std::filesystem::path{s}};
        auto scheme = s.substr(0, colPos);
        auto rest = s.substr(colPos + 1);

        if (scheme == "channel"
            || (rest.starts_with("//")
                && (scheme == "http" || scheme == "https" || scheme == "file" || scheme == "git" || scheme == "s3"
                    || scheme == "ssh")))
            return PseudoUrl{.scheme = std::string{scheme}, .rest = std::string{rest}};

        if (isHookScheme(scheme))
            return Hooked{.scheme = std::string{scheme}, .rest = std::string{rest}};

        return PlainPath{.path = std::filesystem::path{s}};
    }();

    return Path{.raw = std::move(raw)};
}

std::string LookupPath::Path::to_string() const
{
    return std::visit(
        overloaded{
            [](const PlainPath & plainPath) { return plainPath.path.string(); },
            [](const PseudoUrl & pseudoUrl) { return pseudoUrl.scheme + ":" + pseudoUrl.rest; },
            [](const Hooked & hooked) { return hooked.scheme + ":" + hooked.rest; },
        },
        raw);
}

LookupPath::Elem LookupPath::Elem::parse(std::string_view rawElem, const fun<bool(std::string_view)> & isHookScheme)
{
    size_t pos = rawElem.find('=');

    return LookupPath::Elem{
        .prefix =
            Prefix{
                .s = pos == std::string::npos ? std::string{""} : std::string{rawElem.substr(0, pos)},
            },
        .path = Path::parse(rawElem.substr(pos + 1), isHookScheme),
    };
}

std::string LookupPath::Elem::to_string() const
{
    return prefix.s.empty() ? path.to_string() : prefix.s + "=" + path.to_string();
}

LookupPath LookupPath::parse(const Strings & rawElems, const fun<bool(std::string_view)> & isHookScheme)
{
    LookupPath res;
    for (auto & rawElem : rawElems)
        res.elements.emplace_back(LookupPath::Elem::parse(rawElem, isHookScheme));
    return res;
}

} // namespace nix

std::size_t std::hash<nix::LookupPath::Path>::operator()(const nix::LookupPath::Path & path) const noexcept
{
    using Path = nix::LookupPath::Path;
    std::size_t seed = path.raw.index();
    std::visit(
        nix::overloaded{
            [&](const Path::PlainPath & plainPath) {
                nix::hash_combine(seed, std::filesystem::hash_value(plainPath.path));
            },
            [&](const Path::PseudoUrl & pseudoUrl) { nix::hash_combine(seed, pseudoUrl.scheme, pseudoUrl.rest); },
            [&](const Path::Hooked & hooked) { nix::hash_combine(seed, hooked.scheme, hooked.rest); },
        },
        path.raw);
    return seed;
}
