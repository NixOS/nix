#include <algorithm>

#include "nix/store/build/worker.hh"
#include "nix/store/build/substitution-goal.hh"
#include "substituters.hh"
#include "nix/store/nar-info.hh"
#include "nix/store/worker-settings.hh"
#include "nix/util/signals.hh"
#include "nix/util/callback.hh"

#include <array>

namespace nix {

namespace {

enum class SubstitutionResult {
    SubstituterFailed,
    SubstituteGone,
    Ok,
};

GoalBase::Co<SubstitutionResult> tryToRun(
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

/**
 * What trying one substituter amounted to, when it did amount to
 * something: we got the path, or know it cannot be got at all.
 */
using SubstitutionAttempt = std::variant<build_success::Substituted<>, ExceptionPtr<BuildError>>;

GoalBase::Co<build_success::PathSubstitution>
substitutePath(GoalContext & goal, StorePath storePath, RepairFlag repair, std::optional<ContentAddress> ca)
{
    auto & worker = goal.worker;

    goal.trace("init");

    auto maintainExpectedSubstitutions = std::make_unique<MaintainCount<uint64_t>>(worker.expectedSubstitutions);

    worker.store.addTempRoot(storePath);

    /* If the path already exists we're done. */
    if (!repair && worker.store.isValidPath(storePath)) {
        co_return build_success::AlreadyValid<>{};
    }

    if (worker.store.config.getReadOnly())
        throw Error(
            "cannot substitute path '%s' - no write access to the Nix store", worker.store.printStorePath(storePath));

    bool substituterFailed = false;

    auto attempt = [&](ref<Store> sub) -> GoalBase::Co<std::optional<SubstitutionAttempt>> {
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
                waitees.push_back(worker.makePathSubstitutionGoal(i));

        auto refGoals = waitees;
        if (co_await goal.await(std::move(waitees)) > 0) {
            /* If the references are merely not available anywhere, then
               neither is this path, and the waiter should build instead.
               Anything worse is a failure in its own right. */
            bool onlyLackOfSubstituters = std::ranges::all_of(refGoals, [](const GoalPtr & g) {
                auto * failure = g->getFailure();
                return !failure || dynamic_cast<const build_error::NoSubstituters *>(failure);
            });
            auto msg =
                HintFmt("some references of path '%s' could not be realised", worker.store.printStorePath(storePath));
            if (onlyLackOfSubstituters)
                co_return ExceptionPtr<BuildError>::make(build_error::NoSubstituters(std::move(msg)));
            co_return ExceptionPtr<BuildError>::make(build_error::DependencyFailed(std::move(msg)));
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
            co_return build_success::Substituted<>{};

        substituterFailed = substituterFailed || (res == SubstitutionResult::SubstituterFailed);
        co_return std::nullopt;
    };

    auto search =
        co_await findFromSubstituters<std::optional<SubstitutionAttempt>>(worker, worker.getSubstituters(), attempt);

    if (search.found) {
        if (auto * failure = std::get_if<ExceptionPtr<BuildError>>(&*search.found))
            failure->rethrow();
        co_return std::get<build_success::Substituted<>>(*search.found);
    }

    /* A substituter that could not even be asked counts as a failed one,
       just like one that had the path but failed to deliver it. */
    substituterFailed = substituterFailed || search.someFailed;

    /* None left.  Terminate this goal and let someone else deal
       with it. */

    if (substituterFailed)
        worker.failedSubstitutions++;
    /* Also to account for the expected sizes the last attempt released. */
    worker.updateProgress();

    if (substituterFailed)
        throw build_error::TransientFailure(
            "some substituters failed to provide path '%s' (usually happens due to networking issues)",
            worker.store.printStorePath(storePath));
    throw build_error::NoSubstituters(
        "path '%s' is required, but there is no substituter that can build it", worker.store.printStorePath(storePath));
}

namespace {

GoalBase::Co<SubstitutionResult> tryToRun(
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

} // namespace nix
