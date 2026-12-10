#pragma once
///@file

#include "nix/store/build/worker.hh"
#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/build/goal-context.hh"

namespace nix {

/**
 * Realise a store path through a substitute.
 *
 * @param storePath The store path that should be realised through a
 * substitute.
 * @param repair Whether to try to repair a valid path.
 * @param ca Content address for recomputing the store path.
 */
GoalBase::Co<build_success::PathSubstitution> substitutePath(
    GoalContext & goal,
    StorePath storePath,
    RepairFlag repair,
    std::optional<ContentAddress> ca);

} // namespace nix
