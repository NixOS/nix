with import <nixpkgs> { };

runCommand "sandbox-path-parents"
  {
    requiredSystemFeatures = [ "uid-range" ];
  }
  ''
    [[ -d /var/cache/foo ]]
    [[ ! -e /missing ]]
    ln -s /run /var/run
    touch /var/cache/bar
    echo $(stat -c %u:%g /var /var/cache) > $out
  ''
