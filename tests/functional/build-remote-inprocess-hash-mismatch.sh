#!/usr/bin/env bash

# A hash mismatch on the machine fails the build with exit status 1, not 102:
# the worker protocol reports it as a rejected output.

source common.sh

TODO_NixOS
requireDaemonIsThisVersion

cache="$TEST_ROOT/cache"
log="$TEST_ROOT/log"
rm -rf "$cache"
trap '[[ $? -eq 0 ]] || { echo "--- client log ---" >&2; cat "$log" >&2; }; killDaemon' EXIT

status=0
# shellcheck disable=SC2016
timeout 200 nix-build --store "file://$cache" --builders "ssh-ng://localhost - - 1 1" -j0 \
    --no-out-link -vvv -E '
  with import '"${config_nix}"';
  mkDerivation {
    name = "inprocess-hash-mismatch";
    outputHashMode = "flat";
    outputHashAlgo = "sha256";
    outputHash = "0000000000000000000000000000000000000000000000000000000000000000";
    buildCommand = "echo wrong > $out";
  }
' 2> "$log" || status=$?

[[ $status -eq 1 ]] || fail "expected exit status 1, got $status"
grepQuiet "hash mismatch in fixed-output derivation '.*-inprocess-hash-mismatch.drv'" "$log"
grepQuiet "remote build done" "$log"
grepQuietInverse "starting build hook '" "$log"
grepQuietInverse "Nix crashed" "$log"
