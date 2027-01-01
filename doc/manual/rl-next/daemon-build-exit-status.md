---
synopsis: Preserve build failure exit codes when using the Nix daemon
---

When both the Nix client and daemon support the `error-exit-status` protocol feature, the client reports the daemon's [build failure exit code](@docroot@/command-ref/nix-build.md#special-exit-codes-for-build-failure).
For example, when using the daemon, `nix-build --check` now matches the non-daemon behavior by exiting with status `104` when the rebuilt output differs.
Previously, it exited with status `1`.
