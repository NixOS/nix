#include "nix/util/source-path.hh"
#include "nix/util/util.hh"
#include "nix/store/store-dir-config.hh"
#include "nix/store/derivations.hh"
#include "nix/store/globals.hh"
#include "nix/util/logging.hh"
#include "nix/util/result.hh"

namespace nix {

namespace {

enum class CanonStorePathError {
    Empty,
#ifndef _WIN32
    NotAbsolute,
#endif
};

} // namespace

static Result<std::filesystem::path, CanonStorePathError> canonStorePath(std::string_view path)
{
    if (path.empty())
        return CanonStorePathError::Empty;
    // On Windows, `/nix/store` is not a canonical path. More broadly it
    // is unclear whether this function should be using the native
    // notion of a canonical path at all. For example, it makes to
    // support remote stores whose store dir is a non-native path (e.g.
    // Windows <-> Unix ssh-ing).
#ifdef _WIN32
    /* `canonPath` requires an absolute path, which `/nix/store` is not
       on Windows, so just normalise lexically. */
    auto p = std::filesystem::path(path).lexically_normal();
    /* `lexically_normal` keeps a trailing separator (as an empty final
       component), but `canonPath` drops it. */
    if (!p.has_filename())
        p = p.parent_path();
    return p;
#else
    std::filesystem::path rawPath{path};
    if (!rawPath.is_absolute())
        return CanonStorePathError::NotAbsolute;
    return canonPath(rawPath);
#endif
}

StorePath StoreDirConfig::parseStorePath(std::string_view path) const
{
    auto p = valueOr(canonStorePath(path), [&](CanonStorePathError err) {
        switch (err) {
        case CanonStorePathError::Empty:
            throw BadStorePath("empty path is not a valid store path");
#ifndef _WIN32
        case CanonStorePathError::NotAbsolute:
            /* Delegate to canonPath() to throw its "not an absolute path" Error. */
            (void) canonPath(path);
            unreachable();
#endif
        }
    });
    if (p.parent_path() != storeDir)
        throw BadStorePath("path %s is not in the Nix store", PathFmt(p));
    return StorePath(p.filename().string());
}

StorePath StoreDirConfig::parseStorePathCanonical(std::string_view path) const
{
    /* Just for reporting the full string in case of an error. */
    const std::string_view original = path;

    if (!path.starts_with(storeDir))
        throw BadStorePath("path '%s' is not in the Nix store", original);
    path.remove_prefix(storeDir.length());

    if (!path.starts_with('/'))
        throw BadStorePath("path '%s' is not in the Nix store", original);

    return StorePath(path.substr(1));
}

std::optional<StorePath> StoreDirConfig::maybeParseStorePath(std::string_view path) const
{
    auto p = canonStorePath(path);
    if (!p || p.value().parent_path() != storeDir)
        return std::nullopt;
    return StorePath::maybeParse(p.value().filename().string());
}

bool StoreDirConfig::isStorePath(std::string_view path) const
{
    return (bool) maybeParseStorePath(path);
}

std::string StoreDirConfig::printStorePath(const StorePath & path) const
{
    return (storeDir + "/").append(path.to_string());
}

StringSet StoreDirConfig::printStorePathSet(const StorePathSet & paths) const
{
    StringSet res;
    for (auto & i : paths)
        res.insert(printStorePath(i));
    return res;
}

/*
The exact specification of store paths is in `protocols/store-path.md`
in the Nix manual. These few functions implement that specification.

If changes to these functions go beyond mere implementation changes i.e.
also update the user-visible behavior, please update the specification
to match.
*/

StorePath StoreDirConfig::makeStorePath(std::string_view type, std::string_view hash, std::string_view name) const
{
    /* e.g., "source:sha256:1abc...:/nix/store:foo.tar.gz" */
    auto s = std::string(type) + ":" + std::string(hash) + ":" + storeDir + ":" + std::string(name);
    auto h = compressHash(hashString(HashAlgorithm::SHA256, s), 20);
    return StorePath(h, name);
}

StorePath StoreDirConfig::makeStorePath(std::string_view type, const Hash & hash, std::string_view name) const
{
    return makeStorePath(type, hash.to_string(HashFormat::Base16, true), name);
}

StorePath StoreDirConfig::makeOutputPath(std::string_view id, const Hash & hash, std::string_view name) const
{
    return makeStorePath("output:" + std::string{id}, hash, outputPathName(name, id));
}

/* Stuff the references (if any) into the type.  This is a bit
   hacky, but we can't put them in, say, <s2> (per the grammar above)
   since that would be ambiguous. */
static std::string makeType(const StoreDirConfig & store, std::string && type, const StoreReferences & references)
{
    for (auto & i : references.others) {
        type += ":";
        type += store.printStorePath(i);
    }
    if (references.self)
        type += ":self";
    return std::move(type);
}

StorePath StoreDirConfig::makeFixedOutputPath(std::string_view name, const FixedOutputInfo & info) const
{
    if (info.method.withoutFileType() == file::IngestionMethod::Git
        && !(info.hash.algo == HashAlgorithm::SHA1 || info.hash.algo == HashAlgorithm::SHA256)) {
        throw Error(
            "Git file ingestion must use SHA-1 or SHA-256 hash, but instead using: %s", printHashAlgo(info.hash.algo));
    }

    if (info.hash.algo == HashAlgorithm::SHA256 && info.method == file::SerialisationMethod::NixArchive) {
        return makeStorePath(makeType(*this, "source", info.references), info.hash, name);
    } else {
        if (!info.references.empty()) {
            throw Error(
                "fixed output derivation '%s' is not allowed to refer to other store paths.\nYou may need to use the 'unsafeDiscardReferences' derivation attribute, see the manual for more details.",
                name);
        }
        // make a unique digest based on the parameters for creating this store object
        auto payload =
            "fixed:out:" + makeFileIngestionPrefix(info.method) + info.hash.to_string(HashFormat::Base16, true) + ":";
        auto digest = hashString(HashAlgorithm::SHA256, payload);
        return makeStorePath("output:out", digest, name);
    }
}

StorePath
StoreDirConfig::makeFixedOutputPathFromCA(std::string_view name, const ContentAddressWithReferences & ca) const
{
    // New template
    return std::visit(
        overloaded{
            [&](const TextInfo & ti) {
                assert(ti.hash.algo == HashAlgorithm::SHA256);
                return makeStorePath(
                    makeType(
                        *this,
                        "text",
                        StoreReferences{
                            .others = ti.references,
                            .self = false,
                        }),
                    ti.hash,
                    name);
            },
            [&](const FixedOutputInfo & foi) { return makeFixedOutputPath(name, foi); }},
        ca.raw);
}

StoreDirConfig::ComputeStorePathResult StoreDirConfig::computeStorePath(
    std::string_view name,
    const SourcePath & path,
    ContentAddressMethod method,
    HashAlgorithm hashAlgo,
    const StorePathSet & references,
    PathFilter & filter) const
{
    auto res = hashPath(path, method.getFileIngestionMethod(), hashAlgo, filter);
    auto & size = res.numBytesDigested;
    if (settings.warnLargePathThreshold && size && *size >= settings.warnLargePathThreshold)
        warn("hashed large path '%s' (%s)", path, renderSize(*size));
    return {
        .storePath = makeFixedOutputPathFromCA(
            name,
            ContentAddressWithReferences::fromParts(
                ContentAddressMethodWithTypeAsNeeded::forFile(method, res.fileType),
                res.hash,
                {
                    .others = references,
                    .self = false,
                })),
        .fileType = res.fileType,
        .hash = res.hash,
    };
}

} // namespace nix
