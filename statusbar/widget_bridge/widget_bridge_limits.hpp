// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#pragma once

/// @file widget_bridge_limits.hpp
/// @brief How much the bridge keeps of what a network and its browsers send it.

#include <cstddef>

namespace statusbar::widget_bridge {

/// The most the bridge keeps. A program sets its own when it makes the
/// bridge; what is past a limit is refused and counted, and what is kept
/// stays as it is.
struct BridgeLimits
{
    /// Stream connections known at once, over every listener.
    std::size_t connections{4'096};
    /// Octets of messages that wait for one browser. A browser that falls
    /// further behind misses messages, and is told so once it has read the rest.
    std::size_t outbox_octets{std::size_t{4} << 20};
};

/// The least an outbox may be set to: room for the largest message and more.
inline constexpr std::size_t LEAST_OUTBOX_OCTETS = std::size_t{64} << 10;

}  // namespace statusbar::widget_bridge
