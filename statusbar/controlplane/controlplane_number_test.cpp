// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// parse_count and parse_real: text read as a number, or not at all.

#include "statusbar/controlplane/controlplane_number.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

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

TEST(controlplane_number, a_double_fits_an_integer_type_that_holds_its_whole_part)
{
    EXPECT_TRUE(double_fits<std::uint8_t>(0.0) && double_fits<std::uint8_t>(255.0) && double_fits<std::uint8_t>(255.9));
    EXPECT_FALSE(double_fits<std::uint8_t>(256.0));
    EXPECT_FALSE(double_fits<std::uint8_t>(-1.0));
    EXPECT_TRUE(double_fits<std::int16_t>(-32768.0) && double_fits<std::int16_t>(32767.0));
    EXPECT_FALSE(double_fits<std::int16_t>(32768.0));
    EXPECT_FALSE(double_fits<std::int16_t>(-32769.0));
    EXPECT_TRUE(double_fits<std::int32_t>(2147483647.0) && double_fits<std::int32_t>(-2147483648.0));
    EXPECT_FALSE(double_fits<std::int32_t>(2147483648.0));
    // 2^64 is the nearest double to the largest uint64, and 2^63 to the
    // largest int64: neither type holds its neighbour.
    EXPECT_TRUE(double_fits<std::uint64_t>(18446744073709549568.0));
    EXPECT_FALSE(double_fits<std::uint64_t>(18446744073709551616.0));
    EXPECT_TRUE(double_fits<std::int64_t>(-9223372036854775808.0) && double_fits<std::int64_t>(9223372036854774784.0));
    EXPECT_FALSE(double_fits<std::int64_t>(9223372036854775808.0));
    EXPECT_FALSE(double_fits<long long>(1e30));
    EXPECT_FALSE(double_fits<std::uint16_t>(std::numeric_limits<double>::infinity()));
    EXPECT_FALSE(double_fits<std::int64_t>(-std::numeric_limits<double>::infinity()));
    EXPECT_FALSE(double_fits<std::uint32_t>(std::numeric_limits<double>::quiet_NaN()));
}

TEST(controlplane_number, a_double_fits_a_floating_type_up_to_its_largest)
{
    double const inf = std::numeric_limits<double>::infinity();
    EXPECT_TRUE(double_fits<float>(3.4e38) && double_fits<float>(-3.4e38) && double_fits<float>(0.0));
    EXPECT_FALSE(double_fits<float>(3.5e38));
    EXPECT_FALSE(double_fits<float>(-1e300));
    EXPECT_TRUE(double_fits<float>(inf) && double_fits<float>(-inf));
    EXPECT_FALSE(double_fits<float>(std::numeric_limits<double>::quiet_NaN()));
    EXPECT_TRUE(double_fits<double>(1e308) && double_fits<double>(inf));
    EXPECT_FALSE(double_fits<double>(std::numeric_limits<double>::quiet_NaN()));
}

TEST(controlplane_number, a_plain_decimal_number_is_read_as_a_real)
{
    EXPECT_EQ(parse_real("0"), std::optional<double>{0.0});
    EXPECT_EQ(parse_real("-6.5"), std::optional<double>{-6.5});
    EXPECT_EQ(parse_real("+3"), std::optional<double>{3.0});
    EXPECT_EQ(parse_real("1.5e3"), std::optional<double>{1500.0});
    EXPECT_EQ(parse_real("25E-2"), std::optional<double>{0.25});
    // Only the text it is given: the digit after it is not part of it.
    EXPECT_EQ(parse_real(std::string_view{"123"}.substr(0, 2)), std::optional<double>{12.0});
}

TEST(controlplane_number, text_that_is_not_all_a_finite_number_is_no_real)
{
    using namespace std::string_view_literals;
    for (auto const text : {""sv,   "abc"sv, "1.5xyz"sv, "12abc"sv, "nan"sv, "inf"sv, "-inf"sv, "infinity"sv, "0x10"sv, " 1"sv,
                            "1 "sv, "1\n"sv, "1\0"sv,    "1.2.3"sv, "1-2"sv, "1e"sv,  "e5"sv,   "-"sv,        "."sv,    "1,5"sv}) {
        EXPECT_FALSE(parse_real(text).has_value());
    }
    // Too large for a double, which strtod answers with an infinity.
    EXPECT_FALSE(parse_real("1e999").has_value());
    EXPECT_FALSE(parse_real("-1e999").has_value());
    // Too small for one is zero to the last bit it has.
    EXPECT_EQ(parse_real("1e-999"), std::optional<double>{0.0});
}

TEST(controlplane_number, a_leading_real_may_have_a_unit_after_it)
{
    EXPECT_EQ(parse_leading_real("0 dB"), std::optional<double>{0.0});
    EXPECT_EQ(parse_leading_real("-3.6dB"), std::optional<double>{-3.6});
    EXPECT_EQ(parse_leading_real("250ms"), std::optional<double>{250.0});
    EXPECT_EQ(parse_leading_real("5 e"), std::optional<double>{5.0});
    EXPECT_EQ(parse_leading_real("5e"), std::optional<double>{5.0});
    EXPECT_EQ(parse_leading_real("1500000"), std::optional<double>{1500000.0});
    EXPECT_FALSE(parse_leading_real("").has_value());
    EXPECT_FALSE(parse_leading_real("dB").has_value());
    EXPECT_FALSE(parse_leading_real("nan").has_value());
    EXPECT_FALSE(parse_leading_real("inf dB").has_value());
    EXPECT_FALSE(parse_leading_real("1e999 dB").has_value());
    // An x is a unit too, except after the 0 that makes it hexadecimal.
    EXPECT_EQ(parse_leading_real("2x"), std::optional<double>{2.0});
    EXPECT_EQ(parse_leading_real("10x"), std::optional<double>{10.0});
    EXPECT_FALSE(parse_leading_real("0x10").has_value());
    EXPECT_FALSE(parse_leading_real("-0X10").has_value());
}

TEST_MAIN(statusbar_controlplane, controlplane_number_test)
