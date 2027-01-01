#!/usr/bin/env bash

source common.sh

requireDaemonNewerThan "2.8pre20220311"

TODO_NixOS

enableFeatures "ca-derivations impure-derivations"
restartDaemon

# Basic test of impure derivations: building one a second time should not use the previous result.
printf 0 > "$TEST_ROOT"/counter

# `nix derivation add` with impure derivations work
drvPath=$(nix-instantiate ./impure-derivations.nix -A impure)
nix derivation show "$drvPath" | jq '.derivations[]' > "$TEST_HOME"/impure-drv.json
drvPath2=$(nix derivation add < "$TEST_HOME"/impure-drv.json)
[[ "$drvPath" = "$drvPath2" ]]

# But only with the experimental feature!
expectStderr 1 nix derivation add < "$TEST_HOME"/impure-drv.json --experimental-features nix-command | grepQuiet "experimental Nix feature 'impure-derivations' is disabled"

nix build --dry-run --json --file ./impure-derivations.nix impure.all
json=$(nix build -L --no-link --json --file ./impure-derivations.nix impure.all)
path1=$(echo "$json" | jq -r .[].outputs.out)
path1_stuff=$(echo "$json" | jq -r .[].outputs.stuff)
[[ $(< "$path1"/n) = 0 ]]
[[ $(< "$path1_stuff"/bla) = 0 ]]

nix path-info --json --json-format 2 "$path1" | jq -e '.info.[].ca | .method == "nar" and (.hash | startswith("sha256-"))'

path2=$(nix build -L --no-link --json --file ./impure-derivations.nix impure | jq -r .[].outputs.out)
[[ $(< "$path2"/n) = 1 ]]

# Test impure derivations that depend on impure derivations.
path3=$(nix build -L --no-link --json --file ./impure-derivations.nix impureOnImpure | jq -r .[].outputs.out)
[[ $(< "$path3"/n) = X2 ]]

path4=$(nix build -L --no-link --json --file ./impure-derivations.nix impureOnImpure | jq -r .[].outputs.out)
[[ $(< "$path4"/n) = X3 ]]

# Test that (self-)references work.
[[ $(< "$path4"/symlink/bla) = 3 ]]
[[ $(< "$path4"/self/n) = X3 ]]

drvPath=$(nix eval --json --file ./impure-derivations.nix impure.drvPath | jq -r .)
[[ $(nix derivation show "$drvPath" | jq ".derivations[\"$(basename "$drvPath")\"].outputs.out.impure") = true ]]
[[ $(nix derivation show "$drvPath" | jq ".derivations[\"$(basename "$drvPath")\"].outputs.stuff.impure") = true ]]

# Fixed-output derivations *can* depend on impure derivations.
path5=$(nix build -L --no-link --json --file ./impure-derivations.nix contentAddressed | jq -r .[].outputs.out)
[[ $(< "$path5") = X ]]
[[ $(< "$TEST_ROOT"/counter) = 5 ]]

# And they should not be rebuilt.
path5=$(nix build -L --no-link --json --file ./impure-derivations.nix contentAddressed | jq -r .[].outputs.out)
[[ $(< "$path5") = X ]]
[[ $(< "$TEST_ROOT"/counter) = 5 ]]

# Input-addressed derivations can depend on fixed-output derivations that depend on impure derivations.
path6=$(nix build -L --no-link --json --file ./impure-derivations.nix inputAddressedAfterCA | jq -r .[].outputs.out)
[[ $(< "$path6") = X ]]
[[ $(< "$TEST_ROOT"/counter) = 5 ]]

# Test nix/fetchurl.nix.
path7=$(nix build -L --no-link --print-out-paths --expr "import <nix/fetchurl.nix> { impure = true; url = \"file://$PWD/impure-derivations.sh\"; }")
cmp "$path7" "$PWD"/impure-derivations.sh

if isDaemonNewer "2.37.0pre20261210"; then
    # Input-addressed derivations can depend on impure derivations: like those
    # depending on floating content-addressed ones, they are deferred, and get
    # their output paths from the derivation resolved with that build's impure
    # outputs.
    path8=$(nix build -L --no-link --json --file ./impure-derivations.nix inputAddressed | jq -r .[].outputs.out)
    [[ $(< "$path8") = 5 ]]
    path9=$(nix build -L --no-link --json --file ./impure-derivations.nix inputAddressed | jq -r .[].outputs.out)
    [[ $(< "$path9") = 6 ]]
    [[ "$path8" != "$path9" ]]
else
    # Older daemons do not let input-addressed derivations depend on
    # impure derivations directly.
    (! nix build -L --no-link --json --file ./impure-derivations.nix inputAddressed 2>&1) | grep 'depends on impure derivation'
fi

# nix-build gets the output paths of impure derivations from the build result.
printf 0 > "$TEST_ROOT"/counter
path10=$(nix-build --no-out-link ./impure-derivations.nix -A impure)
[[ $(< "$path10"/n) = 0 ]]
nix-build --out-link "$TEST_ROOT"/impure-result ./impure-derivations.nix -A impure.stuff
[[ $(< "$TEST_ROOT"/impure-result-stuff/bla) = 1 ]]

if isDaemonNewer "2.37.0pre20261210"; then
    # The same goes for derivations that are not impure, but depend on one that is.
    path11=$(nix-build --no-out-link ./impure-derivations.nix -A inputAddressed)
    [[ $(< "$path11") = 2 ]]
fi

# A failed impure build is not a permanent failure, so the exit status is 1.
expectStderr 1 nix-build --no-out-link ./impure-derivations.nix -A impureFailing | grepQuiet "Cannot build '.*-impure-failing.drv'"

# All failures are reported, and the permanent one determines the exit status.
expectStderr 100 nix-build --no-out-link --keep-going ./impure-derivations.nix -A impureFailing -A failing > "$TEST_ROOT"/log
grepQuiet "build of .*-impure-failing.drv^out.* failed" "$TEST_ROOT"/log
grepQuiet "build of .*[a-z0-9]\{32\}-failing.drv^out.* failed" "$TEST_ROOT"/log
