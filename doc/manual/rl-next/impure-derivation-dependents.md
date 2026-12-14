---
synopsis: Any derivation can now depend on an impure derivation
prs: [14833]
---

With the [`impure-derivations`](@docroot@/development/experimental-features.md#xp-feature-impure-derivations)
experimental feature, a derivation that is neither impure nor fixed-output used to be refused if
it depended on an impure derivation.

Now any derivation can. An input-addressed derivation depending on an impure one is
[deferred](@docroot@/store/derivation/outputs/input-address.md#deferred),
just like one depending on a floating content-addressed derivation: its output paths are
computed from the derivation resolved with that build's impure outputs, so they are new each time
it is built, as the impure derivation's own outputs are.
