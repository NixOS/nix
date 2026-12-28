#!/usr/bin/env bash

source common.sh

# builder-rpc-v0
requireDaemonNewerThan "2.35pre20260507"

TODO_NixOS

enableFeatures 'dynamic-derivations ca-derivations'
restartDaemon

NIX_BIN_DIR="$(dirname "$(type -p nix)")"
export NIX_BIN_DIR

producerDrv="$(nix-instantiate ./early-release.nix -A producer)"

# The producer submits its `early` output and then sleeps forever without
# submitting `out`. The consumer only needs `early`, so it must finish
# while the producer is still running. The producer holds its build slot
# the whole time, so the consumer needs a second one.
nix build -vvv -L --max-jobs 4 --file ./early-release.nix consumer --no-link > "$TEST_ROOT/early-release.log" 2>&1 &
buildPid=$!

for i in $(seq 1 60); do
    if grep -q consumer-ran-to-completion "$TEST_ROOT/early-release.log"; then
        break
    fi
    if ! kill -0 "$buildPid" 2>/dev/null; then
        echo "build exited before the consumer finished" >&2
        cat "$TEST_ROOT/early-release.log" >&2
        exit 1
    fi
    sleep 1
done
if ! grep -q consumer-ran-to-completion "$TEST_ROOT/early-release.log"; then
    echo "=== client log ===" >&2
    cat "$TEST_ROOT/early-release.log" >&2
    echo "=== producer builder log ===" >&2
    nix log "$producerDrv" >&2 || true
    echo "=== early realisation state ===" >&2
    nix store build-trace info "$producerDrv^early" >&2 || echo "producer^early NOT registered" >&2
    nix store build-trace info "$producerDrv^out" >&2 || echo "producer^out NOT registered" >&2
    exit 1
fi

# The early output must be registered while the producer still runs, and
# `out` must not be.
nix store build-trace info "$producerDrv^early"
if nix store build-trace info "$producerDrv^out" 2>/dev/null; then
    echo "producer^out should not be registered while the builder runs" >&2
    exit 1
fi
kill -0 "$buildPid"

kill "$buildPid" 2>/dev/null || true
wait "$buildPid" || true
