#include "nix/store/build/derived-build-trace-entry-goal.hh"
#include "nix/store/build/derived-build-trace-entry-substitution-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"

namespace nix {

void DerivedBuildTraceEntryGoal::anchor() {}

DerivedBuildTraceEntryGoal::DerivedBuildTraceEntryGoal(
    const SingleDerivedPath::Built & id, Worker & worker, BuildMode buildMode)
    : Goal{worker, init(buildMode)}
    , id{id}
{
    name = fmt("getting derived output '%s'", id.to_string(worker.store));
    trace("created");
}

Goal::Co<BuildResult> DerivedBuildTraceEntryGoal::init(BuildMode buildMode)
{
    trace("init");

    /* Look the output path up: statically, or in the build trace. The
       lookup goal is kept until we are done, so that `DerivationGoal`,
       which looks up its output with the same goal when we fall back on
       building it, finds the lookup already done. */
    auto btGoal = worker.makeDerivedBuildTraceEntrySubstitutionGoal(id);

    co_await await(Goals{upcast_goal(btGoal)});

    if (btGoal->outputInfo) {
        /* Knowing the path is our job; obtaining its contents is left to
           whoever needs them (see `DerivationGoal`), which may well be no
           one, e.g. when the output of a derivation depending on this one
           can be substituted. Except when repairing, where obtaining the
           contents is the point. */
        if (buildMode != bmRepair || worker.store.isValidPath(btGoal->outputInfo->outPath)) {
            trace("found output path via build trace lookup");
            outputPath = btGoal->outputInfo->outPath;
            co_return BuildResult{.inner = BuildResult::Success{.status = BuildResult::Success::Substituted}};
        }
        trace("output path known, but not valid, and we are repairing");
    } else
        trace("no realisation found, falling back to building");

    /* No realisation found. Fall back to building via DerivationGoal.
       We use makeGoal which will create a DerivationTrampolineGoal,
       which handles getting the derivation and building it. */
    auto buildGoal = worker.makeGoal(DerivedPath::fromSingle(id), buildMode);

    buildGoal->preserveFailure = true;

    co_await await(Goals{buildGoal});

    trace("build goal finished");

    /* Extract the output path from the build result, and make the result
       ours, so that any failure info (e.g. hash mismatch errors) is
       available for logging when we finish. */
    auto result = *buildGoal->buildResult;
    if (auto * successP = result.tryGetSuccess()) {
        if (auto * realisation = get(successP->builtOutputs, id.output)) {
            outputPath = realisation->outPath;
        }
    }

    co_return result;
}

} // namespace nix
