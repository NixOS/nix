#include "nix/util/args.hh"
#include "nix/store/content-address.hh"
#include "nix/util/file-content-address.hh"
#include "nix/util/split.hh"
#include "nix/util/json-utils.hh"

namespace nix {

std::string_view makeFileIngestionPrefix(file::IngestionMethod m)
{
    switch (m) {
    case file::IngestionMethod::Flat:
        // Not prefixed for back compat
        return "";
    case file::IngestionMethod::NixArchive:
        return "r:";
    case file::IngestionMethod::Git:
        experimentalFeatureSettings.require(Xp::GitHashing);
        return "git:";
    default:
        unreachable();
    }
}

static std::string_view renderFileTypePrefix(merkle::Mode fileType)
{
    switch (fileType) {
    case merkle::Mode::Directory:
        return "dir:";
    case merkle::Mode::Regular:
        return "reg:";
    case merkle::Mode::Executable:
        return "exe:";
    case merkle::Mode::Symlink:
        return "sym:";
    default:
        unreachable();
    }
}

std::string makeFileIngestionPrefix(const file::IngestionMethodWithTypeAsNeeded & m)
{
    std::string res{makeFileIngestionPrefix(m.withoutFileType())};
    if (auto fileType = m.getFileType())
        res += renderFileTypePrefix(*fileType);
    return res;
}

std::optional<merkle::Mode> parseFileTypePrefix(std::string_view & s)
{
    if (splitPrefix(s, "dir:"))
        return merkle::Mode::Directory;
    else if (splitPrefix(s, "reg:"))
        return merkle::Mode::Regular;
    else if (splitPrefix(s, "exe:"))
        return merkle::Mode::Executable;
    else if (splitPrefix(s, "sym:"))
        return merkle::Mode::Symlink;
    else
        return std::nullopt;
}

std::string_view ContentAddressMethod::render() const
{
    switch (raw) {
    case ContentAddressMethod::Raw::Text:
        return "text";
    case ContentAddressMethod::Raw::Flat:
    case ContentAddressMethod::Raw::NixArchive:
    case ContentAddressMethod::Raw::Git:
        return file::renderIngestionMethod(getFileIngestionMethod());
    default:
        unreachable();
    }
}

/**
 * **Not surjective**
 *
 * This is not exposed because `file::IngestionMethod::Flat` maps to
 * `ContentAddressMethod::Raw::Flat` and
 * `ContentAddressMethod::Raw::Text` alike. We can thus only safely use
 * this when the latter is ruled out (e.g. because it is already
 * handled).
 */
static ContentAddressMethod fileIngestionMethodToContentAddressMethod(file::IngestionMethod m)
{
    switch (m) {
    case file::IngestionMethod::Flat:
        return ContentAddressMethod::Raw::Flat;
    case file::IngestionMethod::NixArchive:
        return ContentAddressMethod::Raw::NixArchive;
    case file::IngestionMethod::Git:
        return ContentAddressMethod::Raw::Git;
    default:
        unreachable();
    }
}

ContentAddressMethod ContentAddressMethod::parse(std::string_view m)
{
    if (m == "text")
        return ContentAddressMethod::Raw::Text;
    else
        return fileIngestionMethodToContentAddressMethod(file::parseIngestionMethod(m));
}

std::string_view ContentAddressMethod::renderPrefix() const
{
    switch (raw) {
    case ContentAddressMethod::Raw::Text:
        return "text:";
    case ContentAddressMethod::Raw::Flat:
    case ContentAddressMethod::Raw::NixArchive:
    case ContentAddressMethod::Raw::Git:
        return makeFileIngestionPrefix(getFileIngestionMethod());
    default:
        unreachable();
    }
}

ContentAddressMethod ContentAddressMethod::parsePrefix(std::string_view & m)
{
    if (splitPrefix(m, "r:")) {
        return ContentAddressMethod::Raw::NixArchive;
    } else if (splitPrefix(m, "git:")) {
        experimentalFeatureSettings.require(Xp::GitHashing);
        return ContentAddressMethod::Raw::Git;
    } else if (splitPrefix(m, "text:")) {
        return ContentAddressMethod::Raw::Text;
    }
    return ContentAddressMethod::Raw::Flat;
}

/**
 * This is slightly more mindful of forward compat in that it uses `fixed:`
 * rather than just doing a raw empty prefix or `r:`, which doesn't "save room"
 * for future changes very well.
 */
static std::string renderPrefixModern(const ContentAddressMethod & ca)
{
    switch (ca.raw) {
    case ContentAddressMethod::Raw::Text:
        return "text:";
    case ContentAddressMethod::Raw::Flat:
    case ContentAddressMethod::Raw::NixArchive:
    case ContentAddressMethod::Raw::Git:
        return "fixed:" + makeFileIngestionPrefix(ca.getFileIngestionMethod());
    default:
        unreachable();
    }
}

std::string ContentAddressMethod::renderWithAlgo(HashAlgorithm ha) const
{
    return renderPrefixModern(*this) + printHashAlgo(ha);
}

file::IngestionMethod ContentAddressMethod::getFileIngestionMethod() const
{
    switch (raw) {
    case ContentAddressMethod::Raw::Flat:
        return file::IngestionMethod::Flat;
    case ContentAddressMethod::Raw::NixArchive:
        return file::IngestionMethod::NixArchive;
    case ContentAddressMethod::Raw::Git:
        return file::IngestionMethod::Git;
    case ContentAddressMethod::Raw::Text:
        return file::IngestionMethod::Flat;
    default:
        unreachable();
    }
}

file::SerialisationMethod ContentAddressMethod::getFileSerialisationMethod() const
{
    switch (raw) {
    case ContentAddressMethod::Raw::Flat:
    case ContentAddressMethod::Raw::Text:
        return file::SerialisationMethod::Flat;
    case ContentAddressMethod::Raw::NixArchive:
    case ContentAddressMethod::Raw::Git:
        return file::SerialisationMethod::NixArchive;
    default:
        unreachable();
    }
}

ContentAddressMethodWithTypeAsNeeded
ContentAddressMethodWithTypeAsNeeded::make(ContentAddressMethod method, std::optional<merkle::Mode> fileType)
{
    auto nonMerkle = [&](NonMerkle res) -> ContentAddressMethodWithTypeAsNeeded {
        if (fileType)
            throw UsageError("content-addressing method '%s' does not allow a file type", method.render());
        return res;
    };

    switch (method.raw) {
    case ContentAddressMethod::Raw::Flat:
        return nonMerkle(Flat);
    case ContentAddressMethod::Raw::NixArchive:
        return nonMerkle(NixArchive);
    case ContentAddressMethod::Raw::Text:
        return nonMerkle(Text);
    case ContentAddressMethod::Raw::Git:
        /* Older versions of Nix did not include the file type in content
           addresses. We cannot tell what it should have been, so we do
           not accept those. */
        if (!fileType)
            throw UsageError("content-addressing method '%s' requires a file type", method.render());
        return file::TypedMerkleMethod{
            .method = file::MerkleMethod::Git,
            .fileType = *fileType,
        };
    default:
        unreachable();
    }
}

ContentAddressMethodWithTypeAsNeeded
ContentAddressMethodWithTypeAsNeeded::forFile(ContentAddressMethod method, merkle::Mode fileType)
{
    return make(method, method == ContentAddressMethod::Raw::Git ? std::optional{fileType} : std::nullopt);
}

ContentAddressMethod ContentAddressMethodWithTypeAsNeeded::withoutFileType() const
{
    if (*this == Text)
        return ContentAddressMethod::Raw::Text;
    return fileIngestionMethodToContentAddressMethod(getFileIngestionMethod().withoutFileType());
}

std::optional<merkle::Mode> ContentAddressMethodWithTypeAsNeeded::getFileType() const
{
    return getFileIngestionMethod().getFileType();
}

std::string ContentAddressMethodWithTypeAsNeeded::renderPrefix() const
{
    if (*this == Text)
        return "text:";
    return makeFileIngestionPrefix(getFileIngestionMethod());
}

file::IngestionMethodWithTypeAsNeeded ContentAddressMethodWithTypeAsNeeded::getFileIngestionMethod() const
{
    return std::visit(
        overloaded{
            [](NonMerkle method) -> file::IngestionMethodWithTypeAsNeeded {
                switch (method) {
                case Flat:
                case Text:
                    return file::SerialisationMethod::Flat;
                case NixArchive:
                    return file::SerialisationMethod::NixArchive;
                }
                unreachable();
            },
            [](const file::TypedMerkleMethod & typed) -> file::IngestionMethodWithTypeAsNeeded { return typed; },
        },
        raw);
}

std::string ContentAddress::render() const
{
    /* The same distinction as in `renderPrefixModern`. */
    return (method == ContentAddressMethodWithTypeAsNeeded::Text ? "" : "fixed:") + method.renderPrefix()
           + hash.to_string(HashFormat::Nix32, true);
}

std::string ContentAddress::renderHash(HashFormat hashFormat) const
{
    auto res = hash.to_string(hashFormat, true);
    if (auto fileType = method.getFileType())
        res += fmt(" (%s)", merkle::renderMode(*fileType));
    return res;
}

/**
 * Parses the method of a content address string, leaving what comes
 * after it: the file type (for merkle methods), hash algorithm, and hash.
 */
static ContentAddressMethod parseContentAddressMethodPrefix(std::string_view & rest)
{
    std::string_view wholeInput{rest};

    std::string_view prefix;
    {
        auto optPrefix = splitPrefixTo(rest, ':');
        if (!optPrefix)
            throw UsageError("not a content address because it is not in the form '<prefix>:<rest>': %s", wholeInput);
        prefix = *optPrefix;
    }

    // Switch on prefix
    if (prefix == "text") {
        // No parsing of the ingestion method, "text" only support flat.
        return ContentAddressMethod::Raw::Text;
    } else if (prefix == "fixed") {
        // Parse method
        auto method = ContentAddressMethod::Raw::Flat;
        if (splitPrefix(rest, "r:"))
            method = ContentAddressMethod::Raw::NixArchive;
        else if (splitPrefix(rest, "git:")) {
            experimentalFeatureSettings.require(Xp::GitHashing);
            method = ContentAddressMethod::Raw::Git;
        }
        return method;
    } else
        throw UsageError(
            "content address prefix '%s' is unrecognized. Recogonized prefixes are 'text' or 'fixed'", prefix);
}

/**
 * Parses the hash algorithm of a content address string, leaving the
 * hash.
 *
 * @param wholeInput Just for the error message.
 */
static HashAlgorithm parseContentAddressHashAlgo(std::string_view & rest, std::string_view wholeInput)
{
    auto hashAlgoRaw = splitPrefixTo(rest, ':');
    if (!hashAlgoRaw)
        throw UsageError("content address hash must be in form '<algo>:<hash>', but found: %s", wholeInput);
    return parseHashAlgo(*hashAlgoRaw);
}

ContentAddress ContentAddress::parse(std::string_view rawCa)
{
    auto rest = rawCa;

    auto caMethod = parseContentAddressMethodPrefix(rest);
    auto typedMethod = ContentAddressMethodWithTypeAsNeeded::make(
        caMethod, caMethod == ContentAddressMethod::Raw::Git ? parseFileTypePrefix(rest) : std::nullopt);
    auto hashAlgo = parseContentAddressHashAlgo(rest, rawCa);

    return ContentAddress{
        .method = std::move(typedMethod),
        .hash = Hash::parseNonSRIUnprefixed(rest, hashAlgo),
    };
}

std::pair<ContentAddressMethod, HashAlgorithm> ContentAddressMethod::parseWithAlgo(std::string_view caMethod)
{
    std::string asPrefix = std::string{caMethod} + ":";
    // The parsers take their argument by reference
    std::string_view asPrefixView = asPrefix;
    auto method = parseContentAddressMethodPrefix(asPrefixView);
    auto hashAlgo = parseContentAddressHashAlgo(asPrefixView, asPrefix);
    return {std::move(method), std::move(hashAlgo)};
}

std::optional<ContentAddress> ContentAddress::parseOpt(std::string_view rawCaOpt)
{
    return rawCaOpt == "" ? std::nullopt : std::optional{ContentAddress::parse(rawCaOpt)};
};

std::string renderContentAddress(std::optional<ContentAddress> ca)
{
    return ca ? ca->render() : "";
}

std::string ContentAddress::printMethodAlgo() const
{
    return method.renderPrefix() + printHashAlgo(hash.algo);
}

bool StoreReferences::empty() const
{
    return !self && others.empty();
}

size_t StoreReferences::size() const
{
    return (self ? 1 : 0) + others.size();
}

ContentAddressWithReferences ContentAddressWithReferences::withoutRefs(const ContentAddress & ca) noexcept
{
    if (ca.method == ContentAddressMethodWithTypeAsNeeded::Text)
        return TextInfo{
            .hash = ca.hash,
            .references = {},
        };
    return FixedOutputInfo{
        .method = ca.method.getFileIngestionMethod(),
        .hash = ca.hash,
        .references = {},
    };
}

ContentAddressWithReferences
ContentAddressWithReferences::fromParts(ContentAddressMethodWithTypeAsNeeded method, Hash hash, StoreReferences refs)
{
    if (method == ContentAddressMethodWithTypeAsNeeded::Text) {
        if (refs.self)
            throw Error("self-reference not allowed with text hashing");
        return TextInfo{
            .hash = std::move(hash),
            .references = std::move(refs.others),
        };
    }
    return FixedOutputInfo{
        .method = method.getFileIngestionMethod(),
        .hash = std::move(hash),
        .references = std::move(refs),
    };
}

ContentAddressMethodWithTypeAsNeeded ContentAddressWithReferences::getMethod() const
{
    return std::visit(
        overloaded{
            [](const TextInfo & th) -> ContentAddressMethodWithTypeAsNeeded {
                return ContentAddressMethodWithTypeAsNeeded::Text;
            },
            [](const FixedOutputInfo & fsh) {
                return ContentAddressMethodWithTypeAsNeeded::make(
                    fileIngestionMethodToContentAddressMethod(fsh.method.withoutFileType()), fsh.method.getFileType());
            },
        },
        raw);
}

Hash ContentAddressWithReferences::getHash() const
{
    return std::visit(
        overloaded{
            [](const TextInfo & th) { return th.hash; },
            [](const FixedOutputInfo & fsh) { return fsh.hash; },
        },
        raw);
}

} // namespace nix

namespace nlohmann {

nix::ContentAddressMethod adl_serializer<nix::ContentAddressMethod>::from_json(const json & json)
{
    return nix::ContentAddressMethod::parse(nix::getString(json));
}

void adl_serializer<nix::ContentAddressMethod>::to_json(json & json, const nix::ContentAddressMethod & m)
{
    json = m.render();
}

nix::ContentAddress adl_serializer<nix::ContentAddress>::from_json(const json & json)
{
    using namespace nix;
    auto obj = getObject(json);
    auto * fileType = optionalValueAt(obj, "fileType");
    return {
        .method = ContentAddressMethodWithTypeAsNeeded::make(
            adl_serializer<ContentAddressMethod>::from_json(valueAt(obj, "method")),
            fileType ? std::optional{merkle::parseMode(getString(*fileType))} : std::nullopt),
        .hash = valueAt(obj, "hash"),
    };
}

void adl_serializer<nix::ContentAddress>::to_json(json & json, const nix::ContentAddress & ca)
{
    json = {
        {"method", ca.method.withoutFileType()},
        {"hash", ca.hash},
    };
    if (auto fileType = ca.method.getFileType())
        json["fileType"] = nix::merkle::renderMode(*fileType);
}

} // namespace nlohmann
