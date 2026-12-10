#include "nix/util/serialise.hh"
#include "nix/util/error.hh"
#include "nix/store/path-with-outputs.hh"
#include "nix/store/build-result.hh"
#include "nix/store/common-protocol.hh"
#include "nix/store/common-protocol-impl.hh"
#include "nix/store/derivations.hh"
#include "nix/store/store-dir-config.hh"
#include "nix/util/signature/local-keys.hh"

#include <nlohmann/json.hpp>

#include <utility>

namespace nix {

/* protocol-agnostic definitions */

std::string CommonProto::Serialise<std::string>::read(const StoreDirConfig & store, CommonProto::ReadConn conn)
{
    return readString(conn.from);
}

void CommonProto::Serialise<std::string>::write(
    const StoreDirConfig & store, CommonProto::WriteConn conn, const std::string & str)
{
    conn.to << str;
}

StorePath CommonProto::Serialise<StorePath>::read(const StoreDirConfig & store, CommonProto::ReadConn conn)
{
    return store.parseStorePathCanonical(readString(conn.from, store.maxCanonicalStorePathLen()));
}

void CommonProto::Serialise<StorePath>::write(
    const StoreDirConfig & store, CommonProto::WriteConn conn, const StorePath & storePath)
{
    conn.to << store.printStorePath(storePath);
}

ContentAddress CommonProto::Serialise<ContentAddress>::read(const StoreDirConfig & store, CommonProto::ReadConn conn)
{
    return ContentAddress::parse(readString(conn.from));
}

void CommonProto::Serialise<ContentAddress>::write(
    const StoreDirConfig & store, CommonProto::WriteConn conn, const ContentAddress & ca)
{
    conn.to << renderContentAddress(ca);
}

std::optional<StorePath>
CommonProto::Serialise<std::optional<StorePath>>::read(const StoreDirConfig & store, CommonProto::ReadConn conn)
{
    auto s = readString(conn.from, store.maxCanonicalStorePathLen());
    return s == "" ? std::optional<StorePath>{} : store.parseStorePathCanonical(s);
}

void CommonProto::Serialise<std::optional<StorePath>>::write(
    const StoreDirConfig & store, CommonProto::WriteConn conn, const std::optional<StorePath> & storePathOpt)
{
    conn.to << (storePathOpt ? store.printStorePath(*storePathOpt) : "");
}

std::optional<ContentAddress>
CommonProto::Serialise<std::optional<ContentAddress>>::read(const StoreDirConfig & store, CommonProto::ReadConn conn)
{
    return ContentAddress::parseOpt(readString(conn.from));
}

void CommonProto::Serialise<std::optional<ContentAddress>>::write(
    const StoreDirConfig & store, CommonProto::WriteConn conn, const std::optional<ContentAddress> & caOpt)
{
    conn.to << (caOpt ? renderContentAddress(*caOpt) : "");
}

Signature CommonProto::Serialise<Signature>::read(const StoreDirConfig & store, CommonProto::ReadConn conn)
{
    return Signature::parse(readString(conn.from));
}

void CommonProto::Serialise<Signature>::write(
    const StoreDirConfig & store, CommonProto::WriteConn conn, const Signature & sig)
{
    conn.to << sig.to_string();
}

BuildResultStatus buildResultStatus(const BuildSuccess & success)
{
    namespace bs = build_success;
    using S = BuildResultStatus;
    return std::visit(
        overloaded{
            [](const bs::PathSubstitution & path) {
                return std::holds_alternative<bs::Substituted<>>(path) ? S::Substituted : S::AlreadyValid;
            },
            [](const bs::DerivationOutputs & outputs) {
                if (outputs.built)
                    return S::Built;
                auto status = S::ResolvesToAlreadyValid;
                for (auto & [_, output] : outputs.obtained)
                    std::visit(
                        overloaded{
                            [&](const bs::Substituted<UnkeyedRealisation> &) { status = S::Substituted; },
                            [&](const bs::AlreadyValid<UnkeyedRealisation> &) {
                                if (status == S::ResolvesToAlreadyValid)
                                    status = S::AlreadyValid;
                            },
                            [&](const bs::ResolvesToAlreadyValid<UnkeyedRealisation> &) {},
                        },
                        output);
                return status;
            },
        },
        success);
}

BuildResultStatus buildResultStatus(const BuildError & failure)
{
    auto kind = build_error::kindName(failure);
#define KIND(k)     \
    if (kind == #k) \
        return BuildResultStatus::k;
    KIND(PermanentFailure)
    KIND(InputRejected)
    KIND(OutputRejected)
    KIND(TransientFailure)
    KIND(TimedOut)
    KIND(MiscFailure)
    KIND(DependencyFailed)
    KIND(LogLimitExceeded)
    KIND(NotDeterministic)
    KIND(NoSubstituters)
#undef KIND
    /* The protocols do not know about hash mismatches yet, but expect
       them to be output rejections, which they are. */
    if (kind == "HashMismatch")
        return BuildResultStatus::OutputRejected;
    unreachable();
}

bool isSuccess(BuildResultStatus status)
{
    using enum BuildResultStatus;
    return status == Built || status == Substituted || status == AlreadyValid || status == ResolvesToAlreadyValid;
}

ExceptionPtr<BuildError> buildErrorOfStatus(BuildResultStatus status, HintFmt msg, std::optional<BuildTimings> timings)
{
    using enum BuildResultStatus;
    auto failure = [&]() -> ExceptionPtr<BuildError> {
        NIX_INCOMPLETE_SWITCH_BEGIN
        switch (status) {
#define KIND(k) \
    case k:     \
        return build_error::makeOfKind(#k, std::move(msg));
            KIND(PermanentFailure)
            KIND(InputRejected)
            KIND(OutputRejected)
            KIND(TransientFailure)
            KIND(TimedOut)
            KIND(MiscFailure)
            KIND(DependencyFailed)
            KIND(LogLimitExceeded)
            KIND(NotDeterministic)
            KIND(NoSubstituters)
#undef KIND
        /* No longer used, but what it was. */
        case CachedFailure:
            return build_error::makeOfKind("PermanentFailure", std::move(msg));
        default:
            throw Error("build result status %d is not that of a failure", (int) status);
        }
        NIX_INCOMPLETE_SWITCH_END
    }();
    if (timings)
        return build_error::withTimings(*failure, std::move(*timings));
    return failure;
}

BuildSuccess buildSuccessOfStatus(
    BuildResultStatus status, bool derivation, SingleDrvOutputs outputs, std::optional<BuildTimings> timings)
{
    using namespace build_success;

    if (!derivation) {
        if (status == BuildResultStatus::Substituted)
            return PathSubstitution{Substituted<>{}};
        return PathSubstitution{AlreadyValid<>{}};
    }

    DerivationOutputs res;
    if (status == BuildResultStatus::Built) {
        res.built = Built<SingleDrvOutputs>{
            .value = std::move(outputs),
            .timings = timings.value_or(BuildTimings{}),
        };
        return res;
    }
    for (auto & [name, output] : outputs)
        res.obtained.insert_or_assign(name, [&]() -> ObtainedOutput {
            NIX_INCOMPLETE_SWITCH_BEGIN
            switch (status) {
            case BuildResultStatus::Substituted:
                return Substituted<UnkeyedRealisation>{std::move(output)};
            case BuildResultStatus::ResolvesToAlreadyValid:
                return ResolvesToAlreadyValid<UnkeyedRealisation>{std::move(output)};
            default:
                return AlreadyValid<UnkeyedRealisation>{std::move(output)};
            }
            NIX_INCOMPLETE_SWITCH_END
        }());
    return res;
}

BuildResultStatus
CommonProto::Serialise<BuildResultStatus>::read(const StoreDirConfig & store, CommonProto::ReadConn conn)
{
    auto rawStatus = readNum<uint8_t>(conn.from);

    if (rawStatus > (uint8_t) BuildResultStatus::NoSubstituters)
        throw Error("Invalid BuildResult status %d from remote", rawStatus);

    return BuildResultStatus{rawStatus};
}

void CommonProto::Serialise<BuildResultStatus>::write(
    const StoreDirConfig & store, CommonProto::WriteConn conn, const BuildResultStatus & status)
{
    conn.to << uint8_t(status);
}

Verbosity CommonProto::Serialise<Verbosity>::read(const StoreDirConfig & store, CommonProto::ReadConn conn)
{
    return verbosityFromIntClamped(readInt(conn.from));
}

void CommonProto::Serialise<Verbosity>::write(
    const StoreDirConfig & store, CommonProto::WriteConn conn, const Verbosity & verbosity)
{
    conn.to << std::to_underlying(verbosity);
}

} // namespace nix
