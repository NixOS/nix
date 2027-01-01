#!/usr/bin/env bash

source common.sh

nix-build ../fixed.nix -A git-sha1 --no-out-link
nix-build ../fixed.nix -A git-sha256 --no-out-link

# The same Git blob as different types of file makes different store objects

regular=$(nix-build ../fixed.nix -A git-regular --no-out-link)
[[ -f "$regular" && ! -x "$regular" ]]

executable=$(nix-build ../fixed.nix -A git-executable --no-out-link)
[[ -f "$executable" && -x "$executable" ]]

symlink=$(nix-build ../fixed.nix -A git-symlink --no-out-link)
[[ -L "$symlink" ]]

[[ "$regular" != "$executable" ]]
[[ "$regular" != "$symlink" ]]
[[ "$executable" != "$symlink" ]]

# The file type is checked, not just the hash

clearStore
expectStderr 102 nix-build ../fixed.nix -A git-wrong-file-type --no-out-link \
    | grepQuiet "got:.*(regular)"

# The file type is mandatory

expectStderr 1 nix-instantiate ../fixed.nix -A git-missing-file-type \
    | grepQuiet "must also have an 'outputHashFileType'"
expectStderr 1 nix-instantiate ../fixed.nix -A git-invalid-file-type \
    | grepQuiet "invalid value 'fifo' for 'outputHashFileType'"
