---
synopsis: "`use-registries` now applies to all flake registry lookups"
---

The [`use-registries`](@docroot@/command-ref/conf-file.md#conf-use-registries) setting (e.g. `--no-use-registries`)
was not consistently applied by all commands/primops performing registry lookups.
Consequently, the setting had no effect on e.g. `nix flake prefetch`, `-I`, `builtins.fetchTree`, etc.
As a side effect even with `use-registries` disabled, commands would still download the global registry
which had to be worked around with e.g. `--option flake-registry ""`.

The setting now applies to all registry lookups, including:

- Commands `nix flake prefetch`, `nix flake clone`, `nix registry resolve` and `nix registry pin`
- flake references passed to `-I`, `NIX_PATH` or `--override-input`
- `builtins.fetchTree` with an indirect flake reference
- `:lf` in the REPL

If the setting is disabled, an indirect flake reference in any of these places causes an error
and no request is made to download the global registry file.
