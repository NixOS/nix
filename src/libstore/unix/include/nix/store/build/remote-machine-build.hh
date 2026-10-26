#pragma once
///@file

#include "nix/store/build-result.hh"
#include "nix/store/derivations.hh"
#include "nix/store/machine-selection.hh"
#include "nix/store/machines.hh"
#include "nix/store/realisation.hh"
#include "nix/store/store-api.hh"
#include "nix/util/serialise-async.hh"

#include <functional>
#include <optional>
#include <set>
#include <string_view>

namespace nix {

struct RemoteMachineBuildRequest
{
    StorePath drvPath;

    /** Its input derivations' outputs must already be among its input sources. */
    ref<const BasicDerivation> drv;

    std::string neededSystem;
    StringSet requiredFeatures;

    StorePathSet inputPaths;

    StringSet wantedOutputs;

    /** Shared so that it outlives the coroutine, however that ends. */
    std::shared_ptr<Logger> messageLogger;

    std::function<void(const std::string &)> onMachine;

    std::shared_ptr<std::set<const Machine *>> unreachable;
};

/**
 * What a remote build produced that the local store does not have yet.
 */
struct MissingOutputs
{
    StorePathSet paths;

    std::set<Realisation> realisations;
};

/**
 * Shared with the build hook, as is `warnFailedBuildKept`.
 */
template<typename Inputs>
MissingOutputs findMissingOutputs(
    Store & store,
    const StorePath & drvPath,
    const derivation::Derivation<Inputs> & drv,
    const StringSet & wantedOutputs,
    const BuildResult & result,
    std::string_view storeUri);

/**
 * Does nothing unless `keep-failed` is set.
 */
void warnFailedBuildKept(const std::string & platform);

/**
 * Only `ssh-ng` stores can suspend instead of blocking the worker.
 */
bool machineRunsInProcess(const Machine & machine);

/**
 * Falls back to another of `machines` if `acquired` cannot be reached. Returns
 * `std::nullopt` if no other is free, or the next one is for the hook.
 * Holds the slot until it returns.
 */
std::optional<BuildResult> buildOnRemoteMachine(
    Store & store,
    Machines & machines,
    AcquiredMachine acquired,
    const RemoteMachineBuildRequest & req,
    asio::io_context & ctx,
    asio::yield_context yield);

} // namespace nix
