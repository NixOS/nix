#include <exception> // IWYU pragma: keep (Needed by rapidcheck on Darwin and FreeBSD)
#include <rapidcheck.h>

#include "nix/util/tests/signature.hh"

namespace rc {

Gen<nix::crypto::Signature> Arbitrary<nix::crypto::Signature>::arbitrary()
{
    /* Ed25519 signatures are 64 bytes, and only signatures of that
       length can be in the legacy form. */
    return gen::map(gen::container<std::string>(64, gen::arbitrary<char>()), [](std::string s) {
        return nix::crypto::Signature::fromEd25519(nix::to_owned(nix::as_bytes(s)));
    });
}

} // namespace rc
