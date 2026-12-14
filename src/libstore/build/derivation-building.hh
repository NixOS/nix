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

struct NeedsSlot
{};

using LocalBuildOutcome = std::variant<BuildResult::Success, NeedsSlot>;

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
 * The timeouts to enforce while reading a child's output: every read
 * done through @ref readChild is given the nearest deadline, and is
 * cancelled when that passes. Zero means no limit.
 */
class ChildTimeouts
{
    using Clock = Timeout::Clock;

    std::chrono::seconds maxSilentTime;
    std::chrono::seconds buildTimeout;
    Timeout timeout;
    Clock::time_point timeStarted = Clock::now();
    Clock::time_point lastOutput = timeStarted;

    friend asio::awaitable<size_t> readChild(AutoCloseStreamFD &, asio::mutable_buffer, ChildTimeouts *);

    /**
     * A deadline, paired with the limit that produced it. Empty when there
     * is no limit, which sorts after every real deadline.
     */
    using Deadline = WithTop<std::pair<Clock::time_point, std::chrono::seconds>>;

    /**
     * The nearest timeout deadline.
     */
    Deadline deadline() const
    {
        auto at = [](std::chrono::seconds limit, Clock::time_point from) -> Deadline {
            if (limit == std::chrono::seconds::zero())
                return std::nullopt;
            return std::pair{from + limit, limit};
        };
        return std::min(at(maxSilentTime, lastOutput), at(buildTimeout, timeStarted));
    }

public:
    ChildTimeouts(asio::any_io_executor ex, std::chrono::seconds maxSilentTime, std::chrono::seconds buildTimeout)
        : maxSilentTime(maxSilentTime)
        , buildTimeout(buildTimeout)
        , timeout(ex)
    {
    }
};

/**
 * Read some output from one of a child process's pipes into `buf`,
 * returning its size, or zero if the child has closed its end. Throws
 * @ref TimedOut if one of `timeouts` passes first; the timeout is part
 * of the read's completion token, see @ref Timeout.
 */
asio::awaitable<size_t>
readChild(AutoCloseStreamFD & stream, asio::mutable_buffer buf, ChildTimeouts * timeouts = nullptr);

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

/**
 * Read a builder's log (its merged standard output and error) until it
 * ends. Throws @ref TimedOut, or what `logLimitExceeded` makes if the
 * log gets larger than `maxLogSize`.
 */
asio::awaitable<void> readBuilderLog(
    AutoCloseStreamFD & stream,
    ChildTimeouts * timeouts,
    uint64_t maxLogSize,
    BuildLog & buildLog,
    LogFile & logFile,
    fun<BuildError()> logLimitExceeded);

asio::awaitable<BuildResult::Success> buildWithHook(
    GoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    BuildTimings & timings,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs);

asio::awaitable<LocalBuildOutcome> buildLocally(
    BuildingGoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    BuildTimings & timings,
    LocalBuildCapability localBuildCap,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    const DerivationOptions<StorePath> & drvOptions,
    PathLocks & outputLocks,
    std::optional<AsyncSemaphore::Handle> & buildSlot);

/**
 * Is the build hook willing to perform the build?
 *
 * @param canBuildLocally Whether we could start a local build right
 * now, which the hook uses to decide whether to postpone.
 */
HookReply tryBuildHook(
    Worker & worker,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    const DerivationOptions<StorePath> & drvOptions,
    bool canBuildLocally);

BuildError logLimitExceeded(GoalContext & goal);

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
checkOutputs(Worker & worker, const StorePath & drvPath, const BasicDerivation & drv, BuildMode buildMode);

/**
 * Whether all of `outputs` are valid, and non-corrupt if repairing.
 */
bool allValid(const std::map<std::string, InitialOutput> & outputs);

/**
 * Those of `outputs` that are valid, as outputs of `drvPath`.
 */
SingleDrvOutputs validOutputs(const StorePath & drvPath, const std::map<std::string, InitialOutput> & outputs);

BuildError fixupBuilderFailureErrorMessage(
    Worker & worker,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuilderFailureError msg,
    BuildLog & buildLog);

} // namespace nix
