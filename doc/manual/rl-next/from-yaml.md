---
synopsis: Add experimental `builtins.fromYAML` and `builtins.fromYAMLAll`
---

Enable the `from-yaml` experimental feature to read a subset of YAML 1.2 during evaluation.

Use `builtins.fromYAML` for exactly one document. Use `builtins.fromYAMLAll` for a stream of documents.
It returns one list element per document in source order, including when the document is itself a sequence.

```nix
builtins.fromYAML "[a, b]"       # [ "a" "b" ]
builtins.fromYAMLAll "[a, b]"    # [ [ "a" "b" ] ]
builtins.fromYAMLAll "a\n---\nb" # [ "a" "b" ]
```

An empty stream gives `[]` with `fromYAMLAll`. Both builtins reject empty documents, duplicate or non-string mapping keys,
anchors, aliases, merge keys, explicit tags and directives. Each document can contain up to 64 levels of nested mappings and sequences.
