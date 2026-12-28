// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/controlplane/controlplane_text.hpp"

namespace statusbar::controlplane {

namespace {

/// Is @p c an octet after the first of a UTF-8 character?
bool continues_a_character(char c)
{
    return (std::uint8_t(c) & 0xC0u) == 0x80u;
}

/// The start of @p text, @p most octets at most, that ends with a whole
/// character.
std::string_view whole_characters(std::string_view text, std::size_t most)
{
    if (text.size() <= most) {
        return text;
    }
    auto end = most;
    while ((end > 0) && continues_a_character(text[end])) {
        --end;
    }
    return text.substr(0, end);
}

}  // namespace

std::vector<std::uint8_t> text_control_value(std::string_view text)
{
    auto const shown = whole_characters(text.substr(0, text.find('\0')), TEXT_CONTROL_OCTETS - 1);
    std::vector<std::uint8_t> value(shown.begin(), shown.end());
    value.push_back(0);
    return value;
}

}  // namespace statusbar::controlplane
