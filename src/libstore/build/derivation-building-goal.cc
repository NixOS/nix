#include "nix/store/build/derivation-building-goal.hh"
#include "nix/store/build/derivation-env-desugar.hh"
#include "nix/store/restricted-store.hh"
#include "nix/store/daemon.hh"
#include "nix/util/system-error.hh"
#ifndef _WIN32 // TODO enable build hook on Windows
#  include "nix/store/build/hook-instance.hh"
#  include "nix/store/build/derivation-builder.hh"
#  include "nix/store/build/remote-machine-build.hh"
#  include <boost/asio/spawn.hpp>
#  include <boost/asio/steady_timer.hpp>
#  include <boost/context/protected_fixedsize_stack.hpp>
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
#include <map>
#include <set>

#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <boost/asio/as_tuple.hpp>

#include "nix/util/strings.hh"

namespace nix {

DerivationBuildingGoal::DerivationBuildingGoal(
    const StorePath & drvPath, ref<const BasicDerivation> drv, Worker & worker, BuildMode buildMode)
    : Goal(worker, init())
    , drvPath(drvPath)
    , drv{std::move(drv)}
    , buildMode(buildMode)
{
    name = fmt("building derivation '%s'", worker.store.printStorePath(drvPath));
    trace("created");

    /* Prevent the .chroot directory from being
       garbage-collected. (See isActiveTempFile() in gc.cc.) */
    worker.store.addTempRoot(this->drvPath);
}

DerivationBuildingGoal::~DerivationBuildingGoal() = default;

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

    friend Goal::Co<size_t> readChild(AutoCloseStreamFD &, asio::mutable_buffer, ChildTimeouts *);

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
Goal::Co<size_t> readChild(AutoCloseStreamFD & stream, asio::mutable_buffer buf, ChildTimeouts * timeouts = nullptr)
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
static Goal::Co<void> runPostBuildHook(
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

Goal::Co<BuildResult> DerivationBuildingGoal::init()
{
    /* The statistics of the build (e.g. its start time and CPU time),
       recorded as the build goes. */
    BuildTimings timings;

    auto result = co_await tryToBuild(timings);

    mcRunningBuilds.reset();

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

    /* Keep the statistics of the build (e.g. its start time and CPU time) that were recorded in `timings`. */
    co_return BuildResult{
        .inner = std::move(result),
        .timings = std::move(timings),
    };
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
static Goal::Co<void> readBuilderLog(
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

Goal::Co<size_t> DerivationBuildingGoal::realiseInputs()
{
    Goals waitees;

    /* Copy the input sources from the eval store to the build
       store.

       Note that some inputs might not be in the eval store because they
       are (resolved) derivation outputs in a resolved derivation. */
    if (&worker.evalStore != &worker.store) {
        RealisedPath::Set inputSrcs;
        for (auto & i : drv->inputs)
            if (worker.evalStore.isValidPath(i))
                inputSrcs.insert(i);
        copyClosure(worker.evalStore, worker.store, inputSrcs);
    }

    for (auto & i : drv->inputs) {
        if (worker.store.isValidPath(i))
            continue;
        if (!worker.settings.useSubstitutes)
            throw Error(
                "dependency '%s' of '%s' does not exist, and substitution is disabled",
                worker.store.printStorePath(i),
                worker.store.printStorePath(drvPath));
        waitees.push_back(upcast_goal(worker.makeStoreObjectSubstitutionGoal(i)));
    }

    auto nrFailed = co_await await(std::move(waitees));

    trace("all inputs realised");

    co_return nrFailed;
}

/* At least one of the output paths could not be
   produced using a substitute.  So we have to build instead. */
Goal::Co<DerivationBuildingGoal::Result> DerivationBuildingGoal::tryToBuild(BuildTimings & timings)
{
    auto nrFailed = co_await realiseInputs();

    if (nrFailed != 0) {
        co_return dependenciesFailed(worker.store, drvPath, *drv, nrFailed);
    }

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
    checkPathValidity(initialOutputs);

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
            addFinalizer([slot = std::move(buildSlot)]() mutable { slot.reset(); });
    });

    auto acquireResources = [&](PathLocks & outputLocks) -> Goal::Co<bool> {
        trace("trying to build");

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
                co_await waitForAWhile();
            } while (!outputLocks.lockPaths(lockFiles, "", false));
        }

        /* Now check again whether the outputs are valid.  This is because
           another process may have started building in parallel.  After
           it has finished and released the locks, we can (and should)
           reuse its results.  (Strictly speaking the first check can be
           omitted, but that would be less efficient.)  Note that since we
           now hold the locks on the output paths, no other process can
           build this derivation, so no further checks are necessary. */
        auto [allValid, validOutputs] = checkPathValidity(initialOutputs);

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

    auto tryHookLoop = [&]() -> Goal::Co<std::optional<Result>> {
        auto buildRemote = [&](RemoteReply && reply, PathLocks outputLocks) -> Goal::Co<std::optional<Result>> {
#ifndef _WIN32
            if (reply.machine)
                co_return co_await buildRemotely(
                    timings, std::move(*reply.machine), drvOptions, inputPaths, initialOutputs, std::move(outputLocks));
#endif
            co_return co_await buildWithHook(
                timings, std::move(reply), inputPaths, initialOutputs, std::move(outputLocks));
        };

        /* An accepted build comes back unbuilt if no machine was reachable.
           Ask again at once, skipping those machines, as the hook would. */
        for (bool askAgain = true; askAgain;) {
            askAgain = false;
            PathLocks outputLocks;
            if (co_await acquireResources(outputLocks))
                co_return Result{BuildResult::Success{
                    .status = BuildResult::Success::AlreadyValid,
                    .builtOutputs = checkPathValidity(initialOutputs).second,
                }};

            auto reply = co_await tryRemoteBuilder(drvOptions, buildSlot.has_value());
            switch (reply.kind) {
            case rpAccept:
                /* The local build slot, if any, is not needed for a remote build. */
                buildSlot.reset();
                if (auto result = co_await buildRemote(std::move(reply), std::move(outputLocks)))
                    co_return result;
                askAgain = true;
                break;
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
        RemoteReply reply;
        {
            // First attempt was postponed. Retry in a loop with an activity
            // that lives until accept or decline.
            std::optional<Activity> act;
            bool postponed = true;

            while (true) {
                if (postponed) {
                    if (!act)
                        act.emplace(
                            *logger,
                            lvlWarn,
                            actBuildWaiting,
                            fmt("waiting for a machine to build '%s'", Magenta(worker.store.printStorePath(drvPath))));
                    co_await waitForAWhile();
                }
                valid = co_await acquireResources(outputLocks);
                if (valid)
                    break;

                reply = co_await tryRemoteBuilder(drvOptions, buildSlot.has_value());
                postponed = reply.kind == rpPostpone;
                switch (reply.kind) {
                case rpAccept:
                    /* The local build slot, if any, is not needed for a remote build. */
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

                act.reset();
                if (auto result = co_await buildRemote(std::move(reply), std::move(outputLocks)))
                    co_return result;
            }
        }

        assert(valid);
        co_return Result{BuildResult::Success{
            .status = BuildResult::Success::AlreadyValid,
            .builtOutputs = checkPathValidity(initialOutputs).second,
        }};
    };

    auto tryBuildLocally = [&]() -> Goal::Co<std::optional<LocalBuildOutcome>> {
        if (auto * cap = std::get_if<LocalBuildCapability>(&localBuildResult)) {
            PathLocks outputLocks;
            if (co_await acquireResources(outputLocks))
                co_return Result{BuildResult::Success{
                    .status = BuildResult::Success::AlreadyValid,
                    .builtOutputs = checkPathValidity(initialOutputs).second,
                }};

            co_return co_await buildLocally(
                timings, *cap, inputPaths, initialOutputs, drvOptions, std::move(outputLocks), buildSlot);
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
        if (auto * result = std::get_if<Result>(&*local))
            co_return std::move(*result);
    }

    std::string storePath = worker.store.printStorePath(drvPath);
    auto * rejection = std::get_if<LocalBuildRejection>(&localBuildResult);
    assert(rejection);
    co_return reject(*rejection, storePath);
}

Goal::Co<DerivationBuildingGoal::Result> DerivationBuildingGoal::buildWithHook(
    BuildTimings & timings,
    RemoteReply reply,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    PathLocks outputLocks)
{
#ifdef _WIN32 // TODO enable build hook on Windows
    unreachable();
#else
    auto ex = co_await asio::this_coro::executor;

    AutoCloseStreamFD fromHook(ex);
    AutoCloseStreamFD builderOut(ex);

    auto hook = std::move(reply.hook);
    assert(hook);
    auto machineName = std::move(reply.hookMachineName);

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
    auto readFromHook = [&]() -> Goal::Co<void> {
        std::array<char, 4096> buf;
        std::string currentHookLine = std::move(hook->partialLine);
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
        builderOut, nullptr, worker.settings.maxLogSize, *buildLog, *logFile, [&] { return logLimitExceeded(); });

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

    trace("hook build done");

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
        auto e = fixupBuilderFailureErrorMessage({BuildResult::Failure::MiscFailure, status, ""}, *buildLog);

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
            auto [allValid, validOutputs] = checkPathValidity(initialOutputs);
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

Goal::Co<DerivationBuildingGoal::LocalBuildOutcome> DerivationBuildingGoal::buildLocally(
    BuildTimings & timings,
    LocalBuildCapability localBuildCap,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    const DerivationOptions<StorePath> & drvOptions,
    PathLocks outputLocks,
    std::optional<AsyncSemaphore::Handle> & buildSlot)
{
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

    // Will continue here while waiting for a build user below
    while (true) {

        if (!buildSlot)
            buildSlot = worker.buildSemaphore.tryAcquire();
        if (!buildSlot) {
            if (worker.settings.maxBuildJobs == 0U) {
                if (worker.remoteMachines().empty())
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
            struct DerivationBuildingGoalCallbacks : DerivationBuilderCallbacks
            {
                DerivationBuildingGoal & goal;
                fun<void()> openLogFileFn;
                fun<void()> closeLogFileFn;

                DerivationBuildingGoalCallbacks(
                    DerivationBuildingGoal & goal, fun<void()> openLogFileFn, fun<void()> closeLogFileFn)
                    : goal{goal}
                    , openLogFileFn{std::move(openLogFileFn)}
                    , closeLogFileFn{std::move(closeLogFileFn)}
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
                              std::make_shared<DerivationBuildingGoalCallbacks>(*this, openLogFile, closeLogFile),
                              std::move(params),
                              *localBuildCap.externalBuilder)
#endif
                          : makeDerivationBuilder(
                                makeBuildingStoreFromLocalStore(localBuildCap.localStore),
                                std::make_shared<DerivationBuildingGoalCallbacks>(*this, openLogFile, closeLogFile),
                                std::move(params));
        }

        auto builderOutFd = builder->startBuild();
        if (!builderOutFd) {
            if (!actLock)
                actLock = std::make_unique<Activity>(
                    *logger,
                    lvlWarn,
                    actBuildWaiting,
                    fmt("waiting for a free build user ID for '%s'", Magenta(worker.store.printStorePath(drvPath))));
            co_await waitForAWhile();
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
        co_await readBuilderLog(
            builderOut, &timeouts, worker.settings.maxLogSize, *buildLog, *logFile, [&] { return logLimitExceeded(); });
    } catch (BuildError & e) {
        builder->killChild();
        /* XXX: Slicing! */
        co_return std::move(e);
    }

    buildLog->flush();

    trace("build done");

    auto [status, diskFull] = builder->unprepareBuild();

    /* The child is gone now, so nothing more can come out of it. */
    builderOut.close();

    /* Check the exit status. */
    if (!statusOk(status)) {
        builder->cleanupBuild(false);
        builder.reset();
        outputLocks.unlock();
        co_return fixupBuilderFailureErrorMessage(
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
        /* Compute the FS closure of the outputs and register them as
           being valid. With builder-rpc-v0 the builder already submitted
           the outputs, so check those instead. */
        builtOutputs = drvOptions.getRequiredSystemFeatures(*drv).count(std::string{drvFeatureBuilderRpcV0})
                           ? builder->checkSubmittedOutputs(localBuildCap.localStore)
                           : builder->registerOutputs(localBuildCap.localStore);
        builder->cleanupBuild(true);
    } catch (BuilderFailureError & e) {
        builder.reset();
        outputLocks.unlock();
        co_return fixupBuilderFailureErrorMessage(std::move(e), *buildLog);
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
        for (auto & [_, output] : buildMode == bmCheck ? checkPathValidity(initialOutputs).second : builtOutputs) {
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

BuildError DerivationBuildingGoal::fixupBuilderFailureErrorMessage(BuilderFailureError e, BuildLog & buildLog)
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

Goal::Co<DerivationBuildingGoal::RemoteReply>
DerivationBuildingGoal::tryBuildHook(const DerivationOptions<StorePath> & drvOptions, bool haveBuildSlot)
{
#ifdef _WIN32 // TODO enable build hook on Windows
    co_return RemoteReply{};
#else
    /* Wait before the checks below: the goal holding the hook may hear `decline-permanently`. */
    auto hookSlot = co_await worker.hookSemaphore.asyncAcquire();

    /* Also after the wait: the goals ahead of us may have taken the free slots. */
    bool canBuildLocally = haveBuildSlot || worker.buildSemaphore.canAcquireNow();

    /* This should use `worker.evalStore`, but per #13179 the build hook
       doesn't work with eval store anyways. */
    if (worker.settings.buildHook.get().empty() || !worker.tryBuildHook || !worker.store.isValidPath(drvPath))
        co_return RemoteReply{};

    std::unique_ptr<HookInstance> hook = std::move(worker.hook);
    if (!hook)
        hook = std::make_unique<HookInstance>(
            worker.settings.buildHook.isDefault() ? worker.settings.defaultBuildHook : worker.settings.buildHook.get(),
            std::chrono::milliseconds(worker.settings.buildHookKillTimeout));

    try {
        /* Send the request to the hook. */
        hook->sink << "try" << (canBuildLocally ? 1 : 0) << drv->platform << worker.store.printStorePath(drvPath)
                   << drvOptions.getRequiredSystemFeatures(*drv);
        hook->sink.flush();
    } catch (SystemError & e) {
        if (!e.is(std::errc::broken_pipe))
            throw;
        printError("build hook died unexpectedly: %s", chomp(drainFD(hook->fromHook.readSide.get(), {.block = false})));
        co_return RemoteReply{};
    }

    /* Read the first line of input, which should be a word indicating
       whether the hook wishes to perform the build, and after `accept`
       the machine's name. */
    std::optional<std::string> reply;
    std::optional<std::string> machineName;
    {
        /* Read without blocking the other goals. The hook gets its pipe back for the next question. */
        AutoCloseStreamFD fromHook(co_await asio::this_coro::executor);
        fromHook = hook->fromHook.readSide;
        Finally giveBack([&]() { hook->fromHook.readSide = AutoCloseFD{fromHook.release()}; });

        std::string line = std::move(hook->partialLine);
        std::array<char, 4096> buf;

        while (!reply || (*reply == "accept" && !machineName)) {
            size_t n;
            try {
                n = co_await readChild(fromHook, asio::buffer(buf));
                if (!n)
                    throw EndOfFile("unexpected EOF reading a line");
            } catch (Error & e) {
                e.addTrace({}, "while reading the response from the build hook");
                throw;
            }
            for (auto c : std::string_view(buf.data(), n)) {
                if (c != '\n') {
                    line += c;
                    continue;
                }
                if (reply && *reply == "accept" && !machineName)
                    machineName = line;
                else if (handleJSONLogMessage(line, worker.act, hook->activities, "the build hook", true))
                    ;
                else if (!reply && line.starts_with("# "))
                    reply = line.substr(2);
                else
                    writeToStderr(line + "\n");
                line.clear();
            }
        }

        hook->partialLine = std::move(line);
    }

    debug("hook reply is '%1%'", *reply);

    if (*reply == "decline" || *reply == "postpone") {
        worker.hook = std::move(hook);
        co_return RemoteReply{.kind = *reply == "decline" ? rpDecline : rpPostpone};
    }
    if (*reply == "decline-permanently") {
        worker.tryBuildHook = false;
        co_return RemoteReply{};
    }
    if (*reply != "accept")
        throw Error("bad hook reply '%s'", *reply);

    co_return RemoteReply{.kind = rpAccept, .hook = std::move(hook), .hookMachineName = std::move(*machineName)};
#endif
}

Goal::Co<DerivationBuildingGoal::RemoteReply>
DerivationBuildingGoal::tryRemoteBuilder(const DerivationOptions<StorePath> & drvOptions, bool haveBuildSlot)
{
#ifndef _WIN32
    /* Compare by value: `loadConfFile` resets `isOverridden()`. */
    if (worker.settings.buildHook.isDefault()) {
        auto reply = selectRemoteMachine(drvOptions, haveBuildSlot || worker.buildSemaphore.canAcquireNow());
        /* Any other machine would block the worker for the whole build. Free
           its slot first, or the hook would count it busy. */
        if (reply.machine && !machineRunsInProcess(*reply.machine->machine)) {
            reply.machine.reset();
            co_return co_await tryBuildHook(drvOptions, haveBuildSlot);
        }
        co_return reply;
    }
#endif
    co_return co_await tryBuildHook(drvOptions, haveBuildSlot);
}

#ifndef _WIN32
DerivationBuildingGoal::RemoteReply
DerivationBuildingGoal::selectRemoteMachine(const DerivationOptions<StorePath> & drvOptions, bool amWilling)
{
    if (worker.settings.buildHook.get().empty() || !worker.tryBuildHook || !worker.store.isValidPath(drvPath))
        return {rpDecline};

    auto & machines = worker.remoteMachines();
    if (machines.empty()) {
        worker.tryBuildHook = false;
        return {rpDecline};
    }

    auto & neededSystem = drv->platform;
    auto requiredFeatures = drvOptions.getRequiredSystemFeatures(*drv);

    auto maxBuildJobs = worker.settings.maxBuildJobs.get();
    bool couldBuildLocally =
        maxBuildJobs > 0
        && (neededSystem == settings.thisSystem.get() || settings.extraPlatforms.get().count(neededSystem) > 0)
        && std::ranges::all_of(requiredFeatures, [&](const std::string & feature) {
               return worker.store.config.systemFeatures.get().count(feature) != 0;
           });
    bool canBuildLocally = amWilling && couldBuildLocally;

    auto currentLoad = getCurrentLoadDir(worker.store);
    createDirs(currentLoad);

    auto selection = acquireMachineSlot(currentLoad, machines, neededSystem, requiredFeatures, *unreachableMachines);

    if (auto * noMachine = std::get_if<NoMachine>(&selection)) {
        if (*noMachine == NoMachine::AllBusy && !canBuildLocally)
            return {rpPostpone};
        printMsg(
            couldBuildLocally ? lvlChatty : lvlWarn,
            noMachineAvailableMessage(machines, drvPath.to_string(), neededSystem, requiredFeatures));
        return {rpDecline};
    }

    return {.kind = rpAccept, .machine = std::get<AcquiredMachine>(std::move(selection))};
}

namespace {

/**
 * Passes a remote build's messages on to `next`, and its log lines also to
 * the log file. Only what a worker protocol connection sends is implemented.
 */
struct RemoteBuildLogger : Logger
{
    Logger & next;

    std::unique_ptr<LogFile> logFile;

    uint64_t maxLogSize;
    uint64_t logSize = 0;
    bool logLimitExceeded = false;
    std::function<void()> onLogLimitExceeded;

    ActivityId buildActivity = 0;

    /* Re-created with local ids: two machines whose daemons share a pid
       would send the same ids, and the progress bar keys activities by id. */
    std::map<ActivityId, Activity> remoteActivities;

    RemoteBuildLogger(Logger & next, Store & store, const StorePath & drvPath, uint64_t maxLogSize)
        : next(next)
        , logFile(std::make_unique<LogFile>(store, drvPath, settings.getLogFileSettings()))
        , maxLogSize(maxLogSize)
    {
    }

    ActivityId localActivity(ActivityId remote) const
    {
        auto i = remoteActivities.find(remote);
        return i == remoteActivities.end() ? buildActivity : i->second.id;
    }

    void closeLogFile()
    {
        logFile.reset();
    }

    void log(Verbosity lvl, std::string_view s) noexcept override
    {
        next.log(lvl, s);
    }

    void logEI(const ErrorInfo & ei) noexcept override
    {
        next.logEI(ei);
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        ActivityType type,
        const std::string & s,
        std::span<const Field> fields,
        ActivityId parent) noexcept override
    {
        try {
            remoteActivities.try_emplace(act, next, lvl, type, s, fields, localActivity(parent));
        } catch (...) {
            ignoreExceptionInDestructor();
        }
    }

    void stopActivity(ActivityId act) noexcept override
    {
        remoteActivities.erase(act);
    }

    void result(ActivityId act, ResultType type, std::span<const Field> fields) noexcept override
    {
        if (logLimitExceeded && (type == resBuildLogLine || type == resSetPhase))
            return;

        next.result(localActivity(act), type, fields);

        if (fields.empty())
            return;
        auto * s = std::get_if<std::string>(&fields[0]);
        if (!s)
            return;
        try {
            if (type == resBuildLogLine) {
                logSize += s->size() + 1;
                if (maxLogSize && logSize > maxLogSize) {
                    if (!logLimitExceeded) {
                        logLimitExceeded = true;
                        if (onLogLimitExceeded)
                            onLogLimitExceeded();
                    }
                    return;
                }
                if (logFile && logFile->sink)
                    (*logFile->sink)(*s + "\n");
            } else if (type == resSetPhase && logFile && logFile->sink) {
                // nixpkgs' stdenv produces lines in the log to signal
                // phase changes.
                // We want to get the same lines in case of remote builds.
                // The format is:
                //   @nix { "action": "setPhase", "phase": "$curPhase" }
                const auto logLine = nlohmann::json::object({{"action", "setPhase"}, {"phase", *s}});
                (*logFile->sink)(
                    "@nix " + logLine.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n");
            }
        } catch (...) {
            ignoreExceptionInDestructor();
        }
    }
};

} // namespace

Goal::Co<std::optional<DerivationBuildingGoal::Result>> DerivationBuildingGoal::buildRemotely(
    BuildTimings & timings,
    AcquiredMachine machine,
    const DerivationOptions<StorePath> & drvOptions,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    PathLocks outputLocks)
{
    auto machineName = machine.machine->storeUri.render();

    StringSet wantedOutputs;
    for (auto & [outputName, status] : initialOutputs) {
        // XXX: Does this include known CA outputs?
        if (buildMode != bmCheck && status.known && status.known->isValid())
            continue;
        wantedOutputs.insert(outputName);
    }

    auto remoteLogger = std::make_shared<RemoteBuildLogger>(*logger, worker.store, drvPath, worker.settings.maxLogSize);

    RemoteMachineBuildRequest request{
        .drvPath = drvPath,
        .drv = drv,
        .neededSystem = drv->platform,
        .requiredFeatures = drvOptions.getRequiredSystemFeatures(*drv),
        .inputPaths = inputPaths,
        .wantedOutputs = std::move(wantedOutputs),
        .messageLogger = remoteLogger,
        .onMachine = [&](const std::string & storeUri) { machineName = storeUri; },
        .unreachable = unreachableMachines,
    };

    timings.startTime = time(nullptr); // inexact

    auto msg =
        fmt(buildMode == bmRepair  ? "repairing outputs of '%s'"_fmt
            : buildMode == bmCheck ? "checking outputs of '%s'"_fmt
                                   : "building '%s'"_fmt,
            worker.store.printStorePath(drvPath));
    msg += fmt(" on '%s'", machineName);

    Activity act(
        *logger,
        lvlInfo,
        actBuild,
        msg,
        std::to_array<Logger::Field>({worker.store.printStorePath(drvPath), machineName, 1, 1}));
    remoteLogger->buildActivity = act.id;
    mcRunningBuilds = std::make_unique<MaintainCount<uint64_t>>(worker.runningBuilds);
    worker.updateProgress();

    auto ex = co_await asio::this_coro::executor;

    /* The limit is hit inside the remote build. Ending `waitForLogLimit` makes
       the group below cancel the build, which then fails its next operation. */
    asio::steady_timer logLimit(ex, asio::steady_timer::time_point::max());
    remoteLogger->onLogLimitExceeded = [&]() { logLimit.cancel(); };

    auto waitForLogLimit = [&]() -> Goal::Co<void> {
        co_await logLimit.async_wait(asio::as_tuple(asio::use_awaitable));
    };

    /* Larger than Boost's default: SQLite, NAR hashing and log compression run on this stack. */
    static constexpr size_t remoteBuildStackSize = 8 * 1024 * 1024;

    /* Stackful, so that the worker protocol's code can suspend in the middle
       of a read. It runs on this goal's executor; `ctx` only creates its I/O
       objects, whose handlers still go through that executor. */
    auto & ctx = static_cast<asio::io_context &>(asio::query(ex, asio::execution::context));

    auto [order, error, result, logLimitError] =
        co_await asio::make_parallel_group(
            asio::spawn(
                ex,
                std::allocator_arg,
                boost::context::protected_fixedsize_stack(remoteBuildStackSize),
                [&](asio::yield_context yield) -> std::optional<BuildResult> {
                    return buildOnRemoteMachine(
                        worker.store, worker.remoteMachines(), std::move(machine), request, ctx, yield);
                },
                asio::deferred),
            asio::co_spawn(ex, waitForLogLimit(), asio::deferred))
            .async_wait(asio::wait_for_one(), asio::use_awaitable);

    trace("remote build done");

    /* Close the log file before the result is handled, as `buildWithHook` does. */
    remoteLogger->closeLogFile();
    remoteLogger->onLogLimitExceeded = nullptr;
    bool logLimitHit = remoteLogger->logLimitExceeded;

    bool unavailable = !error && !result;

    if (!logLimitHit && !unavailable)
        timings.timesBuilt++;
    timings.stopTime = time(nullptr);

    if (logLimitHit) {
        /* We cancelled the build, so `error` is only the aborted operation. */
        outputLocks.unlock();
        co_return logLimitExceeded();
    }

    if (error) {
        outputLocks.unlock();
        /* The goal itself was cancelled. Ask our own state: the streams wrap
           the aborted operation in a `SystemError`. */
        auto cs = co_await asio::this_coro::cancellation_state;
        if (cs.cancelled() != asio::cancellation_type::none)
            throw boost::system::system_error(asio::error::operation_aborted);
        std::string reason;
        try {
            std::rethrow_exception(error);
        } catch (Interrupted &) {
            throw;
        } catch (Error & e) {
            reason = e.msg();
        } catch (std::exception & e) {
            reason = e.what();
        }
        co_return BuildError(
            BuildResult::Failure::MiscFailure,
            "Cannot build '%s' on '%s': %s",
            Magenta(worker.store.printStorePath(drvPath)),
            machineName,
            reason);
    }

    if (unavailable) {
        mcRunningBuilds.reset();
        outputLocks.unlock();
        co_return std::nullopt;
    }

    if (auto * failure = result->tryGetFailure()) {
        outputLocks.unlock();
        failure->addTrace({}, "while building '%s' on '%s'", worker.store.printStorePath(drvPath), machineName);
        co_return std::move(*failure);
    }

    auto builtOutputs = [&] {
        auto [allValid, validOutputs] = checkPathValidity(initialOutputs);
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
}
#endif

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

BuildError DerivationBuildingGoal::logLimitExceeded()
{
    return BuildError(
        BuildResult::Failure::LogLimitExceeded,
        "%s killed after writing more than %d bytes of log output",
        getName(),
        worker.settings.maxLogSize);
}

std::map<std::string, std::optional<StorePath>> DerivationBuildingGoal::queryPartialDerivationOutputMap()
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

std::pair<bool, SingleDrvOutputs>
DerivationBuildingGoal::checkPathValidity(std::map<std::string, InitialOutput> & initialOutputs)
{
    if (type(*drv).isImpure())
        return {false, {}};

    bool checkHash = buildMode == bmRepair;
    SingleDrvOutputs validOutputs;

    for (auto & i : queryPartialDerivationOutputMap()) {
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
                        {
                            .outPath = info.known->path,
                        },
                        drvOutput,
                    },
                    NoCheckSigs);
            }
        }
        if (info.known && info.known->isValid())
            validOutputs.emplace(
                i.first,
                Realisation{
                    {
                        .outPath = info.known->path,
                    },
                    drvOutput,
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

} // namespace nix
