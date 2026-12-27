// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// parse_count: text read as a whole number with a range, or not at all.

#include "statusbar/controlplane/controlplane_number.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>

using namespace statusbar::controlplane;

namespace {

constexpr CountRange<std::uint16_t> PORTS{1, 65535};
constexpr CountRange<unsigned> UP_TO_A_DAY_MS{0, 86'400'000};

}  // namespace

TEST(controlplane_number, a_whole_number_in_range_is_read)
{
    EXPECT_EQ(parse_count("5002", PORTS), std::optional<std::uint16_t>{5002});
    EXPECT_EQ(parse_count("1", PORTS), std::optional<std::uint16_t>{1});
    EXPECT_EQ(parse_count("65535", PORTS), std::optional<std::uint16_t>{65535});
    EXPECT_EQ(parse_count("0080", PORTS), std::optional<std::uint16_t>{80});
    EXPECT_EQ(parse_count("0", UP_TO_A_DAY_MS), std::optional<unsigned>{0});
    EXPECT_EQ(parse_count("86400000", UP_TO_A_DAY_MS), std::optional<unsigned>{86'400'000});
}

TEST(controlplane_number, a_number_the_type_cannot_hold_is_not_cut_to_fit)
{
    // 70000 is 4464 in 16 bits and 65537 is 1.
    EXPECT_FALSE(parse_count("70000", PORTS).has_value());
    EXPECT_FALSE(parse_count("65536", PORTS).has_value());
    EXPECT_FALSE(parse_count("65537", PORTS).has_value());
    EXPECT_FALSE(parse_count("4294967296", UP_TO_A_DAY_MS).has_value());
    EXPECT_FALSE(parse_count("99999999999999999999999999", UP_TO_A_DAY_MS).has_value());
}

TEST(controlplane_number, a_number_outside_the_range_is_refused)
{
    EXPECT_FALSE(parse_count("0", PORTS).has_value());
    EXPECT_FALSE(parse_count("86400001", UP_TO_A_DAY_MS).has_value());
    EXPECT_FALSE(parse_count("4294967295", UP_TO_A_DAY_MS).has_value());
}

TEST(controlplane_number, text_that_is_not_all_digits_is_refused)
{
    // -1 read as unsigned is 4294967295, and 65535 in 16 bits.
    EXPECT_FALSE(parse_count("-1", PORTS).has_value());
    EXPECT_FALSE(parse_count("-1", UP_TO_A_DAY_MS).has_value());
    EXPECT_FALSE(parse_count("+5", PORTS).has_value());
    EXPECT_FALSE(parse_count("", PORTS).has_value());
    EXPECT_FALSE(parse_count(" 80", PORTS).has_value());
    EXPECT_FALSE(parse_count("80 ", PORTS).has_value());
    EXPECT_FALSE(parse_count("80a", PORTS).has_value());
    EXPECT_FALSE(parse_count("abc", PORTS).has_value());
    EXPECT_FALSE(parse_count("0x50", PORTS).has_value());
    EXPECT_FALSE(parse_count("1e3", UP_TO_A_DAY_MS).has_value());
    EXPECT_FALSE(parse_count("1.5", UP_TO_A_DAY_MS).has_value());
}

TEST_MAIN(statusbar_controlplane, controlplane_number_test)
