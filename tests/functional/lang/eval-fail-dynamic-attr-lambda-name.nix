# The same lambda is bound to two dynamic attributes. The error must
# report an anonymous lambda, not `beta`, which was evaluated last.
let
  mk = n: { ${n} = { x }: x; };
  alpha = (mk "alpha").alpha;
  beta = (mk "beta").beta;
in
builtins.seq alpha (builtins.seq beta (alpha { }))
