---
synopsis: Key names of signatures and keys are now checked, and reused names are warned about
prs: [16960]
---

Key names, as in the `<key-name>:<Base64>` format of keys and signatures, must now be non-empty and contain no `:`, space, or other ASCII control character.
Such names could not work reliably before anyway, since key names are stored in space-separated lists (the store database, and the [`trusted-public-keys`](@docroot@/command-ref/conf-file.md#conf-trusted-public-keys) and [`secret-key-files`](@docroot@/command-ref/conf-file.md#conf-secret-key-files) settings) and in line-based `.narinfo` files.
Keys and signatures with invalid names are now rejected when read, and `nix key generate-secret --key-name` and `nix-store --generate-binary-cache-key` refuse to create them.
Other bytes, including non-ASCII ones, are still allowed.

Nix now also warns, rather than silently carrying on, when it encounters different keys or signatures under the same key name:

- A different public key with the same name as one already given (in `trusted-public-keys`, or derived from `secret-key-files`) is ignored, as before, but now with a warning.
- Different signing keys with the same name all still sign, but with a warning, since verifiers only trust one key per name.
- Different signatures with the same key name on one store object are all still kept, but with a warning, since at most one of them can be valid.

The same key or signature listed more than once is not warned about.
