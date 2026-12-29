#pragma once
///@file

#include <map>
#include <string>

#include <nlohmann/json.hpp>

namespace nix {

/**
 * Render the command-line manual pages from the JSON dump produced by
 * `nix __dump-cli`.
 *
 * The returned map maps output file names (e.g. `nix.md`,
 * `nix3-build.md`, `SUMMARY.md`) to their Markdown contents.
 *
 * If `inlineHTML` is true, HTML anchors are emitted for options and
 * store settings. This is needed for the HTML manual, while the
 * terminal help output uses plain Markdown.
 */
std::map<std::string, std::string> renderCommandManpages(const nlohmann::json & commandDump, bool inlineHTML);

} // namespace nix
