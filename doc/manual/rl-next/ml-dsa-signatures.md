---
synopsis: Post-quantum signatures with ML-DSA
prs: [17101]
---

Store objects can now be signed with [ML-DSA](https://doi.org/10.6028/NIST.FIPS.204), a signature algorithm that is believed to be resistant to attacks using quantum computers.
To use it, generate a key with `nix key generate-secret --key-type ml-dsa-65` (or `ml-dsa-44` or `ml-dsa-87`).
Such keys are then used in the same way as Ed25519 ones, which are still the default.

ML-DSA keys and signatures are compatible with those of Determinate Nix.

Versions of Nix before 2.37 do not support ML-DSA.
A binary cache that also has to work with those should sign with an Ed25519 key too.
