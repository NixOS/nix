#include "nix/store/build/derived-build-trace-entry-goal.hh"
#include "nix/store/build/build-trace-entry-substitution-goal.hh"
#include "nix/store/build/derivation-resolution-goal.hh"
#include "nix/store/derivation/resolution.hh"
#include "nix/store/derivation/options.hh"
#include "nix/store/derivations.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"

namespace nix {

asio::awaitable<DerivedBuildTraceEntryResult>
deriveBuildTraceEntry(GoalContext & goal, SingleDerivedPath::Built id, BuildMode buildMode)
{
    auto & worker = goal.worker;

    goal.trace("init");

    auto drvPath = co_await std::visit(
        overloaded{
            [&](const SingleDerivedPath::Opaque & opaque) -> asio::awaitable<StorePath> {
                // At least we know the drv path statically, can proceed
                co_return opaque.path;
            },
            [&](const SingleDerivedPath::Built & outputDeriving) -> asio::awaitable<StorePath> {
                // Dynamic derivation case, need to get the derivation first.
                goal.trace("need to get dynamic derivation first");

                auto g = worker.makeDerivedBuildTraceEntryGoal(
                    {
                        .drvPath = outputDeriving.drvPath,
                        .output = outputDeriving.output,
                    },
                    bmNormal);

                auto nrFailed = co_await goal.await(Goals{g});

                /* Its failure, if any, is ours. */
                if (nrFailed > 0)
                    throw *g->getFailure();

                assert(g->result->outputInfo);
                co_return g->result->outputInfo->outPath;
            },
        },
        id.drvPath->raw());

    goal.trace("have concrete drv path");

    /* Look the output path up: statically, or in the build trace. Not
       finding it is not a failure: we then build it below. */
    auto lookUp = [&]() -> asio::awaitable<std::shared_ptr<const build_trace::Value>> {
        /* The key to look the build trace up by. We may mutate this far
           below. */
        DrvOutput key{
            .drvPath = drvPath,
            .outputName = id.output,
        };

        /* See if we happen to have the derivation already, without
           fetching it: if so, we can check a few things before looking
           anything up, and resolve it first if it needs that. If not, we
           just look up the entry under its path as is. */
        std::optional<Derivation> drvOpt;
        if (worker.evalStore.isValidPath(drvPath))
            drvOpt = worker.evalStore.readDerivation(drvPath);
        else if (worker.store.isValidPath(drvPath))
            drvOpt = worker.store.readDerivation(drvPath);

        if (drvOpt) {
            auto outputs = outputsAndOptPaths(*drvOpt, worker.store);
            auto * output = get(outputs, id.output);
            if (!output)
                throw BuildResult::Failure{{
                    .status = BuildResult::Failure::MiscFailure,
                    .msg = HintFmt(
                        "derivation '%s' has no output named '%s'", worker.store.printStorePath(drvPath), id.output),
                }};

            /* If we have the derivation, and the output's path is
               statically known, that is the answer. */
            if (auto & outPath = output->second)
                co_return std::make_shared<const build_trace::Value>(build_trace::Value{.outPath = *outPath});

            /* An impure derivation's outputs are never in the build trace,
               nor registered locally (see `registerOutputs`): it is built
               anew every time. So there is no entry to find, and resolving
               it to look one up, which builds its impure inputs, would be
               in vain: the build that follows resolves it again, building
               those inputs a second time. */
            if (derivation::type(*drvOpt).isImpure())
                co_return nullptr;

            if (shouldResolve(*drvOpt)) {
                /* If we know it is unresolved, there would be no point
                   trying to look it up. (In fact, even if we found such a
                   "deep" build trace entry, we would not want to use it,
                   because deep entries' meanings are contingent on other
                   shallow build trace entries.) So then we resolve it, and
                   look up the resolved derivation instead. */
                goal.trace("resolving derivation to look up its build trace entry");

                auto g = worker.makeDerivationResolutionGoal(drvPath, make_ref<const Derivation>(*drvOpt), bmNormal);

                /* If it cannot be resolved, it cannot be built either,
                   which is for the build below to report. As far as the
                   build trace goes, there is just no entry. */
                if (co_await goal.await(Goals{g}) > 0)
                    co_return nullptr;

                /* This should be set if the goal succeeded */
                assert(g->result->resolvedDrv);
                key.drvPath = g->result->resolvedDrv->first;
            }
        }

        /* At this point either we don't know what the derivation is, so
           there is nothing to resolve, or we did, and we resolved it (and
           updated `key` accordingly) if we needed to. Now it is finally
           time to look up the underlying base entry. */

        /* A derivation that is cheaper to build than to substitute (see
           `allowSubstitutes`) is not looked up in substituters, only
           locally. Since this is a property of the derivation, every goal
           wanting this entry agrees on it, so this goal is still shared. */
        if (drvOpt
            && !derivation::optionsFromStructuredAttrs(
                    worker.store, drvOpt->inputs, drvOpt->env, get(drvOpt->structuredAttrs))
                    .substitutesAllowed(worker.settings)) {
            for (auto * store : {&worker.store, &worker.evalStore})
                if (auto info = store->queryRealisation(key))
                    co_return info;
            co_return nullptr;
        }

        auto g = worker.makeBuildTraceEntrySubstitutionGoal(key);

        /* We're not writing it to the DB; that's `g`'s job. */
        if (co_await goal.await(Goals{g}) > 0)
            co_return nullptr;
        co_return g->result->outputInfo;
    };

    if (auto found = co_await lookUp()) {
        /* Knowing the path is our job; obtaining its contents is left to
           whoever needs them (see `DerivationGoal`), which may well be no
           one, e.g. when the output of a derivation depending on this one
           can be substituted. Except when repairing, where obtaining the
           contents is the point. */
        if (buildMode != bmRepair || worker.store.isValidPath(found->outPath)) {
            goal.trace("found output path via build trace lookup");
            co_return DerivedBuildTraceEntryResult{
                .buildResult{.inner = BuildResult::Success{.status = BuildResult::Success::Substituted}},
                .outputInfo = found,
            };
        }
        goal.trace("output path known, but not valid, and we are repairing");
    } else
        goal.trace("no realisation found, falling back to building");

    /* No realisation found. Fall back to building via DerivationGoal.
       We use makeGoal which will create a DerivationTrampolineGoal,
       which handles loading the derivation and building it. We have the
       concrete derivation path already, so we build from that rather
       than getting it again. */
    auto buildGoal = worker.makeGoal(
        DerivedPath::Built{
            .drvPath = makeConstantStorePathRef(drvPath),
            .outputs = OutputsSpec::Names{id.output},
        },
        buildMode);

    buildGoal->preserveFailure = true;

    auto nrFailed = co_await goal.await(Goals{buildGoal});

    goal.trace("build goal finished");

    /* Extract the output path from the build result, and make the result
       ours, so that any failure info (e.g. hash mismatch errors) is
       available for logging when we finish. */
    if (nrFailed > 0)
        throw *buildGoal->getFailure();
    DerivedBuildTraceEntryResult result{.buildResult = *buildGoal->result};
    if (auto * successP = result.buildResult.tryGetSuccess()) {
        if (auto * realisation = get(successP->builtOutputs, id.output)) {
            result.outputInfo = std::make_shared<const build_trace::Value>(*realisation);
        }
    }

    co_return result;
}

} // namespace nix
