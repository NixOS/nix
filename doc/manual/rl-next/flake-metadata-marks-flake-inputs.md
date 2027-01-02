---
synopsis: "`nix flake metadata` shows which inputs are flakes"
---

In the `Inputs` tree printed by `nix flake metadata`, inputs that are flakes are now marked with `(flake)`.
Inputs declared with `flake = false` are not marked.
The `--json` output is unchanged.
