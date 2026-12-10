#pragma once
///@file

#include <string>
#include <chrono>
#include <optional>
#include <variant>

#include "nix/store/derived-path.hh"
#include "nix/store/realisation.hh"
#include "nix/util/error.hh"
#include "nix/util/exception-ptr.hh"
#include "nix/util/fmt.hh"
#include "nix/util/json-impls.hh"
#include "nix/util/result.hh"

namespace nix {
/**
 * The statistics of a build (e.g. its start time and CPU time).
 */
struct BuildTimings
{
    /**
     * How many times this build was performed.
     */
    unsigned int timesBuilt = 0;

    /**
     * The start/stop times of the build (or one of the rounds, if it
     * was repeated).
     */
    time_t startTime = 0, stopTime = 0;

    /**
     * User and system CPU time the build took.
     */
    std::optional<std::chrono::microseconds> cpuUser, cpuSystem;

    bool operator==(const BuildTimings &) const noexcept = default;
    auto operator<=>(const BuildTimings &) const noexcept = default;
};

/**
 * Denotes a permanent build failure.
 *
 * What kind of failure it was is the subclass thrown, in
 * `build_error`; a plain `BuildError` is a failure of no more specific
 * kind.
 */
class BuildError : public CloneableError<BuildError, Error>
{
    void anchor() override;

public:
    using CloneableError::CloneableError;

    /**
     * Default constructor for deserialization.
     */
    BuildError()
        : CloneableError("")
    {
    }

    /**
     * Throw a copy of this error, as having happened in a build with
     * @p timings: a `build_error::FailedBuild` of this error's own type.
     */
    [[noreturn]] virtual void throwFromBuild(BuildTimings timings) const;

    /**
     * The timings of the build this error happened in, if it is a
     * `build_error::FailedBuild`.
     */
    virtual const BuildTimings * buildTimings() const
    {
        return nullptr;
    }

    /**
     * The same kind of error (dynamic type), with the same message, and
     * the same timings for a `build_error::FailedBuild`.
     */
    bool operator==(const BuildError & other) const noexcept;
};

/**
 * Declare a kind of `BuildError`, @p newClass, a subclass of
 * @p superClass. Like `MakeError`, but also declaring
 * `BuildError::throwFromBuild`, which needs defining with
 * `DefineBuildError`.
 */
#define MakeBuildError(newClass, superClass)                                   \
    class newClass : public CloneableError<newClass, superClass>               \
    {                                                                          \
        void anchor() override;                                                \
    public:                                                                    \
        using CloneableError<newClass, superClass>::CloneableError;            \
        [[noreturn]] void throwFromBuild(BuildTimings timings) const override; \
    }

namespace build_error {

/**
 * A failure that is known to happen again when retried.
 */
MakeBuildError(PermanentFailure, BuildError);

/**
 * The inputs of a build were not acceptable.
 */
MakeBuildError(InputRejected, BuildError);

/**
 * The outputs of a build were not acceptable.
 */
MakeBuildError(OutputRejected, BuildError);

/**
 * An output did not have the content (hash) it was meant to have.
 */
MakeBuildError(HashMismatch, OutputRejected);

/**
 * A failure that may well not happen again when retried.
 */
MakeBuildError(TransientFailure, BuildError);

/**
 * Something the failure depended on failed.
 */
MakeBuildError(DependencyFailed, BuildError);

/**
 * The log of a build grew beyond the `max-log-size` limit.
 */
MakeBuildError(LogLimitExceeded, BuildError);

/**
 * Building again (with `--check`) gave a different result.
 */
MakeBuildError(NotDeterministic, BuildError);

/**
 * No substituter can provide what is needed. Not quite a failure: whoever
 * needs it may well go on to build it instead.
 */
MakeBuildError(NoSubstituters, BuildError);

/**
 * A build went on for longer than allowed.
 */
class TimedOut : public CloneableError<TimedOut, BuildError>
{
    void anchor() override;

public:
    /**
     * How long was allowed, if known (not when deserialized).
     */
    time_t maxDuration = 0;

    TimedOut(time_t maxDuration);

    using CloneableError::CloneableError;

    [[noreturn]] void throwFromBuild(BuildTimings timings) const override;
};

/**
 * A `BuildError` of kind @p E (so still caught as one) that happened in
 * a build that was performed, along with the timings of that build.
 * Thrown by `BuildError::throwFromBuild`.
 */
template<typename E>
class FailedBuild final : public E
{
    BuildTimings timings;

public:
    FailedBuild(const E & error, BuildTimings timings)
        : E(error)
        , timings(std::move(timings))
    {
    }

    const BuildTimings * buildTimings() const override
    {
        return &timings;
    }

    [[noreturn]] void throwClone() const override
    {
        throw FailedBuild(*this);
    }

    [[noreturn]] void throwFromBuild(BuildTimings timings) const override
    {
        throw FailedBuild(static_cast<const E &>(*this), std::move(timings));
    }
};

/**
 * The name of the kind of @p error, e.g. `TimedOut`, or `MiscFailure`
 * for a plain `BuildError`: what the protocols and JSON call it.
 */
std::string_view kindName(const BuildError & error);

/**
 * A `BuildError` of the kind named @p kind (see `kindName`), with
 * @p msg.
 */
ExceptionPtr<BuildError> makeOfKind(std::string_view kind, HintFmt msg);

/**
 * @p error as having happened in a build with @p timings: see
 * `BuildError::throwFromBuild`.
 */
ExceptionPtr<BuildError> withTimings(const BuildError & error, BuildTimings timings);

/**
 * Define `throwFromBuild` for a kind of `BuildError` declared with
 * `MakeBuildError`.
 */
#define DefineBuildError(newClass)                              \
    void newClass::anchor() {}                                  \
    void newClass::throwFromBuild(BuildTimings timings) const   \
    {                                                           \
        throw FailedBuild<newClass>(*this, std::move(timings)); \
    }

} // namespace build_error

namespace build_success {

/**
 * Ways something (a store path, the outputs of a derivation, ...)
 * can be obtained: a successful result (see `BuildSuccess`) is a sum of
 * the ones that can apply to it. (Failures are `BuildError`s, see
 * `build_error`.)
 *
 * @{
 */

/**
 * It was there already.
 */
template<typename T = std::monostate>
struct AlreadyValid
{
    T value;

    bool operator==(const AlreadyValid &) const = default;
};

/**
 * It was copied in from a substituter.
 */
template<typename T = std::monostate>
struct Substituted
{
    T value;

    bool operator==(const Substituted &) const = default;
};

/**
 * For an output of a derivation that had to be resolved: the output of
 * the resolved derivation was there already.
 */
template<typename T>
struct ResolvesToAlreadyValid
{
    T value;

    bool operator==(const ResolvesToAlreadyValid &) const = default;
};

/**
 * It was built, which is the only way that takes a build, hence the
 * only one with its timings.
 */
template<typename T>
struct Built
{
    T value;

    BuildTimings timings;

    bool operator==(const Built &) const = default;
};

/**
 * @}
 */

/**
 * What realising a store path through a substitute produces: just how it
 * went, as there is no more to it than the path being valid.
 */
using PathSubstitution = std::variant<AlreadyValid<>, Substituted<>>;

/**
 * What realising a single output of a derivation produces: its
 * realisation, along with how it was obtained.
 */
using OutputRealisation = std::variant<
    AlreadyValid<UnkeyedRealisation>,
    Substituted<UnkeyedRealisation>,
    Built<UnkeyedRealisation>,
    ResolvesToAlreadyValid<UnkeyedRealisation>>;

/**
 * What building a derivation produces: its outputs, if they turn out to
 * be valid already, or as built.
 */
using DerivationBuild = std::variant<AlreadyValid<SingleDrvOutputs>, Built<SingleDrvOutputs>>;

/**
 * How an output of a derivation was obtained, other than by building
 * the derivation.
 */
using ObtainedOutput = std::variant<
    AlreadyValid<UnkeyedRealisation>,
    Substituted<UnkeyedRealisation>,
    ResolvesToAlreadyValid<UnkeyedRealisation>>;

/**
 * What realising (some of) the outputs of a derivation produces.
 *
 * All the outputs built were built by the same, single build, so the
 * outputs are split by whether they were: the timings of that build
 * belong to them all.
 */
struct DerivationOutputs
{
    /**
     * The outputs obtained other than by building the derivation.
     */
    std::map<OutputName, ObtainedOutput> obtained;

    /**
     * The outputs built, along with the timings of the build, if the
     * derivation had to be built.
     */
    std::optional<Built<SingleDrvOutputs>> built;

    /**
     * The realisation of the output named @p name, however it was
     * obtained, if it is among these.
     */
    const UnkeyedRealisation * get(const OutputName & name) const;

    bool operator==(const DerivationOutputs &) const = default;
};

} // namespace build_success

/**
 * What a request made of the store (see `DerivedPath`) amounts to when
 * it succeeds: a store path (`DerivedPath::Opaque`), or (some of) the
 * outputs of a derivation (`DerivedPath::Built`).
 */
using BuildSuccess = std::variant<build_success::PathSubstitution, build_success::DerivationOutputs>;

/**
 * What a request made of the store amounted to, when that is handed
 * over rather than thrown (e.g. per request, or across the protocols):
 * what it produced, or else the `BuildError` (of whichever kind) it
 * failed with, kept whole so that its kind survives. When a build
 * was performed, that is a `build_error::FailedBuild`, with the timings
 * of the build.
 */
using BuildResult = Result<BuildSuccess, ExceptionPtr<BuildError>>;

/**
 * The outputs of a derivation @p success holds, however they were
 * obtained: none for a store path.
 */
SingleDrvOutputs buildResultOutputs(const BuildSuccess & success);

/**
 * The timings of the build @p result says was performed, if one was.
 */
std::optional<BuildTimings> buildResultTimings(const BuildResult & result);

/**
 * A `BuildResult` together with its "primary key".
 */
struct KeyedBuildResult
{
    /**
     * The derivation we built or the store path we substituted.
     */
    DerivedPath path;

    BuildResult result;

    bool operator==(const KeyedBuildResult &) const = default;
};

/**
 * Flags tracking different types of build failures for exit status computation.
 */
struct ExitStatusFlags
{
    /**
     * Set if at least one derivation had a BuildError (i.e. permanent
     * failure).
     */
    bool permanentFailure = false;

    /**
     * Set if at least one derivation had a timeout.
     */
    bool timedOut = false;

    /**
     * Set if at least one derivation fails with a hash mismatch.
     */
    bool hashMismatch = false;

    /**
     * Set if at least one derivation is not deterministic in check mode.
     */
    bool checkMismatch = false;

    /**
     * Update flags based on a build failure.
     */
    void update(const BuildError & failure);

    /**
     * The exit status in case of failure.
     *
     * In the case of a build failure, returned value follows this
     * bitmask:
     *
     * ```
     * 0b1100100
     *      ^^^^
     *      |||`- timeout
     *      ||`-- output hash mismatch
     *      |`--- build failure
     *      `---- not deterministic
     * ```
     *
     * In other words, the failure code is at least 100 (0b1100100), but
     * might also be greater.
     *
     * Otherwise (no build failure, but some other sort of failure by
     * assumption), this returned value is 1.
     */
    unsigned int failingExitStatus() const;
};

} // namespace nix

JSON_IMPL(nix::BuildResult)
JSON_IMPL(nix::KeyedBuildResult)
