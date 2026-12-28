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

std::pair<Hash, std::optional<uint64_t>>
hashPath(const SourcePath & path, IngestionMethod method, HashAlgorithm ht, PathFilter & filter)
{
    switch (method) {
    case IngestionMethod::Flat:
    case IngestionMethod::NixArchive: {
        auto res = hashPath(path, (SerialisationMethod) method, ht, filter);
        return {res.hash, res.numBytesDigested};
    }
    case IngestionMethod::Git:
        return {git::dumpHash(ht, path, filter).hash, std::nullopt};
    }
    assert(false);
}

} // namespace nix::file
