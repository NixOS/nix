#include "nix/util/crypto/key-type.hh"
#include "nix/util/crypto/oid.hh"
#include "nix/util/util.hh"

#include <gtest/gtest.h>

namespace nix {

TEST(oid, roundTrip)
{
    using namespace nix::crypto;

    auto oid = Oid::parse("1.3.101.112");
    ASSERT_EQ(oid, (Oid{{1, 3, 101, 112}}));
    ASSERT_EQ(oid.to_string(), "1.3.101.112");
    ASSERT_EQ(key_type::oid(KeyType::Ed25519), oid);
}

TEST(oid, invalid)
{
    for (std::string_view s :
         {"",
          "ed25519",
          "1",
          "3.1",
          "1.40",
          "1..3",
          "1.3.",
          ".1.3",
          "1.03",
          "1.-3",
          "1.+3",
          "1.3 ",
          "1.99999999999999999999"})
        EXPECT_THROW(crypto::Oid::parse(s), FormatError) << s;
}

} // namespace nix
