#!/usr/bin/env bash

# An `ssh://` machine builds through the hook: only `ssh-ng` stores can suspend.

source common.sh

TODO_NixOS
requireDaemonIsThisVersion

cache="$TEST_ROOT/cache"
log="$TEST_ROOT/log"
rm -rf "$cache"
trap '[[ $? -eq 0 ]] || { echo "--- client log ---" >&2; cat "$log" >&2; }; killDaemon' EXIT

# shellcheck disable=SC2016
outPath=$(timeout 200 nix-build --store "file://$cache" --builders "ssh://localhost - - 1 1" -j0 \
    --no-out-link -vvv -E '
  with import '"${config_nix}"';
  mkDerivation { name = "inprocess-legacy-ssh"; buildCommand = "echo legacy > $out"; }
' 2> "$log")

nix path-info --store "file://$cache" "$outPath"

# Both paths print the "building ... on" line.
grepQuiet "building '.*-inprocess-legacy-ssh.drv' on 'ssh://localhost'" "$log"
grepQuiet "starting build hook '" "$log"
grepQuietInverse "remote build done" "$log"

# The hook is the running `nix` itself, not a `nix` on the PATH.
self=$(readlink -f "$(type -P nix)")
mkdir -p "$TEST_ROOT/decoy"
cat > "$TEST_ROOT/decoy/nix" <<EOF
#!$SHELL
touch "$TEST_ROOT/decoy/used"
exit 1
EOF
chmod +x "$TEST_ROOT/decoy/nix"

# shellcheck disable=SC2016
PATH="$TEST_ROOT/decoy:$PATH" timeout 200 "$self" build --store "file://$cache" \
    --builders "ssh://localhost - - 1 1" -j0 --no-link -vvvv --impure --expr '
  with import '"${config_nix}"';
  mkDerivation { name = "inprocess-legacy-ssh-self"; buildCommand = "echo self > $out"; }
' 2> "$log"
grepQuiet "building '.*-inprocess-legacy-ssh-self.drv' on 'ssh://localhost'" "$log"
grepQuiet -F "starting build hook '$self __build-remote'" "$log"
[[ ! -e $TEST_ROOT/decoy/used ]] || fail "the hook was the 'nix' on the PATH"
