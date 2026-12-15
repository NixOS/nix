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
    : Goal(
          worker,
          init(
              std::move(drv),
              buildMode,
              storeDerivation,
              std::move(inputOrigins),
              /* Counted from now on, rather than from when the goal starts. */
              std::make_unique<MaintainCount<uint64_t>>(worker.expectedBuilds)))
    , drvPath(drvPath)
    , wantedOutput(wantedOutput)
{
    name = fmt("getting output '%s' from derivation '%s'", wantedOutput, worker.store.printStorePath(drvPath));
    trace("created");

    worker.updateProgress();
}

/**
 * Where the wanted output of @p drv is, if that is known without asking
 * substituters: from the build trace of our stores, or else statically.
 */
static std::optional<UnkeyedRealisation>
findOutput(Worker & worker, const StorePath & drvPath, const Derivation & drv, const OutputName & wantedOutput);

/**
 * The wanted output, if it is valid already, so that there is nothing to
 * do: when repairing, if it is also not corrupt, once its closure is
 * repaired. Never when checking, which builds anyway.
 */
static Goal::Co<std::optional<UnkeyedRealisation>> alreadyValid(
    Goal & goal,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode);

/**
 * Repair the closure of the wanted output of @p drv, whose own outputs
 * are known to be valid.
 */
static Goal::Co<void>
repairClosure(Goal & goal, const StorePath & drvPath, const Derivation & drv, const OutputName & wantedOutput);

/**
 * Obtain the wanted output from substituters, finding out where it is
 * from their build traces if need be: when repairing, also repair its
 * closure. Returns its realisation, or nothing if it is to be built.
 */
static Goal::Co<std::optional<UnkeyedRealisation>> substitute(
    Goal & goal,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode);

/**
 * Build `drv` by way of the derivation it resolves to, which a
 * `DerivationGoal` of its own builds (or substitutes). Returns the
 * result of that as one for the wanted output of `drv`, keeping the
 * statistics of the build.
 */
static Goal::Co<BuildResult> buildResolved(
    Goal & goal,
    const StorePath & drvPath,
    const ref<const Derivation> & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode);

Goal::Co<BuildResult> DerivationGoal::init(
    ref<const Derivation> drv,
    BuildMode buildMode,
    bool storeDerivation,
    std::map<StorePath, SingleDerivedPath::Built> inputOrigins,
    std::unique_ptr<MaintainCount<uint64_t>> mcExpectedBuilds)
{
    /* Finish with `res`, accounting for it. */
    auto finish = [&](BuildResult res) -> BuildResult {
        mcExpectedBuilds.reset();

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
            res.inner);

        worker.updateProgress();

        return res;
    };

    /* Finish by failing with `ex`. */
    auto fail = [&](BuildError ex) {
        finish({.inner = ex});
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
            if (auto valid = co_await alreadyValid(*this, drvPath, *drv, wantedOutput, buildMode))
                co_return finish(
                    {.inner = BuildResult::Success{
                         .status = BuildResult::Success::AlreadyValid,
                         .builtOutputs = {{wantedOutput, *valid}},
                     }});
            if (worker.settings.useSubstitutes && drvOptions.substitutesAllowed(worker.settings))
                if (auto substituted = co_await substitute(*this, drvPath, *drv, wantedOutput, buildMode))
                    /* When checking, we build anyway, now with something
                       to check against. */
                    if (buildMode != bmCheck)
                        co_return finish(
                            {.inner = BuildResult::Success{
                                 .status = buildMode == bmRepair ? BuildResult::Success::AlreadyValid
                                                                 : BuildResult::Success::Substituted,
                                 .builtOutputs = {{wantedOutput, *substituted}},
                             }});
        } catch (BuildError & e) {
            fail(std::move(e));
        }

        if (buildMode == bmCheck) {
            auto realisation = findOutput(worker, drvPath, *drv, wantedOutput);
            if (!realisation || !worker.store.isValidPath(realisation->outPath))
                throw Error(
                    "some outputs of '%s' are not valid, so checking is not possible\n"
                    "Hint: --rebuild and --check error if the derivation was not previously built and cannot be substituted.\n"
                    "      Remove it to perform a fresh build, or use --repair to rewrite missing or corrupted builds in the store.",
                    worker.store.printStorePath(drvPath));
        }
    }

    if (shouldResolve(*drv)) {
        try {
            co_return finish(co_await buildResolved(*this, drvPath, drv, wantedOutput, buildMode));
        } catch (BuildError & e) {
            fail(std::move(e));
        }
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

    if (auto * success = result.tryGetSuccess()) {
        /* The builder gives us info for our output, but also for other
           outputs. Filter down to just our output so as not to leak info
           on unrelated things. */
        std::erase_if(success->builtOutputs, [&](auto & output) { return output.first != wantedOutput; });

        /* If the wanted output is not in builtOutputs (e.g., because it
           was already valid and therefore not re-registered), we need to
           add it ourselves to ensure we return the correct information. */
        if (!success->builtOutputs.contains(wantedOutput)) {
            debug("BUG! wanted output '%s' not in builtOutputs, working around by adding it manually", wantedOutput);
            auto realisation = findOutput(worker, drvPath, *drv, wantedOutput);
            if (!realisation || !worker.store.isValidPath(realisation->outPath))
                throw Error("some outputs are unexpectedly invalid");
            success->builtOutputs = {{wantedOutput, *realisation}};
        }
    }

    co_return result;
}

static std::optional<UnkeyedRealisation>
findOutput(Worker & worker, const StorePath & drvPath, const Derivation & drv, const OutputName & wantedOutput)
{
    if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations))
        for (auto * drvStore : {&worker.evalStore, &worker.store})
            if (auto real = drvStore->queryRealisation(DrvOutput{drvPath, wantedOutput}))
                return *real;
    if (auto path = drv.outputs.at(wantedOutput).path(worker.store, drv.name, wantedOutput))
        return UnkeyedRealisation{.outPath = std::move(*path)};
    return std::nullopt;
}

/**
 * Record in the build trace that the wanted output is `realisation`,
 * which is valid. Without `ca-derivations`, it is not recorded, but
 * then nothing reads it either.
 */
static void recordOutput(
    Worker & worker, const StorePath & drvPath, const OutputName & wantedOutput, const UnkeyedRealisation & realisation)
{
    if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations))
        // We may know the output because it's a static output of the
        // derivation, and the output path is valid, but we don't have
        // its realisation stored (probably because it has been built
        // without the `ca-derivations` experimental feature).
        worker.store.registerDrvOutput(
            Realisation{
                realisation,
                {
                    .drvPath = drvPath,
                    .outputName = wantedOutput,
                },
            },
            NoCheckSigs);
}

static Goal::Co<std::optional<UnkeyedRealisation>> alreadyValid(
    Goal & goal,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode)
{
    auto & worker = goal.worker;

    if (buildMode == bmCheck)
        co_return std::nullopt;

    auto realisation = findOutput(worker, drvPath, drv, wantedOutput);
    if (!realisation || !worker.store.isValidPath(realisation->outPath))
        co_return std::nullopt;

    if (buildMode == bmRepair && !worker.pathContentsGood(realisation->outPath))
        co_return std::nullopt;

    recordOutput(worker, drvPath, wantedOutput, *realisation);

    if (buildMode == bmRepair)
        co_await repairClosure(goal, drvPath, drv, wantedOutput);

    co_return realisation;
}

static Goal::Co<std::optional<UnkeyedRealisation>> substitute(
    Goal & goal,
    const StorePath & drvPath,
    const Derivation & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode)
{
    auto & worker = goal.worker;

    /* The substitution goals we waited for, kept to tell afterwards
       whether any failure of theirs was more than a lack of
       substituters. */
    Goals substGoals;

    auto realisation = findOutput(worker, drvPath, drv, wantedOutput);
    if (!realisation) {
        auto g = worker.makeBuildTraceEntrySubstitutionGoal(DrvOutput{drvPath, wantedOutput});
        substGoals.push_back(g);
        if (co_await goal.await(Goals{g}) == 0) {
            assert(g->outputInfo);
            realisation = *g->outputInfo;
        }
    }

    bool substituted = false;
    if (realisation) {
        auto * cap = getDerivationCA(drv);
        auto pathGoal = upcast_goal(worker.makeStoreObjectSubstitutionGoal(
            realisation->outPath, buildMode == bmRepair ? Repair : NoRepair, cap ? std::optional{*cap} : std::nullopt));
        substGoals.push_back(pathGoal);
        substituted = co_await goal.await(Goals{pathGoal}) == 0;
    }

    goal.trace("all outputs substituted (maybe)");

    if (!substituted) {
        bool substituterFailed = std::ranges::any_of(substGoals, [](const GoalPtr & g) {
            auto * failure = g->buildResult ? g->buildResult->tryGetFailure() : nullptr;
            return failure && failure->status != BuildResult::Failure::NoSubstituters;
        });

        if (substituterFailed && !worker.settings.tryFallback)
            throw BuildError(
                BuildResult::Failure::TransientFailure,
                "some substitutes for the outputs of derivation '%s' failed (usually happens due to networking issues); try '--fallback' to build derivation from source ",
                worker.store.printStorePath(drvPath));

        co_return std::nullopt;
    }

    recordOutput(worker, drvPath, wantedOutput, *realisation);

    if (buildMode == bmRepair)
        co_await repairClosure(goal, drvPath, drv, wantedOutput);

    co_return realisation;
}

static Goal::Co<BuildResult> buildResolved(
    Goal & goal,
    const StorePath & drvPath,
    const ref<const Derivation> & drv,
    const OutputName & wantedOutput,
    BuildMode buildMode)
{
    auto & worker = goal.worker;

    auto resolutionGoal = worker.makeDerivationResolutionGoal(drvPath, drv, buildMode);
    /* We'll handle the error below. */
    resolutionGoal->preserveFailure = true;
    if (co_await goal.await({resolutionGoal}) != 0) {
        auto * failure = resolutionGoal->buildResult->tryGetFailure();
        assert(failure);
        throw BuildError(*failure);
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

    co_await goal.await({resolvedDrvGoal});

    goal.trace("resolved derivation finished");

    /* Keep the statistics of the build of the resolved derivation. */
    auto res = *resolvedDrvGoal->buildResult;
    std::visit(
        overloaded{
            [&](BuildResult::Success & resolvedSuccess) {
                /* A successful `DerivationGoal` always has its wanted output among
                   its built outputs. */
                auto * realisation = get(resolvedSuccess.builtOutputs, wantedOutput);
                assert(realisation);
                if (resolvedSuccess.status == BuildResult::Success::AlreadyValid)
                    resolvedSuccess.status = BuildResult::Success::ResolvesToAlreadyValid;
                resolvedSuccess.builtOutputs = {{wantedOutput, *realisation}};
            },
            [&](BuildResult::Failure & failure) {
                failure = BuildError{
                    BuildResult::Failure::DependencyFailed,
                    "build of resolved derivation '%s' failed",
                    worker.store.printStorePath(pathResolved),
                };
            },
        },
        res.inner);
    co_return res;
}

static Goal::Co<void>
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
}

} // namespace nix
