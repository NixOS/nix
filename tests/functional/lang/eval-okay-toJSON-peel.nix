# Characterise `builtins.toJSON`'s peeling of `__toString` and `outPath` attrs
#
# You'll see quirky behaviors acknowledged with a comment, but those are no
# excuse to start making breaking changes.
{
  outPathString = builtins.toJSON { outPath = "hello"; };

  # Quirky: just 42
  outPathInt = builtins.toJSON { outPath = 42; };

  outPathNested = builtins.toJSON {
    outPath = {
      outPath = "nested";
    };
  };

  # Quirky: just the inner attrs
  outPathDeadEnd = builtins.toJSON {
    outPath = {
      a = 1;
      b = 2;
    };
  };

  toStringPrecedes = builtins.toJSON {
    __toString = self: "won";
    # Show that it's unused
    outPath = abort "unreached";
  };

  toStringReturnsPeelableAttrs = builtins.toJSON {
    __toString = self: { outPath = "deep"; };
  };

  outPathList = builtins.toJSON {
    outPath = [
      "1"
      {
        a = 1;
        b = {
          outPath = [ ./dir1/a.nix ];
        };
      }
      42
      [ "42" ]
      {
        __toString = self: self.other;
        other = {
          __toString = self2: "hello";
        };
      }
    ];
  };

  plainAttrs = builtins.toJSON {
    a = 1;
    b = "two";
  };

  # Through `outPath` alone, the path is copied to the store
  outPathPath = builtins.toJSON { outPath = ./dir1/a.nix; };

  # Quirky: a path that comes out of `__toString` is not copied to the store
  toStringPath = builtins.toJSON { __toString = self: ./dir1/a.nix; };
  toStringThenOutPathPath = builtins.toJSON {
    __toString = self: { outPath = ./dir1/a.nix; };
  };
  outPathThenToStringPath = builtins.toJSON {
    outPath = {
      __toString = self: ./dir1/a.nix;
    };
  };

  # A copied path and a string that refers to it each carry the store path in their context
  contextOfPath = builtins.getContext (builtins.toJSON { p = ./dir1/a.nix; });
  contextOfString = builtins.getContext (builtins.toJSON { s = "${./dir1/a.nix}"; });
  # A path that is not copied adds no context
  contextOfToStringPath = builtins.getContext (builtins.toJSON { __toString = self: ./dir1/a.nix; });
}
