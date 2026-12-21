# Canary for the stack use per nesting level of `builtins.toJSON`,
# `builtins.toXML` and `builtins.toString`.
#
# The functional tests check that recursions of `builtins.toJSON` and
# `builtins.toXML` stop at `max-call-depth` before the stack overflows. Those
# tests have a margin of stack, so they keep passing while a regression uses
# up the margin.
# A job here fails when the stack use per nesting level of one of the
# measurements is above its limit in `limits`.
#
# The measurements are made by `RecursionStackUseTest` in
# `src/libexpr-tests/recursion-stack-use.cc`. A normal run of `nix-expr-tests`
# checks them against a lenient default limit. Each job here is the run of
# `nix-expr-tests` of a job set, with the gtest settings that select the test
# and fail when none runs, and with the more restrictive limits below.
#
# Run with, for example:
#
#     nix build -L .#hydraJobs.tests.recursion-stack-use.build.x86_64-linux
#     nix build -L .#hydraJobs.tests.recursion-stack-use.buildWithSanitizers.aarch64-darwin
{
  lib,

  /**
    The `hydraJobs` of Nix. The attribute names of `limits` below are names of
    job sets in it, such as `build`.
  */
  hydraJobs,
}:

let
  # The limits in bytes of stack per nesting level, by job set, system and the
  # name of the measurement. Each limit is the stack use that was measured for
  # it when it was set, plus a quarter. The stack use depends on the platform,
  # the compiler and its flags, so each build configuration of Nix has limits
  # of its own on each system.
  # Especially non-sanitizer numbers should stay well under 4096. See
  # RecursionStackUseTest for the accurate number and details.
  limits = {
    build = {
      x86_64-linux = {
        toJSON_attrs = 520;
        toJSON_lists = 560;
        toJSON_outPath = 880;
        toXML_attrs = 480;
        toXML_lists = 400;
        toString_outPath = 180;
        toString_toString = 180;
      };
      aarch64-linux = {
        toJSON_attrs = 500;
        toJSON_lists = 540;
        toJSON_outPath = 900;
        toXML_attrs = 440;
        toXML_lists = 420;
        toString_outPath = 200;
        toString_toString = 200;
      };
      aarch64-darwin = {
        toJSON_attrs = 460;
        toJSON_lists = 420;
        toJSON_outPath = 620;
        toXML_attrs = 340;
        toXML_lists = 340;
        toString_outPath = 160;
        toString_toString = 160;
      };
    };

    buildWithSanitizers = {
      x86_64-linux = {
        toJSON_attrs = 1820;
        toJSON_lists = 2820;
        toJSON_outPath = 3460;
        toXML_attrs = 1820;
        toXML_lists = 2000;
        toString_outPath = 480;
        toString_toString = 480;
      };
      aarch64-linux = {
        toJSON_attrs = 1680;
        toJSON_lists = 2580;
        toJSON_outPath = 3200;
        toXML_attrs = 1700;
        toXML_lists = 1800;
        toString_outPath = 520;
        toString_toString = 520;
      };
      # On Darwin, `buildWithSanitizers` has UBSan but no ASan; see `withASan`
      # in `packaging/hydra.nix`. These limits are lower than those of
      # `buildWithSanitizers` on the other systems for that reason.
      aarch64-darwin = {
        toJSON_attrs = 500;
        toJSON_lists = 460;
        toJSON_outPath = 900;
        toXML_attrs = 400;
        toXML_lists = 400;
        toString_outPath = 200;
        toString_toString = 200;
      };
    };
  };
in

lib.mapAttrs (
  jobSet:
  lib.mapAttrs (
    system: systemLimits:
    let
      nix-expr-tests = hydraJobs.${jobSet}.nix-expr-tests.${system};

      measurementCount = lib.length (lib.attrNames systemLimits);

      # The last line of gtest for that many failed tests. It prints the number with `%2d`.
      allFailed = "${lib.fixedWidthString 2 " " (toString measurementCount)} FAILED TESTS";
    in
    nix-expr-tests.tests.run.overrideAttrs (prev: {
      name = "recursion-stack-use";
      env = prev.env or { } // {
        GTEST_FILTER = "RecursionStackUse/*";
        GTEST_FAIL_IF_NO_TEST_SELECTED = "1";
        _NIX_TEST_RECURSION_STACK_USE_LIMITS = builtins.toJSON systemLimits;
      };
      buildCommand = prev.buildCommand + ''
        # The run above had the limits in its environment.
        if [[ ''${_NIX_TEST_RECURSION_STACK_USE_LIMITS-} != ${lib.escapeShellArg (builtins.toJSON systemLimits)} ]]; then
          echo "the limits did not reach the test" >&2
          exit 1
        fi

        # Check that a limit is enforced: every measurement fails with a limit of 1 byte.
        echo "The failures of the next run are expected: its limits are 1 byte."
        output=$(_NIX_TEST_RECURSION_STACK_USE_LIMITS=${
          lib.escapeShellArg (builtins.toJSON (lib.mapAttrs (name: limit: 1) systemLimits))
        } ${lib.getExe nix-expr-tests}) || true
        echo "$output"
        if [[ $output != *$'\n'${lib.escapeShellArg allFailed} ]]; then
          echo "expected ${toString measurementCount} measurements to fail with limits of 1 byte" >&2
          exit 1
        fi
      '';
    })
  )
) limits
