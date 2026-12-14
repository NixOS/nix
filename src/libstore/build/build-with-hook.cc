#include "derivation-building.hh"
#include "nix/store/build/derivation-env-desugar.hh"
#include "nix/util/system-error.hh"
#include "nix/util/executable-path.hh"
#include "nix/util/async/timeout.hh"
#include "nix/util/async/stream-descriptor.hh"
#include "nix/util/fun.hh"
#include "nix/util/processes.hh"
#include "nix/util/config-global.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"
#include "nix/store/common-protocol.hh"
#include "nix/store/common-protocol-impl.hh"
#include "nix/store/local-store.hh" // TODO remove, along with remaining downcasts
#include "nix/store/globals.hh"

#include <chrono>
#include <algorithm>
#include <array>

#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "nix/util/strings.hh"

namespace nix {

#ifndef _WIN32 // TODO enable build hook on Windows

/**
 * @note Sometimes this is owned by the `Worker`, and sometimes it is
 * owned by a `Goal`. This is for efficiency: rather than starting the
 * hook every time we want to ask whether we can run a remote build
 * (which can be very often), we reuse a hook process for answering
 * those queries until it accepts a build.  So if there are N
 * derivations to be built, at most N hooks will be started.
 */
struct HookInstance
{
    /**
     * Pipes for talking to the build hook.
     */
    Pipe toHook;

    /**
     * Pipe for the hook's standard output/error.
     */
    Pipe fromHook;

    /**
     * Pipe for the builder's standard output/error.
     */
    Pipe builderOut;

    /**
     * The process ID of the hook.
     */
    Pid pid;

    FdSink sink;

    std::map<ActivityId, Activity> activities;

    HookInstance(const Strings & buildHook, std::chrono::milliseconds timeout);

    ~HookInstance();
};

#endif

asio::awaitable<Outcome> buildWithHook(
    GoalContext & goal,
    const StorePath & drvPath,
    const ref<const BasicDerivation> & drv,
    BuildMode buildMode,
    BuildTimings & timings,
    const StorePathSet & inputPaths,
    std::map<std::string, InitialOutput> & initialOutputs,
    PathLocks & outputLocks)
{
    auto & worker = goal.worker;

#ifdef _WIN32 // TODO enable build hook on Windows
    unreachable();
#else
    auto ex = co_await asio::this_coro::executor;

    AutoCloseStreamFD fromHook(ex);
    AutoCloseStreamFD builderOut(ex);

    auto hook = std::move(worker.hook);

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

    auto buildLog = std::make_unique<RunningBuildLog>(worker, drvPath, buildMode, machineName);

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

    co_return BuildResult::Success{
        .status = BuildResult::Success::Built,
        .builtOutputs = std::move(builtOutputs),
    };
#endif
}

HookReply tryBuildHook(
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
        worker.hook.reset(new HookInstance(
            worker.settings.buildHook, std::chrono::milliseconds(worker.settings.buildHookKillTimeout)));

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

#ifndef _WIN32 // TODO enable build hook on Windows

HookInstance::HookInstance(const Strings & _buildHook, std::chrono::milliseconds timeout)
{
    debug("starting build hook '%s'", concatStringsSep(" ", _buildHook));

    auto buildHookArgs = _buildHook;

    if (buildHookArgs.empty())
        throw Error("'build-hook' setting is empty");

    std::filesystem::path buildHook = buildHookArgs.front();
    buildHookArgs.pop_front();

    try {
        buildHook = ExecutablePath::load().findPath(buildHook);
    } catch (ExecutableLookupError & e) {
        e.addTrace(nullptr, "while resolving the 'build-hook' setting'");
        throw;
    }

    Strings args;

    for (auto & arg : buildHookArgs)
        args.push_back(arg);

    args.push_back(std::to_string(std::to_underlying(verbosity)));

    /* Create a pipe to get the output of the child. */
    fromHook.create();

    /* Create the communication pipes. */
    toHook.create();

    /* Create a pipe to get the output of the builder. */
    builderOut.create();

    /* Fork the hook. */
    pid = spawnProgram(
        {
            .program = buildHook,
            .lookupPath = false,
            .args = args,
            .chdir = "/",
            /* Put the child in a separate session (and thus a separate
               process group) so that it has no controlling terminal (meaning
               that e.g. ssh cannot open /dev/tty) and it doesn't receive
               terminal signals. */
            .setSid = true,
            /* Build hook needs a writable store seemingly because it opens the default one?
               How is building in chroot stores supposed to work? */
            .restoreMounts = false,
        },
        std::to_array<FdRedirection>({
            /* These are the pipes for talking with the hook. */
            {.from = toHook.readSide.get(), .to = FdRedirection::stdInput},
            {.from = fromHook.writeSide.get(), .to = FdRedirection::stdOut},
            /* Merge stderr to stdout. */
            {.from = FdRedirection::stdOut, .to = FdRedirection::stdError},
            /* TODO: Can these redirections form a cycle? Do we need to dup them
               (potentially) out of the way first? */
            /* Use fd 4 for the builder's stdout/stderr. */
            {.from = builderOut.writeSide.get(), .to = 4},
            /* Hack: pass the read side of that fd to allow build-remote
               to read SSH error messages. */
            {.from = builderOut.readSide.get(), .to = 5},
        }));

    using namespace std::chrono_literals;

    /* Give custom build hooks the chance to cleanup. */
    pid.setKillSignal(SIGTERM);
    pid.setKillTimeout(timeout);

    pid.setSeparatePG(true);
    fromHook.writeSide = -1;
    toHook.readSide = -1;

    sink = FdSink(toHook.writeSide.get());
    std::map<std::string, Config::SettingInfo> settings;
    globalConfig.getSettings(settings);
    for (auto & setting : settings)
        sink << 1 << setting.first << setting.second.value;
    sink << 0;
}

HookInstance::~HookInstance()
{
    try {
        toHook.writeSide = -1;
        if (pid != -1) {
            pid.kill();
        }
    } catch (...) {
        ignoreExceptionInDestructor();
    }
}

void HookInstanceDeleter::operator()(HookInstance * hook) const
{
    delete hook;
}

#endif

} // namespace nix
