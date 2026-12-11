---
synopsis: Unsupported keys in `trusted-public-keys` or `secret-key-files` are ignored with a warning
prs: [17000]
---

When [`trusted-public-keys`](@docroot@/command-ref/conf-file.md#conf-trusted-public-keys) or [`secret-key-files`](@docroot@/command-ref/conf-file.md#conf-secret-key-files) contains a key that cannot be parsed, Nix now ignores it with a warning rather than failing with a fatal error.
Its signatures will simply not be trusted.
