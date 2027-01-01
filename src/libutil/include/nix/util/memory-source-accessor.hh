#pragma once
///@file

#include "nix/util/source-path.hh"
#include "nix/util/filename.hh"
#include "nix/util/fs-sink.hh"
#include "nix/util/variant-wrapper.hh"
#include "nix/util/json-impls.hh"

namespace nix {

/**
 * File System Object definitions
 *
 * @see https://nix.dev/manual/nix/latest/store/file-system-object.html
 */
namespace file {

template<typename RegularContents>
struct Regular
{
    bool executable = false;
    RegularContents contents;

    auto operator<=>(const Regular &) const = default;
};

/**
 * Child parameter because sometimes we want "shallow" directories without
 * full file children.
 */
template<typename Child>
struct DirectoryT
{
    std::map<Filename, Child, std::less<>> entries;

    inline bool operator==(const DirectoryT &) const noexcept;
    inline std::strong_ordering operator<=>(const DirectoryT &) const noexcept;
};

struct Symlink
{
    std::string target;

    auto operator<=>(const Symlink &) const = default;
};

/**
 * For when we know there is child, but don't know anything about it.
 *
 * This is not part of the core File System Object data model --- this
 * represents not knowing, not an additional type of file.
 */
struct Opaque
{
    auto operator<=>(const Opaque &) const = default;
};

/**
 * `File<std::string>` nicely defining what a "file system object"
 * is in Nix.
 *
 * With a different type argument, it is also can be a "skeletal"
 * version is that abstract syntax for a "NAR listing".
 */
template<typename RegularContents, bool recur>
struct VariantT
{
    bool operator==(const VariantT &) const noexcept;
    std::strong_ordering operator<=>(const VariantT &) const noexcept;

    using Regular = nix::file::Regular<RegularContents>;

    /**
     * In the default case, we do want full file children for our directory.
     */
    using Directory = nix::file::DirectoryT<std::conditional_t<recur, VariantT, Opaque>>;

    using Symlink = nix::file::Symlink;

    using Raw = std::variant<Regular, Directory, Symlink>;
    Raw raw;

    MAKE_WRAPPER_CONSTRUCTOR(VariantT);

    SourceAccessor::Stat lstat() const;
};

template<typename Child>
inline bool DirectoryT<Child>::operator==(const DirectoryT &) const noexcept = default;

template<typename Child>
inline std::strong_ordering DirectoryT<Child>::operator<=>(const DirectoryT &) const noexcept = default;

template<typename RegularContents, bool recur>
inline bool
VariantT<RegularContents, recur>::operator==(const VariantT<RegularContents, recur> &) const noexcept = default;

template<typename RegularContents, bool recur>
inline std::strong_ordering
VariantT<RegularContents, recur>::operator<=>(const VariantT<RegularContents, recur> &) const noexcept = default;

} // namespace file

/**
 * An source accessor for an in-memory file system.
 */
struct MemorySourceAccessor : virtual SourceAccessor
{
private:
    void anchor() override;

public:
    using File = file::VariantT<std::string, true>;

    std::optional<File> root;

    bool operator==(const MemorySourceAccessor &) const noexcept = default;

    bool operator<(const MemorySourceAccessor & other) const noexcept
    {
        return root < other.root;
    }

    void readFile(const CanonPath & path, Sink & sink, fun<void(uint64_t)> sizeCallback) override;
    using SourceAccessor::readFile;

    bool pathExists(const CanonPath & path) override;
    std::optional<Stat> maybeLstat(const CanonPath & path) override;
    DirEntries readDirectory(const CanonPath & path) override;
    std::string readLink(const CanonPath & path) override;

    /**
     * @param create If present, create this file and any parent directories
     * that are needed.
     *
     * Return null if
     *
     * - `create = false`: File does not exist.
     *
     * - `create = true`: some parent file was not a dir, so couldn't
     *   look/create inside.
     */
    File * open(const CanonPath & path, std::optional<File> create);

    /**
     * @brief Insert a new regular file into with the specified @p contents.
     * @todo Have a way to insert "borrowed" std::string_view without copying.
     */
    void addFile(const CanonPath & path, std::string && contents, bool executable = false);

    /**
     * @brief Insert a new, empty directory.
     */
    void addDirectory(const CanonPath & path);

    /**
     * @brief Insert a new symlink to @p target.
     */
    void addSymlink(const CanonPath & path, std::string && target);

private:

    /**
     * Get the file system object at @p path, creating it as @p file if
     * it doesn't exist yet, for the `add*` functions.
     */
    File & add(const CanonPath & path, File file, std::string_view what);
};

/**
 * Write to a `MemorySourceAccessor::File`
 */
struct MemorySink : FileSystemObjectSink
{
private:
    void anchor() override;

    using CreateRoot = fun<MemorySourceAccessor::File &(MemorySourceAccessor::File)>;

    /**
     * The accessor being written to, for showing paths in errors.
     */
    MemorySourceAccessor & accessor;

    /**
     * Where in `accessor` this sink creates its file system object.
     */
    CanonPath path;

    /**
     * Puts the file system object at `path`, returning it.
     */
    CreateRoot createRoot;

    MemorySink(MemorySourceAccessor & accessor, CanonPath path, CreateRoot createRoot)
        : accessor(accessor)
        , path(std::move(path))
        , createRoot(std::move(createRoot))
    {
    }

public:
    /**
     * Write the file system object to the root of @p dst, which must
     * outlive this sink.
     */
    explicit MemorySink(MemorySourceAccessor & dst)
        : MemorySink(dst, CanonPath::root, [&dst](MemorySourceAccessor::File file) -> MemorySourceAccessor::File & {
            /* Like `createChild`, only ever create new entries. */
            if (dst.root)
                throw Error("file '%s' already exists", dst.showPath(CanonPath::root));
            return dst.root.emplace(std::move(file));
        })
    {
    }

    void createDirectory(DirectoryCreatedCallback callback) override;

    void createRegularFile(bool isExecutable, RegularFileCreatedCallback callback) override;

    void createSymlink(const std::string & target) override;
};

template<>
struct json_avoids_null<MemorySourceAccessor::File::Regular> : std::true_type
{};

template<>
struct json_avoids_null<MemorySourceAccessor::File::Directory> : std::true_type
{};

template<>
struct json_avoids_null<MemorySourceAccessor::File::Symlink> : std::true_type
{};

template<>
struct json_avoids_null<MemorySourceAccessor::File> : std::true_type
{};

template<>
struct json_avoids_null<MemorySourceAccessor> : std::true_type
{};

} // namespace nix

namespace nlohmann {

#define ARG nix::file::Regular<RegularContents>
template<typename RegularContents>
JSON_IMPL_INNER(ARG);
#undef ARG

#define ARG nix::file::DirectoryT<Child>
template<typename Child>
JSON_IMPL_INNER(ARG);
#undef ARG

template<>
JSON_IMPL_INNER(nix::file::Symlink);

template<>
JSON_IMPL_INNER(nix::file::Opaque);

#define ARG nix::file::VariantT<RegularContents, recur>
template<typename RegularContents, bool recur>
JSON_IMPL_INNER(ARG);
#undef ARG

} // namespace nlohmann

JSON_IMPL(nix::MemorySourceAccessor)
