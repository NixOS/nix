#!/usr/bin/env bash

source common.sh

instantiate() {
    nix-instantiate rebuild-closure.nix --arg config "$config_nix" "$@"
}

app=$(instantiate -A app)
direct=$(instantiate -A direct)
fixed=$(instantiate -A fixed)
hidden=$(instantiate -A hidden)
leaf=$(instantiate -A leaf)
changed_app=$(instantiate -A app --argstr hiddenRevision after)

# Changing a dependency behind a fixed output changes the recipe but not the output path.
[[ "$app" != "$changed_app" ]]
[[ "$(nix-store -q --outputs "$app")" = "$(nix-store -q --outputs "$changed_app")" ]]

closure=$(nix-store -q --rebuild-closure "$app")
grepQuiet -Fx -- "$app" <<< "$closure"
grepQuiet -Fx -- "$direct" <<< "$closure"
grepQuiet -Fx -- "$fixed" <<< "$closure"
grepQuiet -Fx -- "$leaf" <<< "$closure"
grepQuietInverse -Fx -- "$hidden" <<< "$closure"

[[ "$(nix-store -q --rebuild-closure "$fixed")" = "$fixed" ]]
[[ "$(nix-store -q --rebuild-closure "$fixed" "$app" | sort)" = "$(printf '%s\n' "$app" "$direct" "$fixed" "$leaf" | sort)" ]]

expectStderr 1 nix-store -q --rebuild-closure "$(nix-store -q --outputs "$app")" |
    grepQuiet "expects a derivation path"
