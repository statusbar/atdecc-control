// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for the value of a UTF-8 control.

#include "statusbar/controlplane/controlplane_text.hpp"

#include "statusbar/test/test.hpp"

#include <string>
#include <string_view>

using statusbar::controlplane::TEXT_CONTROL_OCTETS;
using statusbar::controlplane::text_control_value;

namespace {

/// @p text's control value, its terminating zero as the last octet.
std::string value_of(std::string_view text)
{
    auto const value = text_control_value(text);
    return {value.begin(), value.end()};
}

/// @p text with the zero that ends it.
std::string ended(std::string text)
{
    text.push_back('\0');
    return text;
}

}  // namespace

TEST(controlplane_text, a_value_is_the_text_and_a_zero)
{
    EXPECT_TRUE(value_of("PRI=6 STR=\"ready\"") == ended("PRI=6 STR=\"ready\""));
    EXPECT_TRUE(value_of("") == ended(""));
}

TEST(controlplane_text, text_that_fits_is_whole_and_longer_text_is_cut)
{
    std::string const most(TEXT_CONTROL_OCTETS - 1, 'a');
    EXPECT_TRUE(value_of(most) == ended(most));
    EXPECT_TRUE(value_of(most + "b") == ended(most));
    EXPECT_TRUE(value_of(std::string(5000, 'a')) == ended(most));
}

// Two octets for U+00E9 and four for U+1F3B5: a character that does not fit
// whole is left out whole.
TEST(controlplane_text, a_character_is_never_cut_in_two)
{
    std::string const e_acute = "\xC3\xA9";
    std::string const note = "\xF0\x9F\x8E\xB5";
    std::string const before(TEXT_CONTROL_OCTETS - 2, 'a');
    EXPECT_TRUE(value_of(before + e_acute) == ended(before));
    EXPECT_TRUE(value_of(before + note) == ended(before));
    std::string const room_for_two(TEXT_CONTROL_OCTETS - 3, 'a');
    EXPECT_TRUE(value_of(room_for_two + e_acute) == ended(room_for_two + e_acute));
    EXPECT_TRUE(value_of(room_for_two + e_acute + note) == ended(room_for_two + e_acute));
}

TEST(controlplane_text, text_ends_at_a_zero_of_its_own)
{
    EXPECT_TRUE(value_of(std::string_view{"ab\0cd", 5}) == ended("ab"));
    EXPECT_TRUE(value_of(std::string_view{"\0cd", 3}) == ended(""));
}

// Octets that are no UTF-8 have no character to end at; the value still
// ends with a zero and is no longer than it may be.
TEST(controlplane_text, octets_that_are_no_utf8_make_a_value_that_fits)
{
    auto const value = value_of(std::string(400, '\x80'));
    EXPECT_TRUE((!value.empty()) && (value.size() <= TEXT_CONTROL_OCTETS));
    EXPECT_EQ(value.back(), '\0');
}

TEST_MAIN(statusbar_controlplane, controlplane_text_test)
