#include <exception> // IWYU pragma: keep (Needed by rapidcheck on Darwin and FreeBSD)
#include <rapidcheck.h>

#include "nix/util/tests/signature.hh"
#include "nix/store/tests/named-key.hh"

namespace rc {

Gen<nix::KeyName> Arbitrary<nix::KeyName>::arbitrary()
{
    auto byte =
        gen::map(gen::suchThat(gen::inRange<int>(0x21, 0x100), [](int c) { return c != ':' && c != 0x7f; }), [](int c) {
            return static_cast<char>(c);
        });
    return gen::map(
        gen::nonEmpty(gen::container<std::string>(byte)), [](const std::string & s) { return nix::KeyName::parse(s); });
}

Gen<nix::NamedSignatures> Arbitrary<nix::NamedSignatures>::arbitrary()
{
    return gen::map(gen::arbitrary<std::map<nix::KeyName, nix::Signature>>(), [](const auto & entries) {
        nix::NamedSignatures sigs;
        for (auto & [keyName, sig] : entries)
            sigs.insert(keyName, sig);
        return sigs;
    });
}

} // namespace rc
