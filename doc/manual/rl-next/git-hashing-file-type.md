---
synopsis: Git-hashed content addresses include the file type
---

With the [`git-hashing`](@docroot@/development/experimental-features.md#xp-feature-git-hashing) experimental feature, the content address of a store object used to be just a Git hash.
But Git keeps the type of a file in the directory that contains it, so a regular file, an executable, and a symlink with the same contents all have the same hash.
When such a file was the root of a store object, they also got the same store path.

Now the content address is the type of the root file along with the hash, e.g. `fixed:git:dir:sha1:...`, where the type is one of `dir`, `reg`, `exe`, or `sym`.
In JSON, there is a new `fileType` field.

This is an incompatible change to the experimental feature:

- All Git-hashed store objects have different store paths than before.

- The old content addresses, without a file type, are rejected.
  This includes ones already in a store's database, so delete Git-hashed store objects before upgrading.

- Fixed-output derivations with `outputHashMode = "git"` must also have the new attribute [`outputHashFileType`](@docroot@/language/advanced-attributes.md#adv-attr-outputHashFileType), e.g. `outputHashFileType = "directory"`.
