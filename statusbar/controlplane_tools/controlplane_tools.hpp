// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

#include "statusbar/controlplane/controlplane.hpp"
#include "statusbar/controlplane/controlplane_number.hpp"

#include <concepts>
#include <cstdint>
#include <cstdio>
#include <string_view>

// Shared support for the controlplane command-line tools: model dump, scene
// diff, symbol table dump (docs/history/PLAN.md §1), and the reading of an
// option's number. The tool executables themselves are added in this
// directory's CMakeLists as they appear.

namespace statusbar::controlplane_tools {

/// The TCP ports an option may name.
inline constexpr controlplane::CountRange<std::uint16_t> PORT_RANGE{1, 65535};

/// The times in milliseconds an option may give: none, up to a day. Every
/// one of them fits the int that poll() takes.
inline constexpr controlplane::CountRange<unsigned> MILLISECONDS_RANGE{0, 24U * 60U * 60U * 1000U};

/// Reads the value @p text of the option @p name into @p into when it is a
/// whole number in @p range. For anything else, a missing value (null) too,
/// says what the option takes on stderr, leaves @p into as it was and gives
/// false.
template <std::unsigned_integral T>
bool read_count_option(char const* name, char const* text, controlplane::CountRange<T> range, T& into)
{
    auto const value = controlplane::parse_count(text == nullptr ? std::string_view{} : std::string_view{text}, range);
    if (!value) {
        fprintf(stderr, "bad %s (expected a whole number from %llu to %llu)\n", name, 0ULL + range.least, 0ULL + range.most);
        return false;
    }
    into = *value;
    return true;
}

}  // namespace statusbar::controlplane_tools
