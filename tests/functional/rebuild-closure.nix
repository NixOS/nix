{
  config,
  hiddenRevision ? "before",
}:

let
  inherit (import config) mkDerivation;
  leaf = mkDerivation { name = "leaf"; };
  direct = mkDerivation {
    name = "direct";
    inherit leaf;
  };
  hidden = mkDerivation {
    name = "hidden";
    inherit hiddenRevision;
  };
  fixed = mkDerivation {
    name = "fixed";
    input = hidden;
    outputHashMode = "flat";
    outputHashAlgo = "sha256";
    outputHash = builtins.hashString "sha256" "fixed contents";
  };
in
{
  inherit
    direct
    fixed
    hidden
    leaf
    ;
  app = mkDerivation {
    name = "app";
    inherit direct fixed;
  };
}
