# `builtins.toXML` shows the attributes of a derivation the first time it
# sees its `drvPath`, and `<repeated />` after that or when it has no
# `drvPath` string.
# `null` and a primop are two more leaf cases.
let
  drv = {
    type = "derivation";
    name = "x";
    # Not literals, so that they are thunks that `toXML` has to force.
    drvPath = "/nix/store/00000000000000000000000000000000-x" + ".drv";
    outPath = "/nix/store/00000000000000000000000000000000-" + "x";
  };
in
builtins.toXML {
  first = drv;
  second = drv;
  noDrvPath = {
    type = "derivation";
    name = "y";
  };
  drvPathNotAString = {
    type = "derivation";
    drvPath = 1;
    outPath = 2;
  };
  null = null;
  primop = builtins.add;
}
