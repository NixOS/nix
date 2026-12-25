#!/usr/bin/env bash

source common.sh

function subcommands() {
  jq -r '
def recurse($prefix):
    to_entries[] |
    ($prefix + [.key]) as $newPrefix |
    (if .value | has("commands") then
      ($newPrefix, (.value.commands | recurse($newPrefix)))
    else
      $newPrefix
    end);
.args.commands | recurse([]) | join(" ")
'
}

# Verify that the pure C++ help renderer produces the same Markdown as the
# old Nix-based generator in both terminal and HTML mode.
docNixDir=$(readlink -f "$_NIX_TEST_SOURCE_DIR/../../doc/manual")
generatorNix="$docNixDir/generate-manpage.nix"
cliJson="$TEST_ROOT/cli.json"
nix __dump-cli > "$cliJson"

for inline in false true; do
    oldPages="$TEST_ROOT/manpages-old-$inline"
    newPages="$TEST_ROOT/manpages-new-$inline"
    nix --extra-experimental-features 'nix-command flakes' eval --impure --store dummy:// \
        -I "nix=$docNixDir" \
        --expr "import $generatorNix $inline (builtins.readFile $cliJson)" \
        --write-to "$oldPages"
    if [[ $inline == true ]]; then
        nix __dump-manpage "$newPages" --inline-html
    else
        nix __dump-manpage "$newPages"
    fi
    diff -ru "$oldPages" "$newPages"
done

checkHelp() {
    local mdFile="$1"
    shift
    _NIX_TEST_RAW_MARKDOWN=1 nix "$@" > "$TEST_ROOT/help.out"
    cp "$TEST_ROOT/manpages-old-false/$mdFile" "$TEST_ROOT/help.expected"
    printf '\n' >> "$TEST_ROOT/help.expected"
    diff -u "$TEST_ROOT/help.expected" "$TEST_ROOT/help.out"
}

checkHelp nix.md --help
checkHelp nix3-build.md help build
checkHelp nix3-store-info.md help store info
checkHelp nix3-help-stores.md help-stores
checkHelp nix3-config-show.md show-config --help

nix __dump-cli | subcommands | while IFS= read -r cmd; do
    mdFile="nix3-${cmd// /-}.md"
    # shellcheck disable=SC2086 # word splitting of cmd is intended
    checkHelp "$mdFile" $cmd --help
done

# Help rendering must not be affected by evaluator settings.
_NIX_TEST_RAW_MARKDOWN=1 nix --help > "$TEST_ROOT/help-clean.out"
mkdir -p "$TEST_ROOT/profile-dir"
(
    cd "$TEST_ROOT/profile-dir"
    NIX_CONFIG=$'max-call-depth = 1\ntrace-function-calls = true\neval-profiler = flamegraph' \
        _NIX_TEST_RAW_MARKDOWN=1 nix --help > "$TEST_ROOT/help-hostile.out" 2> "$TEST_ROOT/help-hostile.err"
)
diff -u "$TEST_ROOT/help-clean.out" "$TEST_ROOT/help-hostile.out"
if [[ -s "$TEST_ROOT/help-hostile.err" ]]; then
    cat "$TEST_ROOT/help-hostile.err" >&2
    fail "help rendering produced evaluator output on stderr"
fi
if [[ -e "$TEST_ROOT/profile-dir/nix.profile" ]]; then
    fail "help rendering created an evaluator profile"
fi

# A hostile NIX_PATH must not be consulted (see #14085).
mkdir -p "$TEST_ROOT/bad-nix-path"
echo 'throw "help must not evaluate Nix code"' > "$TEST_ROOT/bad-nix-path/utils.nix"
NIX_PATH="nix=$TEST_ROOT/bad-nix-path" \
    _NIX_TEST_RAW_MARKDOWN=1 nix --help > "$TEST_ROOT/help-nix-path.out"
diff -u "$TEST_ROOT/help-clean.out" "$TEST_ROOT/help-nix-path.out"
