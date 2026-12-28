#include "nix/store/build/goals.hh"
#include "nix/store/build/build-log.hh"
#include "nix/store/build/derivation-building-misc.hh"
#include "nix/store/derivation/options.hh"
#include "nix/store/pathlocks.hh"
#include "nix/store/build/derivation-env-desugar.hh"
#include "nix/store/restricted-store.hh"
#include "nix/store/daemon.hh"
#include "nix/util/system-error.hh"
#ifndef _WIN32 // TODO enable build hook on Windows
#  include "nix/store/build/hook-instance.hh"
#  include "nix/store/build/derivation-builder.hh"
#endif
#include "nix/util/async/timeout.hh"
#include "nix/util/with-top.hh"
#include "nix/util/async/stream-descriptor.hh"
#include "nix/util/fun.hh"
#include "nix/util/processes.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/config-global.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"
#include "nix/util/compression.hh"
#include "nix/store/common-protocol.hh"
#include "nix/store/common-protocol-impl.hh"
#include "nix/store/local-store.hh" // TODO remove, along with remaining downcasts
#include "nix/store/outputs-query.hh"
#include "nix/store/globals.hh"
#include "nix/store/machines.hh"

#include <chrono>
#include <algorithm>
#include <array>

#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <boost/asio/as_tuple.hpp>

#include "nix/util/strings.hh"

namespace nix {

struct ExternalBuilder;

typedef enum { rpAccept, rpDecline, rpPostpone } HookReply;

namespace {

struct LocalBuildCapability
{
    LocalStore & localStore;
    const ExternalBuilder * externalBuilder;
};

using Outcome = decltype(BuildResult::inner);

struct NeedsSlot
{};

using LocalBuildOutcome = std::variant<Outcome, NeedsSlot>;

} // namespace

namespace derivation_building_goal {

static asio::awaitable<Outcome> tryToBuild(
    BuildingGoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    std::unique_ptr<MaintainCount<uint64_t>> & mcRunningBuilds,
    BuildTimings & timings);

static asio::awaitable<Outcome> buildWithHook(
    GoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    std::unique_ptr<MaintainCount<uint64_t>> & mcRunningBuilds,
    BuildTimings & timings,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    PathLocks outputLocks);

static asio::awaitable<LocalBuildOutcome> buildLocally(
    BuildingGoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    std::unique_ptr<MaintainCount<uint64_t>> & mcRunningBuilds,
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
 * @param canBuildLocally Whether we could start a local build right
 * now, which the hook uses to decide whether to postpone.
 */
static HookReply tryBuildHook(
    Worker & worker,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    const DerivationOptions<StorePath> & drvOptions,
    bool canBuildLocally);

static BuildError logLimitExceeded(GoalContext & goal);

/**
 * Wrappers around the corresponding Store methods that first consult the
 * derivation.  This is currently needed because when there is no drv file
 * there also is no DB entry.
 */
static std::map<std::string, std::optional<StorePath>>
queryPartialDerivationOutputMap(Worker & worker, const StorePath & drvPath, const ref<const BasicDerivation> & drv);

/**
 * Update 'initialOutputs' to determine the current status of the
 * outputs of the derivation. Also returns a Boolean denoting
 * whether all outputs are valid and non-corrupt, and a
 * 'SingleDrvOutputs' structure containing the valid outputs.
 */
static std::pair<bool, SingleDrvOutputs> checkPathValidity(
    Worker & worker,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    std::map<std::string, InitialOutput> & initialOutputs);

static BuildError fixupBuilderFailureErrorMessage(
    Worker & worker,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuilderFailureError msg,
    BuildLog & buildLog);

} // namespace derivation_building_goal

template<typename InputsType>
std::string
showKnownOutputs(const StoreDirConfig & store, const derivation::Derivation<InputsType, derivation::Output> & drv)
{
    std::string msg;
    StorePathSet expectedOutputPaths;
    for (auto & i : outputsAndOptPaths(drv, store))
        if (i.second.second)
            expectedOutputPaths.insert(*i.second.second);
    if (!expectedOutputPaths.empty()) {
        msg += "\nOutput paths:";
        for (auto & p : expectedOutputPaths)
            msg += fmt("\n  %s", Magenta(store.printStorePath(p)));
    }
    return msg;
}

template std::string showKnownOutputs(const StoreDirConfig & store, const Derivation & drv);
template std::string showKnownOutputs(const StoreDirConfig & store, const BasicDerivation & drv);

template<typename InputsType>
BuildError dependenciesFailed(
    const StoreDirConfig & store,
    const StorePath & drvPath,
    const derivation::Derivation<InputsType, derivation::Output> & drv,
    size_t nrFailed)
{
    auto msg =
        fmt("Cannot build '%s'.\n"
            "Reason: " ANSI_RED "%d %s failed" ANSI_NORMAL ".",
            Magenta(store.printStorePath(drvPath)),
            nrFailed,
            nrFailed == 1 ? "dependency" : "dependencies");
    msg += showKnownOutputs(store, drv);
    return BuildError(BuildResult::Failure::DependencyFailed, msg);
}

template BuildError
dependenciesFailed(const StoreDirConfig & store, const StorePath & drvPath, const Derivation & drv, size_t nrFailed);
template BuildError dependenciesFailed(
    const StoreDirConfig & store, const StorePath & drvPath, const BasicDerivation & drv, size_t nrFailed);

namespace {

struct LogSink : Sink
{
    Activity & act;
    std::string currentLine;

    LogSink(Activity & act)
        : act(act)
    {
    }

    void operator()(std::string_view data) override
    {
        for (auto c : data) {
            if (c == '\n') {
                flushLine();
            } else {
                currentLine += c;
            }
        }
    }

    void flushLine()
    {
        act.result(resPostBuildLogLine, currentLine);
        currentLine.clear();
    }

    ~LogSink()
    {
        if (currentLine != "") {
            currentLine += '\n';
            flushLine();
        }
    }
};

} // namespace

struct PostBuildHookState
{
    const std::string hook;
    Activity act;
    std::unique_ptr<LogSink> sink;
    Pid pid;

    PostBuildHookState(Logger & logger, const std::string hook, const std::string drvPath)
        : hook(hook)
        , act(logger,
              lvlTalkative,
              actPostBuildHook,
              fmt("running post-build-hook '%s'", hook),
              std::to_array<Logger::Field>({drvPath}))
    {
        sink = std::make_unique<LogSink>(act);
    }

    void complete()
    {
        /* TODO: Make this asynchronous. */
        if (int ret = pid.wait()) {
            throw Error("program \"%s\" %s", hook, statusToString(ret));
        }
    }
};

namespace {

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
 * Whether a read error means that the child has closed its end.
 */
static bool isChildEOF(const boost::system::error_code & ec)
{
    if (ec == asio::error::eof)
        return true;
    return ec
           == boost::system::error_code(
#ifndef _WIN32
               /* Reading the master side of a pseudoterminal fails with EIO once
                  the child has closed the slave side. */
               EIO,
#else
               ERROR_BROKEN_PIPE,
#endif
               boost::system::system_category());
}

/**
 * Read some output from one of a child process's pipes into `buf`,
 * returning its size, or zero if the child has closed its end. Throws
 * @ref TimedOut if one of `timeouts` passes first; the timeout is part
 * of the read's completion token, see @ref Timeout.
 */
asio::awaitable<size_t>
readChild(AutoCloseStreamFD & stream, asio::mutable_buffer buf, ChildTimeouts * timeouts = nullptr)
{
    const auto token = asio::as_tuple(asio::use_awaitable);
    auto deadline = timeouts ? timeouts->deadline() : std::nullopt;

    /* Check explicitly, since a child that never stops writing would
       otherwise always win the race against the timer. No deadline is
       never reached. */
    if (Timeout::Clock::now() >= deadline.transform([](auto & d) { return d.first; }))
        throw TimedOut(deadline->second.count());

    if (deadline)
        timeouts->timeout.expiresAt(deadline->first);
    auto [ec, n] = co_await (
        deadline ? stream.async_read_some(buf, timeouts->timeout(token)) : stream.async_read_some(buf, token));

    if (n) {
        if (timeouts)
            timeouts->lastOutput = Timeout::Clock::now();
        co_return n;
    }

    if (ec == asio::error::operation_aborted) {
        if (deadline && timeouts->timeout.expired())
            throw TimedOut(deadline->second.count());
        throw boost::system::system_error(ec);
    }

    if (isChildEOF(ec))
        co_return 0;

    throw SystemError(ec, "reading from child process");
}

} // namespace

/**
 * Run the post-build hook for `drvPath`, streaming its output to the
 * logger, and wait for it to finish.
 */
static asio::awaitable<void> runPostBuildHook(
    const WorkerSettings & workerSettings,
    const StoreDirConfig & store,
    Logger & logger,
    const StorePath & drvPath,
    const StorePathSet & outputPaths)
{
    AutoCloseStreamFD out(co_await asio::this_coro::executor);

    auto state =
        std::make_unique<PostBuildHookState>(logger, workerSettings.postBuildHook.get(), store.printStorePath(drvPath));

    Pipe outPipe;
    outPipe.create();

    auto hook = workerSettings.postBuildHook.get();

    OsStringMap hookEnvironment = getEnvOs();

    hookEnvironment[OS_STR("DRV_PATH")] = string_to_os_string(store.printStorePath(drvPath));
    hookEnvironment[OS_STR("OUT_PATHS")] =
        string_to_os_string(chomp(concatStringsSep(" ", store.printStorePathSet(outputPaths))));
    hookEnvironment[OS_STR("NIX_CONFIG")] = string_to_os_string(globalConfig.toKeyValue());

    AutoCloseFD nullFD = openNullFD();
#ifdef _WIN32
    windows::setHandleInheritability(nullFD.get(), true);
#endif

    state->pid = spawnProgram(
        {
            .program = std::filesystem::path(hook),
            .lookupPath = true,
            .environment = hookEnvironment,
        },
        std::to_array<FdRedirection>({
            {.from = nullFD.get(), .to = FdRedirection::stdInput},
            {.from = outPipe.writeSide.get(), .to = FdRedirection::stdOut},
            {.from = FdRedirection::stdOut, .to = FdRedirection::stdError},
        }));

    outPipe.writeSide.close();
    out = outPipe.readSide;
    /* TODO: Pray to dear lord that writing the log won't block.
       We should make logging asynchronous too. */
    co_await out.drainInto(*state->sink);
    state->complete();
}

asio::awaitable<void> buildBasicDerivation(
    BuildingGoalContext & goal,
    StorePath drvPath,
    ref<const BasicDerivation> drv,
    BuildMode buildMode,
    std::unique_ptr<MaintainCount<uint64_t>> mcExpectedBuilds)
{
    using namespace derivation_building_goal;

    auto & worker = goal.worker;

    /* The statistics of the build (e.g. its start time and CPU time),
       recorded as the build goes. */
    BuildTimings timings;

    /* Counts this goal among the running builds while it builds. */
    std::unique_ptr<MaintainCount<uint64_t>> mcRunningBuilds;

    auto result = co_await tryToBuild(goal, drvPath, drv, buildMode, mcRunningBuilds, timings);

    mcRunningBuilds.reset();
    mcExpectedBuilds.reset();

    std::visit(
        overloaded{
            [&](const BuildResult::Success & success) {
                if (success.status == BuildResult::Success::Built)
                    worker.doneBuilds++;
            },
            [&](const BuildResult::Failure & failure) {
                worker.exitStatusFlags.updateFromStatus(failure.status);
                if (failure.status != BuildResult::Failure::DependencyFailed)
                    worker.failedBuilds++;
            },
        },
        result);

    worker.updateProgress();

    /* Complete the goal of each output not completed already (as it was
       submitted, see `buildLocally`), with the result of the build. */
    for (auto & [outputName, _] : drv->outputs) {
        /* Keep the statistics of the build (e.g. its start time and CPU
           time) that were recorded in `timings`. */
        BuildResult forOutput{
            .inner = result,
            .timings = timings,
        };
        /* The builder gives us info for this output, but also for other
           outputs. Filter down to just this one so as not to leak info on
           unrelated things. */
        if (auto * success = forOutput.tryGetSuccess())
            std::erase_if(success->builtOutputs, [&](auto & o) { return o.first != outputName; });
        goal.complete(outputName, std::move(forOutput));
    }
}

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
static asio::awaitable<void> readBuilderLog(
    AutoCloseStreamFD & stream,
    ChildTimeouts * timeouts,
    uint64_t maxLogSize,
    BuildLog & buildLog,
    LogFile & logFile,
    fun<BuildError()> logLimitExceeded)
{
    std::array<char, 4096> buf;
    uint64_t logSize = 0;
    while (auto n = co_await readChild(stream, asio::buffer(buf), timeouts)) {
        std::string_view data(buf.data(), n);
        logSize += n;
        if (maxLogSize && logSize > maxLogSize)
            throw logLimitExceeded();
        buildLog(data);
        if (logFile.sink)
            (*logFile.sink)(data);
    }
}

struct LocalBuildRejection
{
    bool maxJobsZero = false;

    struct NoLocalStore
    {};

    /**
     * We have a local store, but we don't have an external derivation builder (which is fine), if we did, it'd be
     * fine because we would not care about platforms and features then. Since we don't, we either have the wrong
     * platform, or we are missing some system features.
     */
    struct WrongLocalStore
    {
        template<typename T>
        struct Pair
        {
            T derivation;
            T localStore;
        };

        std::optional<Pair<std::string>> badPlatform;
        std::optional<Pair<StringSet>> missingFeatures;
    };

    std::variant<NoLocalStore, WrongLocalStore> rejection;
};

static BuildError reject(const LocalBuildRejection & rejection, std::string_view thingCannotBuild)
{
    if (std::get_if<LocalBuildRejection::NoLocalStore>(&rejection.rejection))
        return BuildError(
            BuildResult::Failure::InputRejected,
            "Unable to build with a primary store that isn't a local store; "
            "either pass a different '--store' or enable remote builds.\n\n"
            "For more information check 'man nix.conf' and search for '/machines'.");

    auto & wrongStore = std::get<LocalBuildRejection::WrongLocalStore>(rejection.rejection);

    std::string msg = fmt("Cannot build '%s'.", Magenta(thingCannotBuild));

    if (rejection.maxJobsZero)
        msg += "\nReason: " ANSI_RED "local builds are disabled" ANSI_NORMAL
               " (max-jobs = 0)"
               "\nHint: set 'max-jobs' to a non-zero value to enable local builds, "
               "or configure remote builders via 'builders'";

    if (wrongStore.badPlatform)
        msg +=
            fmt("\nReason: " ANSI_RED "platform mismatch" ANSI_NORMAL
                "\nRequired system: '%s'"
                "\nCurrent system: '%s'",
                Magenta(wrongStore.badPlatform->derivation),
                Magenta(wrongStore.badPlatform->localStore));

    if (wrongStore.missingFeatures)
        msg +=
            fmt("\nReason: " ANSI_RED "missing system features" ANSI_NORMAL
                "\nRequired features: {%s}"
                "\nAvailable features: {%s}",
                concatStringsSep(", ", wrongStore.missingFeatures->derivation),
                concatStringsSep<StringSet>(", ", wrongStore.missingFeatures->localStore));

    if (wrongStore.badPlatform || wrongStore.missingFeatures) {
        // since aarch64-darwin has Rosetta 2, this user can actually run x86_64-darwin on their
        // hardware - we should tell them to run the command to install Rosetta
        if (wrongStore.badPlatform && wrongStore.badPlatform->derivation == "x86_64-darwin"
            && wrongStore.badPlatform->localStore == "aarch64-darwin")
            msg +=
                fmt("\nNote: run `%s` to run programs for x86_64-darwin",
                    Magenta("/usr/sbin/softwareupdate --install-rosetta && launchctl stop org.nixos.nix-daemon"));
    }

    return BuildError(BuildResult::Failure::InputRejected, std::move(msg));
}

namespace derivation_building_goal {

/**
 * The precondition of building: every input is present in the store.
 * Obtaining missing ones (copying them from the eval store, realising
 * the outputs they came from, or substituting them) is for whoever
 * builds to do first.
 */
static void assertInputsPresent(Worker & worker, const BasicDerivation & drv)
{
    for (auto & i : drv.inputs)
        assert(worker.store.isValidPath(i));
}

/* At least one of the output paths could not be
   produced using a substitute.  So we have to build instead. */
static asio::awaitable<Outcome> tryToBuild(
    BuildingGoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    std::unique_ptr<MaintainCount<uint64_t>> & mcRunningBuilds,
    BuildTimings & timings)
{
    auto & worker = goal.worker;

    assertInputsPresent(worker, *drv);

    /* Gather information necessary for computing the closure and/or
       running the build hook. */

    /* Determine the full set of input paths. */

    StorePathSet inputPaths;
    worker.store.computeFSClosure(drv->inputs, inputPaths);

    debug("added input paths %s", concatMapStringsSep(", ", inputPaths, [&](auto & p) {
              return "'" + worker.store.printStorePath(p) + "'";
          }));

    /* Okay, try to build.  Note that here we don't wait for a build
       slot to become available, since we don't need one if there is a
       build hook. */

    auto drvOptions = [&] {
        try {
            return derivation::optionsFromStructuredAttrs(worker.store, drv->env, get(drv->structuredAttrs));
        } catch (Error & e) {
            e.addTrace({}, "while parsing derivation '%s'", worker.store.printStorePath(drvPath));
            throw;
        }
    }();

    std::map<std::string, InitialOutput> initialOutputs;

    /* Recheck at this point. In particular, whereas before we were
       given this information by the downstream goal, that cannot happen
       anymore if the downstream goal only cares about one output, but
       we care about all outputs. */
    for (auto & [outputName, _] : drv->outputs) {
        InitialOutput v;

        /* TODO we might want to also allow randomizing the paths
           for regular CA derivations, e.g. for sake of checking
           determinism. */
        if (type(*drv).isImpure()) {
            v.known = InitialOutputStatus{
                .path = StorePath::random(outputPathName(drv->name, outputName)),
                .status = PathStatus::Absent,
            };
        }

        initialOutputs.insert({
            outputName,
            std::move(v),
        });
    }
    checkPathValidity(worker, drvPath, drv, buildMode, initialOutputs);

    auto localBuildResult = [&]() -> std::variant<LocalBuildCapability, LocalBuildRejection> {
        bool maxJobsZero = worker.settings.maxBuildJobs.get() == 0;

        auto * localStoreP = dynamic_cast<LocalStore *>(&worker.store);
        if (!localStoreP)
            return LocalBuildRejection{.maxJobsZero = maxJobsZero, .rejection = LocalBuildRejection::NoLocalStore{}};

        /**
         * Now that we've decided we can't / won't do a remote build, check
         * that we can in fact build locally. First see if there is an
         * external builder for a "semi-local build". If there is, prefer to
         * use that. If there is not, then check if we can do a "true" local
         * build.
         */
        auto * ext = settings.getLocalSettings().findExternalDerivationBuilderIfSupported(*drv);

        if (ext)
            return LocalBuildCapability{*localStoreP, ext};

        using WrongLocalStore = LocalBuildRejection::WrongLocalStore;

        WrongLocalStore wrongStore;

        if (drv->platform != settings.thisSystem.get() && !settings.extraPlatforms.get().count(drv->platform)
            && !drv->isBuiltin())
            wrongStore.badPlatform = WrongLocalStore::Pair<std::string>{drv->platform, settings.thisSystem.get()};

        {
            auto required = drvOptions.getRequiredSystemFeatures(*drv);
            auto & available = worker.store.config.systemFeatures.get();
            if (std::ranges::any_of(required, [&](const std::string & f) { return !available.count(f); }))
                wrongStore.missingFeatures = WrongLocalStore::Pair<StringSet>{required, available};
        }

        if (maxJobsZero || wrongStore.badPlatform || wrongStore.missingFeatures)
            return LocalBuildRejection{.maxJobsZero = maxJobsZero, .rejection = std::move(wrongStore)};

        return LocalBuildCapability{*localStoreP, ext};
    }();

    /* A local build slot, kept across retries of the loop below so that
       waiting for one does not turn into a livelock with other goals. */
    std::optional<AsyncSemaphore::Handle> buildSlot;
    /* Not to be released with this frame, though; see `addFinalizer`. */
    Finally keepSlot([&]() {
        if (buildSlot)
            goal.addFinalizer([slot = std::move(buildSlot)]() mutable { slot.reset(); });
    });

    auto acquireResources = [&](PathLocks & outputLocks) -> asio::awaitable<bool> {
        goal.trace("trying to build");

        /**
         * Output paths to acquire locks on, if known a priori.
         *
         * The locks are automatically released when the caller's `PathLocks` goes
         * out of scope, including on exception unwinding.  If we can't acquire the lock, then
         * continue; hopefully some other goal can start a build, and if not, the
         * main loop will sleep a few seconds and then retry this goal.
         */
        std::set<std::filesystem::path> lockFiles;
        /* FIXME: Should lock something like the drv itself so we don't build same
           CA drv concurrently */
        if (auto * localStore = dynamic_cast<LocalStore *>(&worker.store)) {
            /* If we aren't a local store, we might need to use the local store as
               a build remote, but that would cause a deadlock. */
            /* FIXME: Make it so we can use ourselves as a build remote even if we
               are the local store (separate locking for building vs scheduling? */
            /* FIXME: find some way to lock for scheduling for the other stores so
               a forking daemon with --store still won't farm out redundant builds.
               */
            for (auto & i : outputsAndOptPaths(*drv, worker.store)) {
                if (i.second.second)
                    lockFiles.insert(localStore->toRealPath(*i.second.second));
                else {
                    auto lockPath = localStore->toRealPath(drvPath);
                    lockPath += "." + i.first;
                    lockFiles.insert(std::move(lockPath));
                }
            }
        }

        if (!outputLocks.lockPaths(lockFiles, "", false)) {
            Activity act(
                *logger,
                lvlWarn,
                actBuildWaiting,
                fmt("waiting for lock on %s",
                    Magenta(concatMapStringsSep(", ", lockFiles, [](auto & p) { return "'" + p.string() + "'"; }))));

            /* Wait then try locking again, repeat until success (returned
               boolean is true). */
            do {
                co_await goal.waitForAWhile();
            } while (!outputLocks.lockPaths(lockFiles, "", false));
        }

        /* Now check again whether the outputs are valid.  This is because
           another process may have started building in parallel.  After
           it has finished and released the locks, we can (and should)
           reuse its results.  (Strictly speaking the first check can be
           omitted, but that would be less efficient.)  Note that since we
           now hold the locks on the output paths, no other process can
           build this derivation, so no further checks are necessary. */
        auto [allValid, validOutputs] = checkPathValidity(worker, drvPath, drv, buildMode, initialOutputs);

        if (buildMode != bmCheck && allValid) {
            debug("skipping build of derivation '%s', someone beat us to it", worker.store.printStorePath(drvPath));
            outputLocks.setDeletion(true);
            outputLocks.unlock();
            co_return true;
        }

        /* If any of the outputs already exist but are not valid, delete
           them. */
        if (auto * localStore = dynamic_cast<LocalFSStore *>(&worker.store)) {
            for (auto & [_, status] : initialOutputs) {
                if (!status.known || status.known->isValid())
                    continue;
                auto storePath = status.known->path;
                debug("removing invalid path '%s'", worker.store.printStorePath(status.known->path));
                deletePath(localStore->toRealPath(storePath));
            }
        }

        co_return false;
    };

    auto tryHookLoop = [&]() -> asio::awaitable<std::optional<Outcome>> {
        {
            PathLocks outputLocks;
            if (co_await acquireResources(outputLocks))
                co_return Outcome{BuildResult::Success{
                    .status = BuildResult::Success::AlreadyValid,
                    .builtOutputs = checkPathValidity(worker, drvPath, drv, buildMode, initialOutputs).second,
                }};

            switch (
                tryBuildHook(worker, drvPath, drv, drvOptions, buildSlot || worker.buildSemaphore.canAcquireNow())) {
            case rpAccept:
                /* Yes, it has started doing so.  Wait until we get
                   EOF from the hook. The local build slot, if any, is
                   not needed for a remote build. */
                buildSlot.reset();
                co_return co_await buildWithHook(
                    goal,
                    drvPath,
                    drv,
                    buildMode,
                    mcRunningBuilds,
                    timings,
                    inputPaths,
                    initialOutputs,
                    std::move(outputLocks));
            case rpDecline:
                // We should do it ourselves.
                co_return std::nullopt;
            case rpPostpone:
                /* Not now; wait until at least one child finishes or
                   the wake-up timeout expires. */
                break;
            }
        }

        PathLocks outputLocks;
        bool valid = false;
        {
            // First attempt was postponed. Retry in a loop with an activity
            // that lives until accept or decline.
            Activity act(
                *logger,
                lvlWarn,
                actBuildWaiting,
                fmt("waiting for a machine to build '%s'", Magenta(worker.store.printStorePath(drvPath))));

            while (true) {
                co_await goal.waitForAWhile();
                valid = co_await acquireResources(outputLocks);
                if (valid)
                    break;

                switch (tryBuildHook(
                    worker, drvPath, drv, drvOptions, buildSlot || worker.buildSemaphore.canAcquireNow())) {
                case rpAccept:
                    /* Yes, it has started doing so.  Wait until we get
                       EOF from the hook. The local build slot, if any, is
                       not needed for a remote build. */
                    buildSlot.reset();
                    break;
                case rpPostpone:
                    /* Not now; wait until at least one child finishes or
                       the wake-up timeout expires. */
                    outputLocks.unlock();
                    continue;
                case rpDecline:
                    // We should do it ourselves.
                    co_return std::nullopt;
                }

                break;
            }
        }

        if (valid) {
            co_return Outcome{BuildResult::Success{
                .status = BuildResult::Success::AlreadyValid,
                .builtOutputs = checkPathValidity(worker, drvPath, drv, buildMode, initialOutputs).second,
            }};
        } else {
            co_return co_await buildWithHook(
                goal,
                drvPath,
                drv,
                buildMode,
                mcRunningBuilds,
                timings,
                inputPaths,
                initialOutputs,
                std::move(outputLocks));
        }
    };

    auto tryBuildLocally = [&]() -> asio::awaitable<std::optional<LocalBuildOutcome>> {
        if (auto * cap = std::get_if<LocalBuildCapability>(&localBuildResult)) {
            PathLocks outputLocks;
            if (co_await acquireResources(outputLocks))
                co_return Outcome{BuildResult::Success{
                    .status = BuildResult::Success::AlreadyValid,
                    .builtOutputs = checkPathValidity(worker, drvPath, drv, buildMode, initialOutputs).second,
                }};

            co_return co_await buildLocally(
                goal,
                drvPath,
                drv,
                buildMode,
                mcRunningBuilds,
                timings,
                *cap,
                inputPaths,
                initialOutputs,
                drvOptions,
                std::move(outputLocks),
                buildSlot);
        }

        co_return std::nullopt;
    };

    while (true) {
        std::optional<LocalBuildOutcome> local;

        if (buildMode != bmNormal) {
            // Check and repair modes operate on the state of this store specifically,
            // so they must always build locally.
            local = co_await tryBuildLocally();
        } else if (drvOptions.preferLocalBuild) {
            // Local is preferred, so try it first. If it's not available, fall back to the hook.
            local = co_await tryBuildLocally();
            if (!local)
                if (auto result = co_await tryHookLoop())
                    co_return std::move(*result);
        } else {
            // Default preference is a remote build: they tend to be faster and preserve local
            // resources for other tasks. Fall back to local if no remote is available.
            if (auto result = co_await tryHookLoop())
                co_return std::move(*result);
            local = co_await tryBuildLocally();
        }

        if (!local)
            break;
        if (auto * result = std::get_if<Outcome>(&*local))
            co_return std::move(*result);
    }

    std::string storePath = worker.store.printStorePath(drvPath);
    auto * rejection = std::get_if<LocalBuildRejection>(&localBuildResult);
    assert(rejection);
    co_return reject(*rejection, storePath);
}

static asio::awaitable<Outcome> buildWithHook(
    GoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    std::unique_ptr<MaintainCount<uint64_t>> & mcRunningBuilds,
    BuildTimings & timings,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    PathLocks outputLocks)
{
    auto & worker = goal.worker;

#ifdef _WIN32 // TODO enable build hook on Windows
    unreachable();
#else
    auto ex = co_await asio::this_coro::executor;

    AutoCloseStreamFD fromHook(ex);
    AutoCloseStreamFD builderOut(ex);

    std::unique_ptr<HookInstance> hook = std::move(worker.hook);

    std::string machineName = [&hook]() {
        try {
            return readLine(hook->fromHook.readSide.get());
        } catch (Error & e) {
            e.addTrace({}, "while reading the machine name from the build hook");
            throw;
        }
    }();

    CommonProto::WriteConn conn{hook->sink};

    /* Tell the hook all the inputs that have to be copied to the
       remote system. */
    CommonProto::write(worker.store, conn, inputPaths);

    /* Tell the hooks the missing outputs that have to be copied back
       from the remote system. */
    {
        StringSet missingOutputs;
        for (auto & [outputName, status] : initialOutputs) {
            // XXX: Does this include known CA outputs?
            if (buildMode != bmCheck && status.known && status.known->isValid())
                continue;
            missingOutputs.insert(outputName);
        }
        CommonProto::write(worker.store, conn, missingOutputs);
    }

    hook->sink = FdSink();
    hook->toHook.writeSide.close();

    fromHook = hook->fromHook.readSide;
    builderOut = hook->builderOut.readSide;

    /* Create the log file and pipe. */
    std::unique_ptr<LogFile> logFile = std::make_unique<LogFile>(worker.store, drvPath, settings.getLogFileSettings());

    timings.startTime = time(nullptr); // inexact

    auto msg =
        fmt(buildMode == bmRepair  ? "repairing outputs of '%s'"_fmt
            : buildMode == bmCheck ? "checking outputs of '%s'"_fmt
                                   : "building '%s'"_fmt,
            worker.store.printStorePath(drvPath));
    msg += fmt(" on '%s'", machineName);

    std::unique_ptr<BuildLog> buildLog = std::make_unique<BuildLog>(
        worker.settings.logLines,
        std::make_unique<Activity>(
            *logger,
            lvlInfo,
            actBuild,
            msg,
            std::to_array<Logger::Field>({worker.store.printStorePath(drvPath), machineName, 1, 1})));
    mcRunningBuilds = std::make_unique<MaintainCount<uint64_t>>(worker.runningBuilds);
    worker.updateProgress();

    /* The hook's own messages. */
    auto readFromHook = [&]() -> asio::awaitable<void> {
        std::array<char, 4096> buf;
        std::string currentHookLine;
        while (auto n = co_await readChild(fromHook, asio::buffer(buf)))
            for (auto c : std::string_view(buf.data(), n))
                if (c == '\n') {
                    auto json = parseJSONMessage(currentHookLine, "the derivation builder");
                    if (json) {
                        auto s =
                            handleJSONLogMessage(*json, worker.act, hook->activities, "the derivation builder", true);
                        // ensure that logs from a builder using `ssh-ng://` as protocol
                        // are also available to `nix log`.
                        if (s && logFile->sink) {
                            const auto type = (*json)["type"];
                            const auto fields = (*json)["fields"];
                            if (type == resBuildLogLine) {
                                (*logFile->sink)((fields.size() > 0 ? fields[0].get<std::string>() : "") + "\n");
                            } else if (type == resSetPhase && !fields.is_null()) {
                                const auto phase = fields[0];
                                if (!phase.is_null()) {
                                    // nixpkgs' stdenv produces lines in the log to signal
                                    // phase changes.
                                    // We want to get the same lines in case of remote builds.
                                    // The format is:
                                    //   @nix { "action": "setPhase", "phase": "$curPhase" }
                                    const auto logLine =
                                        nlohmann::json::object({{"action", "setPhase"}, {"phase", phase}});
                                    (*logFile->sink)(
                                        "@nix " + logLine.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
                                        + "\n");
                                }
                            }
                        }
                    }
                    currentHookLine.clear();
                } else
                    currentHookLine += c;
    };

    auto readBuilderOut = readBuilderLog(
        builderOut, nullptr, worker.settings.maxLogSize, *buildLog, *logFile, [&] { return logLimitExceeded(goal); });

    auto [order, builderOutEx, fromHookEx] = co_await asio::make_parallel_group(
                                                 asio::co_spawn(ex, std::move(readBuilderOut), asio::deferred),
                                                 asio::co_spawn(ex, readFromHook(), asio::deferred))
                                                 .async_wait(asio::wait_for_one(), asio::use_awaitable);

    try {
        auto & first = order[0] == 0 ? builderOutEx : fromHookEx;
        auto & second = order[0] == 0 ? fromHookEx : builderOutEx;
        if (first)
            std::rethrow_exception(first);
        /* The other one is expected to have been cancelled. */
        if (second && !isCancellationException(second))
            std::rethrow_exception(second);
    } catch (BuildError & e) {
        hook.reset();
        co_return std::move(e);
    }

    buildLog->flush();

    goal.trace("hook build done");

    /* Since we got an EOF on the logger pipe, the builder is presumed
       to have terminated.  In fact, the builder could also have
       simply have closed its end of the pipe, so just to be sure,
       kill it. */
    int status = hook->pid.kill();

    debug("build hook for '%s' finished", worker.store.printStorePath(drvPath));

    timings.timesBuilt++;
    timings.stopTime = time(nullptr);

    /* Close the read side of the logger pipe. */
    builderOut.close();
    fromHook.close();

    /* Close the log file. */
    logFile.reset();

    /* Check the exit status. */
    if (!statusOk(status)) {
        auto e = fixupBuilderFailureErrorMessage(
            worker, drvPath, drv, {BuildResult::Failure::MiscFailure, status, ""}, *buildLog);

        outputLocks.unlock();

        /* TODO (once again) support fine-grained error codes, see issue #12641. */

        co_return std::move(e);
    }

    /* Compute the FS closure of the outputs and register them as
       being valid. */
    auto builtOutputs =
        /* When using a build hook, the build hook can register the output
           as valid (by doing `nix-store --import').  If so we don't have
           to do anything here.

           We can only early return when the outputs are known a priori. For
           floating content-addressing derivations this isn't the case.

           Aborts if any output is not valid or corrupt, and otherwise
           returns a 'SingleDrvOutputs' structure containing all outputs.
         */
        [&] {
            auto [allValid, validOutputs] = checkPathValidity(worker, drvPath, drv, buildMode, initialOutputs);
            if (!allValid)
                throw Error("some outputs are unexpectedly invalid");
            return validOutputs;
        }();

    StorePathSet outputPaths;
    for (auto & [_, output] : builtOutputs)
        outputPaths.insert(output.outPath);

    if (worker.settings.postBuildHook.get() != "")
        co_await runPostBuildHook(worker.settings, worker.store, *logger, drvPath, outputPaths);

    /* It is now safe to delete the lock files, since all future
       lockers will see that the output paths are valid; they will
       not create new lock files with the same names as the old
       (unlinked) lock files. */
    outputLocks.setDeletion(true);
    outputLocks.unlock();

    co_return BuildResult::Success{
        .status = BuildResult::Success::Built,
        .builtOutputs = std::move(builtOutputs),
    };
#endif
}

static asio::awaitable<LocalBuildOutcome> buildLocally(
    BuildingGoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    std::unique_ptr<MaintainCount<uint64_t>> & mcRunningBuilds,
    BuildTimings & timings,
    LocalBuildCapability localBuildCap,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    const DerivationOptions<StorePath> & drvOptions,
    PathLocks outputLocks,
    std::optional<AsyncSemaphore::Handle> & buildSlot)
{
    auto & worker = goal.worker;

    std::unique_ptr<BuildLog> buildLog;
    std::unique_ptr<LogFile> logFile;

    auto openLogFile = [&]() {
        logFile = std::make_unique<LogFile>(worker.store, drvPath, settings.getLogFileSettings());
    };

    auto closeLogFile = [&]() { logFile.reset(); };

    auto started = [&]() {
        auto msg =
            fmt(buildMode == bmRepair  ? "repairing outputs of '%s'"_fmt
                : buildMode == bmCheck ? "checking outputs of '%s'"_fmt
                                       : "building '%s'"_fmt,
                worker.store.printStorePath(drvPath));
        buildLog = std::make_unique<BuildLog>(
            worker.settings.logLines,
            std::make_unique<Activity>(
                *logger,
                lvlInfo,
                actBuild,
                msg,
                std::to_array<Logger::Field>({worker.store.printStorePath(drvPath), "", 1, 1})));
        mcRunningBuilds = std::make_unique<MaintainCount<uint64_t>>(worker.runningBuilds);
        worker.updateProgress();
    };

    std::unique_ptr<Activity> actLock;

    /* The builder's standard output/error, which `startBuild` hands
       over to us. Declared before `builder` so that it outlives it:
       destroying the builder kills the child, and that should happen
       while the child's output still has somewhere to go. */
    AutoCloseStreamFD builderOut(co_await asio::this_coro::executor);

    DerivationBuilderUnique builder;

    /* The outputs a `builder-rpc-v0` builder has submitted, shared with
       its callbacks. */
    auto submitted = std::make_shared<Sync<OutputPathMap>>();

    // Will continue here while waiting for a build user below
    while (true) {

        if (!buildSlot)
            buildSlot = worker.buildSemaphore.tryAcquire();
        if (!buildSlot) {
            if (worker.settings.maxBuildJobs == 0U) {
                if (Machine::parseConfig({nix::settings.thisSystem}, worker.settings.builders).empty())
                    throw Error(
                        "Unable to start any build; either increase '--max-jobs' or enable remote builds.\n"
                        "\n"
                        "For more information run 'man nix.conf' and search for '/machines'.");
                else
                    throw Error(
                        "Unable to start any build; remote machines may not have all required system features.\n"
                        "\n"
                        "For more information run 'man nix.conf' and search for '/machines'.");
            }
            outputLocks.unlock();
            /* Wait for a slot to open up, then start over so that a build
               hook gets another chance before we build locally. We keep
               the slot while retrying. */
            buildSlot = co_await worker.buildSemaphore.asyncAcquire();
            co_return NeedsSlot{};
        }

        if (!builder) {
            /**
             * Local implementation of these virtual methods, consider
             * this just a record of lambdas.
             */
            struct DerivationBuildingGoalCallbacks : DerivationBuilderCallbacks,
                                                     std::enable_shared_from_this<DerivationBuildingGoalCallbacks>
            {
                BuildingGoalContext & goal;
                fun<void()> openLogFileFn;
                fun<void()> closeLogFileFn;

                /**
                 * The builder and the store it builds in, for checking
                 * the outputs it submits (`builder-rpc-v0`). The builder
                 * is set once it exists, before it starts.
                 */
                DerivationBuilder * builder = nullptr;
                LocalStore & localStore;

                /**
                 * The outputs the builder has submitted so far, each
                 * already checked and registered. Filled from daemon
                 * connection threads.
                 */
                std::shared_ptr<Sync<OutputPathMap>> submitted;

                /**
                 * The worker's executor, where the goal lives.
                 */
                asio::any_io_executor ex;

                DerivationBuildingGoalCallbacks(
                    BuildingGoalContext & goal,
                    fun<void()> openLogFileFn,
                    fun<void()> closeLogFileFn,
                    LocalStore & localStore,
                    std::shared_ptr<Sync<OutputPathMap>> submitted,
                    asio::any_io_executor ex)
                    : goal{goal}
                    , openLogFileFn{std::move(openLogFileFn)}
                    , closeLogFileFn{std::move(closeLogFileFn)}
                    , localStore{localStore}
                    , submitted{std::move(submitted)}
                    , ex{std::move(ex)}
                {
                }

                ~DerivationBuildingGoalCallbacks() override = default;

                void openLogFile() override
                {
                    openLogFileFn();
                }

                void closeLogFile() override
                {
                    closeLogFileFn();
                }

                void outputSubmitted(const OutputName & outputName, const StorePath & path) override
                {
                    builder->checkSubmittedOutput(localStore, outputName, path);
                    submitted->lock()->insert_or_assign(outputName, path);

                    /* Whoever needs only this output can go on now, rather
                       than waiting for the rest of the build. We are on a
                       daemon connection thread, while the goal lives on the
                       worker's executor. */
                    asio::post(ex, [weak = weak_from_this(), outputName, path] {
                        if (auto self = weak.lock())
                            self->goal.complete(
                                outputName,
                                BuildResult{
                                    .inner = BuildResult::Success{
                                        .status = BuildResult::Success::Built,
                                        .builtOutputs = {{outputName, {.outPath = path}}},
                                    },
                                });
                    });
                }

                void processDaemonConnection(
                    ref<Store> store,
                    FdSource && from,
                    FdSink && to,
                    RestrictionContext & context,
                    daemon::RecursiveFlag recursiveFlag) override
                {
                    /**
                     * TODO: We create a fresh Worker here because the
                     * parent Worker is blocked waiting for the current
                     * build to finish, so we can't reuse it from a
                     * daemon thread. Ideally we should reuse the same
                     * Worker to share scheduling state.
                     */
                    Worker freshWorker{goal.worker.store, goal.worker.evalStore};
                    auto builder = makeRestrictedBuilder(freshWorker, context);
                    daemon::processConnection(
                        store, std::move(from), std::move(to), NotTrusted, recursiveFlag, builder.get_ptr());
                }
            };

            decltype(DerivationBuilderParams::defaultPathsInChroot) defaultPathsInChroot =
                localBuildCap.localStore.config->getLocalSettings().sandboxPaths.get();
            DesugaredEnv desugaredEnv;

            /* Add the closure of store paths to the chroot. */
            StorePathSet closure;
            for (auto & i : defaultPathsInChroot)
                try {
                    if (worker.store.isInStore(i.second.source.string()))
                        worker.store.computeFSClosure(
                            worker.store.toStorePath(i.second.source.string()).first, closure);
                } catch (InvalidPath & e) {
                } catch (Error & e) {
                    e.addTrace({}, "while processing sandbox path %s", PathFmt(i.second.source));
                    throw;
                }
            for (auto & i : closure) {
                auto p = worker.store.printStorePath(i);
                defaultPathsInChroot.insert_or_assign(p, ChrootPath{.source = p});
            }

            try {
                desugaredEnv = DesugaredEnv::create(worker.store, *drv, drvOptions, inputPaths);
            } catch (BuildError & e) {
                outputLocks.unlock();
                /* XXX: Slicing! */
                co_return std::move(e);
            }

            DerivationBuilderParams params{
                .drvPath = drvPath,
                .timings = timings,
                .drv = *drv,
                .drvOptions = drvOptions,
                .inputPaths = inputPaths,
                .initialOutputs = initialOutputs,
                .buildMode = buildMode,
                .defaultPathsInChroot = std::move(defaultPathsInChroot),
                .systemFeatures = worker.store.config.systemFeatures.get(),
                .desugaredEnv = std::move(desugaredEnv),
            };

            auto callbacks = std::make_shared<DerivationBuildingGoalCallbacks>(
                goal, openLogFile, closeLogFile, localBuildCap.localStore, submitted, co_await asio::this_coro::executor);

            /* If we have to wait and retry (see below), then `builder` will
               already be created, so we don't need to create it again. */
            builder = localBuildCap.externalBuilder
                          ?
#ifdef _WIN32
                          /* No external-builder support on Windows yet. */
                          throw UnimplementedError("external builders are not yet supported on Windows")
#else
                          makeExternalDerivationBuilder(
                              makeBuildingStoreFromLocalStore(localBuildCap.localStore),
                              callbacks,
                              std::move(params),
                              *localBuildCap.externalBuilder)
#endif
                          : makeDerivationBuilder(
                                makeBuildingStoreFromLocalStore(localBuildCap.localStore),
                                callbacks,
                                std::move(params));
            callbacks->builder = builder.get();
        }

        auto builderOutFd = builder->startBuild();
        if (!builderOutFd) {
            if (!actLock)
                actLock = std::make_unique<Activity>(
                    *logger,
                    lvlWarn,
                    actBuildWaiting,
                    fmt("waiting for a free build user ID for '%s'", Magenta(worker.store.printStorePath(drvPath))));
            co_await goal.waitForAWhile();
            continue;
        }

        builderOut = builderOutFd;

        break;
    }

    actLock.reset();

    ChildTimeouts timeouts(
        co_await asio::this_coro::executor,
        std::chrono::seconds(worker.settings.maxSilentTime.get()),
        std::chrono::seconds(worker.settings.buildTimeout.get()));

    started();

    try {
        co_await readBuilderLog(builderOut, &timeouts, worker.settings.maxLogSize, *buildLog, *logFile, [&] {
            return logLimitExceeded(goal);
        });
    } catch (BuildError & e) {
        builder->killChild();
        /* XXX: Slicing! */
        co_return std::move(e);
    }

    buildLog->flush();

    goal.trace("build done");

    auto [status, diskFull] = builder->unprepareBuild();

    /* The child is gone now, so nothing more can come out of it. */
    builderOut.close();

    /* Check the exit status. */
    if (!statusOk(status)) {
        builder->cleanupBuild(false);
        builder.reset();
        outputLocks.unlock();
        co_return fixupBuilderFailureErrorMessage(
            worker,
            drvPath,
            drv,
            {
                !derivation::type(*drv).isSandboxed() || diskFull ? BuildResult::Failure::TransientFailure
                                                                  : BuildResult::Failure::PermanentFailure,
                status,
                diskFull ? "\nnote: build failure may have been caused by lack of free disk space" : "",
            },
            *buildLog);
    }

    SingleDrvOutputs builtOutputs;
    try {
        if (drvOptions.getRequiredSystemFeatures(*drv).count(std::string{drvFeatureBuilderRpcV0})) {
            /* The builder checked and registered each submission as it
               arrived, so all that is left is making sure every output
               was submitted. */
            auto submittedOutputs = *submitted->readLock();
            for (auto & [outputName, output] : drv->outputs) {
                auto * outputPath = get(submittedOutputs, outputName);
                if (!outputPath)
                    throw BuildError(
                        BuildResult::Failure::OutputRejected,
                        "builder for '%s' failed to submit output path for '%s'",
                        worker.store.printStorePath(drvPath),
                        outputName);
                builtOutputs.emplace(outputName, build_trace::Value{.outPath = *outputPath});
            }
        } else
            /* Compute the FS closure of the outputs and register them as
               being valid. */
            builtOutputs = builder->registerOutputs(localBuildCap.localStore);
        builder->cleanupBuild(true);
    } catch (BuilderFailureError & e) {
        builder.reset();
        outputLocks.unlock();
        co_return fixupBuilderFailureErrorMessage(worker, drvPath, drv, std::move(e), *buildLog);
    } catch (BuildError & e) {
        builder.reset();
        outputLocks.unlock();
        /* XXX: Slicing! */
        co_return std::move(e);
    }
    {
        builder.reset();
        StorePathSet outputPaths;
        /* In the check case we install no store objects, and so
           `builtOutputs` is empty. However, per issue #14287, there is
           an expectation that the post-build hook is still executed.
           (This is useful for e.g. logging successful deterministic rebuilds.)

           In order to make that work, in the check case just load the
           (preexisting) infos from scratch, rather than relying on what
           `DerivationBuilder` returned to us. */
        for (auto & [_, output] : buildMode == bmCheck
                                      ? checkPathValidity(worker, drvPath, drv, buildMode, initialOutputs).second
                                      : builtOutputs) {
            // for sake of `bmRepair`
            worker.markContentsGood(output.outPath);
            outputPaths.insert(output.outPath);
        }

        if (worker.settings.postBuildHook.get() != "") {
#ifdef _WIN32
            throw UnimplementedError("the post-build hook is not yet supported on Windows");
#else
            co_await runPostBuildHook(worker.settings, worker.store, *logger, drvPath, outputPaths);
#endif
        }

        /* It is now safe to delete the lock files, since all future
           lockers will see that the output paths are valid; they will
           not create new lock files with the same names as the old
           (unlinked) lock files. */
        outputLocks.setDeletion(true);
        outputLocks.unlock();
        co_return BuildResult::Success{
            .status = BuildResult::Success::Built,
            .builtOutputs = std::move(builtOutputs),
        };
    }
}

static BuildError fixupBuilderFailureErrorMessage(
    Worker & worker,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuilderFailureError e,
    BuildLog & buildLog)
{
    auto msg =
        fmt("Cannot build '%s'.\n"
            "Reason: " ANSI_RED "builder %s" ANSI_NORMAL ".",
            Magenta(worker.store.printStorePath(drvPath)),
            statusToString(e.builderStatus));

    msg += showKnownOutputs(worker.store, *drv);

    auto & logTail = buildLog.getTail();
    if (!logger->isVerbose() && !logTail.empty()) {
        msg += fmt("\nLast %d log lines:\n", logTail.size());
        for (auto & line : logTail) {
            msg += "> ";
            msg += line;
            msg += "\n";
        }
        auto nixLogCommand = experimentalFeatureSettings.isEnabled(Xp::NixCommand) ? "nix log" : "nix-store -l";
        // The command is on a separate line for easy copying, such as with triple click.
        // This message will be indented elsewhere, so removing the indentation before the
        // command will not put it at the start of the line unfortunately.
        msg +=
            fmt("For full logs, run:\n  " ANSI_BOLD "%s %s" ANSI_NORMAL,
                nixLogCommand,
                worker.store.printStorePath(drvPath));
    }

    msg += e.extraMsgAfter;

    return BuildError{e.status, msg};
}

static HookReply tryBuildHook(
    Worker & worker,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    const DerivationOptions<StorePath> & drvOptions,
    bool canBuildLocally)
{
#ifdef _WIN32 // TODO enable build hook on Windows
    return rpDecline;
#else
    /* This should use `worker.evalStore`, but per #13179 the build hook
       doesn't work with eval store anyways. */
    if (worker.settings.buildHook.get().empty() || !worker.tryBuildHook || !worker.store.isValidPath(drvPath))
        return rpDecline;

    if (!worker.hook)
        worker.hook = std::make_unique<HookInstance>(
            worker.settings.buildHook, std::chrono::milliseconds(worker.settings.buildHookKillTimeout));

    try {

        /* Send the request to the hook. */
        worker.hook->sink << "try" << (canBuildLocally ? 1 : 0) << drv->platform << worker.store.printStorePath(drvPath)
                          << drvOptions.getRequiredSystemFeatures(*drv);
        worker.hook->sink.flush();

        /* Read the first line of input, which should be a word indicating
           whether the hook wishes to perform the build. */
        std::string reply;
        while (true) {
            auto s = [&]() {
                try {
                    return readLine(worker.hook->fromHook.readSide.get());
                } catch (Error & e) {
                    e.addTrace({}, "while reading the response from the build hook");
                    throw;
                }
            }();
            if (handleJSONLogMessage(s, worker.act, worker.hook->activities, "the build hook", true))
                ;
            else if (s.substr(0, 2) == "# ") {
                reply = s.substr(2);
                break;
            } else {
                s += "\n";
                writeToStderr(s);
            }
        }

        debug("hook reply is '%1%'", reply);

        if (reply == "decline")
            return rpDecline;
        else if (reply == "decline-permanently") {
            worker.tryBuildHook = false;
            worker.hook = 0;
            return rpDecline;
        } else if (reply == "postpone")
            return rpPostpone;
        else if (reply != "accept")
            throw Error("bad hook reply '%s'", reply);

    } catch (SystemError & e) {
        if (e.is(std::errc::broken_pipe)) {
            printError("build hook died unexpectedly: %s", chomp(drainFD(worker.hook->fromHook.readSide.get())));
            worker.hook = 0;
            return rpDecline;
        } else
            throw;
    }

    return rpAccept;
#endif
}
} // namespace derivation_building_goal

LogFile::LogFile(Store & store, const StorePath & drvPath, const LogFileSettings & logSettings)
{
    if (!logSettings.keepLog)
        return;

    auto baseName = std::string(baseNameOf(store.printStorePath(drvPath)));

    auto dir = store.config.getLogDir() / LocalFSStore::drvsLogDir / baseName.substr(0, 2);
    createDirs(dir);

    auto logFileName = dir / (baseName.substr(2) + (logSettings.compressLog ? ".bz2" : ""));

    fd = valueOr(
        openNewFileForWrite(
            logFileName,
            0666,
            {
                .truncateExisting = true,
                .followSymlinksOnTruncate = true, /* FIXME: Probably shouldn't follow symlinks. */
            }),
        NIX_THROW_NATIVE_SYS_ERROR_HANDLER("creating log file %1%", PathFmt(logFileName)));

    fileSink = std::make_shared<FdSink>(fd.get());

    if (logSettings.compressLog)
        sink = std::shared_ptr<CompressionSink>(makeCompressionSink(CompressionAlgo::bzip2, *fileSink));
    else
        sink = fileSink;
}

LogFile::~LogFile()
{
    try {
        auto sink2 = std::dynamic_pointer_cast<CompressionSink>(sink);
        if (sink2)
            sink2->finish();
        if (fileSink)
            fileSink->flush();
    } catch (...) {
        ignoreExceptionInDestructor();
    }
}

namespace derivation_building_goal {

static BuildError logLimitExceeded(GoalContext & goal)
{
    auto & worker = goal.worker;
    return BuildError(
        BuildResult::Failure::LogLimitExceeded,
        "%s killed after writing more than %d bytes of log output",
        goal.getName(),
        worker.settings.maxLogSize);
}

static std::map<std::string, std::optional<StorePath>>
queryPartialDerivationOutputMap(Worker & worker, const StorePath & drvPath, const ref<const BasicDerivation> & drv)
{
    assert(!type(*drv).isImpure());

    for (auto * drvStore : {&worker.evalStore, &worker.store})
        if (drvStore->isValidPath(drvPath))
            return worker.store.queryPartialDerivationOutputMap(drvPath, drvStore);

    /* In-memory derivation will naturally fall back on this case, where
       we do best-effort with static information. */
    std::map<std::string, std::optional<StorePath>> res;
    for (auto & [name, output] : drv->outputs)
        res.insert_or_assign(name, output.path(worker.store, drv->name, name));
    return res;
}

static std::pair<bool, SingleDrvOutputs> checkPathValidity(
    Worker & worker,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    std::map<std::string, InitialOutput> & initialOutputs)
{
    if (type(*drv).isImpure())
        return {false, {}};

    bool checkHash = buildMode == bmRepair;
    SingleDrvOutputs validOutputs;

    for (auto & i : queryPartialDerivationOutputMap(worker, drvPath, drv)) {
        auto initialOutput = get(initialOutputs, i.first);
        if (!initialOutput)
            // this is an invalid output, gets caught with (!wantedOutputsLeft.empty())
            continue;
        auto & info = *initialOutput;
        if (i.second) {
            auto outputPath = *i.second;
            info.known = {
                .path = outputPath,
                .status = !worker.store.isValidPath(outputPath)               ? PathStatus::Absent
                          : !checkHash || worker.pathContentsGood(outputPath) ? PathStatus::Valid
                                                                              : PathStatus::Corrupt,
            };
        }
        auto drvOutput = DrvOutput{drvPath, i.first};
        if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations)) {
            if (auto real = worker.store.queryRealisation(drvOutput)) {
                info.known = {
                    .path = real->outPath,
                    .status = worker.store.isValidPath(real->outPath) ? PathStatus::Valid : PathStatus::Absent,
                };
            } else if (info.known && info.known->isValid()) {
                // We know the output because it's a static output of the
                // derivation, and the output path is valid, but we don't have
                // its realisation stored (probably because it has been built
                // without the `ca-derivations` experimental flag).
                worker.store.registerDrvOutput(
                    Realisation{
                        .id = drvOutput,
                        .value =
                            {
                                .outPath = info.known->path,
                            },
                    },
                    NoCheckSigs);
            }
        }
        if (info.known && info.known->isValid())
            validOutputs.emplace(
                i.first,
                UnkeyedRealisation{
                    .outPath = info.known->path,
                });
    }

    bool allValid = true;
    for (auto & [_, status] : initialOutputs) {
        if (!status.known || !status.known->isValid()) {
            allValid = false;
            break;
        }
    }

    return {allValid, validOutputs};
}

} // namespace derivation_building_goal

} // namespace nix
