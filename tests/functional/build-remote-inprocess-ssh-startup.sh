#!/usr/bin/env bash

# A machine whose `ssh` has not connected yet does not hold up other builds, and
# is passed over when `ssh` fails. `ssh` runs in batch mode.

source common.sh

TODO_NixOS
requireDaemonIsThisVersion

cache="$TEST_ROOT/cache"
sync="$TEST_ROOT/sync"
log="$TEST_ROOT/log"
fakeBin="$TEST_ROOT/fake-ssh"
rm -rf "$cache" "$sync" "$fakeBin"
mkdir -p "$sync" "$fakeBin"
client=
trap '[[ $? -eq 0 ]] || { echo "--- client log ---" >&2; cat "$log" >&2; }; touch "$sync/release"; [[ -z $client ]] || kill -KILL -- -"$client" 2> /dev/null || true; killDaemon' EXIT

# Stands in for `ssh` to a host that takes its time and then refuses the login.
cat > "$fakeBin/ssh" <<EOF
#!/bin/sh
printf '%s\n' "\$@" > "$sync/ssh-args.tmp"
mv "$sync/ssh-args.tmp" "$sync/ssh-args"
while [ ! -e "$sync/release" ]; do sleep 0.1; done
echo "Permission denied (publickey)." >&2
exit 255
EOF
chmod +x "$fakeBin/ssh"

cat > "$TEST_ROOT/ssh-startup.nix" <<'NIX'
{ configNix }:
with import configNix;
map (k: mkDerivation {
  name = "inprocess-ssh-startup-${k}";
  buildCommand = "echo ${k} > $out";
}) [ "a" "b" ]
NIX

# The faster machine gets the first build, which then waits for `ssh`.
PATH="$fakeBin:$PATH" NIX_SSHOPTS="-oBatchMode=no" \
  timeout 200 nix-build "$TEST_ROOT/ssh-startup.nix" --argstr configNix "$config_nix" \
  --store "file://$cache" --builders "ssh-ng://slowhost - - 1 2 ; ssh-ng://localhost - - 1 1" \
  -j0 --no-out-link -vvv > "$TEST_ROOT/out-paths" 2> "$log" &
client=$!

for _ in $(seq 240); do
    [[ -e $sync/ssh-args ]] && grepQuiet "remote build done" "$log" && break
    sleep 0.5
done
[[ -e $sync/ssh-args ]] || fail "ssh was not started for the faster machine"
grepQuiet "remote build done" "$log" || fail "the build that waits for ssh held up the other one"

# `ssh` keeps an option's first value, so `NIX_SSHOPTS` must come second.
optionLine() {
    grep -m1 -nxFe "$1" "$sync/ssh-args" | cut -d: -f1
}
batch=$(optionLine -oBatchMode=yes) || fail "ssh was not started in batch mode"
user=$(optionLine -oBatchMode=no) || fail "NIX_SSHOPTS was not passed on"
[[ $batch -lt $user ]] || fail "NIX_SSHOPTS can turn batch mode off"

touch "$sync/release"
status=0
wait "$client" || status=$?
client=
[[ $status -eq 0 ]] || fail "nix-build failed with status $status"
[[ $(wc -l < "$TEST_ROOT/out-paths") -eq 2 ]]
[[ $(grep -c "remote build done" "$log") -eq 2 ]]
grepQuiet "cannot build on 'ssh-ng://slowhost'" "$log"
grepQuiet "failed to start SSH connection to 'slowhost'" "$log"
grepQuietInverse "starting build hook '" "$log"
