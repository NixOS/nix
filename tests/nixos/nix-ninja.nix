# Integration test with nix-ninja, which builds Ninja files by turning each
# Ninja edge into a content-addressing derivation, from within a derivation
# that outputs a derivation (dynamic derivations).
#
# This exercises the scheduler on a realistic dynamic derivation graph:
# `builtins.outputOf`, `text`-mode CA derivations, `builder-rpc-v0`, and
# resolving floating CA derivations whose inputs are themselves built from
# derivation outputs.

{
  lib,
  config,
  nixpkgs,
  nix-ninja,
  nixComponents,
  ...
}:

let
  pkgs = config.nodes.machine.nixpkgs.pkgs;
  inherit (pkgs.stdenv.hostPlatform) system;

  ninjaPkgs = pkgs.extend nix-ninja.overlays.internal;

  # The in-VM evaluation imports Nixpkgs without our overlays, so the
  # closures cached in the VM are taken from the same package set, giving
  # the same store paths.
  plainPkgs = import nixpkgs { inherit system; };

  nix = nixComponents.nix-cli;
  inherit (ninjaPkgs) nix-ninja-task;
  nix-ninja-bin = ninjaPkgs.nix-ninja;

  # Everything the outer (`.drv`-producing) derivation and the derivations it
  # generates need, so that the VM builds only those, offline.
  inputsClosure = plainPkgs.stdenv.mkDerivation {
    name = "nix-ninja-test-inputs";
    nativeBuildInputs = with plainPkgs; [
      coreutils
      meson
      ninja
      patchelf
    ];
    # Only dumps the environment; no other phases, so e.g. meson's configure
    # hook doesn't run.
    phases = [ "buildPhase" ];
    buildPhase = ''
      export >> "$out"
    '';
  };

  # Evaluated inside the VM. The prebuilt store paths are passed with
  # `builtins.storePath`, so evaluation needs `--impure`.
  testExpr = pkgs.writeText "nix-ninja-test.nix" ''
    { example, target }:
    let
      pkgs = import ${nixpkgs} { system = "${system}"; };
      mkMesonPackage = pkgs.callPackage ${nix-ninja}/modules/flake/pkgs/mkMesonPackage {
        nix = builtins.storePath "${nix}";
        nix-ninja = builtins.storePath "${nix-ninja-bin}";
        nix-ninja-task = builtins.storePath "${nix-ninja-task}";
      };
    in
    (mkMesonPackage {
      name = "example-''${example}";
      src = ${nix-ninja}/modules/flake/examples + "/''${example}";
      inherit target;
    }).drvPath
  '';
in

{
  name = "nix-ninja";

  nodes.machine = {
    virtualisation.memorySize = 4096;
    virtualisation.diskSize = 8192;
    virtualisation.writableStore = true;
    virtualisation.additionalPaths = [
      inputsClosure
      nixpkgs
      nix-ninja
      nix-ninja-bin
      nix-ninja-task
    ];

    nix.settings = {
      experimental-features = [
        "nix-command"
        "dynamic-derivations"
        "ca-derivations"
        "recursive-nix"
      ];
      extra-system-features = [ "builder-rpc-v0" ];
      substituters = lib.mkForce [ ];
    };
  };

  # `testExpr` gives the derivation that writes the derivation for the target,
  # whose output `build` then builds.
  testScript = ''
    start_all()
    machine.wait_for_unit("multi-user.target")

    def build(example, target):
        drv = machine.succeed(
            "nix eval --raw --impure --expr "
            f"'import ${testExpr} {{ example = \"{example}\"; target = \"{target}\"; }}'"
        ).strip()
        return machine.succeed(
            f"nix build -L --no-link --print-out-paths '{drv}^out^{target}'"
        ).strip()

    with subtest("hello"):
        out = build("hello", "hello")
        machine.succeed(f"{out}/hello | grep -F 'Hello dynamic derivations!'")

    with subtest("hello again is a no-op"):
        assert build("hello", "hello") == out

    with subtest("multi-source"):
        out = build("multi-source", "main")
        machine.succeed(f"{out}/main")
  '';
}
