# Without `--strict`, `--xml` writes `<unevaluated />` for the attribute `thunk`, which it does not force, and for a value whose evaluation failed under `builtins.tryEval`.
let
  failed = throw "x";
in
builtins.seq (builtins.tryEval failed) {
  thunk = 1 + 1;
  inherit failed;
}
