#include "nix/cmd/command.hh"
#include "nix/cmd/unix-socket-server.hh"
#include "nix/store/local-store.hh"
#include "nix/store/store-api.hh"
#include "nix/store/local-gc.hh"
#include "nix/util/file-descriptor.hh"

#include <thread>

namespace nix {

struct CmdRootsDaemon : StoreConfigCommand
{
    CmdRootsDaemon() {}

    std::string description() override
    {
        return "run a daemon that returns garbage collector roots on request";
    }

    std::string doc() override
    {
        return
#include "store-roots-daemon.md"
            ;
    }

    std::optional<ExperimentalFeature> experimentalFeature() override
    {
        return Xp::LocalOverlayStore;
    }

    void run(ref<StoreConfig> storeConfig) override
    {
        using namespace nix::unix;

        auto localStoreConfig = dynamic_cast<LocalStoreConfig *>(&*storeConfig);
        if (!localStoreConfig) {
            throw UsageError(
                "Roots daemon only functions with a local store, not '%s'", storeConfig->getHumanReadableURI());
        }

        ListenSockets listen = CreateSocket{.path = localStoreConfig->getRootsSocketPath(), .mode = 0666};
        if (auto activated = takeActivatedSockets("nix-roots-daemon.socket"))
            listen = std::move(*activated);

        serveUnixSocket(
            {
                .listen = std::move(listen),
            },
            [&](AutoCloseFD remote) {
                std::thread([&, remote = std::move(remote)]() mutable {
                    auto roots = findRuntimeRootsUnchecked(*localStoreConfig);

                    FdSink sink(remote.get());

                    for (auto & [key, _] : roots) {
                        sink(localStoreConfig->printStorePath(key));
                        sink(std::string_view("\0", 1));
                    }

                    sink.flush();
                    remote.close();
                }).detach();
            });
    }
};

static auto rCmdStoreRootsDaemon = registerCommand2<CmdRootsDaemon>({"store", "roots-daemon"});

} // namespace nix
