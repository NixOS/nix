#include "nix/store/build/derived-build-trace-entry-substitution-goal.hh"
#include "nix/store/build/derived-build-trace-entry-goal.hh"
#include "nix/store/build/build-trace-entry-substitution-goal.hh"
#include "nix/store/build/derivation-resolution-goal.hh"
#include "nix/store/derivation/resolution.hh"
#include "nix/store/derivation/options.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/derivations.hh"
#include "nix/util/util.hh"

namespace nix {

void DerivedBuildTraceEntrySubstitutionGoal::anchor() {}

DerivedBuildTraceEntrySubstitutionGoal::DerivedBuildTraceEntrySubstitutionGoal(
    const SingleDerivedPath::Built & id, Worker & worker)
    : Goal{worker, init()}
    , id{id}
{
    name = fmt("resolving build trace for '%s'", id.to_string(worker.store));
    trace("created");
}

Goal::Co<BuildResult> DerivedBuildTraceEntrySubstitutionGoal::init()
{
    trace("init");

    auto drvPath = co_await std::visit(
        overloaded{
            [&](const SingleDerivedPath::Opaque & opaque) -> Co<StorePath> {
                // At least we know the drv path statically, can proceed
                co_return opaque.path;
            },
            [&](const SingleDerivedPath::Built & outputDeriving) -> Co<StorePath> {
                // Dynamic derivation case, need to resolve that first.
                trace("need to resolve dynamic derivation first");

                auto g = worker.makeDerivedBuildTraceEntryGoal(
                    {
                        outputDeriving.drvPath,
                        outputDeriving.output,
                    },
                    bmNormal);

                auto nrFailed = co_await await(Goals{upcast_goal(g)});

                /* Its failure, if any, is ours: in particular a mere lack of
                   substituters for it is a mere lack of substituters for us. */
                if (nrFailed > 0)
                    throw *g->buildResult->tryGetFailure();

                assert(g->outputPath);
                co_return *g->outputPath;
            },
        },
        id.drvPath->raw());

    DrvOutput id2{
        .drvPath = drvPath,
        .outputName = id.output,
    };

    trace("have concrete drv path");

    /* No build trace entry, for some other reason than that no
       substituter has one. Like then, whoever needs the output goes on
       to build it. */
    auto noEntry = [](HintFmt msg) {
        return BuildResult::Failure{{
            .status = BuildResult::Failure::NoSubstituters,
            .msg = std::move(msg),
        }};
    };

    std::optional<Derivation> drvOpt;
    if (worker.evalStore.isValidPath(id2.drvPath))
        drvOpt = worker.evalStore.readDerivation(id2.drvPath);
    else if (worker.store.isValidPath(id2.drvPath))
        drvOpt = worker.store.readDerivation(id2.drvPath);

    if (drvOpt) {
        auto outputs = outputsAndOptPaths(*drvOpt, worker.store);
        auto * output = get(outputs, id2.outputName);
        if (!output)
            throw BuildResult::Failure{{
                .status = BuildResult::Failure::MiscFailure,
                .msg = HintFmt(
                    "derivation '%s' has no output named '%s'",
                    worker.store.printStorePath(id2.drvPath),
                    id2.outputName),
            }};

        /* If we have the derivation, and the output's path is statically
           known, that is the answer. */
        if (auto & outPath = output->second) {
            outputInfo = std::make_shared<UnkeyedRealisation>(*outPath);
            co_return BuildResult{.inner = BuildResult::Success{.status = BuildResult::Success::AlreadyValid}};
        }

        /* An impure derivation's outputs are never in the build trace,
           nor registered locally (see `registerOutputs`): it is built
           anew every time. So there is no entry to find, and resolving it
           to look one up, which builds its impure inputs, would be in
           vain: the build that follows resolves it again, building those
           inputs a second time. */
        if (derivation::type(*drvOpt).isImpure())
            throw noEntry(
                HintFmt("impure derivation '%s' has no build trace entries", worker.store.printStorePath(id2.drvPath)));
    }

    /* The key to look the build trace up by. A derivation that might be
       resolved --- it isn't known to be *not*-resolved --- might have a
       build trace entry for us to find under its own path.

       Conversely, if we know it is unresolved, there would be no point
       trying to look it up. (In fact, even if we found such a "deep" build
       trace entry, we would not want to use it, because deep entries'
       meanings are contingent on other shallow build trace entries.) So
       then we resolve it, and look up the resolved derivation instead. */
    DrvOutput key = id2;

    if (drvOpt && shouldResolve(*drvOpt)) {
        trace("resolving derivation in build-trace goal");

        auto g = worker.makeDerivationResolutionGoal(id2.drvPath, make_ref<const Derivation>(*drvOpt), bmNormal);

        if (co_await await(Goals{g}) > 0)
            /* Then it cannot be built either, which is for whoever goes on
               to build it to report. As far as the build trace goes, there
               is just no entry. */
            throw noEntry(HintFmt(
                "cannot resolve '%s' to look up its build trace entry", worker.store.printStorePath(id2.drvPath)));

        /* This should be set if the goal succeeded */
        assert(g->resolvedDrv);
        key.drvPath = g->resolvedDrv->first;
    }

    /* A derivation that is cheaper to build than to substitute (see
       `allowSubstitutes`) is not looked up in substituters, only
       locally. Since this is a property of the derivation, every goal
       wanting this entry agrees on it, so this goal is still shared. */
    if (drvOpt
        && !derivation::optionsFromStructuredAttrs(
                worker.store, drvOpt->inputs, drvOpt->env, get(drvOpt->structuredAttrs))
                .substitutesAllowed(worker.settings)) {
        for (auto * store : {&worker.store, &worker.evalStore})
            if ((outputInfo = store->queryRealisation(key)))
                co_return BuildResult{.inner = BuildResult::Success{.status = BuildResult::Success::AlreadyValid}};
        throw noEntry(HintFmt(
            "derivation '%s' does not allow substitutes, and has no local build trace entry",
            worker.store.printStorePath(id2.drvPath)));
    }

    auto g = worker.makeBuildTraceEntrySubstitutionGoal(key);

    co_await await(Goals{upcast_goal(g)});

    /* Its result is ours. When we resolved the derivation, the signature
       of the entry will not match our key, since we're the unresolved
       derivation, but that's fine. We're not writing it to the DB; that's
       `g`'s job. */
    outputInfo = g->outputInfo;
    co_return *g->buildResult;
}

} // namespace nix
