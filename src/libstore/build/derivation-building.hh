#pragma once
///@file
///
/// What the files implementing `DerivationBuildingGoal` share: the goal
/// itself in `derivation-building-goal.cc`, building with the build hook
/// in `build-with-hook.cc`, and building locally in `build-locally.cc`.

#include "nix/store/build/goals.hh"
#include "nix/store/local-store.hh"
#include "nix/store/derivation/options.hh"
#include "nix/store/build/derivation-building-misc.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/globals.hh"
#include "nix/store/build/build-log.hh"
#include "nix/store/pathlocks.hh"
#include "nix/util/async/timeout.hh"
#include "nix/util/async/stream-descriptor.hh"
#include "nix/util/with-top.hh"
#include "nix/util/fun.hh"

namespace nix {

struct BuilderFailureError;
struct ExternalBuilder;
#ifndef _WIN32 // TODO enable build hook on Windows
struct HookInstance;
struct DerivationBuilder;
#endif

typedef enum { rpAccept, rpDecline, rpPostpone } HookReply;

struct LocalBuildCapability
{
    LocalStore & localStore;
    const ExternalBuilder * externalBuilder;
};

/**
 * The log of a build that has started, locally or remotely. For as long
 * as it lives, it also counts the build among the worker's running
 * builds.
 */
struct RunningBuildLog : BuildLog
{
    MaintainCount<uint64_t> running;

    /**
     * @param machineName The remote machine doing the build, or empty
     * for a local build.
     */
    RunningBuildLog(Worker & worker, const StorePath & drvPath, BuildMode buildMode, std::string_view machineName = "")
        : BuildLog(
              worker.settings.logLines,
              [&] {
                  auto msg =
                      fmt(buildMode == bmRepair  ? "repairing outputs of '%s'"_fmt
                          : buildMode == bmCheck ? "checking outputs of '%s'"_fmt
                                                 : "building '%s'"_fmt,
                          worker.store.printStorePath(drvPath));
                  if (!machineName.empty())
                      msg += fmt(" on '%s'", machineName);
                  return std::make_unique<Activity>(
                      *logger,
                      lvlInfo,
                      actBuild,
                      msg,
                      std::to_array<Logger::Field>(
                          {worker.store.printStorePath(drvPath), std::string{machineName}, 1, 1}));
              }())
        , running(worker.runningBuilds)
    {
        worker.updateProgress();
    }

    ~RunningBuildLog() override;
};

/**
 * RAII wrapper for build log file.
 * Constructor opens the log file, destructor closes it.
 */
struct LogFile
{
    AutoCloseFD fd;
    std::shared_ptr<BufferedSink> fileSink, sink;

    LogFile(Store & store, const StorePath & drvPath, const LogFileSettings & logSettings);
    ~LogFile();
};

asio::awaitable<BuildResult::Success> buildWithHook(
    GoalContext & goal,
    const StorePath & drvPath,
    const BasicDerivation & drv,
    BuildMode buildMode,
    BuildTimings & timings,
    const StorePathSet & inputPaths,
    const std::map<std::string, InitialOutput> & initialOutputs);

asio::awaitable<BuildResult::Success> buildLocally(
    BuildingGoalContext & goal,
    const StorePath & drvPath,
    const BasicDerivation & drv,
    BuildMode buildMode,
    BuildTimings & timings,
    LocalBuildCapability localBuildCap,
    const StorePathSet & inputPaths,
    const std::map<std::string, InitialOutput> & initialOutputs,
    const DerivationOptions<StorePath> & drvOptions);

/**
 * Is the build hook willing to perform the build?
 *
 * @param canBuildLocally Whether we could start a local build right
 * now, which the hook uses to decide whether to postpone.
 */
HookReply tryBuildHook(
    Worker & worker,
    const StorePath & drvPath,
    const BasicDerivation & drv,
    const DerivationOptions<StorePath> & drvOptions,
    bool canBuildLocally);

/**
 * The current status of output `outputName` of `drv`, if its path is
 * known (statically, or from a realisation), with its realisation.
 * Never known beforehand for an impure derivation.
 *
 * A valid output that is missing its realisation (probably because it
 * was built without the `ca-derivations` experimental feature) gets it
 * registered.
 */
std::optional<std::pair<UnkeyedRealisation, PathStatus>> checkOutput(
    Worker & worker,
    const StorePath & drvPath,
    const BasicDerivation & drv,
    const OutputName & outputName,
    BuildMode buildMode);

/**
 * The current status of every output of `drv`; see `checkOutput`.
 */
std::map<std::string, InitialOutput>
outputStatuses(Worker & worker, const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode);

/**
 * Whether all of `outputs` are valid, and non-corrupt if repairing.
 */
bool allValid(const std::map<std::string, InitialOutput> & outputs);

/**
 * Those of `outputs` that are valid, as outputs of `drvPath`.
 */
SingleDrvOutputs validOutputs(const StorePath & drvPath, const std::map<std::string, InitialOutput> & outputs);

BuildError fixupBuilderFailureErrorMessage(
    const StoreDirConfig & store,
    const StorePath & drvPath,
    const BasicDerivation & drv,
    BuilderFailureError msg,
    BuildLog & buildLog);

} // namespace nix
