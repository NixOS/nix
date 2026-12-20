#include "nix/util/file-system.hh"
#include "nix/store/globals.hh"
#include "nix/store/named-key.hh"
#include "nix/util/system-error.hh"
#include "nix/util/logging.hh"

namespace nix {

crypto::PublicKeys getDefaultPublicKeys()
{
    crypto::PublicKeys publicKeys;

    // FIXME: filter duplicates

    for (const auto & s : settings.trustedPublicKeys.get()) {
        try {
            crypto::PublicKey key(s);
            publicKeys.emplace(key.name, key);
        } catch (Error & e) {
            auto name = s.substr(0, s.find(':'));
            warn("ignoring unsupported or invalid trusted public key '%s'", name);
        }
    }

    for (const auto & secretKeyFile : settings.secretKeyFiles.get()) {
        try {
            crypto::SecretKey secretKey(readFile(secretKeyFile));
            publicKeys.emplace(secretKey.name, secretKey.toPublicKey());
        } catch (SystemError & e) {
            /* Ignore unreadable key files. That's normal in a
               multi-user installation. */
        } catch (Error & e) {
            warn("ignoring unsupported or invalid secret key file '%s'", secretKeyFile);
        }
    }

    return publicKeys;
}

} // namespace nix
