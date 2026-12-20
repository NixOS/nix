#include "substituters.hh"

#include "nix/store/build/build-trace-entry-substitution-goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/util/callback.hh"

namespace nix {

asio::awaitable<BuildTraceResult> substituteBuildTraceEntry(GoalContext & goal, DrvOutput id)
{
    auto & worker = goal.worker;

    goal.trace("init");

    /* If the derivation already exists, we’re done */
    if (auto outputInfo = worker.store.queryRealisation(id)) {
        co_return BuildTraceResult{
            .buildResult{.inner = BuildResult::Success{.status = BuildResult::Success::AlreadyValid}},
            .outputInfo = std::move(outputInfo),
        };
    }

    auto search = co_await findFromSubstituters<std::shared_ptr<const UnkeyedRealisation>>(
        worker,
        worker.getSubstituters(),
        [&](ref<Store> sub) -> asio::awaitable<std::shared_ptr<const UnkeyedRealisation>> {
            goal.trace("trying next substituter");

            auto info = co_await callbackToAwaitable<std::shared_ptr<const UnkeyedRealisation>>(
                [sub, id](auto cb) { sub->queryRealisation(id, std::move(cb)); });

            if (!info)
                co_return nullptr;

            if (!sub->config.isTrusted && worker.store.realisationIsUntrusted(Realisation{.id = id, .value = *info})) {
                warn(
                    "ignoring substitute for build trace '%s' -> '%s' from '%s', as it's not signed by any of the keys in 'trusted-public-keys'",
                    id.render(worker.store),
                    worker.store.printStorePath(info->outPath),
                    sub->config.getHumanReadableURI());
                co_return nullptr;
            }

            co_return info;
        });

    if (search.found) {
        auto outputInfo = std::move(search.found);
        worker.store.registerDrvOutput({.id = id, .value = *outputInfo}, CheckSigs);
        goal.trace("finished");
        co_return BuildTraceResult{
            .buildResult{.inner = BuildResult::Success{.status = BuildResult::Success::Substituted}},
            .outputInfo = std::move(outputInfo),
        };
    }

    /* None left.  Terminate this goal and let someone else deal
       with it. */
    debug(
        "derivation output '%s' is required, but there is no substituter that can provide it", id.render(worker.store));

    if (search.someFailed) {
        worker.failedSubstitutions++;
        worker.updateProgress();
    }

    throw search.someFailed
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
          }};
}

} // namespace nix
