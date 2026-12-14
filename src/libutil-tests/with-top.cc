#include <gtest/gtest.h>

#include "nix/util/with-top.hh"

namespace nix {

TEST(WithTop, ordering)
{
    WithTop<int> none, one = 1, two = 2;
    ASSERT_LT(one, two);
    ASSERT_LT(two, none);
    ASSERT_EQ(none, WithTop<int>{});
    ASSERT_EQ(std::min(none, two), two);
    /* Against a bare value, too. */
    ASSERT_LT(one, 2);
    ASSERT_GT(none, 2);
    ASSERT_EQ(two, 2);
}

TEST(WithTop, transform)
{
    WithTop<int> none, two = 2;
    auto twice = [](int x) { return 2 * x; };
    ASSERT_EQ(two.transform(twice), WithTop<int>{4});
    ASSERT_EQ(none.transform(twice), none);
}

} // namespace nix
