#!/usr/bin/env bash

# Regression test for https://github.com/NixOS/nix/issues/17001

source common.sh

needLocalStore "--repair needs a local store"

clearStore

# 1. Corrupt a deterministic CA output and verify `nix store repair` restores it.
out=$(nix build --file ./content-addressed.nix rootCA^out --no-link --print-out-paths --substituters "")
origHash=$(nix-hash "$out")

chmod u+w "$out"
touch "$out"/bad
chmod a-w "$out"

(! nix store verify --no-trust "$out")

nix store repair --substituters "" "$out"

[[ ! -e "$out"/bad ]]
[[ "$(nix-hash "$out")" == "$origHash" ]]
nix store verify --no-trust "$out"

# 2. Corrupt the same CA output again and verify `nix build --repair` restores it.
chmod u+w "$out"
touch "$out"/bad
chmod a-w "$out"

(! nix store verify --no-trust "$out")

nix build --file ./content-addressed.nix rootCA^out --repair --no-link --substituters ""

[[ ! -e "$out"/bad ]]
[[ "$(nix-hash "$out")" == "$origHash" ]]
nix store verify --no-trust "$out"

# 3. Remove the CA output from disk and verify `nix store repair` rebuilds it.
chmod -R u+w "$out"
rm -rf "$out"

(! nix store verify --no-trust "$out")

nix store repair --substituters "" "$out"

[[ -e "$out"/dep ]]
[[ "$(nix-hash "$out")" == "$origHash" ]]
nix store verify --no-trust "$out"

# 4. Dependent CA derivation: corrupting the output and repairing via `nix build --repair`
#    and `nix store repair` should also work.
depOut=$(nix build --file ./content-addressed.nix dependentCA --no-link --print-out-paths --substituters "")
depHash=$(nix-hash "$depOut")

chmod u+w "$depOut"
touch "$depOut"/bad
chmod a-w "$depOut"

nix store repair --substituters "" "$depOut"
[[ ! -e "$depOut"/bad ]]
[[ "$(nix-hash "$depOut")" == "$depHash" ]]
nix store verify --no-trust "$depOut"

# 5. Non-deterministic CA output: repairing cannot reproduce the original path,
#    so both `nix build --repair` and `nix store repair` must fail non-zero rather
#    than exiting 0 silently.
counter="$TEST_ROOT/nondet-counter"
echo 0 > "$counter"

ndExpr="
with import ./config.nix;
mkDerivation {
  name = \"ca-nondet-repair\";
  __contentAddressed = true;
  outputHashMode = \"recursive\";
  outputHashAlgo = \"sha256\";
  buildCommand = ''
    n=\$(cat $counter)
    n=\$((n + 1))
    echo \"\$n\" > $counter
    echo \"run-\$n\" > \$out
  '';
}
"

ndOut=$(nix build --impure --no-link --print-out-paths --substituters "" --expr "$ndExpr")

chmod u+w "$ndOut"
echo "corrupted" > "$ndOut"
chmod a-w "$ndOut"

(! nix build --impure --repair --no-link --substituters "" --expr "$ndExpr")
(! nix store repair --substituters "" "$ndOut")

# 6. Failing rebuild during `nix store repair` must fail non-zero rather than
#    exiting 0 silently.
flag="$TEST_ROOT/fail-rebuild"
failExpr="
with import ./config.nix;
mkDerivation {
  name = \"ca-fail-repair\";
  __contentAddressed = true;
  outputHashMode = \"recursive\";
  outputHashAlgo = \"sha256\";
  buildCommand = ''
    if [ -e $flag ]; then
      exit 1
    fi
    echo ok > \$out
  '';
}
"

failOut=$(nix build --impure --no-link --print-out-paths --substituters "" --expr "$failExpr")
touch "$flag"

chmod u+w "$failOut"
echo "corrupted" > "$failOut"
chmod a-w "$failOut"

(! nix store repair --substituters "" "$failOut")
