#include "nix/store/build/goals.hh"
#include "nix/store/build/derivation-building-misc.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/derivation/options.hh"
#include "nix/store/derivation/resolution.hh"
#include "nix/store/outputs-query.hh"
#include "nix/util/util.hh"
#include <algorithm>
#include <array>
#include <ranges>

namespace nix {

asio::awaitable<std::shared_ptr<const Resolution>>
resolveDerivation(GoalContext & goal, StorePath drvPath, ref<const Derivation> drv)
{
    auto & worker = goal.worker;

    /* Resolve each input that is an output of a derivation: only its
       path is needed, not its contents. */
    std::map<SingleDerivedPath::Built, std::shared_ptr<Goal<OutputResolution>>> inputGoals;
    {
        Goals waitees;
        for (const auto & input : drv->inputs)
            if (auto * built = std::get_if<SingleDerivedPath::Built>(&input.raw())) {
                auto g = worker.makeOutputResolutionGoal(*built);
                inputGoals.insert_or_assign(*built, g);
                waitees.push_back(g);
            }

        if (auto nrFailed = co_await goal.await(std::move(waitees)))
            throw dependenciesFailed(worker.store, drvPath, *drv, nrFailed);

        goal.trace("all inputs resolved");
    }

    auto inputPath = [&](const SingleDerivedPath::Built & input) -> const StorePath & {
        auto * g = get(inputGoals, input);
        assert(g && (*g)->result && (*g)->result->value);
        return (*g)->result->value->outPath;
    };

    auto resolution = std::make_shared<Resolution>(Resolution{
        .drvPath = drvPath,
        .drv = make_ref<const BasicDerivation>(drv->mapInputs([&](const std::set<SingleDerivedPath> & inputs) {
            StorePathSet srcs;
            for (auto & input : inputs)
                std::visit(
                    overloaded{
                        [&](const SingleDerivedPath::Opaque & op) { srcs.insert(op.path); },
                        [&](const SingleDerivedPath::Built & built) { srcs.insert(inputPath(built)); },
                    },
                    input.raw());
            return srcs;
        })),
    });

    for (auto & [input, _] : inputGoals)
        resolution->inputOrigins.insert_or_assign(inputPath(input), input);

    /* A derivation that does not need resolving (see `shouldResolve`)
       is resolved in place: built as it is, only with the outputs of
       its input derivations as input sources, rather than as a
       derivation of its own. In particular, it keeps its output paths,
       which resolving it would compute anew. */
    if (shouldResolve(*drv)) {
        experimentalFeatureSettings.require(Xp::CaDerivations);

        /* We are be able to resolve this derivation based on the
           now-known results of dependencies. */
        auto attempt = tryResolve(
            *drv,
            worker.store,
            [&](ref<const SingleDerivedPath> inputDrv, const std::string & outputName) -> std::optional<StorePath> {
                return inputPath(SingleDerivedPath::Built{inputDrv, outputName});
            });

        /* Every input was resolved above. */
        assert(attempt);

        resolution->drvPath = computeStorePath(worker.store, unresolve(*attempt));
        resolution->drv = make_ref<const BasicDerivation>(std::move(*attempt));

        Activity act(
            *logger,
            lvlInfo,
            actBuildWaiting, /* TODO: Is this the right type of activity? */
            fmt("resolved derivation: '%s' -> '%s'",
                worker.store.printStorePath(drvPath),
                worker.store.printStorePath(resolution->drvPath)),
            std::to_array<Logger::Field>({
                worker.store.printStorePath(drvPath),
                worker.store.printStorePath(resolution->drvPath),
            }));
    }

    co_return resolution;
}

namespace output_goals {

/**
 * Fail with @p ex, accounting for it in the exit status. (Builds are
 * counted by the goals building them.)
 */
[[noreturn]] static void fail(Worker & worker, BuildError ex)
{
    worker.exitStatusFlags.updateFromStatus(ex.status);
    throw std::move(ex);
}

} // namespace output_goals

asio::awaitable<LoadedDerivation> getDerivation(GoalContext & goal, const SingleDerivedPath & drvReq)
{
    auto & worker = goal.worker;

    auto drvPath = co_await std::visit(
        overloaded{
            [&](const SingleDerivedPath::Opaque & opaque) -> asio::awaitable<StorePath> { co_return opaque.path; },
            [&](const SingleDerivedPath::Built & built) -> asio::awaitable<StorePath> {
                goal.trace("need to realise dynamic derivation first");
                auto g = worker.makeOutputRealisationGoal(built, bmNormal);
                if (co_await goal.await({g}) > 0)
                    throw BuildError(
                        BuildResult::Failure::DependencyFailed,
                        "failed to obtain derivation of '%s'",
                        drvReq.to_string(worker.store));
                co_return g->result->tryGetSuccess()->builtOutputs.at(built.output).outPath;
            },
        },
        drvReq.raw());

    if (auto * drv = get(worker.knownDerivations, drvPath))
        co_return LoadedDerivation{
            .drvPath = drvPath,
            .drv = *drv,
        };

    /* Make `drvPath` a temporary root *before* checking whether it's
       valid. Otherwise the garbage collector could delete it right after
       the check, and we would skip obtaining it but then fail to read
       it below. */
    worker.evalStore.addTempRoot(drvPath);

    if (!worker.evalStore.isValidPath(drvPath) && !worker.store.isValidPath(drvPath)) {
        goal.trace("need to obtain drv");
        auto g = worker.makeStoreObjectSubstitutionGoal(drvPath);
        if (co_await goal.await({g}) > 0)
            throw BuildError(
                BuildResult::Failure::DependencyFailed,
                "failed to obtain derivation of '%s'",
                drvReq.to_string(worker.store));
    }

    /* It is probably in the eval store, but it might be in the main
       store: dynamic derivations are built, and so are found there. */
    for (auto * drvStore : {&worker.evalStore, &worker.store})
        if (drvStore->isValidPath(drvPath))
            co_return LoadedDerivation{
                .drvPath = drvPath,
                .drv = make_ref<const Derivation>(drvStore->readDerivation(drvPath)),
            };

    /* This can only happen if something deleted the derivation despite
       the temporary root. */
    throw Error("derivation '%s' disappeared while trying to build it", worker.store.printStorePath(drvPath));
}

namespace output_goals {

/**
 * The wanted output comes from the request for it, so the derivation
 * might not have it.
 */
static void
checkHasOutput(Worker & worker, const StorePath & drvPath, const Derivation & drv, const OutputName & output)
{
    if (!drv.outputs.contains(output))
        fail(
            worker,
            BuildError(
                BuildResult::Failure::MiscFailure,
                "derivation '%s' does not have wanted output '%s'",
                worker.store.printStorePath(drvPath),
                output));
}

static DerivationOptions<SingleDerivedPath>
parseOptions(Worker & worker, const StorePath & drvPath, const Derivation & drv)
{
    try {
        return derivation::optionsFromStructuredAttrs(worker.store, drv.inputs, drv.env, get(drv.structuredAttrs));
    } catch (Error & e) {
        e.addTrace({}, "while parsing derivation '%s'", worker.store.printStorePath(drvPath));
        throw;
    }
}

/**
 * Find out which store object @p output of @p drv is without building
 * it: statically, or from the base build trace entry of the derivation
 * resolved.
 *
 * @return Nothing if there is no such entry: then resolution is stuck.
 */
static asio::awaitable<std::optional<build_trace::Value>> lookUpOutput(
    GoalContext & goal, const StorePath & drvPath, const ref<const Derivation> & drv, const OutputName & output)
{
    auto & worker = goal.worker;

    /* If the derivation fixes the output's path statically, that is the
       answer. */
    if (auto path = drv->outputs.at(output).path(worker.store, drv->name, output))
        co_return build_trace::Value{.outPath = std::move(*path)};

    /* An impure derivation's outputs are never in the build trace, nor
       registered locally (see `registerOutputs`): it is built anew every
       time. So there is no entry to find, and resolving it to look one
       up, which builds its impure inputs, would be in vain. */
    if (type(*drv).isImpure())
        co_return std::nullopt;

    /* Base build trace entries are only for resolved derivations, so
       resolve it first. */
    auto resolutionGoal = worker.makeDerivationResolutionGoal(drvPath, drv);
    /* If it cannot be resolved, it cannot be built either, which is for
       the build that follows to report. As far as the build trace goes,
       there is just no entry. */
    resolutionGoal->preserveFailure = true;
    if (co_await goal.await({resolutionGoal}) > 0)
        co_return std::nullopt;

    build_trace::Key key{
        .drvPath = (*resolutionGoal->result)->drvPath,
        .outputName = output,
    };

    /* A derivation that is cheaper to build than to substitute (see
       `allowSubstitutes`) is not looked up in substituters, only
       locally. */
    if (!parseOptions(worker, drvPath, *drv).substitutesAllowed(worker.settings)) {
        for (auto * store : {&worker.store, &worker.evalStore})
            if (auto value = store->queryRealisation(key))
                co_return *value;
        co_return std::nullopt;
    }

    auto g = worker.makeBuildTraceEntrySubstitutionGoal(key);
    g->preserveFailure = true;
    if (co_await goal.await({g}) > 0)
        throw *g->getFailure();
    co_return *g->result;
}

/**
 * Build @p drv to obtain its output @p output: resolve it, obtain the
 * contents of its inputs, and build the derivation it resolves to (with
 * `buildBasicDerivation`).
 *
 * This is where builds of derivations start: `resolveOutput` builds with
 * it when resolution is stuck, and `realiseOutput` when an output it
 * knows the path of cannot be obtained otherwise, and when checking.
 */
static asio::awaitable<BuildResult> buildOutput(
    GoalContext & goal,
    const StorePath & drvPath,
    const ref<const Derivation> & drv,
    const OutputName & output,
    BuildMode buildMode)
{
    auto & worker = goal.worker;

    auto resolutionGoal = worker.makeDerivationResolutionGoal(drvPath, drv);
    /* We'll handle the error below. */
    resolutionGoal->preserveFailure = true;
    if (co_await goal.await({resolutionGoal}) > 0)
        fail(worker, BuildError(*resolutionGoal->getFailure()));
    std::shared_ptr<const Resolution> resolution = *resolutionGoal->result;
    bool resolved = resolution->drvPath != drvPath;

    /* Building needs the contents of the inputs, not just their paths
       (which is all resolving needed). Obtain those that are missing:
       by realising the output they came from, which substitutes it or,
       failing that, builds it, or else (for input sources) substituting
       them. */
    {
        /* Copy the input sources from the eval store to the build store.

           Note that some inputs might not be in the eval store because
           they are (resolved) derivation outputs in a resolved derivation. */
        if (&worker.evalStore != &worker.store) {
            RealisedPath::Set inputSrcs;
            for (auto & i : resolution->drv->inputs)
                if (worker.evalStore.isValidPath(i))
                    inputSrcs.insert(i);
            copyClosure(worker.evalStore, worker.store, inputSrcs);
        }

        Goals waitees;
        for (auto & i : resolution->drv->inputs) {
            if (worker.store.isValidPath(i))
                continue;
            if (auto * origin = get(resolution->inputOrigins, i))
                waitees.push_back(
                    worker.makeOutputRealisationGoal(*origin, buildMode == bmRepair ? bmRepair : bmNormal));
            else if (worker.settings.useSubstitutes)
                waitees.push_back(worker.makeStoreObjectSubstitutionGoal(i));
            else
                throw Error(
                    "dependency '%s' of '%s' does not exist, and substitution is disabled",
                    worker.store.printStorePath(i),
                    worker.store.printStorePath(drvPath));
        }

        /* Counted as elsewhere: inputs that were cancelled because
           another one failed first do not count. */
        if (auto nrFailed = co_await goal.await(std::move(waitees)))
            fail(worker, dependenciesFailed(worker.store, drvPath, *drv, nrFailed));

        /* Each input obtained above comes back with the path it was
           resolved with:

           - floating CA case: its path came from a build trace entry
             recorded in the local store, so a rebuild giving another path
             is refused when its output is registered.

           - An impure input, built anew each time, is never obtained here:
             it was just built to resolve this derivation, so it is valid
             already.

           - Fixed CA or input-addressed: path is static so non-issue. In
             the deferred input-addressed case same arguments hold
             inductively -- those must be undeferred in the same fashion
             within a single `Worker` instance.

           Bottom line is within a single `Worker` instance, everything
           happens once and is then committed, so non-determinism is never
           witnessed (except for with `bmCheck`, internally to one goal).
           */
        for (auto & i : resolution->drv->inputs)
            assert(worker.store.isValidPath(i));
    }

    /* Store the resolved derivation, as part of the record of what we're
       actually building. */
    if (resolved)
        worker.store.writeDerivation(unresolve(*resolution->drv));

    auto g = worker.makeDerivationBuildingGoal(resolution->drvPath, resolution->drv, buildMode);

    /* We will finish with it ourselves, as if we were the derivational
       goal. Except when building a derivation this one resolved to: then
       its failure is reported as it is, and ours is a failure of a
       dependency (see below). */
    g->preserveFailure = !resolved;

    co_await goal.await({g});

    goal.trace("build done");

    auto result = g->result ? *g->result : BuildResult{.inner = *g->getFailure()};

    if (auto * success = result.tryGetSuccess()) {
        /* The builder gives us info for our output, but also for other
           outputs. Filter down to just our output so as not to leak info
           on unrelated things. */
        std::erase_if(success->builtOutputs, [&](auto & o) { return o.first != output; });

        /* In checking mode, the builder will not register any outputs. So
           we take the one we checked, which is there, as it was. */
        if (!success->builtOutputs.contains(output)) {
            auto value = [&]() -> build_trace::Value {
                if (auto real = worker.store.queryRealisation({.drvPath = resolution->drvPath, .outputName = output}))
                    return *real;
                if (auto path = resolution->drv->outputs.at(output).path(worker.store, resolution->drv->name, output))
                    return {.outPath = std::move(*path)};
                throw Error("some outputs are unexpectedly invalid");
            }();
            success->builtOutputs.insert_or_assign(output, std::move(value));
        }

        if (resolved && success->status == BuildResult::Success::AlreadyValid)
            success->status = BuildResult::Success::ResolvesToAlreadyValid;
    } else if (resolved)
        /* Returned rather than thrown (with `fail`), to keep the
           statistics of the build. Being `DependencyFailed`, it needs no
           accounting for in the exit status anyway. */
        result.inner = BuildError{
            BuildResult::Failure::DependencyFailed,
            "build of resolved derivation '%s' failed",
            worker.store.printStorePath(resolution->drvPath),
        };

    co_return result;
}

/**
 * Repair the closure of the wanted output of @p drv, which is itself
 * valid (and not corrupt).
 */
static asio::awaitable<void>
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
            waitees.push_back(worker.makeStoreObjectSubstitutionGoal(i, Repair));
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

/**
 * Substitute the output @p value of @p drv, if substituting it is
 * allowed.
 *
 * @return Whether it was substituted. A substituter failing (rather
 * than just not having it) is thrown, unless we may fall back on
 * building (`--fallback`).
 */
static asio::awaitable<bool> substituteOutput(
    GoalContext & goal,
    const StorePath & drvPath,
    const Derivation & drv,
    const build_trace::Value & value,
    RepairFlag repair)
{
    auto & worker = goal.worker;

    if (!worker.settings.useSubstitutes || !parseOptions(worker, drvPath, drv).substitutesAllowed(worker.settings))
        co_return false;

    auto * cap = getDerivationCA(drv);
    auto g = worker.makeStoreObjectSubstitutionGoal(value.outPath, repair, cap ? std::optional{*cap} : std::nullopt);
    if (co_await goal.await({g}) == 0)
        co_return true;

    if (!worker.settings.tryFallback && g->getFailure()->status != BuildResult::Failure::NoSubstituters)
        fail(
            worker,
            BuildError(
                BuildResult::Failure::TransientFailure,
                "some substitutes for the outputs of derivation '%s' failed (usually happens due to networking issues); try '--fallback' to build derivation from source ",
                worker.store.printStorePath(drvPath)));

    co_return false;
}

/**
 * Check @p output of @p drv: build it again, and compare the result
 * with the output as it is, which must therefore be obtained without
 * building it.
 */
static asio::awaitable<BuildResult>
checkOutput(GoalContext & goal, const StorePath & drvPath, const ref<const Derivation> & drv, const OutputName & output)
{
    auto & worker = goal.worker;

    auto value = co_await lookUpOutput(goal, drvPath, drv, output);

    if (value && !worker.store.isValidPath(value->outPath))
        co_await substituteOutput(goal, drvPath, *drv, *value, NoRepair);

    if (!value || !worker.store.isValidPath(value->outPath))
        throw Error(
            "some outputs of '%s' are not valid, so checking is not possible\n"
            "Hint: --rebuild and --check error if the derivation was not previously built and cannot be substituted.\n"
            "      Remove it to perform a fresh build, or use --repair to rewrite missing or corrupted builds in the store.",
            worker.store.printStorePath(drvPath));

    co_return co_await buildOutput(goal, drvPath, drv, output, bmCheck);
}

} // namespace output_goals

asio::awaitable<OutputResolution> resolveOutput(GoalContext & goal, SingleDerivedPath::Built id)
{
    using namespace output_goals;

    auto [drvPath, drv] = co_await getDerivation(goal, *id.drvPath);
    checkHasOutput(goal.worker, drvPath, *drv, id.output);

    if (auto value = co_await lookUpOutput(goal, drvPath, drv, id.output))
        co_return OutputResolution{.value = std::move(*value)};

    /* Stuck: no build trace has an entry for it. Building it adds one. */
    goal.trace("no build trace entry, building");
    auto result = co_await buildOutput(goal, drvPath, drv, id.output, bmNormal);

    OutputResolution resolution;
    if (auto * success = result.tryGetSuccess())
        resolution.value = success->builtOutputs.at(id.output);
    resolution.built = std::move(result);
    co_return resolution;
}

asio::awaitable<BuildResult> realiseOutput(GoalContext & goal, SingleDerivedPath::Built id, BuildMode buildMode)
{
    using namespace output_goals;

    auto & worker = goal.worker;
    auto & wantedOutput = id.output;

    auto [drvPath, drv] = co_await getDerivation(goal, *id.drvPath);
    checkHasOutput(worker, drvPath, *drv, wantedOutput);

    if (!type(*drv).hasKnownOutputPaths())
        experimentalFeatureSettings.require(Xp::CaDerivations);

    for (auto & i : outputsAndOptPaths(*drv, worker.store))
        if (i.second.second)
            worker.store.addTempRoot(*i.second.second);

    /* We don't yet have any safe way to cache an impure derivation, so
       it is built anew every time. */
    if (type(*drv).isImpure()) {
        experimentalFeatureSettings.require(Xp::ImpureDerivations);
        co_return co_await buildOutput(goal, drvPath, drv, wantedOutput, buildMode);
    }

    if (buildMode == bmCheck)
        co_return co_await checkOutput(goal, drvPath, drv, wantedOutput);

    /* Which store object it is: finding that out may have built it, in
       which case it is obtained already, and that build is our result. */
    auto resolutionGoal = worker.makeOutputResolutionGoal(id);
    /* We will finish with its failure ourselves, as if it were ours. */
    resolutionGoal->preserveFailure = true;
    if (co_await goal.await({resolutionGoal}) > 0) {
        if (resolutionGoal->result && resolutionGoal->result->built)
            co_return *resolutionGoal->result->built;
        fail(worker, BuildError(*resolutionGoal->getFailure()));
    }
    if (resolutionGoal->result->built)
        co_return *resolutionGoal->result->built;
    auto & value = *resolutionGoal->result->value;

    /* Otherwise it is valid already (and, when repairing, not corrupt),
       or can be substituted, or else it is built. */
    auto status = co_await [&]() -> asio::awaitable<std::optional<BuildResult::Success::Status>> {
        if (worker.store.isValidPath(value.outPath)
            && (buildMode != bmRepair || worker.pathContentsGood(value.outPath)))
            co_return buildMode == bmNormal && shouldResolve(*drv) ? BuildResult::Success::ResolvesToAlreadyValid
                                                                   : BuildResult::Success::AlreadyValid;
        if (co_await substituteOutput(goal, drvPath, *drv, value, buildMode == bmRepair ? Repair : NoRepair))
            co_return buildMode == bmRepair ? BuildResult::Success::AlreadyValid : BuildResult::Success::Substituted;
        co_return std::nullopt;
    }();

    if (!status)
        co_return co_await buildOutput(goal, drvPath, drv, wantedOutput, buildMode);

    /* Record it in the build trace, if its path is static: we may know it
       because it is a static output of the derivation, and valid, but
       have no build trace entry for it (probably because it was built
       without the `ca-derivations` experimental feature). Without that
       feature, nothing reads the entry anyway. */
    if (experimentalFeatureSettings.isEnabled(Xp::CaDerivations)
        && drv->outputs.at(wantedOutput).path(worker.store, drv->name, wantedOutput))
        worker.store.registerDrvOutput(
            {
                .id =
                    {
                        .drvPath = drvPath,
                        .outputName = wantedOutput,
                    },
                .value = value,
            },
            NoCheckSigs);

    if (buildMode == bmRepair)
        co_await repairClosure(goal, drvPath, *drv, wantedOutput);

    co_return BuildResult{
        .inner = BuildResult::Success{
            .status = *status,
            .builtOutputs = {{wantedOutput, value}},
        }};
}

asio::awaitable<BuildResult> derivationTrampoline(
    GoalContext & goal, ref<const SingleDerivedPath> drvReq, OutputsSpec wantedOutputs, BuildMode buildMode)
{
    auto & worker = goal.worker;

    /* Which outputs those are: listing all of them is the only reason to
       get the derivation here. */
    auto outputNames = co_await std::visit(
        overloaded{
            [&](const OutputsSpec::Names & names) -> asio::awaitable<OutputsSpec::Names> { co_return names; },
            [&](const OutputsSpec::All &) -> asio::awaitable<OutputsSpec::Names> {
                auto [_, drv] = co_await getDerivation(goal, *drvReq);
                StringSet outputs;
                for (auto & [outputName, _] : drv->outputs)
                    outputs.insert(outputName);
                co_return OutputsSpec::Names{std::move(outputs)};
            },
        },
        wantedOutputs.raw);

    /* Must have at least one wanted output. This is assumed below. */
    assert(!outputNames.empty());

    goal.trace("will kick off goals per wanted output");

    /* One goal per output, shared with any other request for it. */
    std::vector<std::shared_ptr<Goal<BuildResult>>> concreteDrvGoals;
    for (auto & output : outputNames) {
        auto g = worker.makeOutputRealisationGoal({drvReq, output}, buildMode);
        /* We will finish with it ourselves, as if we were the derivational goal. */
        g->preserveFailure = true;
        concreteDrvGoals.push_back(std::move(g));
    }

    auto nrFailed = co_await goal.await(Goals(concreteDrvGoals.begin(), concreteDrvGoals.end()));

    goal.trace("outer build done");

    if (nrFailed != 0) {
        auto gi = std::ranges::find_if(concreteDrvGoals, [](const auto & goal) -> bool {
            /* Note that without --keep-going waitees might be cancelled before
               we are woken up. */
            return goal->getFailure();
        });

        assert(gi != concreteDrvGoals.end() && "expected a failing goal");
        auto & g = *gi;
        const auto * failure = g->getFailure();
        assert(failure && "failing goal does not report a failed build result");

        /* Report the exit status of *some* failing goal. This might not be strictly
           correct, since multiple subgoals can fail independently, but this should be
           a good enough heuristic without --keep-going. Return its whole result,
           including the statistics of the build (e.g. its start time and CPU
           time). */
        if (g->result)
            co_return *g->result;
        throw *failure;
    }

    SingleDrvOutputs outputs;

    auto successes = std::views::transform(concreteDrvGoals, [](const auto & a) -> const BuildResult::Success & {
        auto * success = a->result->tryGetSuccess();
        assert(success && "goal succeeded, but some waitees do not report a successful status");
        return *success;
    });

    for (const auto & success : successes)
        std::ranges::copy(success.builtOutputs, std::inserter(outputs, outputs.end()));

    auto statuses = successes | std::views::transform(&BuildResult::Success::status);

    /* Aggregate the status code. If some outputs we already valid, but we had
       to build/substitute the other ones, report it as the smallest common
       denominator. */
    auto compareSuccesses = [](auto a, auto b) {
        /* This is technically an identity mapping of the underlying values, but
           it would be worse to rely on the enum ordering here. */
        auto toPriority = [](auto st) {
            using enum BuildResult::Success::Status;
            switch (st) {
            case Built:
                return 0;
            case Substituted:
                return 1;
            case AlreadyValid:
                return 2;
            case ResolvesToAlreadyValid:
                return 3;
            default:
                unreachable();
            }
        };
        return toPriority(a) < toPriority(b);
    };

    /* The subgoals are for outputs of the same derivation, so take the statistics of
       the build (e.g. its start time and CPU time) from the one that built the most.
       (Others may not have built anything, e.g. if their output was already valid.) */
    auto mostBuilt = *std::ranges::max_element(
        concreteDrvGoals, {}, [](const auto & goal) { return goal->result->timings.timesBuilt; });
    BuildResult result = *mostBuilt->result;
    result.inner = BuildResult::Success{
        .status = std::ranges::min(statuses, compareSuccesses),
        .builtOutputs = std::move(outputs),
    };

    co_return result;
}

} // namespace nix
