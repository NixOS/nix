---
synopsis: "`--store auto` warns when both the local store and the daemon are usable"
prs: [17052]
---

The default store, [`auto`](@docroot@/store/types/index.md#store-url-format), picks the local store when its state directory is writable and otherwise the daemon, if its socket exists.
When both are usable, as for root on a machine running the daemon, it still picks the local store, but now warns that the choice is ambiguous and may become an error in the future.
To silence the warning, choose explicitly, with [`--store local`](@docroot@/command-ref/conf-file.md#conf-store) or `--store daemon` (or the `store` setting, or `NIX_REMOTE`).

A socket-activated daemon takes `auto` as `local`, as the socket that `auto` would find is its own.
