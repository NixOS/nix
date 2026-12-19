# An endless cyclic chain of `outPath` attributes ends in a controlled error.
let
  x = {
    outPath = x;
  };
in
builtins.toJSON x
