// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/controlplane/controlplane_number.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <string>

namespace statusbar::controlplane {

namespace {

/// True for a character a plain decimal number is written with.
bool is_decimal_character(char c) noexcept
{
    constexpr std::string_view DECIMAL_CHARACTERS = "0123456789+-.eE";
    return DECIMAL_CHARACTERS.find(c) != std::string_view::npos;
}

/// How many characters at the start of @p text a plain decimal number can
/// be written with.
std::size_t decimal_length(std::string_view text) noexcept
{
    return std::size_t(std::ranges::find_if_not(text, is_decimal_character) - text.begin());
}

/// A number, and how many characters of its text it took.
struct RealRead
{
    double value;
    std::size_t length;
};

/// The finite number at the start of @p digits, which holds only decimal
/// characters. Floating-point from_chars needs a newer macOS deployment
/// target, so strtod does the conversion.
std::optional<RealRead> read_real(std::string const& digits)
{
    char* end = nullptr;
    double const value = std::strtod(digits.c_str(), &end);
    auto const length = std::size_t(end - digits.c_str());
    bool const read = (length > 0) && std::isfinite(value);
    return read ? std::optional<RealRead>{RealRead{value, length}} : std::nullopt;
}

/// True when @p text, after a sign if it has one, starts with 0x.
bool has_hex_prefix(std::string_view text) noexcept
{
    bool const has_sign = text.starts_with('-') || text.starts_with('+');
    auto const digits = text.substr(has_sign ? 1 : 0);
    return digits.starts_with("0x") || digits.starts_with("0X");
}

}  // namespace

std::optional<double> parse_real(std::string_view text)
{
    if (decimal_length(text) != text.size()) {
        return std::nullopt;
    }
    auto const read = read_real(std::string{text});
    bool const whole = read.has_value() && (read->length == text.size());
    return whole ? std::optional<double>{read->value} : std::nullopt;
}

std::optional<double> parse_leading_real(std::string_view text)
{
    if (has_hex_prefix(text)) {
        return std::nullopt;
    }
    auto const read = read_real(std::string{text.substr(0, decimal_length(text))});
    return read.has_value() ? std::optional<double>{read->value} : std::nullopt;
}

}  // namespace statusbar::controlplane
