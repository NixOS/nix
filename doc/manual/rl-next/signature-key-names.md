---
synopsis: Key names of signatures and keys are now checked
prs: [16960]
---

Key names, as in the `<key-name>:<Base64>` format of keys and signatures, must now be non-empty and contain no `:`, space, or other ASCII control character.
Such names could not work reliably before anyway, since key names are stored in space-separated lists (the store database, and the [`trusted-public-keys`](@docroot@/command-ref/conf-file.md#conf-trusted-public-keys) and [`secret-key-files`](@docroot@/command-ref/conf-file.md#conf-secret-key-files) settings) and in line-based `.narinfo` files.
Keys and signatures with invalid names are now rejected when read, and `nix key generate-secret --key-name` and `nix-store --generate-binary-cache-key` refuse to create them.
Other bytes, including non-ASCII ones, are still allowed.
