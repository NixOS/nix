#pragma once
///@file

#include "nix/store/derivations.hh"

namespace nix {

class Store;

namespace derivation {

/**
 * Determine whether this derivation should be resolved before building.
 *
 * Only a derivation with input derivations, rather than only input
 * sources, is resolved (otherwise there is nothing to resolve), and then
 * when:
 * - it is input-addressed and deferred (depends on a content-addressing
 *   derivation)
 * - it is content-addressing, and either:
 *   - floating, which must always be resolved
 *   - fixed, when `ca-derivations` is enabled, which is good for avoiding
 *     unnecessary rebuilds
 * - it is impure
 * - any of its inputs are outputs of dynamic derivations
 *
 * In an ideal world, every derivation with input derivations would be
 * resolved, without having to handle those other cases.
 *
 * @see DerivationResolutionGoal
 */
bool shouldResolve(const Full & drv);

/**
 * Return the underlying basic derivation but with these changes:
 *
 * 1. Input drvs are emptied, but the outputs of them that were used
 *    are added directly to input sources.
 *
 * 2. Input placeholders are replaced with realized input store
 *    paths.
 */
std::optional<Basic> tryResolve(const Full & drv, Store & store, Store * evalStore = nullptr);

/**
 * Like the above, but instead of querying the Nix database for
 * realisations, uses a given mapping from input derivation paths +
 * output names to actual output store paths.
 */
std::optional<Basic> tryResolve(
    const Full & drv,
    Store & store,
    fun<std::optional<StorePath>(ref<const SingleDerivedPath> drvPath, const std::string & outputName)>
        queryResolutionChain);

/**
 * Convert a `Basic` derivation to a `Full` derivation.
 * The resulting derivation has empty input drvs since a `Basic`
 * derivation is already resolved.
 */
Full unresolve(const Basic & drv);

} // namespace derivation

} // namespace nix
