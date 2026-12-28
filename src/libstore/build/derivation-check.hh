#pragma once
///@file

#include "nix/store/derivations.hh"
#include "nix/store/derivation/options.hh"
#include "nix/store/path-info.hh"

namespace nix {

/**
 * If outputSpec is a CAFixed or CAFloating output, check that the actual output described in
 * info meets the requirements for a CA output.
 * Do nothing if outputSpec is not a CAFixed or CAFloating output.
 */
void checkCAOutput(
    const StoreDirConfig & store,
    const StorePath & drvPath,
    const DerivationOutput & outputSpec,
    const ValidPathInfo & info,
    const std::string & outputName);

/**
 * Check that an output meets its requirements.
 *
 * @param outputs The outputs of the derivation produced so far, by
 * name, including the one being checked. Reference specs may name
 * any of them, so they are needed to resolve those names. They may
 * not be valid yet (`registerOutputs` checks before registering
 * them), hence they need to contain all information required to
 * compute closure sizes. With `builder-rpc-v0`, they are instead the
 * outputs submitted so far, already registered.
 *
 * @param outputName The name of the output being checked.
 *
 * @param info The output being checked.
 */
void checkOutput(
    Store & store,
    const StorePath & drvPath,
    std::string_view drvName,
    const DerivationOutput & outputSpec,
    const derivation::OutputChecks<StorePath> & checks,
    const std::map<std::string, ValidPathInfo> & outputs,
    const std::string & outputName,
    const ValidPathInfo & info);

/**
 * Check that outputs meets the requirements specified by the
 * 'outputChecks' attribute (or the legacy
 * '{allowed,disallowed}{References,Requisites}' attributes).
 *
 * The outputs may not be valid yet, hence outputs needs to contain all
 * needed info like the NAR size. However, the external (not other
 * output) references of the output must be valid, so we can compute the
 * closure size.
 */
void checkOutputs(
    Store & store,
    const StorePath & drvPath,
    const BasicDerivation & drv,
    const decltype(DerivationOptions<StorePath>::outputChecks) & drvOptions,
    const std::map<std::string, ValidPathInfo> & outputs);

} // namespace nix
