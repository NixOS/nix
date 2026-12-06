---
synopsis: Remote build failures keep their status and the builder's exit code
issues: [12641]
---

When the build hook placed a build on a remote machine and the build failed there, Nix used to report the build hook's own exit status instead of the remote failure: "builder failed with exit code 1", with the status `MiscFailure` and exit code 1, whatever the remote builder did.
Nix now reports the remote failure as the remote machine saw it, with its status, its message and the remote builder's exit status.
A failing remote build therefore again gives the [exit codes](@docroot@/command-ref/status-build-failure.md) a local build gives, such as 100 for a builder that exits unsuccessfully and 101 for a timeout.

A build result now also carries the builder's status when the builder exited unsuccessfully, as `builderStatus` in the [JSON format](@docroot@/protocols/json/build-result.md) and through the daemon protocol to clients that support it, so that tools can read the builder's exit code without parsing the error message.
