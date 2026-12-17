#!/usr/bin/env bash

source common.sh

TODO_NixOS

dd if=/dev/zero of="$TEST_ROOT/first" bs=1024 count=1
cp "$TEST_ROOT/first" "$TEST_ROOT/second"

checkPartialResults() {
    if isDaemonNewer "2.37pre"; then
        grep -F "after deleting $1 store paths ($2 freed from completed deletions)" "$TEST_ROOT/error"
    fi
    test ! -s "$TEST_ROOT/summary"
}

checkDelete() {
    local paths dead live
    paths=$(nix-store --add "$TEST_ROOT/first" "$TEST_ROOT/second" | sort)
    dead=$(echo "$paths" | head -n 1)
    live=$(echo "$paths" | tail -n 1)
    ln -s "$live" "$NIX_STATE_DIR/gcroots/live"

    expect 1 "$@" --no-show-trace "$dead" "$live" > "$TEST_ROOT/summary" 2> "$TEST_ROOT/error"
    grep 'since it is still alive' "$TEST_ROOT/error"
    test ! -e "$dead"
    test -e "$live"
    checkPartialResults 1 '1.0 KiB'

    rm "$NIX_STATE_DIR/gcroots/live"
    "$@" "$live" > "$TEST_ROOT/summary"
    grep -E '^1 store paths deleted, ' "$TEST_ROOT/summary"
    test ! -e "$live"
}

checkGC() {
    if [[ $(id -u) == 0 ]]; then
        return
    fi

    local path status=0
    path=$(nix-store --add "$TEST_ROOT/first")
    chmod u-w "$NIX_STORE_DIR"
    "$@" > "$TEST_ROOT/summary" 2> "$TEST_ROOT/error" || status=$?
    chmod u+w "$NIX_STORE_DIR"

    test "$status" -eq 1
    test -e "$path"
    grep 'cannot unlink' "$TEST_ROOT/error"
    checkPartialResults 0 '0.0 KiB'

    nix-store --delete "$path"
}

checkSummaries() {
    checkDelete nix store delete
    checkDelete nix-store --delete
    checkGC nix store gc
    checkGC nix-store --gc
    checkGC nix-collect-garbage
}

checkSummaries

if [[ "$NIX_REMOTE" != daemon ]]; then
    startDaemon
    checkSummaries
fi
