---
synopsis: Add experimental `builtins.fromYAML`
---

Enable the `from-yaml` experimental feature to read a subset of YAML 1.2 during evaluation.

```nix
builtins.fromYAML (builtins.readFile ./pnpm-lock.yaml)
```

A single document returns its value directly. Multiple documents return a list in source order. A single YAML sequence also returns a list.

Mappings require unique string keys. The reader rejects empty streams, empty documents, anchors, aliases, merge keys, explicit tags and directives. Each document can contain up to 64 levels of nested mappings and sequences.
