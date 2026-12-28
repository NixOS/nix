with import ./config.nix;

mkDerivation {
  name = "sibling-reference";

  requiredSystemFeatures = [ "builder-rpc-v0" ];

  outputs = [
    "out"
    "dev"
  ];

  # Names the sibling output, so checking `out` needs `dev`'s path.
  allowedReferences = [ "dev" ];

  buildCommand = ''
    set -e
    set -u

    PATH=${builtins.getEnv "NIX_BIN_DIR"}:$PATH
    export NIX_CONFIG='extra-experimental-features = nix-command ca-derivations dynamic-derivations'

    mkdir dev
    echo "headers" > dev/foo
    dev="$(nix store add -n sibling-reference-dev ./dev)"
    nix store submit-output "$dev" dev

    mkdir out
    echo "$dev" > out/reference
    out="$(nix store add --scan -n sibling-reference ./out)"
    nix store submit-output "$out" out
  '';

  __contentAddressed = true;
  outputHashMode = "nar";
  outputHashAlgo = "sha256";
}
