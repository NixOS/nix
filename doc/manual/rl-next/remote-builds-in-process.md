---
synopsis: "`ssh-ng` machines that Nix picks no longer need a build hook process"
---

With the default [`build-hook`](@docroot@/command-ref/conf-file.md#conf-build-hook), Nix now picks the remote machine itself.
When it picks an [`ssh-ng`](@docroot@/store/types/experimental-ssh-store.md) machine, it builds there itself instead of starting a `nix __build-remote` process.
The process that the daemon starts for each client connection (or the client itself, when there is no daemon) drives all of its remote builds and keeps running its other builds meanwhile.
Other machine types (`ssh://`, mounted `ssh-ng` and local stores) and custom `build-hook` programs still go through the hook, with the same protocol, and Nix no longer blocks while it waits for the hook's reply.

For `ssh-ng` machines:

- A failed remote build keeps the remote's failure status. Without a daemon, `nix-build` now exits with 100 when the builder fails, as for a local build, instead of 1. A hash mismatch on the remote machine still exits with 1.
- [`max-build-log-size`](@docroot@/command-ref/conf-file.md#conf-max-build-log-size) now also stops these builds. Before, only the remote machine's own setting applied.
- Each build opens its own `ssh` connection; connection sharing (`ControlMaster`) is not used.
- `ssh` runs with `-oBatchMode=yes` and fails instead of prompting, so a builder's key must work without a passphrase prompt (for example through an agent).
