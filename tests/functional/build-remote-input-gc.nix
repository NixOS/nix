{
  busybox,
}:

with import ./config.nix;

let
  mkDerivation =
    args:
    derivation (
      {
        inherit system;
        builder = busybox;
        args = [
          "sh"
          "-e"
          (builtins.toFile "builder-${args.name}.sh" ''
            eval "$buildCommand"
          '')
        ];
      }
      // args
    );

  input = builtins.toFile "build-remote-input-gc-input" "preserved\n";

in
{
  inherit input;

  target = mkDerivation {
    name = "build-remote-input-gc";
    requiredSystemFeatures = [ "build-input-gc" ];
    inherit input;
    # Keep the input path out of the builder's environment, where the
    # runtime-root scanner would find it.
    passAsFile = [ "input" ];
    buildCommand = ''
      echo started > /build-remote-input-gc
      read -r _ < /build-remote-input-gc
      IFS= read -r input < "$inputPath" || [ -n "$input" ]
      read -r value < "$input"
      echo "$value" > "$out"
    '';
  };
}
