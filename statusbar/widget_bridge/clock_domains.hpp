// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

// An entity's clock domains for the browser: each CLOCK_DOMAIN (IEEE
// 1722.1-2021 7.2.32) with the CLOCK_SOURCEs it can take its media clock
// from and the one it takes it from now. Pure: descriptors and payloads
// in, messages out. The WidgetBridge reads GET_CLOCK_SOURCE (7.4.24) and
// sends SET_CLOCK_SOURCE (7.4.23).

#include "statusbar/atdecc_tools/atdecc_controller_simple.hpp"
#include "statusbar/ieee/ieee.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace statusbar::widget_bridge {

struct ClockSourceInfo
{
    std::uint16_t index = 0;
    std::string name;
};

struct ClockDomainInfo
{
    std::uint16_t index = 0;
    std::string name;
    std::vector<ClockSourceInfo> sources;  ///< those the domain lists, in its order
    std::uint16_t current = 0;             ///< the CLOCK_SOURCE index in force
};

/// The clock domains of a crawled model, by index. A domain and a source go
/// by their object_name, else by their localized name in the first LOCALE;
/// a source with neither by its type and where it is: "Internal", "Stream
/// input 2".
[[nodiscard]] auto clock_domains_of(std::vector<atdecc_tools::RawDescriptor> const& raws) -> std::vector<ClockDomainInfo>;

/// What a SET_CLOCK_SOURCE or GET_CLOCK_SOURCE response says.
struct ClockSourceReport
{
    std::uint16_t domain = 0;
    std::uint16_t source = 0;
};
/// @p response read; nullopt when it is too short or of no CLOCK_DOMAIN.
[[nodiscard]] auto parse_clock_source(std::span<std::uint8_t const> response) -> std::optional<ClockSourceReport>;

/// The "clock" message: the domain, its sources and the one in force.
[[nodiscard]] auto message_clock(ieee::Eui64 const& entity, ClockDomainInfo const& domain) -> std::string;

}  // namespace statusbar::widget_bridge
