#!/usr/bin/env bash

# With no user separation, we must rely on mounting derivation inputs read-only,
# instead of just file mode bits in the store.

source common.sh

TODO_NixOS
requireSandboxSupport
requiresUnprivilegedUserNamespaces

export NIX_CONFIG="
store = $TEST_ROOT/store
extra-sandbox-paths = /nix/store
sandbox-build-dir = /build-tmp
"

cd "$TEST_ROOT"

cat >./check-readonly-mounts.nix <<'EOF'
with import ./config.nix;
mkDerivation {
  name = "check-readonly-mounts";
  input = builtins.toFile "input" "ok";
  buildCommand = ''
    if chmod 0700 "$input"; then
      echo "unexpectedly was able to modify derivation input"
      exit 1
    fi
    echo "ok" > $out
  '';
}
EOF

nix-instantiate ./check-readonly-mounts.nix --add-root ./drv
expect 0 nix-build ./drv
