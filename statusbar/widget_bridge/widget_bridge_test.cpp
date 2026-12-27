// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The M8 loopback acceptance test (docs/history/PLAN.md §12): the bridge runs on
// a FAKE ControllerService serving a synthetic 3-control entity, and a
// real WebSocket client on the loopback HTTP server sees the whole
// story — widget specs out, a SET round-tripped through the (fake) AEM
// layer, an unsolicited change pushed live, and the departure. No AVB
// network, no hardware.

#include "statusbar/widget_bridge/widget_bridge.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_control_accessors.hpp"
#include "statusbar/atdecc/atdecc_aem_control_types.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/nanoavb/nanoavb_aem_blob_writer.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/widget_bridge/offline_service.hpp"
#include "statusbar/widget_bridge/widget_json.hpp"

#include <poll.h>
#include <unistd.h>

#include <array>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <sys/socket.h>

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::atdecc_tools;
using namespace statusbar::widget_bridge;
using ieee::Eui64;

namespace {

// ---- the synthetic entity model --------------------------------------------

// ---- the fake backend -------------------------------------------------------

// ---- WS test client ---------------------------------------------------------

// ---- harness ----------------------------------------------------------------

}  // namespace

// A JOYNED MU16 answers GET/SET_CONTROL for its 1 x UINT8 IDENTIFY with a
// 13-byte body (value + zero padding); the decoder must take the leading
// element and ignore the tail, and still reject a body that is too short.
TEST(widget_bridge, decode_tolerates_padded_control_body)
{
    DescriptorControl d{};
    d.control_value_type = pack_control_value_type(false, false, CONTROL_LINEAR_UINT8);
    d.number_of_values = 1;
    std::array<uint8_t, 13> padded{0xFF};
    auto const values = decode_control_values(d, make_const_span(padded));
    EXPECT_TRUE(values.has_value() && (values->size() == 1) && ((*values)[0] == 255.0));

    d.number_of_values = 2;
    std::array<uint8_t, 1> short_body{0x01};
    EXPECT_TRUE(!decode_control_values(d, make_const_span(short_body)).has_value());
    std::array<uint8_t, 3> two_plus_pad{0x01, 0x02, 0x00};
    auto const two = decode_control_values(d, make_const_span(two_plus_pad));
    EXPECT_TRUE(two.has_value() && (two->size() == 2) && ((*two)[0] == 1.0) && ((*two)[1] == 2.0));
}

// A reading in whole numbers that its units make tenths (IEEE 1722.1-2021 7.3.3: a power of ten of
// -1), as a host shows its temperatures: an array of INT16 is a meter with every item, in wire
// numbers, and the multiplier beside them for a client to show 342.6 for 3426. The u bit of its value
// type (7.3.6.1: the value "is not known or does not yet exist") is projected as it is in the descriptor.
TEST(widget_bridge, a_reading_in_tenths_is_a_meter_with_its_multiplier_and_whether_it_is_known)
{
    ArrayView<int16_t> view{};
    view.minimum = 2731;
    view.maximum = 3581;
    view.step = 1;
    view.default_value = 3231;
    view.unit = ControlUnits{-1, UNIT_CODE_KELVIN};
    view.current = {3426, 3530};

    DescriptorControl known{};
    EXPECT_TRUE(init_array<int16_t>(known, view, /*read_only=*/true));
    auto const shown = project_control(known);
    EXPECT_TRUE(shown.kind == WidgetKind::meter);
    EXPECT_TRUE(shown.read_only);
    EXPECT_FALSE(shown.unknown);
    EXPECT_TRUE(shown.current == (std::vector<double>{3426.0, 3530.0}));
    EXPECT_EQ(shown.minimum, 2731.0);
    EXPECT_EQ(shown.maximum, 3581.0);
    EXPECT_EQ(shown.step, 1.0);
    EXPECT_EQ(shown.unit_code, UNIT_CODE_KELVIN);
    EXPECT_EQ(shown.unit_multiplier, -1);

    DescriptorControl not_known{};
    EXPECT_TRUE(init_array<int16_t>(not_known, view, /*read_only=*/true, /*unknown=*/true));
    auto const marked = project_control(not_known);
    EXPECT_TRUE(marked.unknown);
    // The bit says nothing else of the control: it is the same meter with the same numbers.
    EXPECT_TRUE((marked.kind == WidgetKind::meter) && marked.read_only && (marked.current == shown.current));
    // A value body is decoded for it as for any control.
    std::array<uint8_t, 4> const body{0x0D, 0x62, 0x0D, 0xCA};
    auto const values = decode_control_values(not_known, make_const_span(body));
    EXPECT_TRUE(values.has_value() && (*values == (std::vector<double>{3426.0, 3530.0})));
}

// encode_control_values() gives a SET_CONTROL body for a linear control when there is one value for
// each entry and each is a number inside its entry's range, and for a selector when the one value is a
// listed option. Anything else gives no body.
TEST(widget_bridge, encode_takes_values_in_range_and_listed_options_only)
{
    std::array<LinearValueEntry<int16_t>, 2> entries{};
    for (auto& entry : entries) {
        entry.set_minimum(-10);
        entry.set_maximum(10);
        entry.set_step(1);
    }
    DescriptorControl linear{};
    EXPECT_TRUE(init_linear<int16_t>(linear, std::span<LinearValueEntry<int16_t> const>{entries}));
    auto const encoded = [&](DescriptorControl const& d, std::vector<double> const& values) {
        auto const body = encode_control_values(d, values);
        return body.has_value() ? std::optional{std::vector<uint8_t>(body->begin(), body->end())} : std::nullopt;
    };
    EXPECT_TRUE(encoded(linear, {-10.0, 10.0}) == (std::vector<uint8_t>{0xFF, 0xF6, 0x00, 0x0A}));
    EXPECT_TRUE(!encoded(linear, {-11.0, 0.0}).has_value());
    EXPECT_TRUE(!encoded(linear, {0.0, 11.0}).has_value());
    EXPECT_TRUE(!encoded(linear, {0.0, std::numeric_limits<double>::quiet_NaN()}).has_value());
    EXPECT_TRUE(!encoded(linear, {0.0}).has_value());
    EXPECT_TRUE(!encoded(linear, {0.0, 0.0, 0.0}).has_value());

    DescriptorControl read_only{};
    EXPECT_TRUE(init_linear<int16_t>(read_only, std::span<LinearValueEntry<int16_t> const>{entries}, /*read_only=*/true));
    EXPECT_TRUE(!encoded(read_only, {0.0, 0.0}).has_value());

    SelectorView<uint8_t> view{};
    view.current = 1;
    view.default_value = 1;
    view.options = {1, 2, 4};
    DescriptorControl selector{};
    EXPECT_TRUE(init_selector<uint8_t>(selector, view));
    EXPECT_TRUE(encoded(selector, {4.0}) == (std::vector<uint8_t>{0x04}));
    EXPECT_TRUE(!encoded(selector, {3.0}).has_value());
    EXPECT_TRUE(!encoded(selector, {1.0, 2.0}).has_value());
    EXPECT_TRUE(!encoded(selector, {}).has_value());
}

// A "get", a "set" and a "rename" name their control by a number. One that is no descriptor index
// gets the answer the op gives for a control the entity does not have; every other message gets none
// here and goes on to its handler.
TEST(widget_bridge, a_control_number_that_is_no_index_is_answered_as_an_unknown_control)
{
    auto const refusal = [](std::string_view text) { return client_control_refusal(*json_scan(text)); };
    for (std::string const control : {"65536", "-1", "0.5", "1e30", "-1e30", "4294967296"}) {
        EXPECT_TRUE(refusal(R"({"op":"get","control":)" + control + "}") == "unknown control");
        EXPECT_TRUE(refusal(R"({"op":"set","control":)" + control + R"(,"values":[1]})") == "unknown control");
        EXPECT_TRUE(refusal(R"({"op":"rename","control":)" + control + R"(,"name":"x"})") == "unknown widget");
        // An op that names no control is not judged by one.
        EXPECT_FALSE(refusal(R"({"op":"refresh","control":)" + control + "}").has_value());
        EXPECT_FALSE(refusal(R"({"op":"open","control":)" + control + "}").has_value());
        EXPECT_FALSE(refusal(R"({"control":)" + control + "}").has_value());
    }
    for (std::string const control : {"0", "7", "65535"}) {
        EXPECT_FALSE(refusal(R"({"op":"get","control":)" + control + "}").has_value());
        EXPECT_FALSE(refusal(R"({"op":"set","control":)" + control + R"(,"values":[1]})").has_value());
        EXPECT_FALSE(refusal(R"({"op":"rename","control":)" + control + R"(,"name":"x"})").has_value());
    }
    // No number at `control`: the op is incomplete, which its handler says.
    EXPECT_FALSE(refusal(R"({"op":"get"})").has_value());
    EXPECT_FALSE(refusal(R"({"op":"get","control":"7"})").has_value());
}

//
// Test Runner
//

TEST_MAIN(statusbar_widget_bridge, widget_bridge_test)
