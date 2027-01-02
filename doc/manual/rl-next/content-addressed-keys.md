---
synopsis: Signing keys can be referred to by their hash
prs: [17083]
---

If the name of a signing key is a SHA-256 hash in SRI form (`sha256-<Base64>`), it is now taken to be the hash of the public key, and not just a name.
Keys with such a name are ignored, with a warning, unless it really is their hash.
There can only be one signature by such a key on each store object: two different ones are an error.

`nix key generate-secret` makes such a key if it is not given a `--key-name`.

The hash is that of the DER X.509 `SubjectPublicKeyInfo` of the key, so it also covers what the algorithm is.
Older versions of Nix treat the hash like any other key name, so they can use these keys and signatures too.
The exception is JSON, including build trace entries in binary caches: there, signatures by such keys are in a new field `signaturesByKeyHash`, which older versions ignore.
