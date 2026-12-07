#pragma once
///@file

#include "nix/store/build/worker.hh"
#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"

namespace nix {

class PathSubstitutionGoal : public Goal
{
    /**
     * The store path that should be realised through a substitute.
     */
    StorePath storePath;

    using Result = std::pair<ExitCode, BuildResult>;

    /**
     * @param repair Whether to try to repair a valid path.
     * @param ca Content address for recomputing the store path.
     */
    Co<Result> substitute(RepairFlag repair, std::optional<ContentAddress> ca);

public:
    PathSubstitutionGoal(
        const StorePath & storePath,
        Worker & worker,
        RepairFlag repair = NoRepair,
        std::optional<ContentAddress> ca = std::nullopt);

    ~PathSubstitutionGoal();

    std::string key() override
    {
        return "a$" + std::string(storePath.name()) + "$" + worker.store.printStorePath(storePath);
    }

    const StorePath & getStorePath() const &
    {
        return storePath;
    }

    /**
     * The states.
     */
    Co<ExitCode> init(RepairFlag repair, std::optional<ContentAddress> ca);

    JobCategory jobCategory() const override
    {
        return JobCategory::Substitution;
    };
};

} // namespace nix
