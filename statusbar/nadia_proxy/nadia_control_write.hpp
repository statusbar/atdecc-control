// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

#include "statusbar/controlplane/controlplane_aem_binding.hpp"
#include "statusbar/controlplane_devices/nadia_schema.hpp"
#include "statusbar/nadia_proxy/nadia_aem_model.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

// What a controller's SET_CONTROL asks of the device, worked out from the
// octets of the command and the model alone. Nothing here sends anything:
// NadiaProxy sends what these functions give it.

namespace statusbar::nadia_proxy {

/// How the values of one CONTROL lie in a SET_CONTROL or GET_CONTROL body.
struct ControlInfo
{
    std::uint16_t index = 0;       ///< the CONTROL's descriptor_index
    std::uint16_t value_type = 0;  ///< masked CONTROL_* family value
    std::uint16_t count = 0;
    std::size_t element_size = 0;  ///< 0 for a UTF-8 control
    bool read_only = false;
    bool utf8 = false;
};

/// The ControlInfo of the generated CONTROL descriptor @p control.
[[nodiscard]] ControlInfo control_info_of(NadiaAemModel::Raw const& control);

/// One point to set, and what to set it to in the point's own terms (a
/// boolean is 0 or 1).
struct PointWrite
{
    controlplane::ControlPointId point = 0;
    double value = 0.0;

    bool operator==(PointWrite const&) const = default;
};

/// The points that a SET_CONTROL of the numeric control @p info with the
/// octets @p values sets, in value order; a value bound to no point is
/// passed over. An AEM status instead when the write is refused: the octets
/// are too few, or one of the values is no finite number or lies outside its
/// point's range. All of a write is refused or none of it.
[[nodiscard]] std::expected<std::vector<PointWrite>, std::uint8_t> numeric_control_writes(
    controlplane::AemBinding const& binding,
    controlplane_devices::NadiaNamespace const& ns,
    ControlInfo const& info,
    std::span<std::uint8_t const> values);

/// The text that a SET_CONTROL of a UTF-8 control carries in @p values, up
/// to its NUL. Nothing when it holds a line break, which would split the
/// command it is sent in.
[[nodiscard]] std::optional<std::string_view> control_text(std::span<std::uint8_t const> values);

}  // namespace statusbar::nadia_proxy
