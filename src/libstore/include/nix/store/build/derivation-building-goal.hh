#pragma once
///@file

#include "nix/store/derivations.hh"
#include "nix/store/local-store.hh"
#include "nix/store/derivation/structured-attrs.hh"
#include "nix/store/derivation/options.hh"
#include "nix/store/build/derivation-building-misc.hh"
#include "nix/store/store-api.hh"
#include "nix/store/pathlocks.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/build/build-log.hh"
#include "nix/store/machine-selection.hh"

namespace nix {

using std::map;

struct BuilderFailureError;
struct ExternalBuilder;
#ifndef _WIN32 // TODO enable build hook on Windows
struct HookInstance;
struct DerivationBuilder;
#endif

typedef enum { rpAccept, rpDecline, rpPostpone } HookReply;

/**
 * A goal for building a derivation. Substitution, (or any other method of
 * obtaining the outputs) will not be attempted, so it is the calling goal's
 * responsibility to try to substitute first.
 */
struct DerivationBuildingGoal : public Goal
{
    friend class Worker;

    /**
     * @param drv The derivation to build, with the outputs of its input
     * derivations already added to its input sources.
     */
    DerivationBuildingGoal(
        const StorePath & drvPath, ref<const BasicDerivation> drv, Worker & worker, BuildMode buildMode);
    ~DerivationBuildingGoal();

private:

    /** The path of the derivation. */
    const StorePath drvPath;

    /**
     * The derivation to build.
     */
    const ref<const BasicDerivation> drv;

    /**
     * The remainder is state held during the build.
     */

    const BuildMode buildMode;

    std::unique_ptr<MaintainCount<uint64_t>> mcRunningBuilds;

    struct LocalBuildCapability
    {
        LocalStore & localStore;
        const ExternalBuilder * externalBuilder;
    };

    /**
     * The states.
     */
    using Result = decltype(BuildResult::inner);

    struct NeedsSlot
    {};

    using LocalBuildOutcome = std::variant<Result, NeedsSlot>;

    Co<BuildResult> init();
    /**
     * Obtain the inputs of the derivation, returning how many could not
     * be obtained.
     */
    Co<size_t> realiseInputs();
    Co<Result> tryToBuild(BuildTimings & timings);

    /** For `rpAccept`, either the hook and its machine, or the reserved `machine`, is set. */
    struct RemoteReply
    {
        HookReply kind = rpDecline;
#ifndef _WIN32
        std::unique_ptr<HookInstance> hook;
        std::string hookMachineName;
#endif
        std::optional<AcquiredMachine> machine;
    };

    Co<Result> buildWithHook(
        BuildTimings & timings,
        RemoteReply reply,
        const StorePathSet & inputPaths,
        std::map<std::string, InitialOutput> & initialOutputs,
        PathLocks outputLocks);
    Co<LocalBuildOutcome> buildLocally(
        BuildTimings & timings,
        LocalBuildCapability localBuildCap,
        const StorePathSet & inputPaths,
        std::map<std::string, InitialOutput> & initialOutputs,
        const DerivationOptions<StorePath> & drvOptions,
        PathLocks outputLocks,
        std::optional<AsyncSemaphore::Handle> & buildSlot);

    /**
     * Is the build hook willing to perform the build?
     *
     * @param haveBuildSlot Whether we already hold a local build slot. The
     * hook is told whether we do or could get one right now, which it uses
     * to decide whether to postpone.
     */
    Co<RemoteReply> tryBuildHook(const DerivationOptions<StorePath> & drvOptions, bool haveBuildSlot);

#ifndef _WIN32
    /** Skipped by this build only. */
    std::shared_ptr<std::set<const Machine *>> unreachableMachines = std::make_shared<std::set<const Machine *>>();
#endif

    /** Asks the hook program if `build-hook` is not the default or the chosen machine is not an `ssh-ng` one. */
    Co<RemoteReply> tryRemoteBuilder(const DerivationOptions<StorePath> & drvOptions, bool haveBuildSlot);

#ifndef _WIN32
    RemoteReply selectRemoteMachine(const DerivationOptions<StorePath> & drvOptions, bool amWilling);

    /** Returns `std::nullopt` if no machine could be reached, or the next one is for the hook. */
    Co<std::optional<Result>> buildRemotely(
        BuildTimings & timings,
        AcquiredMachine machine,
        const DerivationOptions<StorePath> & drvOptions,
        const StorePathSet & inputPaths,
        std::map<std::string, InitialOutput> & initialOutputs,
        PathLocks outputLocks);
#endif

    BuildError logLimitExceeded();

    /**
     * Wrappers around the corresponding Store methods that first consult the
     * derivation.  This is currently needed because when there is no drv file
     * there also is no DB entry.
     */
    std::map<std::string, std::optional<StorePath>> queryPartialDerivationOutputMap();

    /**
     * Update 'initialOutputs' to determine the current status of the
     * outputs of the derivation. Also returns a Boolean denoting
     * whether all outputs are valid and non-corrupt, and a
     * 'SingleDrvOutputs' structure containing the valid outputs.
     */
    std::pair<bool, SingleDrvOutputs> checkPathValidity(std::map<std::string, InitialOutput> & initialOutputs);

    BuildError fixupBuilderFailureErrorMessage(BuilderFailureError msg, BuildLog & buildLog);
};

} // namespace nix
