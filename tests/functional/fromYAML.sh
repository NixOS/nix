#!/usr/bin/env bash

source common.sh

[[ $(nix eval --experimental-features nix-command --expr 'builtins ? fromYAML') == false ]]
nix __dump-language | jq -e '.fromYAML."experimental-feature" == "from-yaml"' > /dev/null

yamlEval=(nix eval --extra-experimental-features from-yaml)

"${yamlEval[@]}" --file - <<'NIX'
let
  parse = builtins.fromYAML;
  repeat = n: s: builtins.concatStringsSep "" (builtins.genList (_: s) n);
  large = repeat 1025 (repeat 1024 "x");
  nested = repeat 64 "[" + "0" + repeat 64 "]";
  manifest = parse ''
    enabled: false
    count: 42
    url: https://example.com/page#anchor
    title: "a: b"
    files:
      - url: archive
        sha512: abc
        size: 3
  '';
in
assert manifest == {
  enabled = false;
  count = 42;
  url = "https://example.com/page#anchor";
  title = "a: b";
  files = [ { url = "archive"; sha512 = "abc"; size = 3; } ];
};
assert parse "[null, Null, ~, FALSE, True, yes, on, 2026-12-12]" == [ null null null false true "yes" "on" "2026-12-12" ];
assert parse "[0x10, 0o10, +012, -2, 1e2, .5, 3.]" == [ 16 8 12 (-2) 100 0.5 3 ];
assert builtins.isFloat (parse "1e2") && builtins.isInt (parse "0x10");
assert parse "9223372036854775807" == 9223372036854775807;
assert parse "-9223372036854775808" == (-9223372036854775807 - 1);
assert parse "['null', 'true', '1', '', 0.1.16]" == [ "null" "true" "1" "" "0.1.16" ];
assert parse "a:\nb: []\nc: {}" == { a = null; b = []; c = {}; };
assert parse "[{a: 1}, {a: 2}, {'true': 3}, {'<<': 4}]" == [ { a = 1; } { a = 2; } { "true" = 3; } { "<<" = 4; } ];
assert parse "---\n|-\n  true\n..." == "true";
assert parse "[a, b]" == parse "---\na\n---\nb\n";
assert parse "a: 1\n---\na: 2" == [ { a = 1; } { a = 2; } ];
assert parse "---\n[1, 2]\n...\n---\nnull\n---\n[3]" == [ [ 1 2 ] null [ 3 ] ];
assert parse "1\n---\n|-\n  ---\n  text" == [ 1 "---\ntext" ];
assert parse large == large;
assert builtins.length (parse ("[" + repeat 100 (repeat 1000 "0,") + "]")) == 100000;
assert parse (nested + "\n---\n" + nested) == [ (parse nested) (parse nested) ];
assert parse "note: >\n  a\n\n   b\n" == { note = "a\n\n b\n"; };
assert parse "note: \"a\\ \n b\"\n" == { note = "a  b"; };
true
NIX

rejectYAML() {
    local error
    error=$(expectStderr 1 "${yamlEval[@]}" --argstr input "$1" --expr '{ input }: { result = builtins.fromYAML input; }' result)
    grepQuiet -F "while parsing YAML" <<< "$error"
    grepQuiet -F "$2" <<< "$error"
    grepQuietInverse "SENSITIVE" <<< "$error"
}

rejectYAML "" "expected at least one document"
rejectYAML "---" "empty document"
rejectYAML $'a: 1\n---\n' "empty document"
rejectYAML $'a: 1\n---\nb: [one, }' "invalid YAML syntax"
rejectYAML $'a: 1\n---\nb: 2\nb: 3' "at 4:1: duplicate mapping key, first defined at 3:1"
rejectYAML $'a: 1\n...\n%YAML 1.2\n---\nb: 2' "directives"
rejectYAML $'a: 1\na: 2' "at 2:1: duplicate mapping key, first defined at 1:1"
rejectYAML '{a: 1, "\u0061": 2}' "duplicate mapping key"
rejectYAML $'password: SENSITIVE\na: [one, }' "at 2:10: invalid YAML syntax"
rejectYAML $'--- |0\n' "invalid YAML syntax"
rejectYAML ':' "mapping keys must be strings"
rejectYAML '!' "explicit tags"
rejectYAML '1: x' "mapping keys must be strings"
rejectYAML '? [a, b]' "mapping keys must be strings"
rejectYAML '<<: {a: 1}' "merge keys"
rejectYAML '&a [*a]' "anchors"
rejectYAML '[*missing]' "aliases"
rejectYAML '!foo x' "explicit tags"
rejectYAML '!!str 123' "explicit tags"
rejectYAML $'%YAML 1.1\n---\nyes' "directives"
rejectYAML '"x\0y"' "NUL"
rejectYAML '"x\0y": 1' "NUL"
rejectYAML '9223372036854775808' "64-bit range"
rejectYAML '-9223372036854775809' "64-bit range"
rejectYAML '1e400' "floating-point number out of range"
rejectYAML '1e-400' "floating-point number out of range"
rejectYAML '.nan' "non-finite"
rejectYAML '-.Inf' "non-finite"

expectStderr 1 "${yamlEval[@]}" --expr 'builtins.fromYAML (builtins.toFile "input" "a")' | grepQuiet "not allowed to refer to a store path"
expectStderr 1 "${yamlEval[@]}" --expr 'builtins.fromYAML 42' | grepQuiet "expected a string"

expectStderr 1 "${yamlEval[@]}" --expr '
  let repeat = s: builtins.concatStringsSep "" (builtins.genList (_: s) 65);
  in builtins.fromYAML ("1\n---\n" + repeat "[" + "0" + repeat "]")
' | grepQuiet -F "nesting depth"
