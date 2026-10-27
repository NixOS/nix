#!/usr/bin/env bash

# A build that waits for a machine's upload lock does not hold up other builds.

source common.sh

TODO_NixOS
requireDaemonIsThisVersion
[[ $(type -p flock) ]] || skipTest "flock not installed"

cache="$TEST_ROOT/cache"
sync="$TEST_ROOT/sync"
log="$TEST_ROOT/log"
rm -rf "$cache" "$sync"
mkdir -p "$sync"
client=

echo "system-features = upload-a upload-b" >> "$test_nix_conf"
restartDaemon
trap '[[ $? -eq 0 ]] || { echo "--- client log ---" >&2; cat "$log" >&2; }; [[ -z $client ]] || kill -KILL -- -"$client" 2> /dev/null || true; killDaemon' EXIT

cat > "$TEST_ROOT/upload-lock.nix" <<'NIX'
{ configNix, sync }:
with import configNix;
map (k: mkDerivation {
  name = "inprocess-upload-lock-${k}";
  requiredSystemFeatures = [ "upload-${k}" ];
  buildCommand = ''
    touch ${sync}/built-${k}
    echo ${k} > $out
  '';
}) [ "a" "b" ]
NIX

# Hold the lock of the first machine, as another Nix that copies to it would.
mkdir -p "$NIX_STATE_DIR/current-load"
exec {lock}> "$NIX_STATE_DIR/current-load/ssh-ng:__localhost.upload-lock"
flock -x "$lock"

# The parameter gives the second machine a lock of its own.
timeout 200 nix-build "$TEST_ROOT/upload-lock.nix" \
  --argstr configNix "$config_nix" --argstr sync "$sync" --store "file://$cache" \
  --builders "ssh-ng://localhost - - 1 1 upload-a ; ssh-ng://localhost?compress=true - - 1 1 upload-b" \
  -j0 --no-out-link -vvv 2> "$log" &
client=$!

for _ in $(seq 240); do
    grepQuiet "waiting for the upload lock to 'ssh-ng://localhost'" "$log" \
        && grepQuiet "inprocess-upload-lock-b.drv': remote build done" "$log" && break
    sleep 0.5
done
grepQuiet "inprocess-upload-lock-b.drv': remote build done" "$log" || fail "the waiting build held up the other one"
[[ -e $sync/built-b ]]

# The first build has got as far as the lock. Without it, it would soon be built.
grepQuiet "waiting for the upload lock to 'ssh-ng://localhost'" "$log"
sleep 3
[[ ! -e $sync/built-a ]] || fail "the first build did not wait for the upload lock"

flock -u "$lock"
status=0
wait "$client" || status=$?
client=
[[ $status -eq 0 ]] || fail "nix-build failed with status $status"
[[ -e $sync/built-a ]]
[[ $(grep -c "remote build done" "$log") -eq 2 ]]
grepQuietInverse "starting build hook '" "$log"
