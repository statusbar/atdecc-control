// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nadia_proxy/nadia_control_write.hpp"

#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/span_utils.hpp"

#include <array>
#include <cmath>
#include <cstring>

namespace statusbar::nadia_proxy {

using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using controlplane::AemRef;
using controlplane::ControlPointId;
using controlplane_devices::NadiaValueKind;

namespace {

double decode_element(std::uint16_t value_type, std::span<std::uint8_t const> bytes)
{
    switch (value_type) {
        case CONTROL_LINEAR_FLOAT:
        case CONTROL_ARRAY_FLOAT: {
            std::array<std::uint8_t, 4> b{};
            std::memcpy(b.data(), bytes.data(), 4);
            return double(detail::decode_linear_field<float>(b));
        }
        case CONTROL_LINEAR_INT32:
        case CONTROL_ARRAY_INT32: {
            std::array<std::uint8_t, 4> b{};
            std::memcpy(b.data(), bytes.data(), 4);
            return double(detail::decode_linear_field<std::int32_t>(b));
        }
        case CONTROL_LINEAR_INT64:
        case CONTROL_ARRAY_INT64: {
            std::array<std::uint8_t, 8> b{};
            std::memcpy(b.data(), bytes.data(), 8);
            return double(detail::decode_linear_field<std::int64_t>(b));
        }
        default:
            return double(bytes[0]);
    }
}

double wire_to_schema(NadiaValueKind kind, double wire)
{
    return kind == NadiaValueKind::boolean ? (wire != 0.0 ? 1.0 : 0.0) : wire;
}

/// True when the model gives @p h a range and @p schema lies outside it.
bool outside_authored_range(controlplane::Model const& m, ControlPointId h, double schema)
{
    return (m.min(h) < m.max(h)) && ((schema < m.min(h)) || (schema > m.max(h)));
}

/// True when a controller may set @p h to @p schema: a finite number, in
/// the range the model gives the point. A NaN is asked about first, since
/// it compares as outside no range.
bool may_be_set_to(controlplane::Model const& m, ControlPointId h, double schema)
{
    return std::isfinite(schema) && (!outside_authored_range(m, h, schema));
}

}  // namespace

ControlInfo control_info_of(NadiaAemModel::Raw const& control)
{
    DescriptorControl c;
    span_load_padded(c, control.bytes);
    auto const bits = unpack_control_value_type(std::uint16_t(c.control_value_type.get()));
    bool const utf8 = bits.value_type == CONTROL_UTF8;
    return ControlInfo{
        .index = control.descriptor_index,
        .value_type = bits.value_type,
        .count = std::uint16_t(c.number_of_values.get()),
        .element_size = utf8 ? std::size_t{0} : control_value_element_size(bits.value_type),
        .read_only = bits.read_only,
        .utf8 = utf8};
}

std::expected<std::vector<PointWrite>, std::uint8_t> numeric_control_writes(
    controlplane::AemBinding const& binding,
    controlplane_devices::NadiaNamespace const& ns,
    ControlInfo const& info,
    std::span<std::uint8_t const> values)
{
    if (values.size() < (std::size_t(info.count) * info.element_size)) {
        return std::unexpected(AEM_STATUS_BAD_ARGUMENTS);
    }
    std::vector<PointWrite> writes;
    for (std::uint16_t v = 0; v < info.count; ++v) {
        auto const bound = binding.resolve(AemRef{0, DESCRIPTOR_CONTROL, info.index, v});
        if (!bound) {
            continue;
        }
        auto const wire = decode_element(info.value_type, values.subspan(std::size_t(v) * info.element_size, info.element_size));
        auto const value = wire_to_schema(ns.kinds[*bound], wire);
        if (!may_be_set_to(*ns.model, *bound, value)) {
            return std::unexpected(AEM_STATUS_BAD_ARGUMENTS);
        }
        writes.push_back({.point = *bound, .value = value});
    }
    return writes;
}

std::optional<std::string_view> control_text(std::span<std::uint8_t const> values)
{
    std::string_view text(reinterpret_cast<char const*>(values.data()), values.size());
    text = text.substr(0, text.find('\0'));
    bool const one_line = (text.find('\n') == std::string_view::npos) && (text.find('\r') == std::string_view::npos);
    return one_line ? std::optional{text} : std::nullopt;
}

}  // namespace statusbar::nadia_proxy
