#!/usr/bin/env bash

source common.sh

nix eval --expr 'assert 1 + 2 == 3; true'

[[ $(nix eval --impure --expr 'builtins.readFile ./pure-eval.sh') =~ clearStore ]]

missingImpureErrorMsg=$(expectStderr 1 nix eval --expr 'builtins.readFile ./pure-eval.sh')

# shellcheck disable=SC1111
echo "$missingImpureErrorMsg" | grepQuiet -- --impure || \
    fail "The error message should mention the “--impure” flag to unblock users"

[[ $(nix eval --expr 'builtins.pathExists ./pure-eval.sh') == false ]] || \
    fail "Calling 'pathExists' on a non-authorised path should return false"

# A forbidden access while evaluating the argument is an error, not a missing path.
for arg in \
    '(builtins.readFile ./pure-eval.sh)' \
    '(builtins.seq (builtins.readFile ./pure-eval.sh) 1)' \
    '{ outPath = builtins.readFile ./pure-eval.sh; }' \
    '{ __toString = _: builtins.readFile ./pure-eval.sh; }'; do
    expectStderr 1 nix eval --expr "builtins.pathExists $arg" | grepQuiet "is forbidden in pure evaluation mode"
done

# Likewise, looking something up in a lookup path entry that isn't
# allowed is an error, rather than the entry not existing.
mkdir -p "$TEST_ROOT/find-file-dir"
touch "$TEST_ROOT/find-file-dir/file"
output="$(nix eval --expr "builtins.findFile [{ prefix = \"foo\"; path = \"$TEST_ROOT/find-file-dir\"; }] \"foo/file\"" 2>&1 || :)"
echo "$output" | grepQuiet "is forbidden in pure evaluation mode"
echo "$output" | grepQuietInverse "does not exist"

expect 1 nix eval --expr builtins.currentTime
expect 1 nix eval --expr builtins.currentSystem

expect 1 nix-instantiate --pure-eval ./simple.nix

[[ $(nix eval --impure --expr "(import (builtins.fetchurl { url = \"file://$(pwd)/pure-eval.nix\"; })).x") == 123 ]]
expect 1 nix eval --expr "(import (builtins.fetchurl { url = \"file://$(pwd)/pure-eval.nix\"; })).x"
nix eval --expr "(import (builtins.fetchurl { url = \"file://$(pwd)/pure-eval.nix\"; sha256 = \"$(nix hash file pure-eval.nix --type sha256)\"; })).x"

# shellcheck disable=SC2088
expect 1 nix eval --expr '~/foo'

expectStderr 0 nix eval --expr "/some/absolute/path" \
  | grepQuiet "/some/absolute/path"

expectStderr 0 nix eval --expr "/some/absolute/path" --impure \
  | grepQuiet "/some/absolute/path"

expectStderr 0 nix eval --expr "some/relative/path" \
  | grepQuiet "$PWD/some/relative/path"

expectStderr 0 nix eval --expr "some/relative/path" --impure \
  | grepQuiet "$PWD/some/relative/path"
