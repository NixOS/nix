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
    BuildingGoalContext & goal,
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
     * starts the build, closes it when the build is done, and submits
     * outputs as it produces them (`builder-rpc-v0`).
     */
    struct Callbacks : DerivationBuilderCallbacks, std::enable_shared_from_this<Callbacks>
    {
        BuildingGoalContext & goal;
        Worker & worker;
        const StorePath & drvPath;
        std::unique_ptr<LogFile> logFile;

        /**
         * The builder and the store it builds in, for checking the
         * outputs it submits (`builder-rpc-v0`). Set once the builder
         * exists, before it starts.
         */
        DerivationBuilder * builder = nullptr;
        LocalStore * localStore = nullptr;

        /**
         * The outputs the builder has submitted so far, each already
         * checked and registered. Filled from daemon connection threads.
         */
        Sync<OutputPathMap> submitted;

        /**
         * The worker's executor, where the goal lives.
         */
        asio::any_io_executor ex;

        Callbacks(BuildingGoalContext & goal, const StorePath & drvPath, asio::any_io_executor ex)
            : goal{goal}
            , worker{goal.worker}
            , drvPath{drvPath}
            , ex{std::move(ex)}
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

        void outputSubmitted(const OutputName & outputName, const StorePath & path) override
        {
            builder->checkSubmittedOutput(*localStore, outputName, path);
            submitted.lock()->insert_or_assign(outputName, path);

            /* Whoever needs only this output can go on now, rather than
               waiting for the rest of the build. We are on a daemon
               connection thread, while the goal lives on the worker's
               executor. */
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
    auto callbacks = std::make_shared<Callbacks>(goal, drvPath, co_await asio::this_coro::executor);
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
    callbacks->builder = builder.get();
    callbacks->localStore = &localBuildCap.localStore;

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
        if (drvOptions.getRequiredSystemFeatures(drv).count(std::string{drvFeatureBuilderRpcV0})) {
            /* The builder checked and registered each submission as it
               arrived, so all that is left is making sure every output
               was submitted. */
            auto submitted = *callbacks->submitted.readLock();
            for (auto & [outputName, output] : drv.outputs) {
                auto * outputPath = get(submitted, outputName);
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
        throw fixupBuilderFailureErrorMessage(worker.store, drvPath, drv, std::move(e), buildLog);
    }

    co_return BuildResult::Success{
        .status = BuildResult::Success::Built,
        .builtOutputs = std::move(builtOutputs),
    };
}

} // namespace nix
