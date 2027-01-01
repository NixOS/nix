# shellcheck shell=bash

source ../common.sh

TODO_NixOS # Need to enable git hashing feature and make sure test is ok for store we don't clear

# Need backend to support git-hashing too, with file types in content addresses
requireDaemonNewerThan "2.37pre20261228"

enableFeatures "git-hashing"

restartDaemon
