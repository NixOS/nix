# The debugger used to crash when a `with` expression's value was a
# non-attrset value that had already been evaluated.
let
  x = 42;
in
with true;
with { y = 1; };
builtins.seq y (builtins.break x)
