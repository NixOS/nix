{
  lib,
  buildPackages,
  stdenv,
  mkMesonExecutable,
  mkFuzzSeedCheck,
  python3,

  nix-expr,
  nix-expr-c,
  nix-expr-test-support,

  rapidcheck,
  gtest,
  gbenchmark,
  runCommand,

  # Configuration Options

  version,
  resolvePath,
  withBenchmarks ? false,
  withUnitTests ? true,
  withFuzzTargets ? false,
}:

let
  inherit (lib) fileset;
  doBenchmarks = withUnitTests && withBenchmarks;
in

assert lib.assertMsg (
  withUnitTests || withFuzzTargets
) "nix-expr-tests requires unit tests or fuzz targets";

mkMesonExecutable (finalAttrs: {
  pname = "nix-expr-tests";
  inherit version;

  workDir = ./.;
  fileset = fileset.unions [
    ../../nix-meson-build-support
    ./nix-meson-build-support
    ../../.version
    ./.version
    ./fuzz/harnesses
    ./fuzz/meson.build
    ./meson.build
    ./meson.options
    (fileset.fileFilter (file: file.hasExt "cc") ./.)
    (fileset.fileFilter (file: file.hasExt "hh") ./.)
  ];

  buildInputs = [
    nix-expr
  ]
  ++ lib.optionals withUnitTests [
    nix-expr-c
    nix-expr-test-support
    rapidcheck
    gtest
  ]
  ++ lib.optionals doBenchmarks [
    gbenchmark
  ];

  mesonFlags = [
    (lib.mesonBool "unit-tests" withUnitTests)
    (lib.mesonBool "benchmarks" doBenchmarks)
    (lib.mesonBool "fuzzers" withFuzzTargets)
  ];

  passthru = {
    tests = {
      run =
        runCommand "${finalAttrs.pname}-run"
          {
            __structuredAttrs = true;
            strictDeps = true;
            meta.broken = !stdenv.hostPlatform.emulatorAvailable buildPackages;
          }
          (
            lib.optionalString stdenv.hostPlatform.isWindows ''
              export HOME="$PWD/home-dir"
              mkdir -p "$HOME"
            ''
            + lib.optionalString withUnitTests ''
              export _NIX_TEST_UNIT_DATA=${resolvePath ./data}
              ${stdenv.hostPlatform.emulator buildPackages} ${lib.getExe finalAttrs.finalPackage}
            ''
            + lib.optionalString doBenchmarks ''
              ${stdenv.hostPlatform.emulator buildPackages} ${lib.getExe' finalAttrs.finalPackage "nix-expr-benchmarks"}
            ''
            + ''
              ${if withFuzzTargets then "test -x" else "test ! -e"} \
                "${finalAttrs.finalPackage}/bin/fuzz-from-yaml${stdenv.hostPlatform.extensions.executable}"
            ''
            +
              lib.optionalString
                (
                  !withUnitTests
                  && withFuzzTargets
                  && stdenv.hostPlatform.isLinux
                  && stdenv.buildPlatform.canExecute stdenv.hostPlatform
                )
                ''
                  test -e ${finalAttrs.finalPackage.runFuzzSeeds { }}
                ''
            + ''
              touch $out
            ''
          );
    };
  }
  // lib.optionalAttrs withFuzzTargets {
    runFuzzSeeds = import ./fuzz/seed-check.nix {
      inherit mkFuzzSeedCheck runCommand python3;
      package = finalAttrs.finalPackage;
    };
  };

  meta = {
    platforms = lib.platforms.unix ++ lib.platforms.windows;
  }
  // lib.optionalAttrs withUnitTests {
    mainProgram = finalAttrs.pname + stdenv.hostPlatform.extensions.executable;
  };

})
