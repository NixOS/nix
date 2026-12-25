#!/usr/bin/env bash

source common.sh

TODO_NixOS # Requires clearing the store

outPath=$(nix-build dependencies.nix --no-out-link)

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
done
