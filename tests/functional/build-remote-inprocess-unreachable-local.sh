#!/usr/bin/env bash

# If the only machine cannot be reached, the build runs locally.

source common.sh

TODO_NixOS
requireDaemonIsThisVersion
needLocalStore "the log of the process that tries the machine is checked"

log="$TEST_ROOT/log"
trap '[[ $? -eq 0 ]] || { echo "--- client log ---" >&2; cat "$log" >&2; }; killDaemon' EXIT

# shellcheck disable=SC2016
outPath=$(timeout 200 nix-build --no-out-link -vvv --max-jobs 1 \
  --builders "ssh-ng://localhost?remote-program=$TEST_ROOT/no-such-program - - 1 1" -E '
  with import '"${config_nix}"';
  mkDerivation { name = "inprocess-unreachable-local"; buildCommand = "echo local > $out"; }
' 2> "$log")

grepQuiet local "$outPath"

# Tried once by this build.
[[ $(grep -c "cannot build on 'ssh-ng://localhost.*no-such-program" "$log") -eq 1 ]]
grepQuietInverse "copying dependencies to" "$log"
grepQuietInverse "starting build hook '" "$log"
grepQuietInverse "Nix crashed" "$log"
