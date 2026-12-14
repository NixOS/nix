#include <algorithm>

#include "nix/store/build/derivation-goal.hh"
#include "nix/store/build/build-trace-entry-substitution-goal.hh"
#include "derivation-building.hh"
#include "nix/store/build/derivation-resolution-goal.hh"
#include "nix/store/derivation/resolution.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"
#include "nix/store/common-protocol.hh"
#include "nix/store/common-protocol-impl.hh" // Don't remove is actually needed
#include "nix/store/outputs-query.hh"

#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

namespace nix {

void DerivationGoal::anchor() {}

DerivationGoal::DerivationGoal(
    const StorePath & drvPath,
    ref<const Derivation> drv,
    const OutputName & wantedOutput,
    Worker & worker,
    BuildMode buildMode,
    bool storeDerivation,
    std::map<StorePath, SingleDerivedPath::Built> inputOrigins)
    : Goal(worker, init(storeDerivation, std::move(inputOrigins)))
    , drvPath(drvPath)
    , wantedOutput(wantedOutput)
    , drv{std::move(drv)}
    , buildMode(buildMode)
{

    name = fmt("getting output '%s' from derivation '%s'", wantedOutput, worker.store.printStorePath(drvPath));
    trace("created");

    mcExpectedBuilds = std::make_unique<MaintainCount<uint64_t>>(worker.expectedBuilds);
    worker.updateProgress();
}

/**
 * Aborts if any output is not valid or corrupt, and otherwise
 * returns a 'Realisation' for the wanted output.
 */
static UnkeyedRealisation assertPathValidity(
    Worker & worker,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode);

/**
 * Repair the closure of the wanted output of @p drv, whose own outputs
 * are known to be valid, returning its realisation once it is.
 */
static Goal::Co<UnkeyedRealisation>
repairClosure(Goal & goal, const StorePath & drvPath, const Derivation & drv, const OutputName & wantedOutput);

/**
 * Make the wanted output valid without building it, if it can be: it
 * may be valid already, or be substituted. Returns how it came to be
 * valid, with its realisation, or nothing if it is to be built.
 */
static Goal::Co<std::optional<std::pair<BuildResult::Success::Status, UnkeyedRealisation>>> substitute(
    Goal & goal,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode,
    const DerivationOptions<SingleDerivedPath> & drvOptions);

Goal::Co<BuildResult>
DerivationGoal::init(bool storeDerivation, std::map<StorePath, SingleDerivedPath::Built> inputOrigins)
{
    /* Finish with the given outcome. `statsFrom` is the result whose
       statistics of the build (e.g. its start time and CPU time) to
       keep, if any. */
    auto success = [&](BuildResult::Success::Status status,
                       UnkeyedRealisation builtOutput,
                       BuildResult statsFrom = {}) -> BuildResult {
        mcExpectedBuilds.reset();

        if (status == BuildResult::Success::Built)
            worker.doneBuilds++;

        worker.updateProgress();

        auto res = std::move(statsFrom);
        res.inner = BuildResult::Success{
            .status = status,
            .builtOutputs = {{wantedOutput, std::move(builtOutput)}},
        };
        return res;
    };

    /* Account for having failed with `ex`, without finishing yet: for
       when the failure is still to be returned, along with more of a
       `BuildResult`. */
    auto noteFailure = [&](const BuildError & ex) {
        mcExpectedBuilds.reset();

        worker.exitStatusFlags.updateFromStatus(ex.status);
        if (ex.status != BuildResult::Failure::DependencyFailed)
            worker.failedBuilds++;

        worker.updateProgress();
    };

    /* Finish by failing with `ex`. */
    auto fail = [&](BuildError ex) {
        noteFailure(ex);
        throw std::move(ex);
    };

    trace("have derivation");

    /* The wanted output comes from the request for it, so the derivation
       might not have it. */
    if (!drv->outputs.contains(wantedOutput))
        fail(BuildError(
            BuildResult::Failure::MiscFailure,
            "derivation '%s' does not have wanted output '%s'",
            worker.store.printStorePath(drvPath),
            wantedOutput));

    auto drvOptions = [&]() -> DerivationOptions<SingleDerivedPath> {
        try {
            return derivation::optionsFromStructuredAttrs(
                worker.store, drv->inputs, drv->env, get(drv->structuredAttrs));
        } catch (Error & e) {
            e.addTrace({}, "while parsing derivation '%s'", worker.store.printStorePath(drvPath));
            throw;
        }
    }();

    if (!type(*drv).hasKnownOutputPaths())
        experimentalFeatureSettings.require(Xp::CaDerivations);

    for (auto & i : outputsAndOptPaths(*drv, worker.store))
        if (i.second.second)
            worker.store.addTempRoot(*i.second.second);

    /* We don't yet have any safe way to cache an impure derivation at
       this step. */
    if (type(*drv).isImpure()) {
        experimentalFeatureSettings.require(Xp::ImpureDerivations);
    } else {
        try {
            if (auto valid = co_await substitute(*this, drvPath, *drv, wantedOutput, buildMode, drvOptions))
                co_return success(valid->first, valid->second);
        } catch (BuildError & e) {
            noteFailure(e);
            throw;
        }
    }

    if (shouldResolve(*drv)) {
        auto resolutionGoal = worker.makeDerivationResolutionGoal(drvPath, drv, buildMode);
        /* We'll handle the error below. */
        resolutionGoal->preserveFailure = true;
        auto nrFailed = co_await await({resolutionGoal});

        if (nrFailed != 0) {
            auto * failure = resolutionGoal->buildResult->tryGetFailure();
            assert(failure);
            fail(*failure);
        }

        assert(resolutionGoal->resolvedDrv);
        auto & [pathResolved, drvResolved] = *resolutionGoal->resolvedDrv;

        auto resolvedDrvGoal = worker.makeDerivationGoal(
            pathResolved,
            make_ref<const Derivation>(unresolve(drvResolved)),
            wantedOutput,
            buildMode,
            /*storeDerivation=*/true,
            resolutionGoal->inputOrigins);

        {
            Goals waitees{resolvedDrvGoal};
            co_await await(std::move(waitees));
        }

        trace("resolved derivation finished");

        auto resolvedResult = *resolvedDrvGoal->buildResult;

        co_return std::visit(
            overloaded{
                [&](const BuildResult::Success & resolvedSuccess) -> BuildResult {
                    /* A successful `DerivationGoal` always has its wanted output among
                       its built outputs (see `success`). */
                    auto * realisation = get(resolvedSuccess.builtOutputs, wantedOutput);
                    assert(realisation);

                    auto status = resolvedSuccess.status;
                    if (status == BuildResult::Success::AlreadyValid)
                        status = BuildResult::Success::ResolvesToAlreadyValid;

                    /* Keep the statistics of the build of the resolved derivation. */
                    return success(status, *realisation, resolvedResult);
                },
                [&](const BuildResult::Failure &) -> BuildResult {
                    BuildError ex{
                        BuildResult::Failure::DependencyFailed,
                        "build of resolved derivation '%s' failed",
                        worker.store.printStorePath(pathResolved),
                    };
                    noteFailure(ex);
                    /* Keep the statistics of the build of the resolved derivation. */
                    auto res = resolvedResult;
                    res.inner = std::move(ex);
                    return res;
                },
            },
            resolvedResult.inner);
    }

    /* Give up on substitution for the output we want, actually build this derivation */

    /* Project down to the `BasicDerivation` the builder consumes,
       adding the outputs of the input derivations to the input
       sources. */
    auto resolvedDrv = make_ref<const BasicDerivation>(drv->mapInputs([&](const std::set<SingleDerivedPath> & inputs) {
        StorePathSet srcs;
        for (auto & input : inputs)
            std::visit(
                overloaded{
                    [&](const SingleDerivedPath::Opaque & op) { srcs.insert(op.path); },
                    [&](const SingleDerivedPath::Built & built) {
                        auto depDrvPath = std::visit(
                            overloaded{
                                [&](const SingleDerivedPath::Opaque & op) { return op.path; },
                                [&](const SingleDerivedPath::Built &) -> StorePath { std::abort(); }},
                            built.drvPath->raw());
                        auto outMap = [&] {
                            for (auto * drvStore : {&worker.evalStore, &worker.store})
                                if (drvStore->isValidPath(depDrvPath))
                                    return worker.store.queryDerivationOutputMap(depDrvPath, drvStore);
                            assert(false);
                        }();
                        auto outMapPath = outMap.find(built.output);
                        if (outMapPath == outMap.end()) {
                            throw Error(
                                "derivation '%s' requires non-existent output '%s' from input derivation '%s'",
                                worker.store.printStorePath(drvPath),
                                built.output,
                                worker.store.printStorePath(depDrvPath));
                        }
                        srcs.insert(outMapPath->second);
                        /* Where it comes from, for obtaining it below if
                           need be. */
                        inputOrigins.insert_or_assign(outMapPath->second, built);
                    }},
                input.raw());
        return srcs;
    }));

    /* We are going to build, so now we need the contents of our inputs.
       Resolving only needed their paths, which may have come from the
       build trace without the objects themselves, or may be recorded
       there for objects since deleted. Obtain those by obtaining the
       derivation outputs they came from, which substitutes them or,
       failing that, builds them. (Inputs without an origin are left to
       `DerivationBuildingGoal`, which substitutes them.) */
    {
        Goals waitees;
        StorePathSet obtained;
        for (auto & i : resolvedDrv->inputs) {
            if (worker.store.isValidPath(i) || worker.evalStore.isValidPath(i))
                continue;
            auto * origin = get(inputOrigins, i);
            if (!origin)
                continue;
            obtained.insert(i);
            waitees.push_back(
                worker.makeGoal(DerivedPath::fromSingle(*origin), buildMode == bmRepair ? bmRepair : bmNormal));
        }

        auto nrFailed = co_await await(std::move(waitees));

        /* Counted as elsewhere: inputs that were cancelled because
           another one failed first do not count. */
        if (nrFailed != 0) {
            fail(dependenciesFailed(worker.store, drvPath, *drv, nrFailed));
        }

        /* An input obtained this way always comes back with the path it
           was resolved with:

           - floating CA case: its path came from a build trace entry recorded
             in the local store, so a rebuild giving another path is refused when
             its output is registered.

           - An impure input, built anew each time, is never obtained here: it
             was just built to resolve this derivation, so it is valid already.

           - Fixed CA or input-addressed: path is static so non-issue. In the
             deferred input-addressed case same arguments hold inductively --
             those must be undeferred in the same fashion within a single
             `Worker` instance.

           Bottom line is within a single `Worker` instance, everything
           happens once and is then committed, so non-determinism is never
           witnessed (except for with `bmCheck`, internally to one goal).
           */
        for (auto & path : obtained)
            assert(worker.store.isValidPath(path));
    }

    if (storeDerivation) {
        assert(std::ranges::none_of(drv->inputs, [](const auto & input) {
            return std::holds_alternative<SingleDerivedPath::Built>(input.raw());
        }));
        /* `writeDerivation` checks the derivation's references are valid,
           so the eval store's sources must be copied over first. */
        if (&worker.evalStore != &worker.store) {
            RealisedPath::Set inputSrcs;
            for (auto & i : resolvedDrv->inputs)
                if (worker.evalStore.isValidPath(i))
                    inputSrcs.insert(i);
            copyClosure(worker.evalStore, worker.store, inputSrcs);
        }
        /* Store the resolved derivation, as part of the record of
           what we're actually building */
        worker.store.writeDerivation(unresolve(*resolvedDrv));
    }

    auto g = worker.makeDerivationBuildingGoal(drvPath, resolvedDrv, buildMode);

    /* We will finish with it ourselves, as if we were the derivational goal. */
    g->preserveFailure = true;

    co_await await({g});

    trace("outer build done");

    auto result = *g->buildResult;

    if (auto * successP = result.tryGetSuccess()) {
        auto & success = *successP;
        if (buildMode == bmCheck) {
            /* In checking mode, the builder will not register any outputs.
               So we want to make sure the ones that we wanted to check are
               properly there. */
            success.builtOutputs = {{wantedOutput, assertPathValidity(worker, drvPath, *drv, wantedOutput, buildMode)}};
        } else {
            /* Otherwise the builder will give us info for out output, but
               also for other outputs. Filter down to just our output so as
               not to leak info on unrelated things. */
            for (auto it = success.builtOutputs.begin(); it != success.builtOutputs.end();) {
                if (it->first != wantedOutput) {
                    it = success.builtOutputs.erase(it);
                } else {
                    ++it;
                }
            }

            /* If the wanted output is not in builtOutputs (e.g., because it
               was already valid and therefore not re-registered), we need to
               add it ourselves to ensure we return the correct information. */
            if (success.builtOutputs.count(wantedOutput) == 0) {
                debug(
                    "BUG! wanted output '%s' not in builtOutputs, working around by adding it manually", wantedOutput);
                success.builtOutputs = {
                    {wantedOutput, assertPathValidity(worker, drvPath, *drv, wantedOutput, buildMode)}};
            }
        }
    }

    co_return result;
}

static Goal::Co<std::optional<std::pair<BuildResult::Success::Status, UnkeyedRealisation>>> substitute(
    Goal & goal,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode,
    const DerivationOptions<SingleDerivedPath> & drvOptions)
{
    auto & worker = goal.worker;

    /* Check what outputs paths are not already valid. */
    auto checkResult = checkOutput(worker, drvPath, drv, wantedOutput, buildMode);

    /* If they are all valid, then we're done. */
    if (checkResult && checkResult->second == PathStatus::Valid && buildMode == bmNormal) {
        co_return std::pair{BuildResult::Success::AlreadyValid, checkResult->first};
    }

    Goals waitees;

    /* The substitution goals we waited for, kept to tell afterwards
       whether any failure of theirs was more than a lack of
       substituters. */
    Goals substGoals;

    /* We are first going to try to create the invalid output paths
       through substitutes.  If that doesn't work, we'll build
       them. */
    if (worker.settings.useSubstitutes && drvOptions.substitutesAllowed(worker.settings)) {
        if (!checkResult) {
            DrvOutput id{drvPath, wantedOutput};
            auto g = worker.makeBuildTraceEntrySubstitutionGoal(id);
            substGoals.push_back(g);
            auto nrFailed = co_await goal.await(Goals{g});

            if (nrFailed == 0) {
                assert(g->outputInfo);
                auto pathGoal = upcast_goal(worker.makeStoreObjectSubstitutionGoal(g->outputInfo->outPath));
                substGoals.push_back(pathGoal);
                bool pathFailed = co_await goal.await(Goals{pathGoal}) > 0;

                goal.trace("output path substituted");

                if (pathFailed)
                    debug("The output path of the derivation output '%s' could not be substituted", id.to_string());
            }
        } else {
            auto * cap = getDerivationCA(drv);
            auto pathGoal = upcast_goal(worker.makeStoreObjectSubstitutionGoal(
                checkResult->first.outPath,
                buildMode == bmRepair ? Repair : NoRepair,
                cap ? std::optional{*cap} : std::nullopt));
            substGoals.push_back(pathGoal);
            waitees.push_back(pathGoal);
        }
    }

    // optimization depending on moved containers being empty afterwards
    // NOLINTNEXTLINE(bugprone-use-after-move)
    co_await goal.await(std::move(waitees));

    goal.trace("all outputs substituted (maybe)");

    assert(!type(drv).isImpure());

    bool substituterFailed = std::ranges::any_of(substGoals, [](const GoalPtr & g) {
        auto * failure = g->buildResult ? g->buildResult->tryGetFailure() : nullptr;
        return failure && failure->status != BuildResult::Failure::NoSubstituters;
    });

    if (substituterFailed && !worker.settings.tryFallback) {
        throw BuildError(
            BuildResult::Failure::TransientFailure,
            "some substitutes for the outputs of derivation '%s' failed (usually happens due to networking issues); try '--fallback' to build derivation from source ",
            worker.store.printStorePath(drvPath));
    }

    auto recheck = checkOutput(worker, drvPath, drv, wantedOutput, buildMode);

    bool allValid = recheck && recheck->second == PathStatus::Valid;

    if (buildMode == bmNormal && allValid) {
        co_return std::pair{BuildResult::Success::Substituted, recheck->first};
    }
    if (buildMode == bmRepair && allValid) {
        co_return std::pair{
            BuildResult::Success::AlreadyValid, co_await repairClosure(goal, drvPath, drv, wantedOutput)};
    }
    if (buildMode == bmCheck && !allValid)
        throw Error(
            "some outputs of '%s' are not valid, so checking is not possible\n"
            "Hint: --rebuild and --check error if the derivation was not previously built and cannot be substituted.\n"
            "      Remove it to perform a fresh build, or use --repair to rewrite missing or corrupted builds in the store.",
            worker.store.printStorePath(drvPath));

    co_return std::nullopt;
}

static Goal::Co<UnkeyedRealisation>
repairClosure(Goal & goal, const StorePath & drvPath, const Derivation & drv, const OutputName & wantedOutput)
{
    auto & worker = goal.worker;

    assert(!type(drv).isImpure());

    /* If we're repairing, we now know that our own outputs are valid.
       Now check whether the other paths in the outputs closure are
       good.  If not, then start derivation goals for the derivations
       that produced those outputs. */

    /* Get the output closure. */
    auto outputs = [&] {
        for (auto * drvStore : {&worker.evalStore, &worker.store})
            if (drvStore->isValidPath(drvPath))
                return deepQueryDerivationOutputMap(worker.store, drvPath, drvStore);

        OutputPathMap res;
        for (auto & [name, output] : outputsAndOptPaths(drv, worker.store))
            res.insert_or_assign(name, *output.second);
        return res;
    }();

    StorePathSet outputClosure;
    if (auto * mPath = get(outputs, wantedOutput)) {
        worker.store.computeFSClosure(*mPath, outputClosure);
    }

    /* Filter out our own outputs (which we have already checked). */
    for (auto & i : outputs)
        outputClosure.erase(i.second);

    /* Get all dependencies of this derivation so that we know which
       derivation is responsible for which path in the output
       closure. */
    StorePathSet inputClosure;

    /* If we're working from an in-memory derivation with no in-store
       `*.drv` file, we cannot do this part. */
    if (worker.store.isValidPath(drvPath))
        worker.store.computeFSClosure(drvPath, inputClosure);

    std::map<StorePath, StorePath> outputsToDrv;
    for (auto & i : inputClosure)
        if (i.isDerivation()) {
            auto depOutputs = worker.store.queryPartialDerivationOutputMap(i, &worker.evalStore);
            for (auto & j : depOutputs)
                if (j.second)
                    outputsToDrv.insert_or_assign(*j.second, i);
        }

    Goals waitees;

    /* The derivations to rebuild, once each however many of their
       outputs need repairing. */
    std::set<StorePath> derivationsToRebuild;

    /* Check each path (slow!). */
    for (auto & i : outputClosure) {
        if (worker.pathContentsGood(i))
            continue;
        printError(
            "found corrupted or missing path '%s' in the output closure of '%s'",
            worker.store.printStorePath(i),
            worker.store.printStorePath(drvPath));
        auto drvPath2 = outputsToDrv.find(i);
        if (drvPath2 == outputsToDrv.end())
            waitees.push_back(upcast_goal(worker.makeStoreObjectSubstitutionGoal(i, Repair)));
        else
            derivationsToRebuild.insert(drvPath2->second);
    }

    for (auto & deriver : derivationsToRebuild)
        waitees.push_back(worker.makeGoal(
            DerivedPath::Built{
                .drvPath = makeConstantStorePathRef(deriver),
                .outputs = OutputsSpec::All{},
            },
            bmRepair));

    bool haveWaitees = !waitees.empty();
    auto nrFailed = co_await goal.await(std::move(waitees));

    if (haveWaitees) {
        goal.trace("closure repaired");
        if (nrFailed > 0)
            throw Error(
                "some paths in the output closure of derivation '%s' could not be repaired",
                worker.store.printStorePath(drvPath));
    }
    co_return assertPathValidity(worker, drvPath, drv, wantedOutput, bmRepair);
}

template<typename InputsType>
std::optional<std::pair<UnkeyedRealisation, PathStatus>> checkOutput(
    Worker & worker,
    const StorePath & drvPath,
    const derivation::Derivation<InputsType, derivation::Output> & drv,
    const OutputName & outputName,
    BuildMode buildMode)
{
    if (type(drv).isImpure())
        return std::nullopt;

    auto drvOutput = DrvOutput{drvPath, outputName};

    std::optional<UnkeyedRealisation> mRealisation;

    if (auto * mOutput = get(drv.outputs, outputName)) {
        if (auto mPath = mOutput->path(worker.store, drv.name, outputName)) {
            mRealisation = UnkeyedRealisation{
                .outPath = std::move(*mPath),
            };
        }
    } else {
        throw Error(
            "derivation '%s' does not have wanted outputs '%s'", worker.store.printStorePath(drvPath), outputName);
    }

    if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations)) {
        for (auto * drvStore : {&worker.evalStore, &worker.store}) {
            if (auto real = drvStore->queryRealisation(drvOutput)) {
                mRealisation = *real;
                break;
            }
        }
    }

    if (mRealisation) {
        auto & outputPath = mRealisation->outPath;
        bool checkHash = buildMode == bmRepair;
        PathStatus status = !worker.store.isValidPath(outputPath)               ? PathStatus::Absent
                            : !checkHash || worker.pathContentsGood(outputPath) ? PathStatus::Valid
                                                                                : PathStatus::Corrupt;

        if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations) && status == PathStatus::Valid) {
            // We know the output because it's a static output of the
            // derivation, and the output path is valid, but we don't have
            // its realisation stored (probably because it has been built
            // without the `ca-derivations` experimental flag).
            worker.store.registerDrvOutput(
                Realisation{
                    *mRealisation,
                    {
                        .drvPath = drvPath,
                        .outputName = outputName,
                    },
                },
                NoCheckSigs);
        }

        return {{*mRealisation, status}};
    } else
        return std::nullopt;
}

template std::optional<std::pair<UnkeyedRealisation, PathStatus>>
checkOutput(Worker &, const StorePath &, const Derivation &, const OutputName &, BuildMode);
template std::optional<std::pair<UnkeyedRealisation, PathStatus>>
checkOutput(Worker &, const StorePath &, const BasicDerivation &, const OutputName &, BuildMode);

static UnkeyedRealisation assertPathValidity(
    Worker & worker,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode)
{
    auto checkResult = checkOutput(worker, drvPath, drv, wantedOutput, buildMode);
    if (!(checkResult && checkResult->second == PathStatus::Valid))
        throw Error("some outputs are unexpectedly invalid");
    return checkResult->first;
}

} // namespace nix
