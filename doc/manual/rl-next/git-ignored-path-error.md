---
synopsis: Clearer error for files ignored by Git in a flake
issues: [7107]
prs: [17046]
---

Nix with flakes only sees files that Git tracks.
When evaluation reads a file that Git ignores, the error now says so and shows how to find the rule that ignores it, instead of suggesting a `git add` that Git would refuse.

This also affects ignored files in local checkouts read through `builtins.fetchGit`.
