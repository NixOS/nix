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
  nixComponents,
  ...
}:

let
  pkgs = config.nodes.machine.nixpkgs.pkgs;
  nix = nixComponents.nix-cli;

  nixNinja = pkgs.rustPlatform.buildRustPackage {
    pname = "nix-ninja";
    version = "0.1.0-unstable-2026-12-10";

    src = pkgs.fetchFromGitHub {
      owner = "pdtpartners";
      repo = "nix-ninja";
      # I don't know if taking this from the PR https://github.com/pdtpartners/nix-ninja/pull/58
      # actually matters.
      rev = "6fe3f17784a9b9c6b656940c311e09bb40229a78";
      hash = "sha256-T6UwWxAjQfT26YH20TbV94kRG3Nwuz0t+50k/T4ZrB8=";
    };

    cargoHash = "sha256-fAThD8zZBiOFsoIGE1PbjFAPnK3gcysaiECGtsrErCo=";

    nativeBuildInputs = [
      pkgs.pkg-config
    ];

    buildInputs = [
      pkgs.aws-lc
    ];

    doCheck = false;
  };

  # Evaluated inside the VM. The prebuilt store paths are passed with
  # `builtins.storePath`, so evaluation needs `--impure`.
  testExpr = pkgs.writeText "nix-ninja-test.nix" ''
    { example, target }:
    let
      pkgs = import ${nixpkgs} { system = "${pkgs.stdenv.hostPlatform.system}"; };
      mkMesonPackage = pkgs.callPackage ${nixNinja.src}/modules/flake/pkgs/mkMesonPackage {
        nix = builtins.storePath "${nix}";
        nix-ninja = builtins.storePath "${nixNinja}";
        nix-ninja-task = builtins.storePath "${nixNinja}";
      };
    in
    (mkMesonPackage {
      name = "example-''${example}";
      src = ${nixNinja.src}/modules/flake/examples + "/''${example}";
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
      pkgs.stdenv
      pkgs.meson
      pkgs.ninja
      nixpkgs
      nixNinja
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
