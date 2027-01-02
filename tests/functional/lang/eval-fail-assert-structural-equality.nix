let
  id = x: x;
  f = x: x;
  a = [ a 1 ];
  b = [ b 2 ];
in
assert [ f a (abort "unreachable") ] == [ (id f) b (abort "unreachable") ];
true
