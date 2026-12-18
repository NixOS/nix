#!/usr/bin/env bash

source common.sh

requireSandboxSupport
requiresUnprivilegedUserNamespaces
[[ "${busybox-}" =~ busybox ]] || skipTest "no busybox"

# Avoid the store directory being inside the sandbox build directory.
unset NIX_STORE_DIR

localStore="$TEST_ROOT/build-remote-input-gc-local"
builderStore="$TEST_ROOT/build-remote-input-gc-builder"
syncFifo="$TEST_ROOT/build-remote-input-gc.fifo"

mkfifo "$syncFifo"
chmod a+rw "$syncFifo"
echo "extra-sandbox-paths = /build-remote-input-gc=$syncFifo" >> "$test_nix_conf"

builder="ssh-ng://localhost?remote-store=$builderStore?system-features=build-input-gc"

drvPath=$(nix-instantiate \
  --store "$localStore" \
  build-remote-input-gc.nix \
  -A target \
  --arg busybox "$busybox")
outPath=$(nix-store --store "$localStore" -q "$drvPath")
mapfile -t inputs < <(nix-store --store "$localStore" -q --references "$drvPath")

# Use a separate process so its connection and temporary roots are gone before
# the remote build starts. Do not copy the derivation itself: the direct
# buildDerivation call sends its contents without registering it on the builder.
nix copy \
  --no-check-sigs \
  --from "$localStore" \
  --to "$builderStore" \
  "${inputs[@]}"

buildPid=
cleanup() {
  if [[ -n "$buildPid" ]]; then
    kill "$buildPid" 2> /dev/null || true
  fi
}
trap cleanup EXIT

# Call buildDerivation directly. A regular remote build copies its inputs with
# copyPaths(), which roots them on the destination and would hide whether
# buildDerivation itself protects inputs that are already present.
"${_NIX_TEST_BUILD_DIR}/build-remote-input-gc/build-remote-input-gc" \
  "$localStore" \
  "$builder" \
  "$drvPath" &
buildPid=$!

# Wait until the builder has started, collect unrooted paths on its store, then
# allow the builder to read the input for the first time.
started=$(timeout 30 cat "$syncFifo")
[[ "$started" = started ]]
nix store gc --store "$builderStore"
echo continue > "$syncFifo"

wait "$buildPid"
buildPid=

grepQuiet preserved "$builderStore/$outPath"
