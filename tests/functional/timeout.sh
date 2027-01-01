#!/usr/bin/env bash

# Test the `--timeout' option.

source common.sh

timeoutStatus=$(buildFailureExitCode 101)
expectStderr "$timeoutStatus" nix-build -Q timeout.nix -A infiniteLoop --timeout 2 | grepQuiet "timed out"

# Untrusted daemon clients cannot override the build log limit.
if isTrustedByAmbientStore; then
    expectStderr 1 nix-build -Q timeout.nix -A infiniteLoop --max-build-log-size 100 | grepQuiet "killed after writing more than 100 bytes of log output"
fi

expectStderr "$timeoutStatus" nix-build timeout.nix -A silent --max-silent-time 2 | grepQuiet "timed out after 2 seconds"

expectStderr "$(buildFailureExitCode 100)" nix-build timeout.nix -A closeLog | grepQuiet "builder failed due to signal"

expectStderr 1 nix build -f timeout.nix silent --max-silent-time 2 | grepQuiet "timed out after 2 seconds"
