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

  # Boost 1.93 is still in beta, so Nixpkgs doesn't have it yet. This
  # mirrors how Nixpkgs builds its `boostNNN` attributes: `b2` is built
  # from the same source as the libraries.
  #
  boost193 = lib.fix (
    self:
    # TODO Before the next Nix release, upstream `boost193` (the final
    # 1.93.0) to Nixpkgs and use `pkgs.boost193` instead of this.
    pkgs.callPackage (pkgs.path + "/pkgs/development/libraries/boost/generic.nix") {
      boost-build = pkgs.buildPackages.boost-build.override {
        useBoost = self;
      };
      version = "1.93.0";
      src = pkgs.fetchurl {
        url = "https://archives.boost.io/beta/1.93.0.beta1/source/boost_1_93_0_b1.tar.bz2";
        # SHA256 from https://archives.boost.io/beta/1.93.0.beta1/source/boost_1_93_0_b1.tar.bz2.json
        sha256 = "d195115f488cf1a30670a005967f28a933471f00151e4eef37b63e085f60528d";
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

  # By the time for the next release, hopefully libgit2 2.0 is released properly.
  libgit2 = pkgs.libgit2.overrideAttrs rec {
    version = "2.0.0-rc.1";
    src = pkgs.fetchFromGitHub {
      owner = "libgit2";
      repo = "libgit2";
      tag = "v${version}";
      hash = "sha256-J3e9BGk0L3Fd1wLW0B969T5IzK0km6rnVLLNqAGFuTE=";
    };
  };
}
