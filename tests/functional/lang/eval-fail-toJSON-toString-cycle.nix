# An endless cyclic chain of `__toString` results ends in a controlled error.
builtins.toJSON { __toString = self: self; }
