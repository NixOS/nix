#include <exception> // IWYU pragma: keep (Needed by rapidcheck on Darwin and FreeBSD)
#include <rapidcheck.h>

#include "nix/util/tests/signature.hh"

namespace rc {

Gen<nix::crypto::Signature> Arbitrary<nix::crypto::Signature>::arbitrary()
{
    return gen::map(gen::nonEmpty(gen::arbitrary<std::string>()), [](std::string s) {
        return nix::crypto::Signature::fromEd25519(nix::to_owned(nix::as_bytes(s)));
    });
}

} // namespace rc
