---
synopsis: "The macOS case hack is confined to the host file system"
prs: [17124]
---

On macOS, where file systems usually ignore case, Nix stores file names that differ only in case with a suffix such as `~nix~case~hack~1`.
Previously this was done as part of reading and writing NARs, so the suffix was missed by whatever didn't go through a NAR, such as Git hashing, and appeared where no file system was involved, such as in NAR listings.
Now it is added when writing to the file system, and removed when reading from it.

In particular, the evaluator now sees the real names: `builtins.readDir` returns `foo` rather than `foo~nix~case~hack~1`.
Paths with the suffix can still be read.
