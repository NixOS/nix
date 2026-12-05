---
synopsis: Experimental `parse-toml-timestamps` feature has been removed
prs: [16962]
---

The `parse-toml-timestamps` experimental feature, allowing `builtins.fromTOML` to deserialise
TOML RFC3339 date and time stamps into `{ "_type" = "timestamp"; value = "..."; }` attribute sets
has been removed.

The subsecond precision semantics of the format are underspecified and inconsistently implemented.
Also, the experimental behavior lead to ambiguous deserialisation.

`builtins.fromTOML` now produces better diagnostics when encountering such unsupported value in TOML:

```
error: while parsing TOML: dates and times cannot be represented as Nix values
 --> fromTOML
    |
 53 | odt1 = 1979-05-27T07:32:00Z
    |        ^^^^^^^^^^^^^^^^^^^^-- encountered here
```
