R""(

# Examples

* Generate a new secret key:

  ```console
  # nix key generate-secret --key-name cache.example.org-1 > ./secret-key
  ```

  We can then use this key to sign the closure of the Hello package:

  ```console
  # nix build nixpkgs#hello
  # nix store sign --key-file ./secret-key --recursive ./result
  ```

  Finally, we can verify the store paths using the corresponding
  public key:

  ```
  # nix store verify --trusted-public-keys $(nix key convert-secret-to-public < ./secret-key) ./result
  ```

# Description

This command generates a new secret key for signing store
paths and prints it on standard output. Use `nix key
convert-secret-to-public` to get the corresponding public key for
verifying signed store paths.

The argument `--key-name` specifies a key name (such as
`cache.example.org-1`). It is used to look up keys on the client when
it verifies signatures. It can be anything, but it’s suggested to use
the host name of your cache (e.g.  `cache.example.org`) with a suffix
denoting the number of the key (to be incremented every time you need
to revoke a key).

Without `--key-name`, the name is the hash of the public key, as
`sha256-<Base64>`. Such a key is *content-addressed*: the name can only
ever refer to that one key, which Nix checks whenever it reads a key with
such a name. The hash is the SHA-256 of the public key as a DER X.509
`SubjectPublicKeyInfo`, which includes the algorithm, regardless of the
format the key itself is written in.

Nix supports keys in the following formats (specified using the `--key-type` option):

* `ed25519`. This is the default key type. It produces compact keys and signatures, but may not be resistant to attacks using quantum computers.

* `ml-dsa-44`, `ml-dsa-65`, `ml-dsa-87`. These are the three parameter sets of ML-DSA ([FIPS 204](https://doi.org/10.6028/NIST.FIPS.204)), from the smallest and fastest to the most secure. Their keys and signatures are much larger (a signature is 2.4 to 4.6 kB, rather than 64 bytes), but they are believed to be resistant to attacks using quantum computers. Versions of Nix before 2.37 do not support them.

* `ecdsa-p384`, `ecdsa-p521`. These are ECDSA ([FIPS 186-5](https://doi.org/10.6028/NIST.FIPS.186-5)), with the P-384 curve and SHA-384, or the P-521 curve and SHA-512. Like `ed25519`, they may not be resistant to attacks using quantum computers. Versions of Nix before 2.37 do not support them.

# Format

Both secret and public keys are represented as the key name followed
by a [Base64](https://en.wikipedia.org/wiki/Base64) encoding of the key data, e.g.

```
cache.example.org-0:E7lAO+MsPwTFfPXsdPtW8GKui/5ho4KQHVcAGnX+Tti1V4dUxoVoqLyWJ4YESuZJwQ67GVIksDt47og+tPVUZw==
```

For `ed25519`, the key data is the raw key. For all other key types, it is DER: a PKCS#8 `PrivateKeyInfo` for a secret key (or, for ECDSA, an `ECPrivateKey`), and an X.509 `SubjectPublicKeyInfo` for a public key.

)""
