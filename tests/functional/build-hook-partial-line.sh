#!/usr/bin/env bash

# The build hook's output is read in pieces: a reply may come in two reads, and
# what follows it in the same read is the start of the next line.

source common.sh

requireDaemonIsThisVersion
TODO_NixOS

hook="$TEST_ROOT/hook.sh"
ran="$TEST_ROOT/hook-ran"
requests="$TEST_ROOT/hook-requests"
rm -f "$ran"
: > "$requests"

# Each request names the derivation, so the answers wait for their request.
cat > "$hook" <<EOF
#!/bin/sh
echo ran >> "$ran"
waitForRequest() {
  while [ "\$(grep -ao 'hook-partial-line\.drv' "$requests" | wc -l)" -lt "\$1" ]; do
    sleep 0.1
  done
}
(
  waitForRequest 1
  printf '# post'
  sleep 1
  printf 'pone\n@nix {"action":"msg","level":0,"msg":"left'
  waitForRequest 2
  printf 'over"}\n# decline-permanently\n'
) >&2 &
exec cat > "$requests"
EOF
chmod +x "$hook"

{
    echo "build-hook = $hook"
    echo "build-poll-interval = 1"
} >> "$test_nix_conf"
restartDaemon

# shellcheck disable=SC2016
timeout 100 nix-build --no-out-link -E '
  with import '"${config_nix}"';
  mkDerivation { name = "hook-partial-line"; buildCommand = "echo > $out"; }
' 2> "$TEST_ROOT/log" || fail "the build failed: $(< "$TEST_ROOT/log")"

grepQuiet "leftover" "$TEST_ROOT/log"
[[ $(wc -l < "$ran") -eq 1 ]]
