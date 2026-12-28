#pragma once
///@file

#include <variant>

#include "nix/util/merkle-files.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/variant-wrapper.hh"

namespace nix {

struct SourcePath;
struct FileSystemObjectSink;

namespace file {

/**
 * An enumeration of the ways we can serialize file system
 * objects.
 *
 * See `file-system-object/content-address.md#serial` in the manual for
 * a user-facing description of this concept, but note that this type is also
 * used for storing or sending copies; not just for addressing.
 * Note also that there are other content addressing methods that don't
 * correspond to a serialisation method.
 */
enum struct SerialisationMethod : uint8_t {
    /**
     * Flat-file. The contents of a single file exactly.
     *
     * See `file-system-object/content-address.md#serial-flat` in the
     * manual.
     */
    Flat,

    /**
     * Nix Archive. Serializes the file-system object in
     * Nix Archive format.
     *
     * See `file-system-object/content-address.md#serial-nix-archive` in
     * the manual.
     */
    NixArchive,
};

/**
 * Parse a `SerialisationMethod` by name. Choice of:
 *
 *  - `flat`: `SerialisationMethod::Flat`
 *  - `nar`: `SerialisationMethod::NixArchive`
 *
 * Opposite of `renderSerialisationMethod`.
 */
SerialisationMethod parseSerialisationMethod(std::string_view input);

/**
 * Render a `SerialisationMethod` by name.
 *
 * Opposite of `parseSerialisationMethod`.
 */
std::string_view renderSerialisationMethod(SerialisationMethod method);

/**
 * Dump a serialization of the given file system object.
 */
void dumpPath(
    const SourcePath & path, Sink & sink, SerialisationMethod method, PathFilter & filter = defaultPathFilter);

/**
 * Restore a serialisation of the given file system object into @p sink.
 */
void restorePath(FileSystemObjectSink & sink, Source & source, SerialisationMethod method);

/**
 * Compute the hash of the given file system object according to the
 * given method.
 *
 * the hash is defined as (in pseudocode):
 *
 * ```
 * hashString(ha, dumpPath(...))
 * ```
 */
HashResult hashPath(
    const SourcePath & path, SerialisationMethod method, HashAlgorithm ha, PathFilter & filter = defaultPathFilter);

/**
 * An enumeration of the merkle formats we can ingest file system
 * objects with.
 *
 * Unlike with `SerialisationMethod`, there is no single serialisation of the
 * whole file system object which is hashed. Instead there are multiple rounds
 * of serialisation (of part of the DAG) and hashing, with previous hashes used
 * in subsequent serialisations.
 *
 * See `file-system-object/content-address.md#merkle` in the manual for a
 * user-facing description of this concept.
 */
enum struct MerkleMethod : uint8_t {
    /**
     * Git hashing.
     *
     * Part of `ExperimentalFeature::GitHashing`.
     *
     * See `file-system-object/content-address.md#git` in the manual.
     */
    Git,
};

/**
 * An enumeration of the ways we can ingest file system
 * objects, producing a hash or digest.
 *
 * This is the sum of `SerialisationMethod` and
 * `MerkleMethod`: it has exactly the cases of both.
 *
 * See `file-system-object/content-address.md` in the manual for a
 * user-facing description of this concept. It is divided the same way:
 *
 *  - `file-system-object/content-address.md#serial` for
 *    `SerialisationMethod`
 *
 *  - `file-system-object/content-address.md#merkle` for
 *    `MerkleMethod`
 */
enum struct IngestionMethod : uint8_t {
    /**
     * Hash `SerialisationMethod::Flat` serialisation.
     *
     * See `file-system-object/content-address.md#serial-flat` in the
     * manual.
     */
    Flat,

    /**
     * Hash `SerialisationMethod::NixArchive` serialisation.
     *
     * See `file-system-object/content-address.md#serial-nix-archive` in
     * the manual.
     */
    NixArchive,

    /**
     * Git hashing.
     *
     * Part of `ExperimentalFeature::GitHashing`.
     *
     * See `file-system-object/content-address.md#git` in the manual.
     */
    Git,
};

/**
 * Parse a `IngestionMethod` by name. Choice of:
 *
 *  - `flat`: `IngestionMethod::Flat`
 *  - `nar`: `IngestionMethod::NixArchive`
 *  - `git`: `IngestionMethod::Git`
 *
 * Opposite of `renderIngestionMethod`.
 */
IngestionMethod parseIngestionMethod(std::string_view input);

/**
 * Render a `IngestionMethod` by name.
 *
 * Opposite of `parseIngestionMethod`.
 */
std::string_view renderIngestionMethod(IngestionMethod method);

/**
 * A merkle format, along with the type of the root file.
 *
 * A merkle format records the type of each file in its parent
 * directory. The root has no parent, so its type must be kept alongside
 * the hash. Without it e.g. an executable and a non-executable file with
 * the same contents would be conflated.
 */
struct TypedMerkleMethod
{
    MerkleMethod method;
    merkle::Mode fileType;

    bool operator==(const TypedMerkleMethod &) const = default;
    auto operator<=>(const TypedMerkleMethod &) const = default;
};

/**
 * A `IngestionMethod`, along with whatever is needed besides the
 * hash to identify a file system object ingested that way.
 *
 * For methods that hash a serialisation, that is nothing. For merkle
 * methods, it is the type of the root file.
 */
struct IngestionMethodWithTypeAsNeeded
{
    using Raw = std::variant<SerialisationMethod, TypedMerkleMethod>;

    Raw raw;

    bool operator==(const IngestionMethodWithTypeAsNeeded &) const = default;
    auto operator<=>(const IngestionMethodWithTypeAsNeeded &) const = default;

    MAKE_WRAPPER_CONSTRUCTOR(IngestionMethodWithTypeAsNeeded);

    /**
     * Forget the file type (if any).
     */
    IngestionMethod withoutFileType() const;

    /**
     * The type of the root file, just for merkle methods.
     */
    std::optional<merkle::Mode> getFileType() const;
};

/**
 * Return value of `hashPath` for an `IngestionMethod`.
 */
struct IngestionResult
{
    /**
     * The type of the root file. This is always returned, even though
     * only merkle methods need it to be kept alongside the hash.
     */
    merkle::Mode fileType;

    Hash hash;

    /**
     * The size of the serialisation. Not returned for merkle methods, as
     * this is not both simple and useful to define for them.
     */
    std::optional<uint64_t> numBytesDigested;
};

/**
 * Hash the given file system object according to the given method.
 *
 * Unlike the other `hashPath`, this works on an arbitrary
 * `IngestionMethod` instead of `SerialisationMethod`.
 */
IngestionResult
hashPath(const SourcePath & path, IngestionMethod method, HashAlgorithm ha, PathFilter & filter = defaultPathFilter);

} // namespace file

} // namespace nix
