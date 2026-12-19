# Without `--no-location`, attributes and functions have a source location.
{
  a = 1;
  f = x: x;
  nested = {
    b = [ { c = null; } ];
  };
}
