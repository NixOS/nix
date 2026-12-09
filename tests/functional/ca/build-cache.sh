#!/usr/bin/env bash

source common.sh

signIfNeeded

# Older daemons, which do the substituting here, still fetch inputs that
# are only needed for building (#11928).
requireDaemonNewerThan "2.37.0pre20261209"

drv=$(nix-instantiate ./content-addressed.nix -A rootCA --arg seed 1)^out
nix derivation show "$drv" --arg seed 1

buildAttr () {
    local derivationPath=$1
    local seedValue=$2
    shift; shift
    local args=("./content-addressed.nix" "-A" "$derivationPath" --arg seed "$seedValue" "--no-out-link")
    args+=("$@")
    nix-build "${args[@]}"
}

copyAttr () {
    local derivationPath=$1
    local seedValue=$2
    shift; shift
    local args=("-f" "./content-addressed.nix" "$derivationPath" --arg seed "$seedValue")
    args+=("$@")

    # Build the outputs first so all NARs are in the store.
    nix-build "./content-addressed.nix" -A "$derivationPath" --arg seed "$seedValue" --no-out-link

    # TODO: we shouldn't need to copy the entire build closure like this.
    # After #11928, it should be fine to use a realization referring to an
    # output that is not uploaded. But until then, it isn't, so we need to
    # make sure the intermediate shallow realizations have intermediate objects with them,
    nix --extra-experimental-features nix-command copy --to "file://$cacheDir" --all --no-require-sigs
    nix copy --to "file://$cacheDir" "${args[@]}"
}

testRemoteCacheFor () {
    local derivationPath=$1
    clearBinaryCache
    copyAttr "$derivationPath" 1
    clearStore
    # Check nothing gets built.
    buildAttr "$derivationPath" 1 --option substituters "file://$cacheDir?trusted=1" --no-require-sigs -j0
}

testRemoteCache () {
    testRemoteCacheFor rootCA
    testRemoteCacheFor dependentCA
    testRemoteCacheFor dependentNonCA
    testRemoteCacheFor dependentFixedOutput
    testRemoteCacheFor dependentForBuildCA
    # Its inputs are only needed to build it, so with its own output
    # substitutable, resolving it must not fetch them (#11928).
    # shellcheck disable=SC2010
    if ls "$NIX_STORE_DIR" | grep -E -- '-(rootCA(-dev|-foo)?|simple-input-addressed)$'; then
        fail "fetched inputs only needed for building"
    fi
    testRemoteCacheFor dependentForBuildNonCA
}

clearStore
testRemoteCache
