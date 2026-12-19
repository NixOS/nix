# Without `--strict`, `--xml` does not force `drvPath` or `outPath`, so it shows no attributes.
{
  type = "derivation";
  drvPath = "/nix/store/00000000000000000000000000000000-x" + ".drv";
  outPath = "/nix/store/00000000000000000000000000000000-" + "x";
}
