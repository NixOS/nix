#pragma once
///@file

#include "nix/store/build/worker.hh"
#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"

namespace nix {

class StoreObjectSubstitutionGoal : public Goal
{
    /**
     * The store path that should be realised through a substitute.
     *
     * Also the key by which the `Worker` finds this goal in its goal
     * maps (see `Worker::removeGoal`).
     */
    StorePath storePath;

    /**
     * @param repair Whether to try to repair a valid path.
     * @param ca Content address for recomputing the store path.
     */
    asio::awaitable<BuildResult> substitute(RepairFlag repair, std::optional<ContentAddress> ca);

public:
    StoreObjectSubstitutionGoal(
        const StorePath & storePath,
        Worker & worker,
        RepairFlag repair = NoRepair,
        std::optional<ContentAddress> ca = std::nullopt);

    ~StoreObjectSubstitutionGoal();

    const StorePath & getStorePath() const &
    {
        return storePath;
    }
};

} // namespace nix
