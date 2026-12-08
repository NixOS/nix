
#include "nix/store/build/drv-output-substitution-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/callback.hh"

namespace nix {

DrvOutputSubstitutionGoal::DrvOutputSubstitutionGoal(const DrvOutput & id, Worker & worker)
    : Goal(worker, init())
    , id(id)
{
    name = fmt("substitution of '%s'", id.render(worker.store));
    trace("created");
}

Goal::Co<BuildResult> DrvOutputSubstitutionGoal::init()
{
    trace("init");

    /* If the derivation already exists, we’re done */
    if ((outputInfo = worker.store.queryRealisation(id))) {
        co_return BuildResult{.inner = BuildResult::Success{.status = BuildResult::Success::AlreadyValid}};
    }

    auto & subs = worker.getSubstituters();

    bool substituterFailed = false;

    for (const auto & sub : subs) {
        trace("trying next substituter");

        try {
            outputInfo = co_await callbackToAwaitable<std::shared_ptr<const UnkeyedRealisation>>(
                [sub, id = this->id](auto cb) { sub->queryRealisation(id, std::move(cb)); });
        } catch (std::exception & e) {
            if (isInterruptionException(std::current_exception()))
                throw;
            printError(e.what());
            substituterFailed = true;
        }

        if (!outputInfo)
            continue;

        if (!sub->config.isTrusted && worker.store.realisationIsUntrusted(Realisation{*outputInfo, this->id})) {
            warn(
                "ignoring substitute for build trace '%s' -> '%s' from '%s', as it's not signed by any of the keys in 'trusted-public-keys'",
                this->id.render(worker.store),
                worker.store.printStorePath(outputInfo->outPath),
                sub->config.getHumanReadableURI());
            continue;
        }

        trace("finished");
        co_return BuildResult{.inner = BuildResult::Success{.status = BuildResult::Success::Substituted}};
    }

    /* None left.  Terminate this goal and let someone else deal
       with it. */
    debug(
        "derivation output '%s' is required, but there is no substituter that can provide it", id.render(worker.store));

    if (substituterFailed) {
        worker.failedSubstitutions++;
        worker.updateProgress();
    }

    co_return BuildResult{
        .inner =
            substituterFailed
                ? BuildResult::Failure{{
                      .status = BuildResult::Failure::TransientFailure,
                      .msg = HintFmt(
                          "some substituters failed to provide derivation output '%s' (usually happens due to networking issues)",
                          id.render(worker.store)),
                  }}
                : BuildResult::Failure{{
                      .status = BuildResult::Failure::NoSubstituters,
                      .msg = HintFmt(
                          "derivation output '%s' is required, but there is no substituter that can provide it",
                          id.render(worker.store)),
                  }}};
}

std::string DrvOutputSubstitutionGoal::key()
{
    return "a$" + std::string(id.render(worker.store));
}

} // namespace nix
