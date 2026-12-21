#!/usr/bin/env bash

source common.sh

clearStoreIfPossible

# Test the Lore fetcher against a stand-in for the `lore` program, so
# that no Lore installation or server is needed
rev=$(printf 'ab%.0s' {1..32})
log=$TEST_ROOT/lore.log

mkdir -p "$TEST_ROOT/fake-lore"
cat > "$TEST_ROOT/fake-lore/lore" <<EOF
#!$SHELL
set -eu
echo "\$*" >> "$log"
case " \$* " in
    *" clone "*)
        dir="\${@: -1}"
        mkdir -p "\$dir/.lore"
        echo hello > "\$dir/file"
        ;;
    *" status "*)
        echo '{"tagName":"repositoryStatusRevision","data":{"revision":"$rev","revisionNumber":3}}'
        ;;
    *" revision info "*)
        echo '{"tagName":"metadata","data":{"key":"timestamp","value":{"tagName":"numeric","data":1700000000123}}}'
        ;;
    *)
        exit 1
        ;;
esac
EOF
chmod +x "$TEST_ROOT/fake-lore/lore"
export PATH="$TEST_ROOT/fake-lore:$PATH"

url=lore://localhost:41337/repo
features=(--extra-experimental-features 'lore-inputs blake3-hashes')

# The feature is off by default
expectStderr 1 nix eval --impure --expr "builtins.fetchTree \"$url\"" | grepQuiet "lore-inputs"

fetch() {
    nix eval "${features[@]}" --impure --raw --expr "let t = builtins.fetchTree $1; in $2"
}

[[ $(fetch "\"$url\"" t.rev) = "$rev" ]]
[[ $(fetch "\"$url\"" 'toString t.revCount') = 3 ]]
[[ $(fetch "\"$url\"" 'toString t.lastModified') = 1700000000 ]]
[[ $(fetch "\"$url\"" 'builtins.readFile (t + "/file")') = hello ]]
[[ $(fetch "\"$url\"" 'toString (builtins.pathExists (t + "/.lore"))') = "" ]]

# The store path is cached
[[ $(grep -c ' clone ' "$log") = 1 ]]

# A pinned revision is passed to `lore clone`
clearStoreIfPossible
rm -rf "$TEST_HOME/.cache"
: > "$log"
[[ $(fetch "{ type = \"lore\"; url = \"$url\"; rev = \"$rev\"; }" t.rev) = "$rev" ]]
grepQuiet -- "--revision $rev" "$log"

# A branch is passed to `lore clone`
rm -rf "$TEST_HOME/.cache"
: > "$log"
[[ $(fetch "\"$url?ref=main\"" t.rev) = "$rev" ]]
grepQuiet -- "--branch main" "$log"

# A revision other than the requested one is rejected
rm -rf "$TEST_HOME/.cache"
other=$(printf 'cd%.0s' {1..32})
expectStderr 1 nix eval "${features[@]}" --impure --expr "builtins.fetchTree \"$url?rev=$other\"" | grepQuiet "instead of"

# Revisions must be full hashes
expectStderr 1 nix eval "${features[@]}" --impure --expr "builtins.fetchTree \"$url?rev=abcdef\"" | grepQuiet "invalid Lore revision"
