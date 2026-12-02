#!/usr/bin/env bash

source common.sh

testStdinHeredoc=$(nix eval -f - <<EOF
{
  bar = 3 + 1;
  foo = 2 + 2;
}
EOF
)
[[ $testStdinHeredoc == '{ bar = 4; foo = 4; }' ]]

nix eval --expr 'assert 1 + 2 == 3; true'

[[ $(nix eval int -f "./eval.nix") == 123 ]]
[[ $(nix eval str -f "./eval.nix") == '"foo\nbar"' ]]
[[ $(nix eval str --raw -f "./eval.nix") == $'foo\nbar' ]]
[[ "$(nix eval attr -f "./eval.nix")" == '{ foo = "bar"; }' ]]
[[ $(nix eval attr --json -f "./eval.nix") == '{"foo":"bar"}' ]]
[[ $(nix eval int -f - < "./eval.nix") == 123 ]]
[[ "$(nix eval --expr '{"assert"=1;bar=2;}')" == '{ "assert" = 1; bar = 2; }' ]]

# Check if toFile can be utilized during restricted eval
[[ $(nix eval --restrict-eval --expr 'import (builtins.toFile "source" "42")') == 42 ]]
# Listing the store should work.
expect 0 nix-instantiate --eval --expr 'builtins.readDir builtins.storeDir'
expect 0 nix eval --impure --expr 'builtins.readDir builtins.storeDir'

nix-instantiate --eval -E 'assert 1 + 2 == 3; true'
[[ $(nix-instantiate -A int --eval "./eval.nix") == 123 ]]
[[ $(nix-instantiate -A str --eval "./eval.nix") == '"foo\nbar"' ]]
[[ $(nix-instantiate -A str --raw --eval "./eval.nix") == $'foo\nbar' ]]
[[ "$(nix-instantiate -A attr --eval "./eval.nix")" == '{ foo = "bar"; }' ]]
[[ $(nix-instantiate -A attr --eval --json "./eval.nix") == '{"foo":"bar"}' ]]
[[ $(nix-instantiate -A int --eval - < "./eval.nix") == 123 ]]
[[ "$(nix-instantiate --eval -E '{"assert"=1;bar=2;}')" == '{ "assert" = 1; bar = 2; }' ]]

# Check that symlink cycles don't cause a hang.
ln -sfn cycle.nix "$TEST_ROOT/cycle.nix"
(! nix eval --file "$TEST_ROOT/cycle.nix")

# Test that printing deep data structures produces a controlled error.
# The expression creates a non-cyclic but infinitely deep structure:
# f returns immediately with a thunk, so Nix call depth stays at 1,
# but Printer::print recurses on the C++ stack.
expectStderr 1 nix eval --expr 'let f = n: { inner = f (n + 1); }; in f 0' --max-call-depth 100 \
  | grepQuiet "stack overflow; max-call-depth exceeded"

# Same for builtins.toXML
expectStderr 1 nix eval --expr 'builtins.toXML (let f = n: { inner = f (n + 1); }; in f 0)' --max-call-depth 100 \
  | grepQuiet "stack overflow; max-call-depth exceeded"

# Same for equality comparison (n is not observable, so structures are equal)
expectStderr 1 nix eval --expr 'let f = n: { inner = f (n + 1); }; in f 0 == f 1' --max-call-depth 100 \
  | grepQuiet "stack overflow; max-call-depth exceeded"

# Same for assert with equality (uses assertEqValues)
expectStderr 1 nix eval --expr 'let f = n: { inner = f (n + 1); }; in assert f 0 == f 1; true' --max-call-depth 100 \
  | grepQuiet "stack overflow; max-call-depth exceeded"

# Same for string coercion with __toString
# shellcheck disable=SC2016
expectStderr 1 nix eval --expr 'let f = n: { __toString = _: f (n + 1); }; in "${f 0}"' --max-call-depth 100 \
  | grepQuiet "stack overflow; max-call-depth exceeded"

# builtins.toXML must stop at max-call-depth before the stack overflows.
# Several factors constrain the solution and the test.
# - Indentation in the XML output requires O(depth^2) memory, so to avoid
#   allocating gigabytes, we reduce max-call-depth, and the stack size
#   proportionately, so that we still test the right property.
# - Currently macOS is the limiting factor for stack size, at 60 MiB as
#   of writing (refer to src/nix/meson.build), setting the bar at max 6.3 kB
#   per call depth.
#
# For this test we pick 8 MiB for 2000 levels, which is a more stringent
# 4 KiB per level minus some margin for the stack usage before the recursion.
toXMLReachesMaxCallDepth() {
    local nextLevel=$1
    (
        ulimit -s 8192 &&
        expectStderr 1 nix eval --max-call-depth 2000 \
            --expr "builtins.toXML (builtins.foldl' (inner: _: $nextLevel) null (builtins.genList (x: x) 4000))"
    ) | grepQuiet "stack overflow; max-call-depth exceeded" \
      || fail "builtins.toXML of 4000 levels of $nextLevel did not stop at max-call-depth 2000 under ulimit -s 8192"
}
if (ulimit -s 8192); then
    toXMLReachesMaxCallDepth '{ inherit inner; }'
    toXMLReachesMaxCallDepth '[ inner ]'
else
    echo "not checking builtins.toXML at max-call-depth: the hard limit on the stack is below 8 MiB" >&2
fi

# --file and --pure-eval don't mix.
expectStderr 1 nix eval --pure-eval --file "$TEST_ROOT/cycle.nix" | grepQuiet "not compatible"

# Check that relative symlinks are resolved correctly.
mkdir -p "$TEST_ROOT/xyzzy" "$TEST_ROOT/foo"
ln -sfn ../xyzzy "$TEST_ROOT/foo/bar"
printf 123 > "$TEST_ROOT/xyzzy/default.nix"
[[ $(nix eval --impure --expr "import $TEST_ROOT/foo/bar") = 123 ]]

# Test --arg-from-file.
[[ "$(nix eval --raw --arg-from-file foo "${config_nix}" --expr '{ foo }: { inherit foo; }' foo)" = "$(cat "${config_nix}")" ]]

# Check that special(-ish) files are drained.
if [[ -e /proc/version ]]; then
    [[ "$(nix eval --raw --arg-from-file foo /proc/version --expr '{ foo }: { inherit foo; }' foo)" = "$(cat /proc/version)" ]]
fi

# Test --arg-from-stdin.
[[ "$(echo bla | nix eval --raw --arg-from-stdin foo --expr '{ foo }: { inherit foo; }' foo)" = bla ]]

# Test that unknown settings are warned about
out="$(expectStderr 0 nix eval --option foobar baz --expr '""' --raw)"
[[ "$(echo "$out" | grep -c foobar)" = 1 ]]

# Test flag alias
out="$(nix eval --expr '{}' --build-cores 1)"
[[ "$(echo "$out" | wc -l)" = 1 ]]
