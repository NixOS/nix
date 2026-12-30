import ./. {
  withSanitizers = true;
  withCoverage = true;
  # Needs to be built with clang for coverage collection.
  getStdenv = pkgs: pkgs.clangStdenv;
}
