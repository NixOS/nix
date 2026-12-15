#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/store/build/goal.hh"

namespace nix {

class Worker;

/**
 * A goal for obtaining the
 * [derived build trace entry](https://nix.dev/manual/nix/latest/store/build-trace.html#derived)
 * of a single derived output, building the output if need be.
 *
 * It looks the entry up with `DerivedBuildTraceEntrySubstitutionGoal`,
 * and if our stores' build traces (both this store's and the
 * substituters') don't have it, falls back on building the output (with
 * `Worker::makeGoal`) to create a new entry. For a floating
 * content-addressing derivation with no build trace entry, building it
 * is the only way to find out its output.
 *
 * `DerivedBuildTraceEntrySubstitutionGoal` in turn gets the derivation
 * of a dynamic derivation's output, and (through
 * `DerivationResolutionGoal`) the inputs of a derivation it resolves,
 * with this goal, so the fallback applies at every level of nesting.
 *
 * Only such a build obtains the store object itself. When the output is
 * known statically, or from the build trace, the store object is not
 * obtained. The exception is repairing, where a known output that is not
 * valid is built too.
 */
class DerivedBuildTraceEntryGoal : public Goal
{
    void anchor() override;

public:
    /**
     * The output deriving path we're trying to realise.
     * This can be nested (dynamic derivations).
     *
     * Also the key by which the `Worker` finds this goal in its goal
     * maps (see `Worker::removeGoal`).
     */
    const SingleDerivedPath::Built id;

    DerivedBuildTraceEntryGoal(const SingleDerivedPath::Built & id, Worker & worker, BuildMode buildMode);

    /**
     * The output path. Will be set once the goal succeeds.
     */
    std::optional<StorePath> outputPath;

private:
    Co<BuildResult> init(BuildMode buildMode);
};

} // namespace nix
