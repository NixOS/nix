{ busybox }:

with import ./config.nix;

derivation {
  name = "failing-with-status";
  inherit system;
  builder = busybox;
  args = [
    "sh"
    "-c"
    "echo 'the builder is about to fail'; exit 101"
  ];
}
