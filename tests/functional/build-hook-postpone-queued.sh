#!/usr/bin/env bash

# A goal that waited its turn for the build hook tells it whether a local build
# can start now, not whether one could when it began to wait.

source common.sh

requireDaemonIsThisVersion
TODO_NixOS

cache="$TEST_ROOT/cache"
sync="$TEST_ROOT/sync"
log="$TEST_ROOT/log"
rm -rf "$cache" "$sync"
mkdir -p "$sync"
: > "$log"
client=
holder=

{
    echo "build-hook = $(type -P nix) __build-remote"
    echo "builders = ssh-ng://localhost - - 1 1"
    echo "build-poll-interval = 1"
} >> "$test_nix_conf"
restartDaemon
trap '[[ $? -eq 0 ]] || { echo "--- client log ---" >&2; cat "$log" >&2; }; touch "$sync/release" "$sync/release-holder"; [[ -z $client ]] || kill -KILL -- -"$client" 2> /dev/null || true; [[ -z $holder ]] || kill -KILL -- -"$holder" 2> /dev/null || true; killDaemon' EXIT

cat > "$TEST_ROOT/postpone-queued.nix" <<'NIX'
{ configNix, sync }:
with import configNix;
{
  holder = mkDerivation {
    name = "postpone-queued-holder";
    buildCommand = ''
      touch ${sync}/holding
      while [ ! -e ${sync}/release-holder ]; do sleep 0.1; done
      echo > $out
    '';
  };
  waiting = map (k: mkDerivation {
    name = "postpone-queued-${k}";
    buildCommand = ''
      while [ ! -e ${sync}/release ]; do sleep 0.1; done
      echo ${k} > $out
    '';
  }) [ "a" "b" "c" ];
}
NIX
args=("$TEST_ROOT/postpone-queued.nix" --argstr configNix "$config_nix" --argstr sync "$sync" --no-out-link)

# Another client's build takes the machine's only slot until the end.
timeout 250 nix-build "${args[@]}" -A holder --store "file://$cache" -j0 2> "$TEST_ROOT/holder-log" &
holder=$!
for _ in $(seq 120); do
    [[ -e $sync/holding ]] && break
    sleep 0.5
done
[[ -e $sync/holding ]] || fail "the machine did not start its build: $(< "$TEST_ROOT/holder-log")"

# Three goals ask the hook, and there is one local slot, which stays taken.
timeout 200 nix-build "${args[@]}" -A waiting -j1 -vvv > "$TEST_ROOT/out-paths" 2> "$log" &
client=$!
for _ in $(seq 120); do
    [[ $(grep -c "hook reply is '" "$log") -ge 3 ]] && break
    sleep 0.5
done
[[ $(grep -c "hook reply is 'decline'" "$log") -eq 1 ]] || fail "a goal claimed a local slot that was taken"
grepQuiet "hook reply is 'postpone'" "$log" || fail "no goal is waiting for the machine"

touch "$sync/release"
wait "$client"
client=
[[ $(wc -l < "$TEST_ROOT/out-paths") -eq 3 ]]

touch "$sync/release-holder"
wait "$holder"
holder=
