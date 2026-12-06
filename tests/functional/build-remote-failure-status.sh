#!/usr/bin/env bash

source common.sh

requireSandboxSupport
requiresUnprivilegedUserNamespaces
[[ "${busybox-}" =~ busybox ]] || skipTest "no busybox"

# Avoid store dir being inside sandbox build-dir
unset NIX_STORE_DIR

# A build that the build hook places on a remote machine reports how the
# remote build failed, not the exit status of the build hook (#12641).
#
# Note: ssh://localhost and ssh-ng://localhost bypass ssh. See
# tests/functional/build-remote.sh for more details.
for builder in \
    "ssh-ng://localhost?remote-store=$TEST_ROOT/machine1" \
    "ssh://localhost?remote-store=$TEST_ROOT/machine1" \
    "$TEST_ROOT/machine1"
do
    chmod -R +w "$TEST_ROOT/machine"* || true
    rm -rf "$TEST_ROOT/machine"* || true

    # Exit code 100 is a permanent build failure, as for a local build.
    out="$(expectStderr 100 nix-build failing-with-status.nix \
        --no-out-link \
        --store "$TEST_ROOT/machine0" \
        --max-jobs 0 \
        --builders "$builder" \
        --arg busybox "$busybox")"

    grepQuiet "builder failed with exit code 101" <<< "$out"
    grepQuietInverse "builder failed with exit code 1\." <<< "$out"
done
