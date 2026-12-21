---
synopsis: "Experimental support for fetching Lore repositories"
---

With the `lore-inputs` and `blake3-hashes` experimental features, `builtins.fetchTree` and flake inputs can fetch a revision of a remote [Lore](https://github.com/EpicGames/lore) repository:

```nix
inputs.example.url = "lore://example.org:41337/my-project?ref=main";
```

The revision is pinned in `flake.lock`. This requires the `lore` program in `PATH`.
Local Lore working copies are not yet detected.
