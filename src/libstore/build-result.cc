#include "nix/store/build-result.hh"
#include "nix/util/json-utils.hh"
#include "nix/util/util.hh"

#include <functional>
#include <typeinfo>

namespace nix {

void BuildError::anchor() {}

void BuildError::throwFromBuild(BuildTimings timings) const
{
    throw build_error::FailedBuild<BuildError>(*this, std::move(timings));
}

bool BuildError::operator==(const BuildError & other) const noexcept
{
    if (typeid(*this) != typeid(other) || message() != other.message())
        return false;
    auto * timings = buildTimings();
    return !timings || *timings == *other.buildTimings();
}

const UnkeyedRealisation * build_success::DerivationOutputs::get(const OutputName & name) const
{
    if (auto * output = nix::get(obtained, name))
        return std::visit([](auto & o) { return &o.value; }, *output);
    if (built)
        if (auto * output = nix::get(built->value, name))
            return output;
    return nullptr;
}

namespace build_error {

DefineBuildError(PermanentFailure) DefineBuildError(InputRejected) DefineBuildError(OutputRejected)
    DefineBuildError(HashMismatch) DefineBuildError(TransientFailure) DefineBuildError(DependencyFailed)
        DefineBuildError(LogLimitExceeded) DefineBuildError(NotDeterministic) DefineBuildError(NoSubstituters)

            void TimedOut::anchor()
{
}

TimedOut::TimedOut(time_t maxDuration)
    : CloneableError("timed out after %1% seconds", maxDuration)
    , maxDuration(maxDuration)
{
}

void TimedOut::throwFromBuild(BuildTimings timings) const
{
    throw FailedBuild<TimedOut>(*this, std::move(timings));
}

namespace {

/**
 * A kind of `BuildError`: what it is called, how to tell, and how to
 * make one.
 */
struct Kind
{
    std::string_view name;
    std::function<bool(const BuildError &)> is;
    std::function<ExceptionPtr<BuildError>(HintFmt)> make;
};

template<typename E>
Kind kind(std::string_view name)
{
    return {
        .name = name,
        .is = [](const BuildError & e) { return dynamic_cast<const E *>(&e) != nullptr; },
        .make = [](HintFmt msg) { return ExceptionPtr<BuildError>::make(E(std::move(msg))); },
    };
}

/**
 * Subclasses before their superclasses, so that the first kind an error
 * is is its own.
 */
const std::vector<Kind> & kinds()
{
    static const std::vector<Kind> kinds{
        kind<PermanentFailure>("PermanentFailure"),
        kind<InputRejected>("InputRejected"),
        kind<HashMismatch>("HashMismatch"),
        kind<OutputRejected>("OutputRejected"),
        kind<TransientFailure>("TransientFailure"),
        kind<TimedOut>("TimedOut"),
        kind<DependencyFailed>("DependencyFailed"),
        kind<LogLimitExceeded>("LogLimitExceeded"),
        kind<NotDeterministic>("NotDeterministic"),
        kind<NoSubstituters>("NoSubstituters"),
        kind<BuildError>("MiscFailure"),
    };
    return kinds;
}

} // namespace

std::string_view kindName(const BuildError & error)
{
    for (auto & kind : kinds())
        if (kind.is(error))
            return kind.name;
    unreachable();
}

ExceptionPtr<BuildError> makeOfKind(std::string_view name, HintFmt msg)
{
    for (auto & kind : kinds())
        if (kind.name == name)
            return kind.make(std::move(msg));
    throw Error("unknown kind of build failure '%s'", name);
}

ExceptionPtr<BuildError> withTimings(const BuildError & error, BuildTimings timings)
{
    try {
        error.throwFromBuild(std::move(timings));
    } catch (BuildError & e) {
        return ExceptionPtr<BuildError>::current(e);
    }
    unreachable();
}

} // namespace build_error

SingleDrvOutputs buildResultOutputs(const BuildSuccess & success)
{
    SingleDrvOutputs res;
    if (auto * outputs = std::get_if<build_success::DerivationOutputs>(&success)) {
        for (auto & [name, output] : outputs->obtained)
            res.insert_or_assign(name, std::visit([](auto & o) { return o.value; }, output));
        if (outputs->built)
            for (auto & [name, output] : outputs->built->value)
                res.insert_or_assign(name, output);
    }
    return res;
}

std::optional<BuildTimings> buildResultTimings(const BuildResult & result)
{
    if (result) {
        if (auto * outputs = std::get_if<build_success::DerivationOutputs>(&result.value()))
            if (outputs->built)
                return outputs->built->timings;
        return std::nullopt;
    }
    if (auto * timings = result.error()->buildTimings())
        return *timings;
    return std::nullopt;
}

void ExitStatusFlags::update(const BuildError & failure)
{
    using namespace build_error;
    if (dynamic_cast<const TimedOut *>(&failure))
        timedOut = true;
    else if (dynamic_cast<const HashMismatch *>(&failure))
        hashMismatch = true;
    else if (dynamic_cast<const NotDeterministic *>(&failure))
        checkMismatch = true;
    else if (
        dynamic_cast<const PermanentFailure *>(&failure)
        // Also considered a permanent failure, it seems
        || dynamic_cast<const InputRejected *>(&failure))
        permanentFailure = true;
}

unsigned int ExitStatusFlags::failingExitStatus() const
{
    bool buildFailure = permanentFailure || timedOut || hashMismatch;

    /* Any of the 4 booleans we track */
    bool problemWithSpecialExitCode = checkMismatch || buildFailure;

    unsigned int mask = 0;
    if (problemWithSpecialExitCode) {
        mask |= 0b1100000;
        if (buildFailure) {
            mask |= 0b0100; // 100
            if (timedOut)
                mask |= 0b0001; // 101
            if (hashMismatch)
                mask |= 0b0010; // 102
        }
        if (checkMismatch)
            mask |= 0b1000; // 104
    }

    /* We still (per the function docs) only call this function in the
       failure case, so the default should not be 0, but 1, indicating
       "some other kind of error. */
    return mask ? mask : 1;
}

} // namespace nix

namespace nlohmann {

using namespace nix;
using namespace nix::build_success;

static json timingsToJSON(const BuildTimings & timings)
{
    auto res = json::object();
    res["timesBuilt"] = timings.timesBuilt;
    res["startTime"] = timings.startTime;
    res["stopTime"] = timings.stopTime;
    if (timings.cpuUser)
        res["cpuUser"] = timings.cpuUser->count();
    if (timings.cpuSystem)
        res["cpuSystem"] = timings.cpuSystem->count();
    return res;
}

static BuildTimings timingsFromJSON(const json & json0)
{
    auto & json = getObject(json0);
    BuildTimings timings{
        .timesBuilt = (unsigned int) getUnsigned(valueAt(json, "timesBuilt")),
        .startTime = (time_t) getUnsigned(valueAt(json, "startTime")),
        .stopTime = (time_t) getUnsigned(valueAt(json, "stopTime")),
    };
    if (auto cpuUser = optionalValueAt(json, "cpuUser"))
        timings.cpuUser = std::chrono::microseconds(getUnsigned(*cpuUser));
    if (auto cpuSystem = optionalValueAt(json, "cpuSystem"))
        timings.cpuSystem = std::chrono::microseconds(getUnsigned(*cpuSystem));
    return timings;
}

/**
 * How something was obtained, other than by building it.
 */
template<typename T>
static json obtainedToJSON(const std::variant<AlreadyValid<T>, Substituted<T>, ResolvesToAlreadyValid<T>> & obtained)
{
    return std::visit(
        overloaded{
            [](const AlreadyValid<T> & x) { return json{{"how", "alreadyValid"}, {"value", x.value}}; },
            [](const Substituted<T> & x) { return json{{"how", "substituted"}, {"value", x.value}}; },
            [](const ResolvesToAlreadyValid<T> & x) {
                return json{{"how", "resolvesToAlreadyValid"}, {"value", x.value}};
            },
        },
        obtained);
}

static ObtainedOutput obtainedOutputFromJSON(const json & json0)
{
    auto & json = getObject(json0);
    auto how = getString(valueAt(json, "how"));
    UnkeyedRealisation value = valueAt(json, "value");
    if (how == "alreadyValid")
        return AlreadyValid<UnkeyedRealisation>{std::move(value)};
    if (how == "substituted")
        return Substituted<UnkeyedRealisation>{std::move(value)};
    if (how == "resolvesToAlreadyValid")
        return ResolvesToAlreadyValid<UnkeyedRealisation>{std::move(value)};
    throw Error("unknown way of obtaining a derivation output '%s'", how);
}

static json successToJSON(const BuildSuccess & success)
{
    return std::visit(
        overloaded{
            [](const PathSubstitution & path) {
                return json{
                    {"type", "path"},
                    {"how",
                     std::visit(
                         overloaded{
                             [](const AlreadyValid<> &) { return "alreadyValid"; },
                             [](const Substituted<> &) { return "substituted"; },
                         },
                         path)},
                };
            },
            [](const DerivationOutputs & outputs) {
                auto obtained = json::object();
                for (auto & [name, output] : outputs.obtained)
                    obtained[name] = obtainedToJSON(output);
                auto res = json{
                    {"type", "derivation"},
                    {"obtained", std::move(obtained)},
                    {"built", nullptr},
                };
                if (outputs.built)
                    res["built"] = json{
                        {"outputs", outputs.built->value},
                        {"timings", timingsToJSON(outputs.built->timings)},
                    };
                return res;
            },
        },
        success);
}

static BuildSuccess successFromJSON(const json & json0)
{
    auto & json = getObject(json0);
    auto type = getString(valueAt(json, "type"));
    if (type == "path") {
        auto how = getString(valueAt(json, "how"));
        if (how == "alreadyValid")
            return PathSubstitution{AlreadyValid<>{}};
        if (how == "substituted")
            return PathSubstitution{Substituted<>{}};
        throw Error("unknown way of obtaining a store path '%s'", how);
    }
    if (type == "derivation") {
        DerivationOutputs outputs;
        for (auto & [name, output] : getObject(valueAt(json, "obtained")))
            outputs.obtained.insert_or_assign(name, obtainedOutputFromJSON(output));
        if (auto & built = valueAt(json, "built"); !built.is_null())
            outputs.built = Built<SingleDrvOutputs>{
                .value = valueAt(getObject(built), "outputs"),
                .timings = timingsFromJSON(valueAt(getObject(built), "timings")),
            };
        return outputs;
    }
    throw Error("unknown type of build success '%s'", type);
}

static json failureToJSON(const BuildError & failure)
{
    auto res = json{
        {"kind", build_error::kindName(failure)},
        {"errorMsg", failure.message()},
    };
    if (auto * timings = failure.buildTimings())
        res["timings"] = timingsToJSON(*timings);
    return res;
}

static ExceptionPtr<BuildError> failureFromJSON(const json & json0)
{
    auto & json = getObject(json0);
    auto failure =
        build_error::makeOfKind(getString(valueAt(json, "kind")), HintFmt(getString(valueAt(json, "errorMsg"))));
    if (auto timings = optionalValueAt(json, "timings"))
        return build_error::withTimings(*failure, timingsFromJSON(*timings));
    return failure;
}

void adl_serializer<BuildResult>::to_json(json & res, const BuildResult & br)
{
    if (br)
        res = json{{"success", true}, {"value", successToJSON(br.value())}};
    else
        res = json{{"success", false}, {"error", failureToJSON(*br.error())}};
}

BuildResult adl_serializer<BuildResult>::from_json(const json & json0)
{
    auto & json = getObject(json0);
    if (getBoolean(valueAt(json, "success")))
        return successFromJSON(valueAt(json, "value"));
    return failureFromJSON(valueAt(json, "error"));
}

KeyedBuildResult adl_serializer<KeyedBuildResult>::from_json(const json & json0)
{
    auto & json = getObject(json0);
    return KeyedBuildResult{
        .path = valueAt(json, "path"),
        .result = valueAt(json, "result"),
    };
}

void adl_serializer<KeyedBuildResult>::to_json(json & json, const KeyedBuildResult & kbr)
{
    json = nlohmann::json{
        {"path", kbr.path},
        {"result", kbr.result},
    };
}

} // namespace nlohmann
