{
  mkFuzzSeedCheck,
  package,
  runCommand,
  python3,
}:

let
  corpus = runCommand "from-yaml-seeds" { nativeBuildInputs = [ python3 ]; } ''
    mkdir "$out"
    python3 - "$out" <<'PY'
    import json
    import pathlib
    import sys

    cases = json.loads(pathlib.Path("${../data/yaml-test-suite.json}").read_bytes())
    for name, case in cases.items():
        (pathlib.Path(sys.argv[1]) / name.replace("/", "-")).write_bytes(case["input"].encode())
    PY
  '';
in
mkFuzzSeedCheck {
  inherit package;
  targets = [
    {
      name = "fuzz-from-yaml";
      inherit corpus;
    }
  ];
}
