#!/usr/bin/env bash

source common.sh

# builder-rpc-v0
requireDaemonNewerThan "2.36pre"

TODO_NixOS

enableFeatures 'dynamic-derivations ca-derivations'
restartDaemon

NIX_BIN_DIR="$(dirname "$(type -p nix)")"
export NIX_BIN_DIR

expectStderr 1 nix build -L --file ./submit-failure.nix noSubmit --no-link | grepQuiet "failed to submit output"
# The duplicate submission still fails the submitting call and kills the
# builder, but the first submission already delivered the output and
# released its waiters, so the build itself succeeds.
nix build -L --file ./submit-failure.nix duplicate --no-link 2>&1 | grepQuiet "submit duplicate output"
