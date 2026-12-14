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
asio::awaitable<BuildResult::Success> buildLocally(
    GoalContext & goal,
    const StorePath & drvPath,
    const BasicDerivation & drv,
    BuildMode buildMode,
    BuildTimings & timings,
    LocalBuildCapability localBuildCap,
    const StorePathSet & inputPaths,
    const std::map<std::string, InitialOutput> & initialOutputs,
    const DerivationOptions<StorePath> & drvOptions)
{
    auto & worker = goal.worker;

    /* The builder's standard output/error, which `startBuild` hands
       over to us. Declared before `builder` so that it outlives it:
       destroying the builder kills the child, and that should happen
       while the child's output still has somewhere to go. */
    AutoCloseStreamFD builderOut(co_await asio::this_coro::executor);

    /**
     * What the builder calls back for: it opens the log file when it
     * starts the build, and closes it when the build is done.
     */
    struct Callbacks : DerivationBuilderCallbacks
    {
        Worker & worker;
        const StorePath & drvPath;
        std::unique_ptr<LogFile> logFile;

        Callbacks(Worker & worker, const StorePath & drvPath)
            : worker{worker}
            , drvPath{drvPath}
        {
        }

        ~Callbacks() override = default;

        void openLogFile() override
        {
            logFile = std::make_unique<LogFile>(worker.store, drvPath, settings.getLogFileSettings());
        }

        void closeLogFile() override
        {
            logFile.reset();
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
            Worker freshWorker{worker.store, worker.evalStore};
            auto builder = makeRestrictedBuilder(freshWorker, context);
            daemon::processConnection(
                store, std::move(from), std::move(to), NotTrusted, recursiveFlag, builder.get_ptr());
        }
    };

    decltype(DerivationBuilderParams::defaultPathsInChroot) defaultPathsInChroot =
        localBuildCap.localStore.config->getLocalSettings().sandboxPaths.get();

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

    auto desugaredEnv = DesugaredEnv::create(worker.store, drv, drvOptions, inputPaths);

    DerivationBuilderParams params{
        .drvPath = drvPath,
        .timings = timings,
        .drv = drv,
        .drvOptions = drvOptions,
        .inputPaths = inputPaths,
        .initialOutputs = initialOutputs,
        .buildMode = buildMode,
        .defaultPathsInChroot = std::move(defaultPathsInChroot),
        .systemFeatures = worker.store.config.systemFeatures.get(),
        .desugaredEnv = std::move(desugaredEnv),
    };

    std::shared_ptr<BuildingStore> buildingStore = makeBuildingStoreFromLocalStore(localBuildCap.localStore);
    auto callbacks = std::make_shared<Callbacks>(worker, drvPath);
    DerivationBuilderUnique builder = localBuildCap.externalBuilder
                                          ?
#ifdef _WIN32
                                          /* No external-builder support on Windows yet. */
                                          throw UnimplementedError("external builders are not yet supported on Windows")
#else
                                          makeExternalDerivationBuilder(
                                              buildingStore,
                                              callbacks,
                                              std::move(params),
                                              *localBuildCap.externalBuilder)
#endif
                                          : makeDerivationBuilder(buildingStore, callbacks, std::move(params));

    {
        /* Created when we first have to wait for a build user, and
           lives until we have one. */
        std::unique_ptr<Activity> waitingForBuildUser;
        AutoCloseFD builderOutFd;
        while (!(builderOutFd = builder->startBuild())) {
            if (!waitingForBuildUser)
                waitingForBuildUser = std::make_unique<Activity>(
                    *logger,
                    lvlWarn,
                    actBuildWaiting,
                    fmt("waiting for a free build user ID for '%s'", Magenta(worker.store.printStorePath(drvPath))));
            co_await goal.waitForAWhile();
        }
        builderOut = builderOutFd;
    }

    ChildTimeouts timeouts(
        co_await asio::this_coro::executor,
        std::chrono::seconds(worker.settings.maxSilentTime.get()),
        std::chrono::seconds(worker.settings.buildTimeout.get()));

    RunningBuildLog buildLog(worker, drvPath, buildMode);

    co_await readBuilderLog(
        builderOut, &timeouts, worker.settings.maxLogSize, buildLog, callbacks->logFile->sink.get(), goal.getName());

    buildLog.flush();

    goal.trace("build done");

    auto [status, diskFull] = builder->unprepareBuild();

    /* The child is gone now, so nothing more can come out of it. */
    builderOut.close();

    /* Check the exit status. */
    if (!statusOk(status)) {
        builder->cleanupBuild(false);
        throw fixupBuilderFailureErrorMessage(
            worker.store,
            drvPath,
            drv,
            {
                !derivation::type(drv).isSandboxed() || diskFull ? BuildResult::Failure::TransientFailure
                                                                 : BuildResult::Failure::PermanentFailure,
                status,
                diskFull ? "\nnote: build failure may have been caused by lack of free disk space" : "",
            },
            buildLog);
    }

    SingleDrvOutputs builtOutputs;
    try {
        /* Compute the FS closure of the outputs and register them as
           being valid. With builder-rpc-v0 the builder already submitted
           the outputs, so check those instead. */
        builtOutputs = drvOptions.getRequiredSystemFeatures(drv).count(std::string{drvFeatureBuilderRpcV0})
                           ? builder->checkSubmittedOutputs(localBuildCap.localStore)
                           : builder->registerOutputs(localBuildCap.localStore);
        builder->cleanupBuild(true);
    } catch (BuilderFailureError & e) {
        throw fixupBuilderFailureErrorMessage(worker.store, drvPath, drv, std::move(e), buildLog);
    }

    co_return BuildResult::Success{
        .status = BuildResult::Success::Built,
        .builtOutputs = std::move(builtOutputs),
    };
}

} // namespace nix
