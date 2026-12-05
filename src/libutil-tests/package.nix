{
  lib,
  buildPackages,
  stdenv,
  mkFuzzSeedCheck,
  mkMesonExecutable,

  nix-util,
  nix-util-c,
  nix-util-test-support,

  rapidcheck,
  gtest,
  gbenchmark,
  zstd,
  runCommand,
  util-linux,

  # Configuration Options

  version,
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
) "nix-util-tests requires unit tests or fuzz targets";

mkMesonExecutable (finalAttrs: {
  pname = "nix-util-tests";
  inherit version;

  workDir = ./.;
  fileset = fileset.unions [
    ../../nix-meson-build-support
    ./nix-meson-build-support
    ./fuzz/harnesses
    ../../.version
    ./.version
    ./meson.options
    (fileset.fileFilter (file: file.name == "meson.build") ./.)
    (fileset.fileFilter (file: file.hasExt "cc") ./.)
    (fileset.fileFilter (file: file.hasExt "hh") ./.)
  ];

  buildInputs = [
    nix-util
  ]
  ++ lib.optionals withUnitTests [
    nix-util-c
    nix-util-test-support
    rapidcheck
    gtest
    zstd
  ]
  ++ lib.optionals (withUnitTests && stdenv.hostPlatform.isLinux) [
    util-linux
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
            meta.broken = withUnitTests && !stdenv.hostPlatform.emulatorAvailable buildPackages;
          }
          (
            lib.optionalString (withUnitTests && stdenv.hostPlatform.isWindows) ''
              export HOME="$PWD/home-dir"
              mkdir -p "$HOME"
            ''
            + lib.optionalString withUnitTests ''
              export _NIX_TEST_UNIT_DATA=${./data}
              ${stdenv.hostPlatform.emulator buildPackages} ${lib.getExe finalAttrs.finalPackage}
            ''
            + lib.optionalString doBenchmarks ''
              ${stdenv.hostPlatform.emulator buildPackages} ${lib.getExe' finalAttrs.finalPackage "nix-store-benchmarks"}
            ''
            + ''
              ${if withUnitTests then "test -x" else "test ! -e"} \
                "${finalAttrs.finalPackage}/bin/${finalAttrs.pname}${stdenv.hostPlatform.extensions.executable}"
              for target in fuzz-parse-dump fuzz-parse-dump-case-hacked; do
                ${if withFuzzTargets then "test -x" else "test ! -e"} \
                  "${finalAttrs.finalPackage}/bin/$target${stdenv.hostPlatform.extensions.executable}"
              done
            ''
            +
              # Sanitizer CI also builds fuzzers with unit tests. Replay only
              # in the fuzzer-only check to avoid running every seed twice.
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
    }
    //
      lib.optionalAttrs
        (
          withUnitTests && stdenv.hostPlatform.isLinux && stdenv.buildPlatform.canExecute stdenv.hostPlatform
        )
        {
          # Run the same tests with newer syscalls disabled via seccomp, to
          # exercise fallback paths.
          run-without-new-syscalls =
            runCommand "${finalAttrs.pname}-run-without-new-syscalls"
              {
                __structuredAttrs = true;
                strictDeps = true;
                meta.broken = !stdenv.hostPlatform.emulatorAvailable buildPackages;
                nativeBuildInputs = [ util-linux ];
              }
              ''
                export _NIX_TEST_UNIT_DATA=${./data}
                enosys \
                  --syscall openat2 \
                  --syscall fchmodat2 \
                  --syscall close_range \
                  --syscall copy_file_range \
                  -- ${lib.getExe finalAttrs.finalPackage}
                touch $out
              '';
        };
  }
  // lib.optionalAttrs withFuzzTargets {
    /**
      Replay every checked-in seed, then optionally run the fuzzer for `runs` mutations.
    */
    runFuzzSeeds = import ./fuzz/seed-check.nix {
      inherit mkFuzzSeedCheck;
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
