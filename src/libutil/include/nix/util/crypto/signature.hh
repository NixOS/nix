#pragma once
///@file

#include "nix/util/bytes.hh"
#include "nix/util/json-impls.hh"

#include <string>
#include <string_view>

namespace nix::crypto {

/**
 * A cryptographic signature, without saying which key produced
 * it.
 */
struct Signature
{
    /**
     * The raw signature bytes.
     */
    Bytes sig;

    /**
     * @param sig the raw bytes of an Ed25519 signature. Not checked:
     * a malformed signature just fails to verify.
     */
    static Signature fromEd25519(Bytes sig)
    {
        return Signature(std::move(sig));
    }

    auto operator<=>(const Signature &) const = default;

private:

    explicit Signature(Bytes sig)
        : sig(std::move(sig))
    {
    }
};

} // namespace nix::crypto

JSON_IMPL(nix::crypto::Signature)
