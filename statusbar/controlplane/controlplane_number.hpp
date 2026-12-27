// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

#include <charconv>
#include <concepts>
#include <optional>
#include <string_view>
#include <system_error>

// Text from a command line, a file or a device, read as a whole number with
// a range. A caller gets the number or nothing: never one that was wrapped
// or cut to fit.

namespace statusbar::controlplane {

/// The counts from least to most, both included.
template <std::unsigned_integral T>
struct CountRange
{
    T least;
    T most;
};

/// The whole of @p text as a decimal number in @p range. Nothing for empty
/// text, for text with anything but digits in it (a sign too), for a number
/// T cannot hold and for one outside @p range.
template <std::unsigned_integral T>
std::optional<T> parse_count(std::string_view text, CountRange<T> range) noexcept
{
    T value = 0;
    char const* const end = text.data() + text.size();
    auto const read = std::from_chars(text.data(), end, value, 10);
    bool const whole = (read.ec == std::errc{}) && (read.ptr == end);
    bool const in_range = (value >= range.least) && (value <= range.most);
    return (whole && in_range) ? std::optional<T>{value} : std::nullopt;
}

}  // namespace statusbar::controlplane
