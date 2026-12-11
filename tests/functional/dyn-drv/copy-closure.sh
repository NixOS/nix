#!/usr/bin/env bash

source common.sh

generator=$(nix eval --raw --file ./copy-closure.nix generator.drvPath)
reference=$(nix eval --raw --file ./copy-closure.nix reference)
leaf=$(nix eval --raw --file ./copy-closure.nix leaf)
child=$(nix build --no-link --print-out-paths "$generator^out")
target=(--file ./copy-closure.nix wrapper)
output=$(nix build --no-link --print-out-paths "${target[@]}")

nix path-info --json "$child" | jq -e --arg ref "$reference" '.[].references | index($ref) != null'
nix path-info --recursive --json "$output" | jq -e --arg ref "$reference" 'has($ref) | not'

noRecursion="file://$TEST_ROOT/non-recursive-cache"
expectStderr 1 nix copy --max-jobs 0 --builders "" --no-recursive --to "$noRecursion" "${target[@]}" \
    | grepQuiet -F "cannot add '$child' to the binary cache because the reference "
expect 1 nix path-info --store "$noRecursion" "$reference"

cache="file://$TEST_ROOT/recursive-cache"
nix copy --max-jobs 0 --builders "" --to "$cache" "${target[@]}"
nix path-info --store "$cache" "$child" "$reference" "$leaf" "$output"
