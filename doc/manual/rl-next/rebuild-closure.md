---
synopsis: "`nix-store --query --rebuild-closure` lists derivation dependencies up to fixed outputs"
issues: [10376]
---

The new [`--rebuild-closure`](@docroot@/command-ref/nix-store/query.md) query
includes fixed-output derivations and stops before following their inputs.
