#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"
#include "nix/store/realisation.hh"

namespace nix {

class Worker;

/**
 * Try to obtain build trace key-value pairs for a concrete derivation output.
 *
 * This goal takes a concrete `DrvOutput` (StorePath + output name) and queries
 * substituters for the realisation. For nested/dynamic derivations, use
 * `BuildTraceTrampolineGoal` which resolves the path first.
 *
 * If the output store object itself should also be substituted, that is
 * the responsibility of the caller to do so.
 *
 * It never falls back on building the output: `DerivationGoal` looks
 * up its own outputs with this goal before building them, so building
 * here would cause a cycle.
 *
 * @todo rename this `BuildTraceGoal` (hence `BuildTraceTrampolineGoal`'s
 * name), which will make sense especially once `Realisation` is renamed
 * to `BuildTraceEntry`.
 */
class DrvOutputSubstitutionGoal : public Goal
{
    friend class Worker;

    /**
     * The concrete derivation output we're trying to find.
     */
    DrvOutput id;

public:
    DrvOutputSubstitutionGoal(const DrvOutput & id, Worker & worker);

    /**
     * The realisation corresponding to the given output id.
     * Will be filled once we can get it.
     */
    std::shared_ptr<const UnkeyedRealisation> outputInfo;

    Co<BuildResult> init();

    std::string key() override;
};

} // namespace nix
