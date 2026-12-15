#include <algorithm>

#include "nix/store/build/derivation-goal.hh"
#include "nix/store/build/build-trace-entry-substitution-goal.hh"
#include "nix/store/build/derived-build-trace-entry-substitution-goal.hh"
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
    BuildMode buildMode)
    : Goal(worker, init(std::move(drv), buildMode))
    , drvPath(drvPath)
    , wantedOutput(wantedOutput)
{
    name = fmt("getting output '%s' from derivation '%s'", wantedOutput, worker.store.printStorePath(drvPath));
    trace("created");
}

namespace derivation_goal {

/**
 * Repair the closure of the wanted output of @p drv, which is itself
 * valid (and not corrupt).
 */
static Goal::Co<void>
repairClosure(Goal & goal, const StorePath & drvPath, const Derivation & drv, const OutputName & wantedOutput);

} // namespace derivation_goal

Goal::Co<BuildResult> DerivationGoal::init(ref<const Derivation> drv, BuildMode buildMode)
{
    /* Finish by failing with `ex`, accounting for it in the exit status.
       (Builds are counted by `DerivationBuildingGoal`, which does them.) */
    auto fail = [&](BuildError ex) {
        worker.exitStatusFlags.updateFromStatus(ex.status);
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
        /* Where the output is, if that is known without asking
           substituters: from the build trace of our stores, or else
           statically. */
        auto realisation = [&]() -> std::optional<UnkeyedRealisation> {
            if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations))
                for (auto * drvStore : {&worker.evalStore, &worker.store})
                    if (auto real = drvStore->queryRealisation(DrvOutput{drvPath, wantedOutput}))
                        return *real;
            if (auto outPath = drv->outputs.at(wantedOutput).path(worker.store, drv->name, wantedOutput))
                return UnkeyedRealisation{.outPath = std::move(*outPath)};
            return std::nullopt;
        }();
        /* Whether it was found without the build trace goal, which
           records what it finds itself (and for a resolved derivation,
           under the resolved one, rather than as a "deep" entry under
           ours). */
        bool foundHere = realisation.has_value();

        /* How the output was obtained without building it, if it was. */
        std::optional<BuildResult::Success::Status> obtained;

        /* If it is valid already (and, when repairing, not corrupt), there
           is nothing to do. Not when checking, which builds anyway. */
        if (buildMode != bmCheck && realisation && worker.store.isValidPath(realisation->outPath)
            && (buildMode != bmRepair || worker.pathContentsGood(realisation->outPath))) {
            obtained = BuildResult::Success::AlreadyValid;
        } else if (worker.settings.useSubstitutes && drvOptions.substitutesAllowed(worker.settings)) {
            /* The substitution goals we waited for, kept to tell afterwards
               whether any failure of theirs was more than a lack of
               substituters. */
            Goals substGoals;
            if (!realisation) {
                /* Not known statically: from the build trace, resolving the
                   derivation first if it needs that. */
                auto g = worker.makeDerivedBuildTraceEntrySubstitutionGoal(
                    {makeConstantStorePathRef(drvPath), wantedOutput});
                substGoals.push_back(upcast_goal(g));
                if (co_await await(Goals{upcast_goal(g)}) == 0) {
                    assert(g->outputInfo);
                    realisation = *g->outputInfo;
                }
            }

            bool substituted = false;
            /* Whether it was valid already, without substituting it. */
            bool wasValid = false;
            if (realisation) {
                auto * cap = getDerivationCA(*drv);
                auto pathGoal = upcast_goal(worker.makeStoreObjectSubstitutionGoal(
                    realisation->outPath,
                    buildMode == bmRepair ? Repair : NoRepair,
                    cap ? std::optional{*cap} : std::nullopt));
                substGoals.push_back(pathGoal);
                substituted = co_await await(Goals{pathGoal}) == 0;
                wasValid =
                    substituted && pathGoal->buildResult->tryGetSuccess()->status == BuildResult::Success::AlreadyValid;
            }

            trace("all outputs substituted (maybe)");

            if (substituted) {
                /* When checking, we build anyway, now with something
                   to check against. */
                if (buildMode != bmCheck)
                    obtained = buildMode == bmRepair             ? BuildResult::Success::AlreadyValid
                               : wasValid && shouldResolve(*drv) ? BuildResult::Success::ResolvesToAlreadyValid
                                                                 : BuildResult::Success::Substituted;
            } else if (!worker.settings.tryFallback && std::ranges::any_of(substGoals, [](const GoalPtr & g) {
                           auto * failure = g->buildResult ? g->buildResult->tryGetFailure() : nullptr;
                           return failure && failure->status != BuildResult::Failure::NoSubstituters;
                       }))
                fail(BuildError(
                    BuildResult::Failure::TransientFailure,
                    "some substitutes for the outputs of derivation '%s' failed (usually happens due to networking issues); try '--fallback' to build derivation from source ",
                    worker.store.printStorePath(drvPath)));
        }

        /* Record it in the build trace, if we found it ourselves: we may
           know it because it is a static output of the derivation, and
           valid, but have no build trace entry for it (probably because it
           was built without the `ca-derivations` experimental feature).
           Without that feature, nothing reads the entry anyway. */
        if (obtained && foundHere && experimentalFeatureSettings.isEnabled(Xp::CaDerivations))
            worker.store.registerDrvOutput(
                Realisation{
.id = {
                        .drvPath = drvPath,
                        .outputName = wantedOutput,
                    },
.value = *realisation,
},
                NoCheckSigs);

        if (obtained && buildMode == bmRepair)
            co_await derivation_goal::repairClosure(*this, drvPath, *drv, wantedOutput);

        if (obtained)
            co_return BuildResult{
                .inner = BuildResult::Success{
                    .status = *obtained,
                    .builtOutputs = {{wantedOutput, *realisation}},
                }};

        if (buildMode == bmCheck) {
            if (!realisation || !worker.store.isValidPath(realisation->outPath))
                throw Error(
                    "some outputs of '%s' are not valid, so checking is not possible\n"
                    "Hint: --rebuild and --check error if the derivation was not previously built and cannot be substituted.\n"
                    "      Remove it to perform a fresh build, or use --repair to rewrite missing or corrupted builds in the store.",
                    worker.store.printStorePath(drvPath));
        }
    }

    /* Give up on substitution for the output we want, actually build this derivation */

    /* Resolve the derivation to the one to build: itself, with the
       outputs of its input derivations as input sources, or, if it
       needs resolving to a derivation of its own (see `shouldResolve`),
       that one. */
    auto resolutionGoal = worker.makeDerivationResolutionGoal(drvPath, drv, buildMode);
    /* We'll handle the error below. */
    resolutionGoal->preserveFailure = true;
    if (co_await await({resolutionGoal}) != 0) {
        auto * failure = resolutionGoal->buildResult->tryGetFailure();
        assert(failure);
        fail(BuildError(*failure));
    }

    /* Resolving only finds out the paths of the outputs of our input
       derivations, which may come from the build trace without the
       objects themselves, or may be recorded there for objects since
       deleted. But building needs their contents, so obtain those that
       are missing in full: substitute them or, failing that, build them.
       (Input sources are left to `DerivationBuildingGoal`, which
       substitutes them.) Those resolving had to build to find out their
       paths, such as an impure one, which is built anew each time, are
       valid already, and not built again. */
    {
        Goals waitees;
        for (auto & [input, path] : resolutionGoal->inputPaths)
            if (!worker.store.isValidPath(path) && !worker.evalStore.isValidPath(path))
                waitees.push_back(worker.makeGoal(
                    DerivedPath::fromSingle(SingleDerivedPath{input}), buildMode == bmRepair ? bmRepair : bmNormal));

        /* Counted as elsewhere: inputs that were cancelled because
           another one failed first do not count. */
        if (auto nrFailed = co_await await(std::move(waitees)))
            fail(dependenciesFailed(worker.store, drvPath, *drv, nrFailed));
    }
    assert(resolutionGoal->resolvedDrv);
    auto & [pathResolved, drvResolved] = *resolutionGoal->resolvedDrv;
    bool resolved = pathResolved != drvPath;

    {
        /* Each input obtained above comes back with the path it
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
        StorePathSet sources;
        for (auto & input : drv->inputs)
            if (auto * opaque = std::get_if<SingleDerivedPath::Opaque>(&input.raw()))
                sources.insert(opaque->path);
        for (auto & path : drvResolved.inputs)
            if (!sources.contains(path))
                assert(worker.store.isValidPath(path));
    }

    if (resolved) {
        /* `writeDerivation` checks the derivation's references are valid,
           so the eval store's sources must be copied over first. */
        if (&worker.evalStore != &worker.store) {
            RealisedPath::Set inputSrcs;
            for (auto & i : drvResolved.inputs)
                if (worker.evalStore.isValidPath(i))
                    inputSrcs.insert(i);
            copyClosure(worker.evalStore, worker.store, inputSrcs);
        }
        /* Store the resolved derivation, as part of the record of
           what we're actually building */
        worker.store.writeDerivation(unresolve(drvResolved));
    }

    auto g = worker.makeDerivationBuildingGoal(pathResolved, make_ref<const BasicDerivation>(drvResolved), buildMode);

    /* We will finish with it ourselves, as if we were the derivational
       goal. Except when building a derivation this one resolved to: then
       its failure is reported as it is, and ours is a failure of a
       dependency (see below). */
    g->preserveFailure = !resolved;

    co_await await({g});

    trace("outer build done");

    auto result = *g->buildResult;

    if (auto * success = result.tryGetSuccess()) {
        /* The builder gives us info for our output, but also for other
           outputs. Filter down to just our output so as not to leak info
           on unrelated things. */
        std::erase_if(success->builtOutputs, [&](auto & output) { return output.first != wantedOutput; });

        /* `DerivationBuildingGoal` returns all the outputs, including
           those that were valid already. */
        assert(success->builtOutputs.contains(wantedOutput));

        if (resolved && success->status == BuildResult::Success::AlreadyValid)
            success->status = BuildResult::Success::ResolvesToAlreadyValid;
    } else if (resolved)
        /* Returned rather than thrown (with `fail`), to keep the
           statistics of the build. Being `DependencyFailed`, it needs no
           accounting for in the exit status anyway. */
        result.inner = BuildError{
            BuildResult::Failure::DependencyFailed,
            "build of resolved derivation '%s' failed",
            worker.store.printStorePath(pathResolved),
        };

    co_return result;
}

namespace derivation_goal {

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

} // namespace derivation_goal

} // namespace nix
