#include "substituters.hh"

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

    auto search = co_await findFromSubstituters<std::shared_ptr<const UnkeyedRealisation>>(
        worker, worker.getSubstituters(), [&](ref<Store> sub) -> Co<std::shared_ptr<const UnkeyedRealisation>> {
            trace("trying next substituter");

            auto info = co_await callbackToAwaitable<std::shared_ptr<const UnkeyedRealisation>>(
                [sub, id = this->id](auto cb) { sub->queryRealisation(id, std::move(cb)); });

            if (!info)
                co_return nullptr;

            if (!sub->config.isTrusted && worker.store.realisationIsUntrusted(Realisation{*info, this->id})) {
                warn(
                    "ignoring substitute for build trace '%s' -> '%s' from '%s', as it's not signed by any of the keys in 'trusted-public-keys'",
                    this->id.render(worker.store),
                    worker.store.printStorePath(info->outPath),
                    sub->config.getHumanReadableURI());
                co_return nullptr;
            }

            co_return info;
        });

    if (search.found) {
        outputInfo = std::move(search.found);
        worker.store.registerDrvOutput({*outputInfo, id}, CheckSigs);
        trace("finished");
        co_return BuildResult{.inner = BuildResult::Success{.status = BuildResult::Success::Substituted}};
    }

    /* None left.  Terminate this goal and let someone else deal
       with it. */
    debug(
        "derivation output '%s' is required, but there is no substituter that can provide it", id.render(worker.store));

    if (search.someFailed) {
        worker.failedSubstitutions++;
        worker.updateProgress();
    }

    co_return BuildResult{
        .inner =
            search.someFailed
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
