#!/usr/bin/env bash

source common.sh

# Create a directory with a symlink and a nested `.`/`..` component.
mkdir -p "$TEST_ROOT"/foo
echo bla > "$TEST_ROOT"/foo/bar
ln -s foo "$TEST_ROOT"/link

# builtins.canonicalPath resolves symlinks and removes `.`/`..` components,
# similar to the `realpath` command.
[[ $(nix eval --raw --impure --expr "builtins.canonicalPath $TEST_ROOT/link/bar") = "$TEST_ROOT/foo/bar" ]]

[[ $(nix eval --raw --impure --expr "builtins.canonicalPath $TEST_ROOT/foo/../foo/bar") = "$TEST_ROOT/foo/bar" ]]

# A path value is accepted as well as a string.
[[ $(nix eval --raw --impure --expr "builtins.canonicalPath ($TEST_ROOT + /link/bar)") = "$TEST_ROOT/foo/bar" ]]