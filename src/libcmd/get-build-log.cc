#include "nix/cmd/get-build-log.hh"
#include "nix/store/log-store.hh"
#include "nix/store/store-open.hh"
#include "nix/util/logging.hh"

namespace nix {

std::string fetchBuildLog(ref<Store> store, const StorePath & path, std::string_view what)
{
    auto tryStore = [&](ref<Store> sub) -> std::optional<std::string> {
        auto * logSubP = dynamic_cast<LogStore *>(&*sub);
        if (!logSubP) {
            printInfo("Skipped '%s' which does not support retrieving build logs", sub->config.getHumanReadableURI());
            return std::nullopt;
        }
        auto & logSub = *logSubP;

        auto log = logSub.getBuildLog(path);
        if (!log)
            return std::nullopt;
        printInfo("got build log for '%s' from '%s'", what, logSub.config.getHumanReadableURI());
        return log;
    };

    /* The local store first, then the substituters.

       TODO: once we have C++26, iterate over the `std::views::concat` of
       the two instead of splitting the body into a lambda. */
    if (auto log = tryStore(store))
        return std::move(*log);

    for (auto & sub : getDefaultSubstituters())
        if (auto log = tryStore(sub))
            return std::move(*log);

    throw Error("build log of '%s' is not available", what);
}

} // namespace nix
