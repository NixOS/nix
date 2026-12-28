#include "nix/util/file-content-address.hh"
#include "nix/util/archive.hh"
#include "nix/util/git.hh"
#include "nix/util/source-path.hh"
#include "nix/util/fs-sink.hh"
#include "nix/util/system-error.hh"

namespace nix::file {

static std::optional<SerialisationMethod> parseSerialisationMethodOpt(std::string_view input)
{
    if (input == "flat") {
        return SerialisationMethod::Flat;
    } else if (input == "nar") {
        return SerialisationMethod::NixArchive;
    } else {
        return std::nullopt;
    }
}

SerialisationMethod parseSerialisationMethod(std::string_view input)
{
    auto ret = parseSerialisationMethodOpt(input);
    if (ret)
        return *ret;
    else
        throw UsageError("Unknown file serialiation method '%s', expect `flat` or `nar`", input);
}

IngestionMethod parseIngestionMethod(std::string_view input)
{
    if (input == "git") {
        return IngestionMethod::Git;
    } else {
        auto ret = parseSerialisationMethodOpt(input);
        if (ret)
            return static_cast<IngestionMethod>(*ret);
        else
            throw UsageError("Unknown file ingestion method '%s', expect `flat`, `nar`, or `git`", input);
    }
}

std::string_view renderSerialisationMethod(SerialisationMethod method)
{
    switch (method) {
    case SerialisationMethod::Flat:
        return "flat";
    case SerialisationMethod::NixArchive:
        return "nar";
    default:
        assert(false);
    }
}

std::string_view renderIngestionMethod(IngestionMethod method)
{
    switch (method) {
    case IngestionMethod::Flat:
    case IngestionMethod::NixArchive:
        return renderSerialisationMethod(static_cast<SerialisationMethod>(method));
    case IngestionMethod::Git:
        return "git";
    default:
        unreachable();
    }
}

void dumpPath(const SourcePath & path, Sink & sink, SerialisationMethod method, PathFilter & filter)
{
    switch (method) {
    case SerialisationMethod::Flat:
        path.readFile(sink);
        break;
    case SerialisationMethod::NixArchive:
        path.dumpPath(sink, filter);
        break;
    }
}

void restorePath(FileSystemObjectSink & sink, Source & source, SerialisationMethod method)
{
    switch (method) {
    case SerialisationMethod::Flat:
        sink.createRegularFile(
            /*isExecutable=*/false, [&](FileSystemObjectSink::OnRegularFile & crf) { source.drainInto(crf); });
        break;
    case SerialisationMethod::NixArchive:
        parseDump(sink, source);
        break;
    }
}

HashResult hashPath(const SourcePath & path, SerialisationMethod method, HashAlgorithm ha, PathFilter & filter)
{
    HashSink sink{ha};
    dumpPath(path, sink, method, filter);
    return sink.finish();
}

IngestionMethod IngestionMethodWithTypeAsNeeded::withoutFileType() const
{
    return std::visit(
        overloaded{
            [](SerialisationMethod method) { return static_cast<IngestionMethod>(method); },
            [](const TypedMerkleMethod & typed) {
                switch (typed.method) {
                case MerkleMethod::Git:
                    return IngestionMethod::Git;
                }
                unreachable();
            },
        },
        raw);
}

std::optional<merkle::Mode> IngestionMethodWithTypeAsNeeded::getFileType() const
{
    if (auto * typed = std::get_if<TypedMerkleMethod>(&raw))
        return typed->fileType;
    return std::nullopt;
}

static merkle::Mode getFileType(const SourcePath & path)
{
    auto st = path.lstat();

    switch (st.type) {
    case SourceAccessor::tRegular:
        return st.isExecutable ? merkle::Mode::Executable : merkle::Mode::Regular;
    case SourceAccessor::tDirectory:
        return merkle::Mode::Directory;
    case SourceAccessor::tSymlink:
        return merkle::Mode::Symlink;
    case SourceAccessor::tChar:
    case SourceAccessor::tBlock:
    case SourceAccessor::tSocket:
    case SourceAccessor::tFifo:
    case SourceAccessor::tUnknown:
    default:
        throw Error("file '%1%' has an unsupported type of %2%", path, st.typeString());
    }
}

IngestionResult hashPath(const SourcePath & path, IngestionMethod method, HashAlgorithm ht, PathFilter & filter)
{
    switch (method) {
    case IngestionMethod::Flat:
    case IngestionMethod::NixArchive: {
        auto res = hashPath(path, static_cast<SerialisationMethod>(method), ht, filter);
        return {
            .fileType = getFileType(path),
            .hash = res.hash,
            .numBytesDigested = res.numBytesDigested,
        };
    }
    case IngestionMethod::Git: {
        auto root = git::dumpHash(ht, path, filter);
        return {
            .fileType = root.mode,
            .hash = root.hash,
            .numBytesDigested = std::nullopt,
        };
    }
    }
    assert(false);
}

} // namespace nix::file
