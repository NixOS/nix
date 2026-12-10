#pragma once
///@file

#include "nix/util/serialise.hh"

#include <variant>

#include "nix/store/build-result.hh"

namespace nix {

struct StoreDirConfig;
struct Source;

// items being serialized
class StorePath;
struct ContentAddress;

namespace build_trace {
struct Key;
struct Entry;
} // namespace build_trace

using DrvOutput = build_trace::Key;
using Realisation = build_trace::Entry;

struct Signature;

/**
 * Shared serializers between the worker protocol, serve protocol, and a
 * few others.
 *
 * This `struct` is basically just a `namespace`; We use a type rather
 * than a namespace just so we can use it as a template argument.
 */
struct CommonProto
{
    /**
     * A unidirectional read connection, to be used by the read half of the
     * canonical serializers below.
     */
    struct ReadConn
    {
        Source & from;
    };

    /**
     * A unidirectional write connection, to be used by the write half of the
     * canonical serializers below.
     */
    struct WriteConn
    {
        Sink & to;
    };

    template<typename T>
    struct Serialise;

    /**
     * Wrapper function around `CommonProto::Serialise<T>::write` that allows us to
     * infer the type instead of having to write it down explicitly.
     */
    template<typename T>
    static void write(const StoreDirConfig & store, WriteConn conn, const T & t)
    {
        CommonProto::Serialise<T>::write(store, conn, t);
    }
};

#define DECLARE_COMMON_SERIALISER(T)                                                                 \
    struct CommonProto::Serialise<T>                                                                 \
    {                                                                                                \
        static T read(const StoreDirConfig & store, CommonProto::ReadConn conn);                     \
        static void write(const StoreDirConfig & store, CommonProto::WriteConn conn, const T & str); \
    }

template<>
DECLARE_COMMON_SERIALISER(std::string);
template<>
DECLARE_COMMON_SERIALISER(StorePath);
template<>
DECLARE_COMMON_SERIALISER(ContentAddress);
template<>
DECLARE_COMMON_SERIALISER(DrvOutput);
template<>
DECLARE_COMMON_SERIALISER(Realisation);
template<>
DECLARE_COMMON_SERIALISER(Signature);

#define COMMA_ ,
template<typename T>
DECLARE_COMMON_SERIALISER(std::vector<T>);
template<typename T, typename Compare>
DECLARE_COMMON_SERIALISER(std::set<T COMMA_ Compare>);
template<typename... Ts>
DECLARE_COMMON_SERIALISER(std::tuple<Ts...>);

template<typename K, typename V, typename Compare>
DECLARE_COMMON_SERIALISER(std::map<K COMMA_ V COMMA_ Compare>);
#undef COMMA_

/**
 * These use the empty string for the null case, relying on the fact
 * that the underlying types never serialize to the empty string.
 *
 * We do this instead of a generic std::optional<T> instance because
 * ordinal tags (0 or 1, here) are a bit of a compatibility hazard. For
 * the same reason, we don't have a std::variant<T..> instances (ordinal
 * tags 0...n).
 *
 * We could the generic instances and then these as specializations for
 * compatibility, but that's proven a bit finnicky, and also makes the
 * worker protocol harder to implement in other languages where such
 * specializations may not be allowed.
 */
template<>
DECLARE_COMMON_SERIALISER(std::optional<StorePath>);
template<>
DECLARE_COMMON_SERIALISER(std::optional<ContentAddress>);

/**
 * What the protocols report a `BuildResult` by: one number, for either
 * how it succeeded, or what kind of failure it was. The values are
 * those on the wire.
 */
enum struct BuildResultStatus : uint8_t {
    Built = 0,
    Substituted = 1,
    AlreadyValid = 2,
    PermanentFailure = 3,
    InputRejected = 4,
    OutputRejected = 5,
    TransientFailure = 6,
    /// No longer used
    CachedFailure = 7,
    TimedOut = 8,
    MiscFailure = 9,
    DependencyFailed = 10,
    LogLimitExceeded = 11,
    NotDeterministic = 12,
    ResolvesToAlreadyValid = 13,
    NoSubstituters = 14,
};

/**
 * The status of @p success. For outputs of a derivation obtained in
 * different ways, the smallest common denominator: built, over
 * substituted, over already valid.
 */
BuildResultStatus buildResultStatus(const BuildSuccess & success);

/**
 * The status of @p failure, by its kind.
 */
BuildResultStatus buildResultStatus(const BuildError & failure);

/**
 * Whether @p status is that of a success.
 */
bool isSuccess(BuildResultStatus status);

/**
 * The failure @p status, with @p msg, and @p timings if a build was
 * performed.
 */
ExceptionPtr<BuildError> buildErrorOfStatus(BuildResultStatus status, HintFmt msg, std::optional<BuildTimings> timings);

/**
 * The success @p status of a request for a store path (@p derivation
 * false), or for the outputs of a derivation, @p outputs, all of which
 * the status applies to. @p timings are those of a build, if the status
 * is that one was performed.
 */
BuildSuccess buildSuccessOfStatus(
    BuildResultStatus status, bool derivation, SingleDrvOutputs outputs, std::optional<BuildTimings> timings);

template<>
DECLARE_COMMON_SERIALISER(BuildResultStatus);
template<>
DECLARE_COMMON_SERIALISER(Verbosity);

#undef COMMA_

} // namespace nix
