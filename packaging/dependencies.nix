# These overrides are applied to the dependencies of the Nix components.

{
  # The raw Nixpkgs, not affected by this scope
  pkgs,

  stdenv,
}:

let
  inherit (pkgs) lib;
in
scope: {
  inherit stdenv;

  boehmgc =
    (pkgs.boehmgc.override {
      enableLargeConfig = true;
    }).overrideAttrs
      (attrs: {
        # Increase the initial mark stack size to avoid stack
        # overflows, since these inhibit parallel marking (see
        # GC_mark_some()). To check whether the mark stack is too
        # small, run Nix with GC_PRINT_STATS=1 and look for messages
        # such as `Mark stack overflow`, `No room to copy back mark
        # stack`, and `Grew mark stack to ... frames`.
        env.NIX_CFLAGS_COMPILE = "-DINITIAL_MARK_STACK_SIZE=1048576";
      });

  curl = pkgs.curl.override {
    http3Support = !pkgs.stdenv.hostPlatform.isWindows;
    # Make sure we enable all the dependencies for Content-Encoding/Transfer-Encoding decompression.
    zstdSupport = true;
    brotliSupport = true;
    zlibSupport = true;
  };

  # libfyaml 0.9.6 and 1.0.0-rc2 decode some folded and escaped scalars
  # differently. Check the fromYAML regression tests when updating this pin.
  libfyaml = stdenv.mkDerivation (
    {
      pname = "libfyaml";
      version = "1.0.0-rc2";
      src = pkgs.fetchFromGitHub {
        owner = "pantoniou";
        repo = "libfyaml";
        rev = "096a91a6c7199ace63756c1a2c7e44b7f0c52432";
        hash = "sha256-2avXYEVekrjX2bku+4yfgaBD4uvcmAvbrKl7C2mN1Lk=";
      };
      nativeBuildInputs = [ pkgs.buildPackages.cmake ];
      cmakeFlags = [
        (lib.cmakeBool "BUILD_SHARED_LIBS" (!stdenv.hostPlatform.isStatic))
        (lib.cmakeBool "BUILD_TESTING" false)
        (lib.cmakeBool "ENABLE_NETWORK" false)
        (lib.cmakeBool "ENABLE_PORTABLE_TARGET" true)
        (lib.cmakeBool "ENABLE_GENERIC" false)
        (lib.cmakeBool "ENABLE_REFLECTION" false)
        (lib.cmakeBool "ENABLE_PYTHON_BINDINGS" false)
      ];
    }
    // lib.optionalAttrs (stdenv.hostPlatform.isUnix && !stdenv.hostPlatform.isStatic) {
      outputs = [
        "out"
        "dev"
        "bin"
        "man"
      ];
      postInstall = ''
        moveToOutput "lib/libfyaml.a" "$dev"
      '';
    }
  );

  libblake3 = pkgs.libblake3.override {
    useTBB =
      !(
        stdenv.hostPlatform.isWindows
        || stdenv.hostPlatform.isStatic
        # Some tbb tests fail with libc++.
        || (stdenv.cc.libcxx != null && stdenv.cc.libcxx.isLLVM)
      );
  };

  boost193 = lib.fix (
    self:
    # TODO: Backport https://github.com/NixOS/nixpkgs/pull/601518 to 26.11 maybe.
    pkgs.callPackage (pkgs.path + "/pkgs/development/libraries/boost/generic.nix") {
      boost-build = pkgs.buildPackages.boost-build.override {
        useBoost = self;
      };
      version = "1.93.0";
      src = pkgs.applyPatches {
        src = pkgs.fetchurl {
          url = "https://archives.boost.io/release/1.93.0/source/boost_1_93_0.tar.bz2";
          hash = "sha256-85ipJxw2PHprtR9Xc025Im3YqJviutZ5K6kGyeWw/rs=";
        };
        patches = [
          # Fix build with musl.
          (pkgs.fetchpatch {
            url = "https://github.com/boostorg/serialization/commit/3e4f164ed226215bf2772a4f04a621a516d7978c.patch";
            relative = "include";
            hash = "sha256-p9Zn8If+ZmWqS1FyaRSv8NaclRZtcq3f9QWAYbWuqww=";
          })
        ];
      };
    }
  );

  # TODO Hack until https://github.com/NixOS/nixpkgs/issues/45462 is fixed.
  boost =
    (scope.boost193.override {
      extraB2Args = [
        "--with-container"
        "--with-context"
        "--with-coroutine"
        "--with-iostreams"
        "--with-url"
      ];
      enableIcu = false;
    }).overrideAttrs
      (old: {
        # Need to remove `--with-*` to use `--with-libraries=...`
        buildPhase = lib.replaceStrings [ "--without-python" ] [ "" ] old.buildPhase;
        installPhase = lib.replaceStrings [ "--without-python" ] [ "" ] old.installPhase;
      });

  # Use libgit2 2.0 release for sha256 oid support and reftables. TODO: Upstream to nixpkgs
  # as libgit2_2.
  libgit2 = pkgs.libgit2.overrideAttrs rec {
    version = "2.0.0";
    src = pkgs.fetchFromGitHub {
      owner = "libgit2";
      repo = "libgit2";
      tag = "v${version}";
      hash = "sha256-LnQBAxITKT6aJsRVVaO1e1MOrKoTuOkFcl605bcCWoc=";
    };
  };
}
