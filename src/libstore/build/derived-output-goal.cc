#include "nix/store/build/derived-output-goal.hh"
#include "nix/store/build/build-trace-trampoline-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/util.hh"

namespace nix {

DerivedOutputGoal::DerivedOutputGoal(const SingleDerivedPath::Built & id, Worker & worker, BuildMode buildMode)
    : Goal{worker, init()}
    , id{id}
    , buildMode{buildMode}
{
    name = fmt("getting derived output '%s'", id.to_string(worker.store));
    trace("created");
}

std::string DerivedOutputGoal::key()
{
    return "do$" + std::string(id.drvPath->getBaseStorePath().name()) + "$" + id.to_string(worker.store);
}

Goal::Co<BuildResult> DerivedOutputGoal::init()
{
    trace("init");

    // ASSUME WE CANNOT FETCH REALISTION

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
    auto result = buildGoal->buildResult;
    if (auto * successP = result.tryGetSuccess()) {
        if (auto * realisation = get(successP->builtOutputs, id.output)) {
            outputPath = realisation->outPath;
        }
    }

    co_return result;
}

} // namespace nix
