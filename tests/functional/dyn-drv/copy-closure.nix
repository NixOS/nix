with import ./config.nix;

let
  leaf = builtins.toFile "copy-closure-leaf" "dynamic copy closure\n";
  reference = builtins.toFile "copy-closure-reference" "${leaf}\n";
  child = mkDerivation {
    name = "copy-closure-child";
    buildCommand = ''
      read -r input < ${reference}
      cp "$input" "$out"
    '';
  };
in
rec {
  inherit leaf reference;

  generator = mkDerivation {
    name = "copy-closure-child.drv";
    __contentAddressed = true;
    outputHashMode = "text";
    outputHashAlgo = "sha256";
    buildCommand = ''
      cp ${builtins.unsafeDiscardOutputDependency child.drvPath} "$out"
    '';
  };

  wrapper = mkDerivation {
    name = "copy-closure-result";
    buildCommand = ''
      cp ${builtins.outputOf generator.outPath "out"} "$out"
    '';
  };
}
