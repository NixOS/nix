#include <algorithm>
#include <cerrno>
#include <limits>
#include <fcntl.h>
#include <map>

#include <strings.h> // for strcasecmp

#include "nix/util/archive.hh"
#include "nix/util/config-global.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/source-path.hh"
#include "nix/util/file-system.hh"
#include "nix/util/fs-sink.hh"
#include "nix/util/signals.hh"

namespace nix {

struct ArchiveSettings : Config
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

static ArchiveSettings archiveSettings;

static GlobalConfig::Register rArchiveSettings(&archiveSettings);

PathFilter defaultPathFilter = [](const std::string &) { return true; };

void SourceAccessor::dumpPath(const CanonPath & path, Sink & sink, PathFilter & filter)
{
    dumpPath(path, sink, filter, archiveSettings.useCaseHack);
}

void SourceAccessor::dumpPath(const CanonPath & path, Sink & sink, PathFilter & filter, bool useCaseHack)
{
    auto dumpContents = [&sink](SourceAccessor & accessor, const CanonPath & path) {
        sink << "contents";
        std::optional<uint64_t> size;
        accessor.readFile(path, sink, [&](uint64_t _size) {
            size = _size;
            sink << _size;
        });
        assert(size);
        writePadding(*size, sink);
    };

    sink << narVersionMagic1;

    [&sink, &filter, &dumpContents, useCaseHack](
        this const auto & dump,
        SourceAccessor & accessor,
        const CanonPath & path,
        const CanonPath & filterPath,
        size_t depth) -> void {
        checkInterrupt();

        if (depth >= narMaxDepth)
            throw Error("path '%s' exceeds maximum NAR directory depth of %d", accessor.showPath(path), narMaxDepth);

        auto st = accessor.lstat(path);

        sink << "(";

        if (st.type == tRegular) {
            sink << "type" << "regular";
            if (st.isExecutable)
                sink << "executable" << "";
            dumpContents(accessor, path);
        }

        else if (st.type == tDirectory) {
            sink << "type" << "directory";

            /* If we're on a case-insensitive system like macOS, undo
               the case hack applied by restorePath(). */
            /* Original names, by name with any case hack undone. */
            std::map<Filename, Filename> unhacked;
            for (auto & i : accessor.readDirectory(path))
                if (useCaseHack) {
                    Filename name = i.first;
                    if (auto pos = i.first.str().find(caseHackSuffix); pos != std::string::npos) {
                        debug("removing case hack suffix from '%s'", path / i.first);
                        /* Only removing the suffix can make the name invalid:
                           empty, `.` or `..`. */
                        name = Filename::fromStringThrowing(i.first.str().substr(0, pos));
                    }
                    if (!unhacked.emplace(name, i.first).second)
                        throw Error(
                            "file name collision between '%s' and '%s'", (path / unhacked.at(name)), (path / i.first));
                } else
                    unhacked.emplace(i.first, i.first);

            accessor.readDirectory(path, [&](SourceAccessor & subdirAccessor, const CanonPath & subdirRelPath) {
                for (auto & i : unhacked)
                    if (filter((filterPath / i.first).abs())) {
                        sink << "entry" << "(" << "name" << i.first.str() << "node";
                        dump(subdirAccessor, subdirRelPath / i.second, filterPath / i.second, depth + 1);
                        sink << ")";
                    }
            });
        }

        else if (st.type == tSymlink)
            sink << "type" << "symlink" << "target" << accessor.readLink(path);

        else
            throw Error("file '%s' has an unsupported type", path);

        sink << ")";
    }(*this, path, path, 0);
}

void ArchiveSettings::anchor() {}

time_t dumpPathAndGetMtime(const std::filesystem::path & path, Sink & sink, PathFilter & filter)
{
    SourcePath path2 = makeFSSourceAccessor(path, {.trackLastModified = true, .requireAbsolute = false});
    path2.dumpPath(sink, filter);
    return path2.accessor->getLastModified().value();
}

void dumpPath(const std::filesystem::path & path, Sink & sink, PathFilter & filter)
{
    SourcePath path2 = makeFSSourceAccessor(path, {.requireAbsolute = false});
    path2.dumpPath(sink, filter);
}

void dumpString(std::string_view s, Sink & sink)
{
    sink << narVersionMagic1 << "(" << "type" << "regular" << "contents" << s << ")";
}

template<typename... Args>
static SerialisationError badArchive(FormatString<sizeof...(Args)> fs, const Args &... args)
{
    return SerialisationError("bad archive: %s", Uncolored(HintFmt(fs, args...).str()));
}

static void parseContents(FileSystemObjectSink::OnRegularFile & sink, Source & source)
{
    uint64_t size = readLongLong(source);

    sink.preallocateContents(size);

    if (sink.skipContents) {
        uint64_t left = size;
        /* Source::skip takes a size_t, which might be narrower on 32 bit systems, so
           be careful around truncations. */
        while (left) {
            size_t toSkip = std::min<uint64_t>(left, std::numeric_limits<size_t>::max());
            source.skip(toSkip);
            left -= toSkip;
        }
    } else {
        source.drainInto(sink, size);
    }

    readPadding(size, source);
}

struct CaseInsensitiveCompare
{
    bool operator()(const std::string & a, const std::string & b) const
    {
        return strcasecmp(a.c_str(), b.c_str()) < 0;
    }
};

static void parse(FileSystemObjectSink & sink, Source & source, size_t depth, bool useCaseHack)
{
    if (depth >= narMaxDepth)
        throw badArchive("NAR directory nesting exceeds maximum depth of %d", narMaxDepth);

    /* NAR keywords are all <= 10 bytes; a little slack keeps error
       messages useful for short garbage without allowing large
       allocations. */
    constexpr size_t narMaxTag = 32;
    /* Format-defined bounds, intentionally independent of host
       NAME_MAX/PATH_MAX. */
    constexpr size_t narMaxName = 255;
    constexpr size_t narMaxTarget = 4095;

    auto getString = [&](size_t max) {
        checkInterrupt();
        return readString(source, max);
    };

    auto expectTag = [&](std::string_view expected) {
        auto tag = getString(narMaxTag);
        if (tag != expected)
            throw badArchive("expected tag '%s', got '%s'", expected, tag);
    };

    expectTag("(");

    expectTag("type");

    auto type = getString(narMaxTag);

    if (type == "regular") {
        auto tag = getString(narMaxTag);

        bool isExecutable = false;
        if (tag == "executable") {
            auto s2 = getString(0);
            if (s2 != "")
                throw badArchive("executable marker has non-empty value");
            isExecutable = true;
            tag = getString(narMaxTag);
        }

        if (tag != "contents")
            throw badArchive("expected tag 'contents', got '%s'", tag);

        sink.createRegularFile(isExecutable, [&](auto & crf) { parseContents(crf, source); });

        expectTag(")");
    }

    else if (type == "directory") {
        sink.createDirectory([&](FileSystemObjectSink::OnDirectory & dirSink) {
            std::map<std::string, int, CaseInsensitiveCompare> names;

            std::string prevName;

            while (1) {
                auto tag = getString(narMaxTag);

                if (tag == ")")
                    break;

                if (tag != "entry")
                    throw badArchive("expected tag 'entry' or ')', got '%s'", tag);

                expectTag("(");

                expectTag("name");

                auto name = getString(narMaxName);
                try {
                    FilenameView::fromStringThrowing(name);
                } catch (BadFilename & e) {
                    throw badArchive("NAR contains invalid file name '%s': %s", name, BadFilename::describe(e.problem));
                }
                if (name <= prevName)
                    throw badArchive("NAR directory is not sorted");
                prevName = name;
                if (useCaseHack) {
                    auto i = names.find(name);
                    if (i != names.end()) {
                        debug("case collision between '%1%' and '%2%'", i->first, name);
                        name += caseHackSuffix;
                        name += std::to_string(++i->second);
                        auto j = names.find(name);
                        if (j != names.end())
                            throw badArchive(
                                "NAR contains file name '%s' that collides with case-hacked file name '%s'",
                                prevName,
                                j->first);
                    } else
                        names[name] = 0;
                }

                expectTag("node");

                /* Checked above, and the case hack only appends to it. */
                dirSink.createChild(FilenameView::fromStringAsserting(name), [&](FileSystemObjectSink & childSink) {
                    parse(childSink, source, depth + 1, useCaseHack);
                });

                expectTag(")");
            }
        });
    }

    else if (type == "symlink") {
        expectTag("target");

        auto target = getString(narMaxTarget);
        if (target.empty() || target.find((char) 0) != std::string::npos)
            throw badArchive("NAR contains invalid symlink target");
        sink.createSymlink(target);

        expectTag(")");
    }

    else
        throw badArchive("unknown file type '%s'", type);
}

void parseDump(FileSystemObjectSink & sink, Source & source)
{
    parseDump(sink, source, archiveSettings.useCaseHack);
}

void parseDump(FileSystemObjectSink & sink, Source & source, bool useCaseHack)
{
    std::string version;
    try {
        version = readString(source, narVersionMagic1.size());
    } catch (SerialisationError & e) {
        /* This generally means the integer at the start couldn't be
           decoded.  Ignore and throw the exception below. */
    }
    if (version != narVersionMagic1)
        throw badArchive("input doesn't look like a Nix archive");
    parse(sink, source, 0, useCaseHack);
}

void copyNAR(Source & source, Sink & sink)
{
    // FIXME: if 'source' is the output of dumpPath() followed by EOF,
    // we should just forward all data directly without parsing.

    NullFileSystemObjectSink parseSink; /* just parse the NAR */

    TeeSource wrapper{source, sink};

    parseDump(parseSink, wrapper);
}

} // namespace nix
