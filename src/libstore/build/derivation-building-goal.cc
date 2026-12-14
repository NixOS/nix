#include "derivation-building.hh"
#include "nix/store/build/derivation-env-desugar.hh"
#include "nix/store/restricted-store.hh"
#include "nix/store/daemon.hh"
#include "nix/util/system-error.hh"
#ifndef _WIN32 // TODO enable build hook on Windows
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

/**
 * Obtain the inputs of the derivation, returning how many could not be
 * obtained.
 */
static Goal::Co<size_t> realiseInputs(Goal & goal, const StorePath & drvPath, const ref<const BasicDerivation> & drv);

static Goal::Co<BuildResult::Success> tryToBuild(
    Goal & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    BuildTimings & timings);

/**
 * Wrappers around the corresponding Store methods that first consult the
 * derivation.  This is currently needed because when there is no drv file
 * there also is no DB entry.
 */
static std::map<std::string, std::optional<StorePath>>
queryPartialDerivationOutputMap(Worker & worker, const StorePath & drvPath, const ref<const BasicDerivation> & drv);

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

RunningBuildLog::~RunningBuildLog() = default;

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
Goal::Co<size_t> readChild(AutoCloseStreamFD & stream, asio::mutable_buffer buf, ChildTimeouts * timeouts)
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
    auto & goal = *this;

    /* The statistics of the build (e.g. its start time and CPU time),
       recorded as the build goes. */
    BuildTimings timings;

    /* Failures are caught here rather than left to the scheduler, so
       that the result keeps the statistics of the failed build. */
    decltype(BuildResult::inner) result;
    try {
        result = co_await tryToBuild(goal, drvPath, drv, buildMode, timings);
    } catch (BuildError & e) {
        /* XXX: Slicing! */
        result = std::move(e);
    }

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
 * Read a builder's log (its merged standard output and error) until it
 * ends. Throws @ref TimedOut, or what `logLimitExceeded` makes if the
 * log gets larger than `maxLogSize`.
 */
Goal::Co<void> readBuilderLog(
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

static Goal::Co<size_t> realiseInputs(Goal & goal, const StorePath & drvPath, const ref<const BasicDerivation> & drv)
{
    auto & worker = goal.worker;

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

    auto nrFailed = co_await goal.await(std::move(waitees));

    goal.trace("all inputs realised");

    co_return nrFailed;
}

/* At least one of the output paths could not be
   produced using a substitute.  So we have to build instead. */
static Goal::Co<BuildResult::Success> tryToBuild(
    Goal & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    BuildTimings & timings)
{
    auto & worker = goal.worker;

    auto nrFailed = co_await realiseInputs(goal, drvPath, drv);

    if (nrFailed != 0) {
        throw dependenciesFailed(worker.store, drvPath, *drv, nrFailed);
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

    auto acquireResources = [&](PathLocks & outputLocks) -> Goal::Co<std::optional<BuildResult::Success>> {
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
            co_return BuildResult::Success{
                .status = BuildResult::Success::AlreadyValid,
                .builtOutputs = std::move(validOutputs),
            };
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

        co_return std::nullopt;
    };

    /* What is left to do once either the hook or a local build has
       built the outputs, while we still hold their locks. */
    auto finishBuilt = [&](PathLocks & outputLocks, BuildResult::Success success) -> Goal::Co<BuildResult::Success> {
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
                                      : success.builtOutputs) {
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
        co_return success;
    };

    auto tryHookLoop = [&]() -> Goal::Co<std::optional<BuildResult::Success>> {
        /* Created when the hook first postpones, and lives until it
           accepts or declines. */
        std::unique_ptr<Activity> act;

        while (true) {
            PathLocks outputLocks;
            if (auto alreadyValid = co_await acquireResources(outputLocks))
                co_return std::move(*alreadyValid);

            switch (
                tryBuildHook(worker, drvPath, drv, drvOptions, buildSlot || worker.buildSemaphore.canAcquireNow())) {
            case rpAccept: {
                /* Yes, it has started doing so.  Wait until we get
                   EOF from the hook. The local build slot, if any, is
                   not needed for a remote build. */
                buildSlot.reset();
                auto outcome =
                    co_await buildWithHook(goal, drvPath, drv, buildMode, timings, inputPaths, initialOutputs);
                co_return co_await finishBuilt(outputLocks, std::move(outcome));
            }
            case rpDecline:
                // We should do it ourselves.
                co_return std::nullopt;
            case rpPostpone:
                /* Not now; wait until at least one child finishes or
                   the wake-up timeout expires. */
                if (!act)
                    act = std::make_unique<Activity>(
                        *logger,
                        lvlWarn,
                        actBuildWaiting,
                        fmt("waiting for a machine to build '%s'", Magenta(worker.store.printStorePath(drvPath))));
                break;
            }

            outputLocks.unlock();
            co_await goal.waitForAWhile();
        }
    };

    auto tryBuildLocally = [&]() -> Goal::Co<std::optional<LocalBuildOutcome>> {
        if (auto * cap = std::get_if<LocalBuildCapability>(&localBuildResult)) {
            PathLocks outputLocks;
            if (auto alreadyValid = co_await acquireResources(outputLocks))
                co_return std::move(*alreadyValid);

            auto local = co_await buildLocally(
                goal,
                drvPath,
                drv,
                buildMode,
                timings,
                *cap,
                inputPaths,
                initialOutputs,
                drvOptions,
                outputLocks,
                buildSlot);
            if (auto * outcome = std::get_if<BuildResult::Success>(&local))
                co_return co_await finishBuilt(outputLocks, std::move(*outcome));
            co_return local;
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
        if (auto * result = std::get_if<BuildResult::Success>(&*local))
            co_return std::move(*result);
    }

    std::string storePath = worker.store.printStorePath(drvPath);
    auto * rejection = std::get_if<LocalBuildRejection>(&localBuildResult);
    assert(rejection);
    throw reject(*rejection, storePath);
}

BuildError fixupBuilderFailureErrorMessage(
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

BuildError logLimitExceeded(Goal & goal)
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

std::pair<bool, SingleDrvOutputs> checkPathValidity(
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
