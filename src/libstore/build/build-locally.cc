#include "derivation-building.hh"
#include "nix/store/build/derivation-env-desugar.hh"
#include "nix/store/restricted-store.hh"
#include "nix/store/daemon.hh"
#include "nix/util/system-error.hh"
#include "nix/store/build/derivation-builder.hh"
#include "nix/util/async/timeout.hh"
#include "nix/util/async/stream-descriptor.hh"
#include "nix/util/fun.hh"
#include "nix/util/processes.hh"
#include "nix/util/config-global.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"
#include "nix/store/local-store.hh" // TODO remove, along with remaining downcasts
#include "nix/store/globals.hh"
#include "nix/store/machines.hh"

#include <chrono>
#include <algorithm>
#include <array>

#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include "nix/util/strings.hh"

namespace nix {

/**
 * Build the derivation locally with a `DerivationBuilder` that lives
 * only for the length of this call. By the time this returns, the
 * builder, and with it the build process, is gone, so the caller may
 * release the output locks.
 */
static asio::awaitable<Outcome> runBuilder(
    GoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    BuildTimings & timings,
    LocalBuildCapability localBuildCap,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    const DerivationOptions<StorePath> & drvOptions)
{
    auto & worker = goal.worker;

    std::unique_ptr<RunningBuildLog> buildLog;
    std::unique_ptr<LogFile> logFile;

    auto openLogFile = [&]() {
        logFile = std::make_unique<LogFile>(worker.store, drvPath, settings.getLogFileSettings());
    };

    auto closeLogFile = [&]() { logFile.reset(); };

    std::unique_ptr<Activity> actLock;

    /* The builder's standard output/error, which `startBuild` hands
       over to us. Declared before `builder` so that it outlives it:
       destroying the builder kills the child, and that should happen
       while the child's output still has somewhere to go. */
    AutoCloseStreamFD builderOut(co_await asio::this_coro::executor);

    /**
     * Local implementation of these virtual methods, consider
     * this just a record of lambdas.
     */
    struct DerivationBuildingGoalCallbacks : DerivationBuilderCallbacks
    {
        GoalContext & goal;
        fun<void()> openLogFileFn;
        fun<void()> closeLogFileFn;

        DerivationBuildingGoalCallbacks(GoalContext & goal, fun<void()> openLogFileFn, fun<void()> closeLogFileFn)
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
                worker.store.computeFSClosure(worker.store.toStorePath(i.second.source.string()).first, closure);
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

    DerivationBuilderUnique builder =
        localBuildCap.externalBuilder
            ?
#ifdef _WIN32
            /* No external-builder support on Windows yet. */
            throw UnimplementedError("external builders are not yet supported on Windows")
#else
            makeExternalDerivationBuilder(
                makeBuildingStoreFromLocalStore(localBuildCap.localStore),
                std::make_shared<DerivationBuildingGoalCallbacks>(goal, openLogFile, closeLogFile),
                std::move(params),
                *localBuildCap.externalBuilder)
#endif
            : makeDerivationBuilder(
                  makeBuildingStoreFromLocalStore(localBuildCap.localStore),
                  std::make_shared<DerivationBuildingGoalCallbacks>(goal, openLogFile, closeLogFile),
                  std::move(params));

    // Will continue here while waiting for a build user
    while (true) {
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

    buildLog = std::make_unique<RunningBuildLog>(worker, drvPath, buildMode);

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
        /* Compute the FS closure of the outputs and register them as
           being valid. With builder-rpc-v0 the builder already submitted
           the outputs, so check those instead. */
        builtOutputs = drvOptions.getRequiredSystemFeatures(*drv).count(std::string{drvFeatureBuilderRpcV0})
                           ? builder->checkSubmittedOutputs(localBuildCap.localStore)
                           : builder->registerOutputs(localBuildCap.localStore);
        builder->cleanupBuild(true);
    } catch (BuilderFailureError & e) {
        co_return fixupBuilderFailureErrorMessage(worker, drvPath, drv, std::move(e), *buildLog);
    } catch (BuildError & e) {
        /* XXX: Slicing! */
        co_return std::move(e);
    }
    co_return BuildResult::Success{
        .status = BuildResult::Success::Built,
        .builtOutputs = std::move(builtOutputs),
    };
}

asio::awaitable<LocalBuildOutcome> buildLocally(
    GoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    BuildTimings & timings,
    LocalBuildCapability localBuildCap,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    const DerivationOptions<StorePath> & drvOptions,
    PathLocks & outputLocks,
    std::optional<AsyncSemaphore::Handle> & buildSlot)
{
    auto & worker = goal.worker;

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

    co_return co_await runBuilder(
        goal, drvPath, drv, buildMode, timings, std::move(localBuildCap), inputPaths, initialOutputs, drvOptions);
}

} // namespace nix
