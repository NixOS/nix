#!/usr/bin/env bash

source common.sh

TODO_NixOS # Requires clearing the store

outPath=$(nix-build dependencies.nix --no-out-link)
HASH=$(nix hash path "$outPath")

# Exercise the zstd frame size and long-distance matching store
# settings end-to-end. The unit tests check the exact frame layout;
# here we verify that the settings are accepted and that the resulting
# NARs can be decompressed through the binary cache substituter path.
for options in \
    "zstd-frame-size=0" \
    "zstd-frame-size=1024" \
    "compression-level=19&zstd-frame-size=0&zstd-long=27" \
    "zstd-frame-size=0&zstd-long=30" \
    "zstd-long=27&parallel-compression=false"; do
    clearBinaryCache

    cacheURI="file://$cacheDir?compression=zstd&$options"

    nix copy --to "$cacheURI" "$outPath"

    clearStore

    nix copy --from "$cacheURI" "$outPath" --no-check-sigs

    [[ -e $outPath ]]
    [[ $(nix hash path "$outPath") == "$HASH" ]]
done

# By default zstd-long raises the frame size to the window size.
clearBinaryCache
expectStderr 0 nix copy --to "file://$cacheDir?compression=zstd&zstd-long=27" "$outPath" |
    grepQuietInverse "smaller than the long-distance matching window"

# An explicitly set frame size smaller than the long-distance window is
# accepted, but warns that the window cannot be fully used.
clearBinaryCache
expectStderr 0 nix copy --to "file://$cacheDir?compression=zstd&zstd-frame-size=1024&zstd-long=27" "$outPath" |
    grepQuiet "smaller than the long-distance matching window"

# A zstd-long value below the level's default window warns that it will
# reduce the compression window.
clearBinaryCache
expectStderr 0 nix copy --to "file://$cacheDir?compression=zstd&compression-level=19&zstd-frame-size=0&zstd-long=20" "$outPath" |
    grepQuiet "default window log"

# Over-large zstd-long values warn when clamped.
clearBinaryCache
expectStderr 0 nix copy --to "file://$cacheDir?compression=zstd&zstd-long=30" "$outPath" |
    grepQuiet "clamping to 27"

# Invalid zstd-long values are rejected when the store config is constructed.
expectStderr 1 nix copy --to "file://$cacheDir?compression=zstd&zstd-long=5" "$outPath" |
    grepQuiet "zstd-long"

# zstd-only settings warn when another compression method is selected.
clearBinaryCache
expectStderr 0 nix copy --to "file://$cacheDir?compression=xz&zstd-long=27" "$outPath" |
    grepQuiet "ignored unless compression is 'zstd'"

clearBinaryCache
expectStderr 0 nix copy --to "file://$cacheDir?compression=xz&zstd-frame-size=1024" "$outPath" |
    grepQuiet "ignored unless compression is 'zstd'"
