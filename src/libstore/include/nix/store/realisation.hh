#pragma once
///@file

#include <variant>

#include "nix/util/hash.hh"
#include "nix/util/std-hash.hh"
#include "nix/store/path.hh"
#include "nix/store/derived-path.hh"
#include <nlohmann/json_fwd.hpp>
#include "nix/util/comparator.hh"
#include "nix/util/signature/signer.hh"

namespace nix {

class Store;
struct OutputsSpec;

/**
 * Build traces, and in particular their
 * [entries](https://nix.dev/manual/nix/latest/store/build-trace.html#entry).
 */
namespace build_trace {

/**
 * The key of a build trace entry.
 *
 * This is similar to a `DerivedPath::Built`, except it is only a single
 * step: `drvPath` is a `StorePath` rather than a `DerivedPath`.
 *
 * In a [base build trace](https://nix.dev/manual/nix/latest/store/build-trace.html)
 * (a "shallow" one, in the terms of
 * [Build Systems à la Carte](https://doi.org/10.1145/3236774)),
 * `drvPath` *must* refer to a
 * [resolved](https://nix.dev/manual/nix/latest/store/resolution.html)
 * derivation. For a
 * [*derived* build trace entry](https://nix.dev/manual/nix/latest/store/build-trace.html#derived),
 * however, this is relaxed, and it may be any derivation.
 *
 * (Build Systems à la Carte just has "shallow" and "deep"; "derived"
 * means a deep build trace entry derived from base ones in a way that can
 * be verified post hoc, as opposed to one that cannot, and so is missing
 * provenance information and more subject to all-or-nothing trust.)
 *
 * A `DerivedPath::Built` can be seen as a further relaxation: a key that
 * needs multiple rounds of derivation and build trace lookups to fully
 * resolve to an output.
 *
 * @todo A store path does not securely identify a derivation, since
 * its digest is truncated. Signatures should cover the (resolved)
 * derivation itself, not just its store path, or keys should stop
 * referring to derivations by store path altogether.
 */
struct Key
{
    /**
     * The store path to the derivation
     */
    StorePath drvPath;

    /**
     * The name of the output.
     */
    OutputName outputName;

    /**
     * Skips the store dir on the `drvPath`
     */
    std::string to_string() const;

    /**
     * Skips the store dir on the `drvPath`
     */
    static Key from_string(std::string_view);

    /**
     * Includes the store dir on `drvPath`
     */
    std::string render(const StoreDirConfig & store) const;

    /**
     * Includes the store dir on `drvPath`
     */
    static Key parse(const StoreDirConfig & store, std::string_view);

    bool operator==(const Key &) const = default;
    auto operator<=>(const Key &) const = default;
};

/**
 * The value of a build trace entry: the store path the output was
 * built to, and signatures of the entry.
 *
 * Note that the signature cannot be verified without the key. This type
 * doesn't really stand on its own, but it is useful in e.g. maps where we
 * don't want to repeat the key.
 *
 * @todo in the future this needs to be more rigorous. We should replace
 * the store path with something that forces the store object to be
 * content-addressed, and probably the whole closure too. We may also need
 * to likewise lock down the derivation of the closure.
 */
struct Value
{
    StorePath outPath;

    std::set<Signature> signatures;

    std::string fingerprint(const Key & key) const;

    /**
     * Returns a signature but does not modify the stored signatures
     */
    Signature sign(const Key & key, const Signer &) const;

    /**
     * Inserts the new signature into the set of stored ones
     */
    void sign(const Key & key, const Signer &);

    bool checkSignature(const Key & key, const PublicKeys & publicKeys, const Signature & sig) const;

    size_t checkSignatures(const Key & key, const PublicKeys & publicKeys) const;

    /**
     * Just check the `outPath`. Signatures don't matter for this.
     * Callers must ensure that the corresponding key is the same for
     * most use-cases.
     */
    bool isCompatibleWith(const Value & other) const
    {
        return outPath == other.outPath;
    }

    const StorePath & getPath() const
    {
        return outPath;
    }

    // TODO sketchy that it avoids signatures
    GENERATE_CMP(Value, me->outPath);
};

/**
 * An [entry](https://nix.dev/manual/nix/latest/store/build-trace.html#entry)
 * in the build trace: a key-value pair, mapping an output of a
 * derivation to the store object it was built to.
 *
 * @todo The outputs of a derivation are built together, but their
 * entries are signed separately, one per output.
 *
 * @todo The signature scheme is rudimentary, not yet fit for attribution,
 * reproducibility verification, or remote attestation.
 *
 * @todo This will probably converge with `BuildResult`.
 */
struct Entry
{
    using Key = build_trace::Key;
    using Value = build_trace::Value;

    Key id;
    Value value;

    bool operator==(const Entry &) const = default;
    auto operator<=>(const Entry &) const = default;
};

} // namespace build_trace

/// Back-compat @todo get rid of
using Realisation = build_trace::Entry;
/// Back-compat @todo get rid of
using DrvOutput = build_trace::Key;
/// Back-compat @todo get rid of
using UnkeyedRealisation = build_trace::Value;

/**
 * Collection type for a single derivation's outputs' `Realisation`s.
 *
 * Since these are the outputs of a single derivation, we know the
 * output names are unique so we can use them as the map key.
 */
typedef std::map<OutputName, UnkeyedRealisation> SingleDrvOutputs;

struct OpaquePath
{
    StorePath path;

    const StorePath & getPath() const &
    {
        return path;
    }

    bool operator==(const OpaquePath &) const = default;
    auto operator<=>(const OpaquePath &) const = default;
};

/**
 * A store path with all the history of how it went into the store
 */
struct RealisedPath
{
    /**
     * A path is either the result of the realisation of a derivation or
     * an opaque blob that has been directly added to the store
     */
    using Raw = std::variant<Realisation, OpaquePath>;
    Raw raw;

    using Set = std::set<RealisedPath>;

    RealisedPath(StorePath path)
        : raw(OpaquePath{path})
    {
    }

    RealisedPath(Realisation r)
        : raw(r)
    {
    }

    /**
     * Get the raw store path associated to this
     */
    const StorePath & path() const &;

    bool operator==(const RealisedPath &) const = default;
    auto operator<=>(const RealisedPath &) const = default;
};

namespace build_trace {

class Missing final : public CloneableError<Missing, Error>
{
    void anchor() override;

public:
    Missing(const StoreDirConfig & store, Key & outputId)
        : Missing(store, outputId.drvPath, outputId.outputName)
    {
    }

    Missing(const StoreDirConfig & store, const StorePath & drvPath, const OutputName & outputName);
    Missing(
        const StoreDirConfig & store,
        const SingleDerivedPath & drvPath,
        const StorePath & drvPathResolved,
        const OutputName & outputName);
};

} // namespace build_trace

/// Back-compat @todo get rid of
using MissingRealisation = build_trace::Missing;

} // namespace nix

template<>
struct std::hash<nix::DrvOutput>
{
    std::size_t operator()(const nix::DrvOutput & id) const noexcept
    {
        std::size_t h = 0;
        nix::hash_combine(h, id.drvPath, id.outputName);
        return h;
    }
};

namespace nix::build_trace {

inline std::size_t hash_value(const Key & id)
{
    return std::hash<Key>{}(id);
}

} // namespace nix::build_trace

JSON_IMPL(nix::DrvOutput)
JSON_IMPL(nix::UnkeyedRealisation)
JSON_IMPL(nix::Realisation)
