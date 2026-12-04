#!/usr/bin/env bash

source common.sh

TODO_NixOS

drvPath=$(nix-instantiate dependencies.nix)
outPath=$(nix-store -rvv "$drvPath")

# Set a GC root.
rm -f "$NIX_STATE_DIR/gcroots/foo"
ln -sf "$outPath" "$NIX_STATE_DIR/gcroots/foo"

[ "$(nix-store -q --roots "$outPath")" = "$NIX_STATE_DIR/gcroots/foo -> $outPath" ]

nix-store --gc --print-roots | grep "$outPath"
nix-store --gc --print-live | grep "$outPath"
nix-store --gc --print-dead | grep "$drvPath"
if nix-store --gc --print-dead | grep -E "$outPath"$; then false; fi

nix-store --gc --print-dead

# Query modes must not delete anything, not even entries that aren't store paths.
if isDaemonNewer "2.36pre"; then
    touch "$NIX_STORE_DIR/not-a-store-path"
    nix-store --gc --print-dead
    nix-store --gc --print-live
    nix store gc --dry-run
    test -e "$NIX_STORE_DIR/not-a-store-path"
fi

inUse=$(readLink "$outPath/reference-to-input-2")
if nix-store --delete "$inUse"; then false; fi
test -e "$inUse"

if nix-store --delete "$outPath"; then false; fi
test -e "$outPath"

if [[ -e /dev/full ]]; then
    expect 1 nix-store --delete "$outPath" >/dev/full 2>"$TEST_ROOT/stderr"
    grepQuiet "Cannot delete path.*since it is still alive" "$TEST_ROOT/stderr"
    expect 1 nix store delete "$outPath" >/dev/full 2>"$TEST_ROOT/stderr"
    grepQuiet "Cannot delete path.*since it is still alive" "$TEST_ROOT/stderr"
fi
test -e "$outPath"

for i in "$NIX_STORE_DIR"/*; do
    if [[ $i =~ /trash ]]; then continue; fi # compat with old daemon
    touch "$i.lock"
    touch "$i.chroot"
done

nix-collect-garbage >"$TEST_ROOT/stdout" 2>"$TEST_ROOT/stderr"
[[ ! -s "$TEST_ROOT/stdout" ]]
grepQuiet "store paths deleted, .* freed" "$TEST_ROOT/stderr"

# Check that the root and its dependencies haven't been deleted.
cat "$outPath/foobar"
cat "$outPath/reference-to-input-2/bar"

# Check that the derivation has been GC'd.
if test -e "$drvPath"; then false; fi

rm "$NIX_STATE_DIR/gcroots/foo"

nix-collect-garbage

# Check that the output has been GC'd.
if test -e "$outPath/foobar"; then false; fi

# Check that the store is empty.
rmdir "$NIX_STORE_DIR/.links"
rmdir "$NIX_STORE_DIR"
