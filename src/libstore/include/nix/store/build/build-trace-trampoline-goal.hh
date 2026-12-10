#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/build/goal-context.hh"
#include "nix/store/build/drv-output-substitution-goal.hh"
#include "nix/store/realisation.hh"

namespace nix {

class Worker;

/**
 * This is the "outermost" goal type relating to build trace lookups.
 *
 * It handles nested `SingleDerivedPath::Built` (dynamic derivations) by
 * recursively resolving the path before delegating to
 * `DrvOutputSubstitutionGoal` (which should be renamed to
 * `BuildTraceGoal`, hence this goal's name).
 *
 * This is analogous to `DerivationTrampolineGoal` which handles nested paths
 * for derivation building.
 *
 * @param id The output deriving path we're trying to resolve.
 * This can be nested (dynamic derivations).
 */
GoalBase::Co<UnkeyedRealisation> buildTraceTrampoline(GoalContext & goal, SingleDerivedPath::Built id);

} // namespace nix
