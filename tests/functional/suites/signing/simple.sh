# shellcheck shell=bash

: "${cacheDir:?}"
: "${keyType:?}"

nix key generate-secret --key-name cache1.example.org --key-type "$keyType" > "$TEST_ROOT"/sk1
nix key convert-secret-to-public < "$TEST_ROOT"/sk1 > "$TEST_ROOT"/pk1
pk1=$(cat "$TEST_ROOT"/pk1)
nix key generate-secret --key-name cache2.example.org --key-type "$keyType" > "$TEST_ROOT"/sk2
nix key convert-secret-to-public < "$TEST_ROOT"/sk2 > "$TEST_ROOT"/pk2
pk2=$(cat "$TEST_ROOT"/pk2)

# Build a path.
outPath=$(nix-build "$_NIX_TEST_SOURCE_DIR"/dependencies.nix --no-out-link --secret-key-files "$TEST_ROOT/sk1 $TEST_ROOT/sk2")

# Verify that the path got signed.
info=$(nix path-info --json --json-format 2 "$outPath")
echo "$info" | jq -e '.info.[] | .ultimate == true'
TODO_NixOS # looks like an actual bug? Following line fails on NixOS:
echo "$info" | jq -e '.info.[] | .signatures.[] | select(startswith("cache1.example.org"))'
echo "$info" | jq -e '.info.[] | .signatures.[] | select(startswith("cache2.example.org"))'

# Test "nix store verify".
nix store verify -r "$outPath"

expect 2 nix store verify -r "$outPath" --sigs-needed 1

nix store verify -r "$outPath" --sigs-needed 1 --trusted-public-keys "$pk1"

expect 2 nix store verify -r "$outPath" --sigs-needed 2 --trusted-public-keys "$pk1"

nix store verify -r "$outPath" --sigs-needed 2 --trusted-public-keys "$pk1 $pk2"

nix store verify --all --sigs-needed 2 --trusted-public-keys "$pk1 $pk2"

# A key of an unsupported type (e.g. not 32 bytes long) should be
# ignored with a warning rather than causing an error.
unknownKey="cache3.example.org:$(head -c 64 /dev/zero | base64 -w0)"
nix store verify -r "$outPath" --no-trust --trusted-public-keys "$unknownKey" 2>&1 \
    | grepQuiet "ignoring unsupported or invalid trusted public key 'cache3.example.org'"
nix store verify -r "$outPath" --sigs-needed 2 --trusted-public-keys "$pk1 $unknownKey $pk2"
expect 2 nix store verify -r "$outPath" --sigs-needed 1 --trusted-public-keys "$unknownKey"
echo "cache3.example.org:$(head -c 128 /dev/zero | base64 -w0)" > "$TEST_ROOT/sk-unknown"
nix store verify -r "$outPath" --no-trust --secret-key-files "$TEST_ROOT/sk-unknown" 2>&1 \
    | grepQuiet "ignoring unsupported or invalid secret key file '$TEST_ROOT/sk-unknown'"
nix store verify -r "$outPath" --sigs-needed 1 --trusted-public-keys "$pk1" --secret-key-files "$TEST_ROOT/sk-unknown"

# Build something unsigned.
outPath2=$(nix-build "$_NIX_TEST_SOURCE_DIR"/simple.nix --no-out-link)

nix store verify -r "$outPath"

# Verify that the path did not get signed but does have the ultimate bit.
info=$(nix path-info --json --json-format 2 "$outPath2")
echo "$info" | jq -e '.info.[] | .ultimate == true'
echo "$info" | jq -e '.info.[] | .signatures == []'

# Test "nix store verify".
nix store verify -r "$outPath2"

expect 2 nix store verify -r "$outPath2" --sigs-needed 1

expect 2 nix store verify -r "$outPath2" --sigs-needed 1 --trusted-public-keys "$pk1"

# Test "nix store sign".
nix store sign --key-file "$TEST_ROOT"/sk1 "$outPath2"

nix store verify -r "$outPath2" --sigs-needed 1 --trusted-public-keys "$pk1"

# Build something content-addressed.
outPathCA=$(IMPURE_VAR1=foo IMPURE_VAR2=bar nix-build "$_NIX_TEST_SOURCE_DIR"/fixed.nix -A good.0 --no-out-link)

nix path-info --json --json-format 2 "$outPathCA" | jq -e '.info.[].ca | .method == "flat" and (.hash | startswith("md5-"))'

# Content-addressed paths don't need signatures, so they verify
# regardless of --sigs-needed.
nix store verify "$outPathCA"
nix store verify "$outPathCA" --sigs-needed 1000

# Check that signing a content-addressed path doesn't overflow validSigs
nix store sign --key-file "$TEST_ROOT"/sk1 "$outPathCA"
nix store verify -r "$outPathCA" --sigs-needed 1000 --trusted-public-keys "$pk1"

# Copy to a binary cache.
nix copy --to file://"$cacheDir" "$outPath2"

# Verify that signatures got copied.
info=$(nix path-info --store file://"$cacheDir" --json --json-format 2 "$outPath2")
echo "$info" | jq -e '.info.[] | .ultimate == false'
echo "$info" | jq -e '.info.[] | .signatures.[] | select(startswith("cache1.example.org"))'
echo "$info" | expect 4 jq -e '.info.[] | .signatures.[] | select(startswith("cache2.example.org"))'

# Verify that adding a signature to a path in a binary cache works.
nix store sign --store file://"$cacheDir" --key-file "$TEST_ROOT"/sk2 "$outPath2"
info=$(nix path-info --store file://"$cacheDir" --json --json-format 2 "$outPath2")
echo "$info" | jq -e '.info.[] | .signatures.[] | select(startswith("cache1.example.org"))'
echo "$info" | jq -e '.info.[] | .signatures.[] | select(startswith("cache2.example.org"))'

# Copying to a diverted store should fail due to a lack of signatures by trusted keys.
chmod -R u+w "$TEST_ROOT"/store0 || true
rm -rf "$TEST_ROOT"/store0

# Fails or very flaky only on GHA + macOS:
#     expectStderr 1 nix copy --to $TEST_ROOT/store0 $outPath | grepQuiet -E 'cannot add path .* because it lacks a signature by a trusted key'
# but this works:
(! nix copy --to "$TEST_ROOT"/store0 "$outPath")

# But succeed if we supply the public keys.
nix copy --to "$TEST_ROOT"/store0 "$outPath" --trusted-public-keys "$pk1"

expect 2 nix store verify --store "$TEST_ROOT"/store0 -r "$outPath"

nix store verify --store "$TEST_ROOT"/store0 -r "$outPath" --trusted-public-keys "$pk1"
nix store verify --store "$TEST_ROOT"/store0 -r "$outPath" --sigs-needed 2 --trusted-public-keys "$pk1 $pk2"

# It should also succeed if we disable signature checking.
(! nix copy --to "$TEST_ROOT"/store0 "$outPath2")
nix copy --to "$TEST_ROOT"/store0?require-sigs=false "$outPath2"

# But signatures should still get copied.
nix store verify --store "$TEST_ROOT"/store0 -r "$outPath2" --trusted-public-keys "$pk1"

# Content-addressed stuff can be copied without signatures.
nix copy --to "$TEST_ROOT"/store0 "$outPathCA"

# Test multiple signing keys
nix copy --to "file://$TEST_ROOT/storemultisig?secret-keys=$TEST_ROOT/sk1,$TEST_ROOT/sk2" "$outPath"
for file in "$TEST_ROOT/storemultisig/"*.narinfo; do
    if [[ "$(grep -cE  '^Sig: cache[1,2]\.example.org' "$file")" -ne 2 ]]; then
        echo "ERROR: Cannot find cache1.example.org and cache2.example.org signatures in ${file}"
        cat "${file}"
        exit 1
    fi
done

# Test warnings about different keys and signatures sharing a key name.
# `sk3` has the same name as `sk1`, but is a different key.
nix key generate-secret --key-name cache1.example.org --key-type "$keyType" > "$TEST_ROOT"/sk3
nix key convert-secret-to-public < "$TEST_ROOT"/sk3 > "$TEST_ROOT"/pk3
pk3=$(cat "$TEST_ROOT"/pk3)

# Different public keys with the same name: the first one wins, with a warning.
expectStderr 0 nix store verify -r "$outPath" --sigs-needed 1 --trusted-public-keys "$pk1 $pk3" \
    | grepQuiet "ignoring public key named 'cache1.example.org'"
expectStderr 2 nix store verify -r "$outPath" --sigs-needed 1 --trusted-public-keys "$pk3 $pk1" \
    | grepQuiet "ignoring public key named 'cache1.example.org'"

# The same public key listed twice is not worth warning about.
expectStderr 0 nix store verify -r "$outPath" --sigs-needed 1 --trusted-public-keys "$pk1 $pk1" \
    | grepQuietInverse "ignoring public key"

# Different signing keys with the same name: both sign, with a warning.
expectStderr 0 nix copy --to "file://$TEST_ROOT/storedupname?secret-keys=$TEST_ROOT/sk1,$TEST_ROOT/sk3" "$outPath2" \
    | grepQuiet "multiple different signing keys are named 'cache1.example.org'"

# The same signing key listed twice is not worth warning about. Nor is
# the identical signature it makes again, which `$outPath2` already has.
expectStderr 0 nix copy --to "file://$TEST_ROOT/storesamekey?secret-keys=$TEST_ROOT/sk1,$TEST_ROOT/sk1" "$outPath2" \
    | grepQuietInverse -E "signing keys are named|multiple different signatures"

# Test content-addressed keys, which are named after their hash.
nix key generate-secret --key-type "$keyType" > "$TEST_ROOT"/sk-ca
nix key convert-secret-to-public < "$TEST_ROOT"/sk-ca > "$TEST_ROOT"/pk-ca
pkCA=$(cat "$TEST_ROOT"/pk-ca)
caKeyName=${pkCA%%:*}
[[ "$caKeyName" =~ ^sha256-.{43}=$ ]]

expect 2 nix store verify "$outPath2" --sigs-needed 1 --trusted-public-keys "$pkCA"
nix store sign --key-file "$TEST_ROOT"/sk-ca "$outPath2"
nix store verify "$outPath2" --sigs-needed 1 --trusted-public-keys "$pkCA"
# Signing again does not add another signature.
nix store sign --key-file "$TEST_ROOT"/sk-ca "$outPath2" 2>&1 | grepQuiet "added 0 signatures"

# A key with the hash of another one is ignored.
expectStderr 2 nix store verify "$outPath2" --sigs-needed 1 --trusted-public-keys "$caKeyName:${pk1#*:}" \
    | grepQuiet "is a hash, but not that of the key"
expectStderr 1 nix key generate-secret --key-name "$caKeyName" --key-type "$keyType" \
    | grepQuiet "is a hash, but not that of the key"

# Two different signatures by the same content-addressed key are an error.
caCache=$TEST_ROOT/ca-key-cache
nix copy --to "file://$caCache" "$outPath2"
narInfo=$caCache/$(basename "$outPath2" | cut -c1-32).narinfo
grepQuiet "^Sig: $caKeyName:" "$narInfo"
nix path-info --store "file://$caCache" "$outPath2"
echo "Sig: $caKeyName:$(head -c 64 /dev/zero | base64 -w0)" >> "$narInfo"
clearCacheCache
expectStderr 1 nix path-info --store "file://$caCache" "$outPath2" \
    | grepQuiet "two different signatures by the key with hash '$caKeyName'"
expectStderr 1 nix store copy-sigs --substituter "file://$caCache" "$outPath2" \
    | grepQuiet "two different signatures by the key with hash '$caKeyName'"

# Different signatures with the same key name on one path: kept, with a warning.
# (This is last, since every later read of `$outPath2` would warn too.)
# The warning comes from the store adding the signature, which may be an
# older daemon.
if isDaemonNewer "2.37.0pre"; then
    expectStderr 0 nix store sign --key-file "$TEST_ROOT"/sk3 "$outPath2" \
        | grepQuiet "multiple different signatures with key name 'cache1.example.org'"
fi
