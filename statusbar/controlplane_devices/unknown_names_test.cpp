// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// UnknownNames: each name once, in the order first seen, up to the limits.

#include "statusbar/controlplane_devices/unknown_names.hpp"

#include "statusbar/test/test.hpp"

#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::controlplane_devices;

TEST(unknown_names, a_name_is_kept_once_in_the_order_first_seen)
{
    UnknownNames unknown;
    unknown.note("b");
    unknown.note("a");
    unknown.note("b");
    EXPECT_TRUE(unknown.names() == (std::vector<std::string>{"b", "a"}));
    EXPECT_EQ(unknown.refused(), 0U);
}

TEST(unknown_names, a_new_name_past_the_limit_is_counted_and_a_known_one_is_not)
{
    UnknownNames unknown{{.names = 2}};
    unknown.note("a");
    unknown.note("b");
    unknown.note("c");
    unknown.note("a");
    EXPECT_TRUE(unknown.names() == (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(unknown.refused(), 1U);
}

TEST(unknown_names, a_name_that_is_too_long_is_counted_and_not_kept)
{
    UnknownNames unknown{{.octets_per_name = 3}};
    unknown.note("abcd");
    unknown.note("abc");
    EXPECT_TRUE(unknown.names() == (std::vector<std::string>{"abc"}));
    EXPECT_EQ(unknown.refused(), 1U);
}

TEST_MAIN(statusbar_controlplane_devices, unknown_names_test)
