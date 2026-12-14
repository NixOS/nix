#include "nix/store/build/build-trace-trampoline-goal.hh"
#include "nix/store/build/drv-output-substitution-goal.hh"
#include "nix/store/build/derivation-resolution-goal.hh"
#include "nix/store/derivation/resolution.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/derivations.hh"
#include "nix/util/util.hh"
#include "nix/util/result.hh"

namespace nix {

BuildTraceTrampolineGoal::BuildTraceTrampolineGoal(const SingleDerivedPath::Built & id, Worker & worker)
    : Goal{worker, init()}
    , id{id}
{
    name = fmt("resolving build trace for '%s'", id.to_string(worker.store));
    trace("created");
}

std::string BuildTraceTrampolineGoal::key()
{
    return "bt$" + std::string(id.drvPath->getBaseStorePath().name()) + "$" + id.to_string(worker.store);
}

Goal::Co<BuildResult> BuildTraceTrampolineGoal::init()
{
    trace("init");

    auto drvPathOrFailure = co_await std::visit(
        overloaded{
            [&](const SingleDerivedPath::Opaque & opaque) -> Co<Result<StorePath, BuildResult>> {
                // At least we know the drv path statically, can proceed
                co_return opaque.path;
            },
            [&](const SingleDerivedPath::Built & outputDeriving) -> Co<Result<StorePath, BuildResult>> {
                // Dynamic derivation case, need to resolve that first.
                trace("need to resolve dynamic derivation first");

                auto g = worker.makeBuildTraceTrampolineGoal({
                    outputDeriving.drvPath,
                    outputDeriving.output,
                });

                co_await await(Goals{upcast_goal(g)});

                /* Its failure, if any, is ours: in particular a mere lack of
                   substituters for it is a mere lack of substituters for us. */
                if (nrFailed > 0)
                    co_return *g->buildResult;

                co_return g->outputInfo->outPath;
            },
        },
        id.drvPath->raw());

    if (!drvPathOrFailure)
        co_return std::move(drvPathOrFailure).error();
    auto & drvPath = drvPathOrFailure.value();

    DrvOutput id2{
        .drvPath = drvPath,
        .outputName = id.output,
    };

    trace("have concrete drv path");

    /* No build trace entry, for some other reason than that no
       substituter has one. Like then, whoever needs the output goes on
       to build it. */
    auto noEntry = [](HintFmt msg) {
        return BuildResult{
            .inner = BuildResult::Failure{{
                .status = BuildResult::Failure::NoSubstituters,
                .msg = std::move(msg),
            }}};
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
            co_return BuildResult{
                .inner = BuildResult::Failure{{
                    .status = BuildResult::Failure::MiscFailure,
                    .msg = HintFmt(
                        "derivation '%s' has no output named '%s'",
                        worker.store.printStorePath(id2.drvPath),
                        id2.outputName),
                }}};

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
            co_return noEntry(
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

        co_await await(Goals{g});

        if (nrFailed > 0)
            /* Then it cannot be built either, which is for whoever goes on
               to build it to report. As far as the build trace goes, there
               is just no entry. */
            co_return noEntry(HintFmt(
                "cannot resolve '%s' to look up its build trace entry", worker.store.printStorePath(id2.drvPath)));

        /* This should be set if the goal succeeded */
        assert(g->resolvedDrv);
        key.drvPath = g->resolvedDrv->first;
    }

    auto g = worker.makeDrvOutputSubstitutionGoal(key);

    co_await await(Goals{upcast_goal(g)});

    /* Its result is ours. When we resolved the derivation, the signature
       of the entry will not match our key, since we're the unresolved
       derivation, but that's fine. We're not writing it to the DB; that's
       `g`'s job. */
    outputInfo = g->outputInfo;
    co_return *g->buildResult;
}

} // namespace nix
