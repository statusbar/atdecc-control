// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

// Text a device reports, as the value a UTF-8 control is served with.

namespace statusbar::controlplane {

/// The octets of one UTF-8 control's value, its terminating zero included:
/// what a nanoavb::DescriptorStorageHandler keeps for a control. It refuses
/// a longer value.
constexpr std::size_t TEXT_CONTROL_OCTETS = 160;

/// @p text as a UTF-8 control's value: its octets and a terminating zero,
/// TEXT_CONTROL_OCTETS at most. Longer text is cut before the character
/// that does not fit whole. Text ends at a zero of its own.
[[nodiscard]] std::vector<std::uint8_t> text_control_value(std::string_view text);

}  // namespace statusbar::controlplane
