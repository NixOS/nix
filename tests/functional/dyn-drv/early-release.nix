with import ./config.nix;

let
  buildSubmitting =
    name: attrs: command:
    mkDerivation (
      {
        inherit name;

        requiredSystemFeatures = [ "builder-rpc-v0" ];

        buildCommand = ''
          set -e
          set -u

          PATH=${builtins.getEnv "NIX_BIN_DIR"}:$PATH
          export NIX_CONFIG='extra-experimental-features = nix-command ca-derivations dynamic-derivations'

          ${command}
        '';

        __contentAddressed = true;
        outputHashMode = "nar";
        outputHashAlgo = "sha256";
      }
      // attrs
    );

  producer = buildSubmitting "producer" { outputs = [ "out" "early" ]; } ''
    mkdir producer-early
    echo "released before the builder exits" > producer-early/data
    early="$(nix store add --scan ./producer-early)"
    nix store submit-output "$early" early

    # Never submit `out`, the test kills us once the consumer is done.
    sleep 300
  '';
in
{
  inherit producer;

  consumer = mkDerivation {
    name = "consumer";
    buildCommand = ''
      mkdir $out
      cat ${producer.early}/data > $out/copied
      echo consumer-ran-to-completion
    '';
  };
}
