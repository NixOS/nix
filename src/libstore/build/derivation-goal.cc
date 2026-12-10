#include <algorithm>

#include "nix/store/build/derivation-goal.hh"
#include "nix/store/build/drv-output-substitution-goal.hh"
#include "nix/store/build/derivation-building-goal.hh"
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

/**
 * Return `std::nullopt` if the output is unknown, e.g. un unbuilt
 * floating content-addressing derivation. Otherwise, returns a pair
 * of a `Realisation`, containing among other things the store path
 * of the wanted output, and a `PathStatus` with the
 * current status of that output.
 */
static std::optional<std::pair<UnkeyedRealisation, PathStatus>> checkPathValidity(
    Worker & worker,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode);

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
static GoalBase::Co<UnkeyedRealisation>
repairClosure(GoalContext & goal, const StorePath & drvPath, const Derivation & drv, const OutputName & wantedOutput);

GoalBase::Co<build_success::OutputRealisation> realiseDerivationOutput(
    GoalContext & goal,
    StorePath drvPath,
    ref<const Derivation> drv,
    OutputName wantedOutput,
    BuildMode buildMode,
    bool storeDerivation,
    std::map<StorePath, SingleDerivedPath::Built> inputOrigins)
{
    auto & worker = goal.worker;

    auto mcExpectedBuilds = std::make_unique<MaintainCount<uint64_t>>(worker.expectedBuilds);
    worker.updateProgress();

    /* Finish successfully, having obtained our output as `how` says. */
    auto success = [&](build_success::OutputRealisation how) {
        mcExpectedBuilds.reset();

        if (std::holds_alternative<build_success::Built<UnkeyedRealisation>>(how))
            worker.doneBuilds++;

        worker.updateProgress();

        return how;
    };

    /* Account for our failing with `ex`, without finishing yet: for
       when the failure is still to be passed on in some other way. */
    auto noteFailure = [&](const BuildError & ex) {
        mcExpectedBuilds.reset();

        worker.exitStatusFlags.update(ex);
        if (!dynamic_cast<const build_error::DependencyFailed *>(&ex))
            worker.failedBuilds++;

        worker.updateProgress();
    };

    /* Finish by failing with `ex`, thrown keeping its type. */
    auto fail = [&]<std::derived_from<BuildError> E>(E ex) {
        noteFailure(ex);
        throw std::move(ex);
    };

    goal.trace("have derivation");

    /* The wanted output comes from the request for it, so the derivation
       might not have it. */
    if (!drv->outputs.contains(wantedOutput))
        fail(BuildError(
            "derivation '%s' does not have wanted output '%s'", worker.store.printStorePath(drvPath), wantedOutput));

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
        /* Check what outputs paths are not already valid. */
        auto checkResult = checkPathValidity(worker, drvPath, *drv, wantedOutput, buildMode);

        /* If they are all valid, then we're done. */
        if (checkResult && checkResult->second == PathStatus::Valid && buildMode == bmNormal) {
            co_return success(build_success::AlreadyValid<UnkeyedRealisation>{checkResult->first});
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
                auto g = worker.makeDrvOutputSubstitutionGoal(id);
                substGoals.push_back(g);
                auto nrFailed = co_await goal.await(Goals{g});

                if (nrFailed == 0) {
                    assert(g->result);
                    auto pathGoal = worker.makePathSubstitutionGoal(g->result->outPath);
                    substGoals.push_back(pathGoal);
                    bool pathFailed = co_await goal.await(Goals{pathGoal}) > 0;

                    goal.trace("output path substituted");

                    if (pathFailed)
                        debug("The output path of the derivation output '%s' could not be substituted", id.to_string());
                }
            } else {
                auto * cap = getDerivationCA(*drv);
                auto pathGoal = worker.makePathSubstitutionGoal(
                    checkResult->first.outPath,
                    buildMode == bmRepair ? Repair : NoRepair,
                    cap ? std::optional{*cap} : std::nullopt);
                substGoals.push_back(pathGoal);
                waitees.push_back(pathGoal);
            }
        }

        // optimization depending on moved containers being empty afterwards
        // NOLINTNEXTLINE(bugprone-use-after-move)
        co_await goal.await(std::move(waitees));

        goal.trace("all outputs substituted (maybe)");

        assert(!type(*drv).isImpure());

        bool substituterFailed = std::ranges::any_of(substGoals, [](const GoalPtr & g) {
            auto * failure = g->getFailure();
            return failure && !dynamic_cast<const build_error::NoSubstituters *>(failure);
        });

        if (substituterFailed && !worker.settings.tryFallback) {
            fail(
                build_error::TransientFailure(
                    "some substitutes for the outputs of derivation '%s' failed (usually happens due to networking issues); try '--fallback' to build derivation from source ",
                    worker.store.printStorePath(drvPath)));
        }

        checkResult = checkPathValidity(worker, drvPath, *drv, wantedOutput, buildMode);

        bool allValid = checkResult && checkResult->second == PathStatus::Valid;

        if (buildMode == bmNormal && allValid) {
            co_return success(build_success::Substituted<UnkeyedRealisation>{checkResult->first});
        }
        if (buildMode == bmRepair && allValid) {
            co_return success(
                build_success::AlreadyValid<UnkeyedRealisation>{
                    co_await repairClosure(goal, drvPath, *drv, wantedOutput)});
        }
        if (buildMode == bmCheck && !allValid)
            throw Error(
                "some outputs of '%s' are not valid, so checking is not possible\n"
                "Hint: --rebuild and --check error if the derivation was not previously built and cannot be substituted.\n"
                "      Remove it to perform a fresh build, or use --repair to rewrite missing or corrupted builds in the store.",
                worker.store.printStorePath(drvPath));
    }

    if (shouldResolve(*drv)) {
        auto resolutionGoal = worker.makeDerivationResolutionGoal(drvPath, drv, buildMode);
        /* We'll handle the error below. */
        resolutionGoal->preserveFailure = true;
        auto nrFailed = co_await goal.await({resolutionGoal});

        if (nrFailed != 0) {
            auto * failure = resolutionGoal->getFailure();
            assert(failure);
            noteFailure(*failure);
            resolutionGoal->rethrowFailure();
        }

        auto & [pathResolved, drvResolved] = resolutionGoal->result->resolvedDrv;

        auto resolvedDrvGoal = worker.makeDerivationGoal(
            pathResolved,
            make_ref<const Derivation>(unresolve(drvResolved)),
            wantedOutput,
            buildMode,
            /*storeDerivation=*/true,
            resolutionGoal->result->inputOrigins);
        /* We'll handle the error below. */
        resolvedDrvGoal->preserveFailure = true;

        {
            Goals waitees{resolvedDrvGoal};
            co_await goal.await(std::move(waitees));
        }

        goal.trace("resolved derivation finished");

        if (!resolvedDrvGoal->result) {
            build_error::DependencyFailed e(
                "build of resolved derivation '%s' failed", worker.store.printStorePath(pathResolved));
            noteFailure(e);
            /* Keep the statistics of the build of the resolved derivation. */
            if (auto * timings = resolvedDrvGoal->getFailure()->buildTimings())
                e.throwFromBuild(*timings);
            throw e;
        }

        /* That the resolved derivation's output was there already means
           ours resolves to it. */
        co_return success(
            std::visit(
                overloaded{
                    [](const build_success::AlreadyValid<UnkeyedRealisation> & r) -> build_success::OutputRealisation {
                        return build_success::ResolvesToAlreadyValid<UnkeyedRealisation>{r.value};
                    },
                    [](const auto & r) -> build_success::OutputRealisation { return r; },
                },
                *resolvedDrvGoal->result));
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

        auto nrFailed = co_await goal.await(std::move(waitees));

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

    co_await goal.await({g});

    goal.trace("outer build done");

    /* Its failure, including the timings of a failed build, is ours. */
    if (!g->result)
        g->rethrowFailure();

    auto realisationOf = [&](const SingleDrvOutputs & builtOutputs) -> UnkeyedRealisation {
        if (buildMode == bmCheck) {
            /* In checking mode, the builder will not register any outputs.
               So we want to make sure the ones that we wanted to check are
               properly there. */
            return assertPathValidity(worker, drvPath, *drv, wantedOutput, buildMode);
        }
        /* Otherwise the builder will give us info for out output, but
           also for other outputs. Filter down to just our output so as
           not to leak info on unrelated things. */
        if (auto * realisation = get(builtOutputs, wantedOutput))
            return *realisation;
        /* If the wanted output is not in builtOutputs (e.g., because it
           was already valid and therefore not re-registered), we need to
           add it ourselves to ensure we return the correct information. */
        debug("BUG! wanted output '%s' not in builtOutputs, working around by adding it manually", wantedOutput);
        return assertPathValidity(worker, drvPath, *drv, wantedOutput, buildMode);
    };

    co_return std::visit(
        overloaded{
            [&](const build_success::AlreadyValid<SingleDrvOutputs> & outputs) -> build_success::OutputRealisation {
                return build_success::AlreadyValid<UnkeyedRealisation>{realisationOf(outputs.value)};
            },
            [&](const build_success::Built<SingleDrvOutputs> & outputs) -> build_success::OutputRealisation {
                return build_success::Built<UnkeyedRealisation>{realisationOf(outputs.value), outputs.timings};
            },
        },
        *g->result);
}

static GoalBase::Co<UnkeyedRealisation>
repairClosure(GoalContext & goal, const StorePath & drvPath, const Derivation & drv, const OutputName & wantedOutput)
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
            waitees.push_back(worker.makePathSubstitutionGoal(i, Repair));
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

static std::optional<std::pair<UnkeyedRealisation, PathStatus>> checkPathValidity(
    Worker & worker,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode)
{
    if (type(drv).isImpure())
        return std::nullopt;

    auto drvOutput = DrvOutput{drvPath, wantedOutput};

    std::optional<UnkeyedRealisation> mRealisation;

    if (auto * mOutput = get(drv.outputs, wantedOutput)) {
        if (auto mPath = mOutput->path(worker.store, drv.name, wantedOutput)) {
            mRealisation = UnkeyedRealisation{
                .outPath = std::move(*mPath),
            };
        }
    } else {
        throw Error(
            "derivation '%s' does not have wanted outputs '%s'", worker.store.printStorePath(drvPath), wantedOutput);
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
                        .outputName = wantedOutput,
                    },
                },
                NoCheckSigs);
        }

        return {{*mRealisation, status}};
    } else
        return std::nullopt;
}

static UnkeyedRealisation assertPathValidity(
    Worker & worker,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode)
{
    auto checkResult = checkPathValidity(worker, drvPath, drv, wantedOutput, buildMode);
    if (!(checkResult && checkResult->second == PathStatus::Valid))
        throw Error("some outputs are unexpectedly invalid");
    return checkResult->first;
}

} // namespace nix
