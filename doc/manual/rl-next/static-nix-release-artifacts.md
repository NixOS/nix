---
synopsis: Statically linked `nix` binaries are published on releases.nixos.org
issues: [9176]
---

The statically linked `nix` executables that Hydra already builds for `x86_64-linux` and `aarch64-linux` are now uploaded alongside the other release artifacts, as `nix-static-x86_64-linux` and `nix-static-aarch64-linux`:

```
base=https://releases.nixos.org/nix/nix-$VERSION/nix-static-x86_64-linux
curl -sSfL "$base" -o nix
echo "$(curl -sSfL "$base.sha256")  nix" | sha256sum -c
chmod +x nix
```

The `.sha256` file holds the bare hash, as for the binary tarballs.
Until now these binaries could only be fetched from a Hydra build page, whose URL contains a build id and whose artifacts are subject to garbage collection.
