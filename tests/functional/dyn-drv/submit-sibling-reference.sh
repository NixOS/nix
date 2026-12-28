#!/usr/bin/env bash

source common.sh

# builder-rpc-v0
requireDaemonNewerThan "2.36pre"

TODO_NixOS

enableFeatures 'dynamic-derivations ca-derivations'
restartDaemon

NIX_BIN_DIR="$(dirname "$(type -p nix)")"
export NIX_BIN_DIR

# `out` is checked on submission, against reference specs naming `dev`,
# which was submitted (and registered) before it.
nix build -L --file ./submit-sibling-reference.nix --no-link
