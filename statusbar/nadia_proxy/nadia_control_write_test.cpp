// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for what a controller's SET_CONTROL asks of the device: which
// points it sets and to what, and which writes are refused. No device and no
// socket is needed for any of it.

#include "statusbar/nadia_proxy/nadia_control_write.hpp"

#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::nadia_proxy;

namespace {

controlplane_devices::NadiaNamespace const& ns()
{
    static auto const instance = [] {
        controlplane_devices::NadiaShape s;
        s.inputs = 2;
        s.buses = 3;
        s.outputs = 1;
        s.eq_bands = 1;
        return controlplane_devices::build_nadia_namespace(s);
    }();
    return instance;
}

NadiaAemModel const& model()
{
    static auto const instance = build_nadia_proxy_aem_model(ns());
    return instance;
}

controlplane::ControlPointId point_at(std::string_view path)
{
    return *ns().resolve_path(path);
}

/// The ControlInfo of the control that serves the point at @p path.
ControlInfo info_at(std::string_view path)
{
    auto const index = model().binding.address_of(point_at(path)).descriptor_index;
    for (auto const& d : model().descriptors) {
        if ((d.descriptor_type == DESCRIPTOR_CONTROL) && (d.descriptor_index == index)) {
            return control_info_of(d);
        }
    }
    return {};
}

std::vector<std::uint8_t> floats(std::initializer_list<float> vs)
{
    std::vector<std::uint8_t> out;
    for (float const v : vs) {
        std::array<std::uint8_t, 4> b{};
        detail::encode_linear_field(v, b);
        out.insert(out.end(), b.begin(), b.end());
    }
    return out;
}

auto writes_of(ControlInfo const& info, std::vector<std::uint8_t> const& values)
{
    return numeric_control_writes(model().binding, ns(), info, values);
}

bool is_refused(ControlInfo const& info, std::vector<std::uint8_t> const& values)
{
    auto const writes = writes_of(info, values);
    return (!writes.has_value()) && (writes.error() == AEM_STATUS_BAD_ARGUMENTS);
}

std::optional<std::string_view> text_of(std::string_view octets)
{
    return control_text({reinterpret_cast<std::uint8_t const*>(octets.data()), octets.size()});
}

constexpr char const* ROW = "/input/1/bus/1/level";

}  // namespace

TEST(nadia_control_write, a_control_is_described_as_its_descriptor_has_it)
{
    auto const row = info_at(ROW);
    EXPECT_EQ(row.index, model().binding.address_of(point_at(ROW)).descriptor_index);
    EXPECT_EQ(row.value_type, CONTROL_ARRAY_FLOAT);
    EXPECT_EQ(row.count, 3u);
    EXPECT_EQ(row.element_size, 4u);
    EXPECT_FALSE(row.read_only || row.utf8);

    EXPECT_TRUE(info_at("/input/1/meter").read_only);
    auto const name = info_at("/input/1/name");
    EXPECT_TRUE(name.utf8);
    EXPECT_EQ(name.element_size, 0u);
}

TEST(nadia_control_write, each_value_of_a_row_goes_to_its_own_point)
{
    auto const writes = writes_of(info_at(ROW), floats({-6.5f, 0.f, -20.f}));
    EXPECT_TRUE(writes.has_value());
    std::vector<PointWrite> const expected{
        {.point = point_at("/input/1/bus/1/level"), .value = -6.5},
        {.point = point_at("/input/1/bus/2/level"), .value = 0.0},
        {.point = point_at("/input/1/bus/3/level"), .value = -20.0}};
    EXPECT_TRUE(*writes == expected);
}

TEST(nadia_control_write, one_value_out_of_range_refuses_all_of_them)
{
    auto const row = info_at(ROW);
    auto const point = point_at(ROW);
    auto const low = float(ns().model->min(point));
    auto const high = float(ns().model->max(point));
    EXPECT_TRUE(writes_of(row, floats({low, high, 0.f})).has_value());
    EXPECT_TRUE(is_refused(row, floats({high + 1.f, 0.f, 0.f})));
    EXPECT_TRUE(is_refused(row, floats({0.f, 0.f, high + 1.f})));
    EXPECT_TRUE(is_refused(row, floats({0.f, low - 1.f, 0.f})));
}

TEST(nadia_control_write, a_value_that_is_no_finite_number_is_refused)
{
    auto const row = info_at(ROW);
    constexpr float INFINITE = std::numeric_limits<float>::infinity();
    EXPECT_TRUE(is_refused(row, floats({0.f, std::numeric_limits<float>::quiet_NaN(), 0.f})));
    EXPECT_TRUE(is_refused(row, floats({INFINITE, 0.f, 0.f})));
    EXPECT_TRUE(is_refused(row, floats({0.f, 0.f, -INFINITE})));
}

// Too few octets for the control's values are not read past; octets after
// them are.
TEST(nadia_control_write, a_body_too_short_for_the_values_is_refused)
{
    auto const row = info_at(ROW);
    auto body = floats({-1.f, -2.f, -3.f});
    body.push_back(0);
    EXPECT_TRUE(writes_of(row, body).has_value());
    body.resize(11);
    EXPECT_TRUE(is_refused(row, body));
    EXPECT_TRUE(is_refused(row, {}));
}

// A boolean is 0 or 255 in the control and 0 or 1 to the device; any octet
// but 0 is on.
TEST(nadia_control_write, a_boolean_is_set_to_0_or_1)
{
    auto const mute = info_at("/input/1/mute");
    auto const point = point_at("/input/1/mute");
    EXPECT_TRUE(writes_of(mute, {255}) == std::vector<PointWrite>({{.point = point, .value = 1.0}}));
    EXPECT_TRUE(writes_of(mute, {1}) == std::vector<PointWrite>({{.point = point, .value = 1.0}}));
    EXPECT_TRUE(writes_of(mute, {0}) == std::vector<PointWrite>({{.point = point, .value = 0.0}}));
}

TEST(nadia_control_write, a_value_bound_to_no_point_is_passed_over)
{
    auto longer = info_at(ROW);
    longer.count = 4;
    auto const writes = writes_of(longer, floats({-1.f, -2.f, -3.f, -4.f}));
    EXPECT_TRUE(writes.has_value());
    EXPECT_EQ(writes->size(), 3u);
}

TEST(nadia_control_write, a_text_ends_at_its_nul_and_holds_no_line_break)
{
    using namespace std::string_view_literals;
    EXPECT_TRUE(text_of("Lead Vocal\0"sv) == "Lead Vocal"sv);
    EXPECT_TRUE(text_of("Lead Vocal"sv) == "Lead Vocal"sv);
    EXPECT_TRUE(text_of("Lead\0Vocal\n"sv) == "Lead"sv);
    EXPECT_TRUE(text_of("\0"sv) == ""sv);
    EXPECT_TRUE(text_of(""sv) == ""sv);
    EXPECT_FALSE(text_of("Lead\nset input 1 mute = true\0"sv).has_value());
    EXPECT_FALSE(text_of("Lead\rVocal\0"sv).has_value());
}

//
// Test Runner
//

TEST_MAIN(statusbar_nadia_proxy, nadia_control_write_test)
