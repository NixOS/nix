#include "nix/store/build/derived-output-goal.hh"
#include "nix/store/build/build-trace-trampoline-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"

namespace nix {

GoalBase::Co<DerivedOutputResult>
realiseDerivedOutput(GoalContext & goal, SingleDerivedPath::Built id, BuildMode buildMode)
{
    auto & worker = goal.worker;

    goal.trace("init");

    /* Look the output path up: statically, or in the build trace. */
    auto btGoal = worker.makeBuildTraceTrampolineGoal(id);

    co_await goal.await(Goals{btGoal});

    if (btGoal->result->outputInfo) {
        /* Knowing the path is our job; obtaining its contents is left to
           whoever needs them (see `DerivationGoal`), which may well be no
           one, e.g. when the output of a derivation depending on this one
           can be substituted. Except when repairing, where obtaining the
           contents is the point. */
        if (buildMode != bmRepair || worker.store.isValidPath(btGoal->result->outputInfo->outPath)) {
            goal.trace("found output path via build trace lookup");
            co_return DerivedOutputResult{
                .buildResult{.inner = BuildResult::Success{.status = BuildResult::Success::Substituted}},
                .outputPath = btGoal->result->outputInfo->outPath,
            };
        }
        goal.trace("output path known, but not valid, and we are repairing");
    } else
        goal.trace("no realisation found, falling back to building");

    /* No realisation found. Fall back to building via DerivationGoal.
       We use makeGoal which will create a DerivationTrampolineGoal,
       which handles getting the derivation and building it. */
    auto buildGoal = worker.makeGoal(DerivedPath::fromSingle(id), buildMode);

    buildGoal->preserveFailure = true;

    auto nrFailed = co_await goal.await(Goals{buildGoal});

    goal.trace("build goal finished");

    /* Extract the output path from the build result, and make the result
       ours, so that any failure info (e.g. hash mismatch errors) is
       available for logging when we finish. */
    if (nrFailed > 0)
        throw *buildGoal->getFailure();
    DerivedOutputResult result{.buildResult = *buildGoal->result};
    if (auto * successP = result.buildResult.tryGetSuccess()) {
        if (auto * realisation = get(successP->builtOutputs, id.output)) {
            result.outputPath = realisation->outPath;
        }
    }

    co_return result;
}

} // namespace nix
