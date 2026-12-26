---
synopsis: "Fix non-transitive equivalence in `builtins.lessThan` for mixed integer/float comparisons"
---

```nix
let
  j = 9007199254740992;
  i = j + 1;
  f = 9007199254740992.0;
in [(i <= f) (f <= j) (i <= j)]
```

Before: `[ true true false ]`. Now: `[ false true false ]`.
