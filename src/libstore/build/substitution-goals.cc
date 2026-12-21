#include "nix/store/build/goals.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/nar-info.hh"
#include "nix/store/worker-settings.hh"
#include "nix/util/signals.hh"
#include "nix/util/callback.hh"
#include <algorithm>
#include <concepts>
#include <exception>
#include <list>
#include <optional>
#include <type_traits>
#include <utility>

namespace nix {

using Substituters = std::list<ref<Store>>;

/**
 * The outcome of @ref findFromSubstituters.
 */
template<typename T>
struct SubstituterSearch
{
    /**
     * What the query returned for the substituter that had it, or a
     * falsy value if none did.
     */
    T found{};

    /**
     * Whether some substituter failed to answer (as opposed to not
     * having it). Such an error is thrown instead if nothing was found
     * and `fallback` is not set.
     */
    bool someFailed = false;
};

/**
 * Try the substituters in order until `query` finds what is wanted,
 * which it signals by returning something truthy.
 *
 * An error from a substituter is deferred: it is logged when the next
 * one is tried, and the last one is thrown if nothing was found and the
 * `fallback` setting is off; with it on, it is logged.
 */
template<typename T>
asio::awaitable<SubstituterSearch<T>> findFromSubstituters(Worker & worker, const Substituters & subs, auto && query)
    requires std::same_as<std::invoke_result_t<decltype(query), ref<Store>>, asio::awaitable<T>>
             && std::constructible_from<bool, const T &> && std::default_initializable<T>
{
    SubstituterSearch<T> res;
    /* Kept as an `std::exception_ptr`, not an `Error`, so that it is
       rethrown with its own type. */
    std::exception_ptr lastStoresException;

    auto logLastStoresException = [&] {
        try {
            std::rethrow_exception(std::exchange(lastStoresException, nullptr));
        } catch (Error & e) {
            logError(e.info());
        }
    };

    for (auto & sub : subs) {
        if (lastStoresException)
            logLastStoresException();

        try {
            res.found = co_await query(sub);
        } catch (Error &) {
            res.someFailed = true;
            lastStoresException = std::current_exception();
            continue;
        }

        if (res.found)
            co_return res;
    }

    if (lastStoresException) {
        if (!worker.settings.tryFallback)
            std::rethrow_exception(lastStoresException);
        logLastStoresException();
    }

    co_return res;
}

namespace {

enum class SubstitutionResult {
    SubstituterFailed,
    SubstituteGone,
    Ok,
};

asio::awaitable<SubstitutionResult> tryToRun(
    GoalContext & goal,
    Worker & worker,
    StorePath storePath,
    RepairFlag repair,
    StorePath subPath,
    nix::ref<Store> sub,
    std::shared_ptr<const ValidPathInfo> info,
    std::unique_ptr<MaintainCount<uint64_t>> maintainExpectedNar,
    std::unique_ptr<MaintainCount<uint64_t>> maintainExpectedDownload,
    std::unique_ptr<MaintainCount<uint64_t>> & maintainExpectedSubstitutions);

} // namespace

asio::awaitable<BuildResult>
substituteStoreObject(GoalContext & goal, StorePath storePath, RepairFlag repair, std::optional<ContentAddress> ca)
{
    auto & worker = goal.worker;

    goal.trace("init");

    auto maintainExpectedSubstitutions = std::make_unique<MaintainCount<uint64_t>>(worker.expectedSubstitutions);

    worker.store.addTempRoot(storePath);

    /* If the path already exists we're done. */
    if (!repair && worker.store.isValidPath(storePath)) {
        co_return BuildResult{.inner = BuildResult::Success{.status = BuildResult::Success::AlreadyValid}};
    }

    if (worker.store.config.getReadOnly())
        throw Error(
            "cannot substitute path '%s' - no write access to the Nix store", worker.store.printStorePath(storePath));

    bool substituterFailed = false;

    auto attempt = [&](ref<Store> sub) -> asio::awaitable<std::optional<BuildResult>> {
        goal.trace("trying next substituter");

        /* The path the substituter refers to the path as. This will be
         * different when the stores have different names. */
        std::optional<StorePath> subPath;

        /* Path info returned by the substituter's query info operation. */
        std::shared_ptr<const ValidPathInfo> info;

        if (ca) {
            subPath = sub->makeFixedOutputPathFromCA(
                std::string{storePath.name()}, ContentAddressWithReferences::withoutRefs(*ca));
            if (sub->storeDir == worker.store.storeDir)
                assert(subPath == storePath);
        } else if (sub->storeDir != worker.store.storeDir) {
            co_return std::nullopt;
        }

        try {
            info = co_await callbackToAwaitable<ref<const ValidPathInfo>>(
                [sub, path = subPath.value_or(storePath)](auto cb) { sub->queryPathInfo(path, std::move(cb)); });
        } catch (InvalidPath &) {
            co_return std::nullopt;
        }

        if (info->path != storePath) {
            if (info->isContentAddressed(*sub) && info->references.empty()) {
                auto info2 = std::make_shared<ValidPathInfo>(*info);
                info2->path = storePath;
                info = info2;
            } else {
                printError(
                    "asked '%s' for '%s' but got '%s'",
                    sub->config.getHumanReadableURI(),
                    worker.store.printStorePath(storePath),
                    sub->printStorePath(info->path));
                co_return std::nullopt;
            }
        }

        /* Update the total expected download size. */
        auto narInfo = std::dynamic_pointer_cast<const NarInfo>(info);

        auto maintainExpectedNar = std::make_unique<MaintainCount<uint64_t>>(worker.expectedNarSize, info->narSize);

        auto maintainExpectedDownload =
            narInfo && narInfo->fileSize
                ? std::make_unique<MaintainCount<uint64_t>>(worker.expectedDownloadSize, narInfo->fileSize)
                : nullptr;

        worker.updateProgress();

        /* Bail out early if this substituter lacks a valid
           signature. LocalStore::addToStore() also checks for this, but
           only after we've downloaded the path. */
        if (!sub->config.isTrusted && worker.store.pathInfoIsUntrusted(*info)) {
            warn(
                "ignoring substitute for '%s' from '%s', as it's not signed by any of the keys in 'trusted-public-keys'",
                worker.store.printStorePath(storePath),
                sub->config.getHumanReadableURI());
            co_return std::nullopt;
        }

        Goals waitees;

        /* To maintain the closure invariant, we first have to realise the
           paths referenced by this one. */
        for (auto & i : info->references)
            if (i != storePath) /* ignore self-references */
                waitees.push_back(worker.makeStoreObjectSubstitutionGoal(i));

        auto refGoals = waitees;
        if (co_await goal.await(std::move(waitees)) > 0) {
            /* If the references are merely not available anywhere, then
               neither is this path, and the waiter should build instead.
               Anything worse is a failure in its own right. */
            bool onlyLackOfSubstituters = std::ranges::all_of(refGoals, [](const GoalPtr & g) {
                auto * failure = g->getFailure();
                return !failure || failure->status == BuildResult::Failure::NoSubstituters;
            });
            co_return BuildResult{
                .inner = BuildResult::Failure{{
                    .status = onlyLackOfSubstituters ? BuildResult::Failure::NoSubstituters
                                                     : BuildResult::Failure::DependencyFailed,
                    .msg = HintFmt(
                        "some references of path '%s' could not be realised", worker.store.printStorePath(storePath)),
                }}};
        }

        SubstitutionResult res = co_await tryToRun(
            goal,
            worker,
            storePath,
            repair,
            subPath ? *subPath : storePath,
            sub,
            info,
            std::move(maintainExpectedNar),
            std::move(maintainExpectedDownload),
            maintainExpectedSubstitutions);
        if (res == SubstitutionResult::Ok)
            co_return BuildResult{.inner = BuildResult::Success{.status = BuildResult::Success::Substituted}};

        substituterFailed = substituterFailed || (res == SubstitutionResult::SubstituterFailed);
        co_return std::nullopt;
    };

    auto search = co_await findFromSubstituters<std::optional<BuildResult>>(worker, worker.getSubstituters(), attempt);

    if (search.found)
        co_return std::move(*search.found);

    /* A substituter that could not even be asked counts as a failed one,
       just like one that had the path but failed to deliver it. */
    substituterFailed = substituterFailed || search.someFailed;

    /* None left.  Terminate this goal and let someone else deal
       with it. */

    if (substituterFailed)
        worker.failedSubstitutions++;
    /* Also to account for the expected sizes the last attempt released. */
    worker.updateProgress();

    throw substituterFailed
        ? BuildResult::Failure{{
              .status = BuildResult::Failure::TransientFailure,
              .msg = HintFmt(
                  "some substituters failed to provide path '%s' (usually happens due to networking issues)",
                  worker.store.printStorePath(storePath)),
          }}
        : BuildResult::Failure{{
              .status = BuildResult::Failure::NoSubstituters,
              .msg = HintFmt(
                  "path '%s' is required, but there is no substituter that can build it",
                  worker.store.printStorePath(storePath)),
          }};
}

namespace {

asio::awaitable<SubstitutionResult> tryToRun(
    GoalContext & goal,
    Worker & worker,
    StorePath storePath,
    RepairFlag repair,
    StorePath subPath,
    nix::ref<Store> sub,
    std::shared_ptr<const ValidPathInfo> info,
    std::unique_ptr<MaintainCount<uint64_t>> maintainExpectedNar,
    std::unique_ptr<MaintainCount<uint64_t>> maintainExpectedDownload,
    std::unique_ptr<MaintainCount<uint64_t>> & maintainExpectedSubstitutions)
{
    goal.trace("all references realised");

    for (auto & i : info->references)
        /* ignore self-references */
        if (i != storePath) {
            if (!worker.store.isValidPath(i)) {
                throw Error(
                    "reference '%s' of path '%s' is not a valid path",
                    worker.store.printStorePath(i),
                    worker.store.printStorePath(storePath));
            }
        }

    goal.trace("trying to run");

    /* Make sure that we are allowed to start a substitution.  Note that even
       if maxSubstitutionJobs == 0, we still allow a substituter to run. This
       prevents infinite waiting. */
    auto slot = co_await worker.substitutionSemaphore.asyncAcquire();

    auto maintainRunningSubstitutions = std::make_unique<MaintainCount<uint64_t>>(worker.runningSubstitutions);
    worker.updateProgress();

    try {
        co_await runBlocking(worker.getSubstitutionThreadPool(), [&worker, storePath, subPath, sub, repair] {
            Activity act(
                *logger,
                actSubstitute,
                std::to_array<Logger::Field>(
                    {worker.store.printStorePath(storePath), sub->config.getHumanReadableURI()}));
            PushActivity pact(act.id);
            copyStorePath(*sub, worker.store, subPath, repair, sub->config.isTrusted ? NoCheckSigs : CheckSigs);
        });
    } catch (SubstituteGone & sg) {
        /* Missing NARs are expected when they've been garbage collected.
           This is not a failure, so log as a warning instead of an error. */
        logWarning({.msg = sg.info().msg});
        co_return SubstitutionResult::SubstituteGone;
    } catch (std::exception & e) {
        if (isInterruptionException(std::current_exception()))
            throw;
        printError(e.what());
        co_return SubstitutionResult::SubstituterFailed;
    }

    goal.trace("substitute finished");

    worker.markContentsGood(storePath);

    printMsg(lvlChatty, "substitution of path '%s' succeeded", worker.store.printStorePath(storePath));

    maintainRunningSubstitutions.reset();

    maintainExpectedSubstitutions.reset();
    worker.doneSubstitutions++;

    if (maintainExpectedDownload) {
        auto fileSize = maintainExpectedDownload->delta;
        maintainExpectedDownload.reset();
        worker.doneDownloadSize += fileSize;
    }

    assert(maintainExpectedNar);
    worker.doneNarSize += maintainExpectedNar->delta;
    maintainExpectedNar.reset();

    worker.updateProgress();

    co_return SubstitutionResult::Ok;
}

} // namespace

asio::awaitable<std::optional<build_trace::Value>> substituteBuildTraceEntry(GoalContext & goal, build_trace::Key id)
{
    auto & worker = goal.worker;

    goal.trace("init");

    /* If we have the entry already, we’re done */
    for (auto * store : {&worker.store, &worker.evalStore})
        if (auto value = store->queryRealisation(id))
            co_return *value;

    auto search = co_await findFromSubstituters<std::shared_ptr<const build_trace::Value>>(
        worker,
        worker.getSubstituters(),
        [&](ref<Store> sub) -> asio::awaitable<std::shared_ptr<const build_trace::Value>> {
            goal.trace("trying next substituter");

            auto value = co_await callbackToAwaitable<std::shared_ptr<const build_trace::Value>>(
                [sub, id](auto cb) { sub->queryRealisation(id, std::move(cb)); });

            if (!value)
                co_return nullptr;

            if (!sub->config.isTrusted && worker.store.realisationIsUntrusted({.id = id, .value = *value})) {
                warn(
                    "ignoring substitute for build trace '%s' -> '%s' from '%s', as it's not signed by any of the keys in 'trusted-public-keys'",
                    id.render(worker.store),
                    worker.store.printStorePath(value->outPath),
                    sub->config.getHumanReadableURI());
                co_return nullptr;
            }

            co_return value;
        });

    if (search.found) {
        worker.store.registerDrvOutput({.id = id, .value = *search.found}, CheckSigs);
        goal.trace("finished");
        co_return *search.found;
    }

    /* None left. */
    debug(
        "derivation output '%s' is required, but there is no substituter that can provide it", id.render(worker.store));

    if (search.someFailed) {
        worker.failedSubstitutions++;
        worker.updateProgress();

        /* Unless we may fall back on building, a substituter failing is
           not the same as none having the entry. */
        if (!worker.settings.tryFallback)
            throw BuildError(
                BuildResult::Failure::TransientFailure,
                "some substituters failed to provide derivation output '%s' (usually happens due to networking issues); try '--fallback' to build derivation from source ",
                id.render(worker.store));
    }

    co_return std::nullopt;
}

} // namespace nix
