---
synopsis: Fix `lastModified` mismatch errors for locked tarball inputs
---

Fetching a locked tarball input could fail with `mismatch in field 'lastModified'` if Nix had cached a [`Link: rel="immutable"`](@docroot@/protocols/tarball-fetcher.md) header for its URL after the input was locked.
This happened, for example, when locking a `releases.nixos.org` URL directly and later fetching a `channels.nixos.org` URL that redirects to it.
Nix now ignores the header for locked inputs, so existing lock files work without changes.
