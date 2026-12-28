// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// ConnectionModel tests: stream kinds and format fit, connections learned from
// the controller's events, and a browser's connect and disconnect turned into
// controller actions and answered. The model is fed events by hand; nothing is
// sent and no clock is read.

#include "statusbar/widget_bridge/connection_model.hpp"

#include "statusbar/atdecc/atdecc_acmp_types.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/test/test.hpp"

#include <cstring>
#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::atdecc_tools;
using namespace statusbar::widget_bridge;
using ieee::Eui64;

namespace {

constexpr std::uint64_t AM824_8 = 0x00A0040840000800ULL;        // AM824, 96 kHz, 8 channels
constexpr std::uint64_t AM824_UP_TO_8 = 0x00A0040860000800ULL;  // the same, "up to 8"
constexpr std::uint64_t AM824_2 = 0x00A0040240000200ULL;        // AM824, 96 kHz, 2 channels
constexpr std::uint64_t AAF_8 = 0x0207022000806000ULL;          // AAF, 96 kHz, 8 channels, 32 bits, 6 frames
constexpr std::uint64_t CRF = 0x041060010000BB80ULL;            // CRF audio sample, 48000 Hz base

constexpr Eui64 TALKER{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x00, 0x00, 0x01};
constexpr Eui64 LISTENER{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x00, 0x00, 0x02};
constexpr std::size_t SLOT = 3;

auto stream(std::uint16_t const uid, std::uint64_t const format, std::vector<std::uint64_t> formats = {}) -> StreamEnd
{
    if (formats.empty()) {
        formats.push_back(format);
    }
    return StreamEnd{.uid = uid, .name = "s", .format = format, .formats = std::move(formats), .kind = stream_kind_of(format)};
}

/// A talker with an AM824 output 0 and a CRF output 1; a listener with an AM824
/// input 0 that takes exactly 2 channels now and up to 8 when set, an AAF input
/// 1, and a CRF input 2.
auto model_with_two_entities() -> ConnectionModel
{
    ConnectionModel model;
    (void)model.add_entity(TALKER, EntityStreams{.inputs = {}, .outputs = {stream(0, AM824_8), stream(1, CRF)}});
    (void)model.add_entity(
        LISTENER,
        EntityStreams{.inputs = {stream(0, AM824_2, {AM824_2, AM824_UP_TO_8}), stream(1, AAF_8), stream(2, CRF)}, .outputs = {}});
    return model;
}

auto request(std::uint16_t const talker_uid, std::uint16_t const listener_uid, std::string req = "r1") -> ConnectionRequest
{
    return ConnectionRequest{
        .slot = SLOT, .req = std::move(req), .talker = Endpoint{TALKER, talker_uid}, .listener = Endpoint{LISTENER, listener_uid}};
}

auto acmp_done(
    std::uint8_t const message_type, std::uint8_t const status, std::uint16_t const listener_uid, bool const timed_out = false)
    -> ControllerEvent
{
    return AcmpCommandCompletedEvent{
        .message_type = message_type,
        .status = status,
        .timed_out = timed_out,
        .talker_entity_id = TALKER,
        .talker_unique_id = 0,
        .listener_entity_id = LISTENER,
        .listener_unique_id = listener_uid};
}

auto added(std::uint16_t const talker_uid, std::uint16_t const listener_uid) -> ControllerEvent
{
    ActiveConnection c{};
    c.talker_entity_id = TALKER;
    c.talker_unique_id = talker_uid;
    c.listener_entity_id = LISTENER;
    c.listener_unique_id = listener_uid;
    return ConnectionAddedEvent{c};
}

auto format_answered(std::uint8_t const status) -> ControllerEvent
{
    CommandCompletedEvent done{};
    done.entity_id = LISTENER;
    done.command_type = AEM_COMMAND_SET_STREAM_FORMAT;
    done.delivery = AemCommandDelivery::Responded;
    done.aem_status = status;
    return done;
}

auto contains(std::string const& text, std::string_view const part) -> bool
{
    return text.find(part) != std::string::npos;
}

}  // namespace

// ---- formats ------------------------------------------------------------------

// AM824 and AAF are audio, CRF is a clock reference.
TEST(connection_model, a_streams_kind_follows_its_format)
{
    EXPECT_TRUE(stream_kind_of(AM824_8) == StreamKind::audio);
    EXPECT_TRUE(stream_kind_of(AAF_8) == StreamKind::audio);
    EXPECT_TRUE(stream_kind_of(CRF) == StreamKind::clock);
    EXPECT_TRUE(stream_kind_of(0x0300000000000000ULL) == StreamKind::other);
}

// An AM824 entry with ut set takes the same format with fewer channels, never
// more; one with ut clear takes only itself.
TEST(connection_model, an_up_to_am824_entry_takes_fewer_channels_and_an_exact_one_only_itself)
{
    EXPECT_TRUE(format_covers(AM824_UP_TO_8, AM824_8));
    EXPECT_TRUE(format_covers(AM824_UP_TO_8, AM824_2));
    EXPECT_FALSE(format_covers(AM824_8, AM824_2));
    EXPECT_TRUE(format_covers(AM824_8, AM824_8));
    EXPECT_FALSE(format_covers(AM824_UP_TO_8, AM824_UP_TO_8));          // a wanted format never has ut
    EXPECT_FALSE(format_covers(AM824_UP_TO_8, 0x00A0040940000900ULL));  // 9 channels
}

// A talker output fits a listener input as it is, after the listener's format
// is set to one it lists, or not at all.
TEST(connection_model, a_talker_output_fits_now_after_a_format_change_or_never)
{
    EXPECT_TRUE(stream_fit(stream(0, AM824_2), stream(0, AM824_2)) == Fit::compatible);
    EXPECT_TRUE(stream_fit(stream(0, AM824_8), stream(0, AM824_2, {AM824_2, AM824_UP_TO_8})) == Fit::needs_listener_format);
    EXPECT_TRUE(stream_fit(stream(0, AM824_8), stream(0, AM824_2)) == Fit::incompatible);
    EXPECT_TRUE(stream_fit(stream(0, CRF), stream(0, AM824_2)) == Fit::incompatible);
}

// The crawl's STREAM_INPUT and STREAM_OUTPUT descriptors become the entity's
// inputs and outputs, with their formats lists; other descriptors are passed over.
TEST(connection_model, the_crawled_stream_descriptors_are_the_entitys_streams)
{
    DescriptorStream d{};
    d.descriptor_type = DESCRIPTOR_STREAM_INPUT;
    d.object_name = AtdeccString{"AM824 Input"};
    d.current_format = Eui64{}.from_uint64(AM824_8);
    (void)d.push_stream_format(Eui64{}.from_uint64(AM824_8));
    (void)d.push_stream_format(Eui64{}.from_uint64(AM824_UP_TO_8));
    std::vector<std::uint8_t> bytes(d.wire_size());
    std::memcpy(bytes.data(), &d, bytes.size());
    auto const s = streams_of(
        {RawDescriptor{.type = DESCRIPTOR_STREAM_INPUT, .index = 4, .data = bytes},
         RawDescriptor{.type = DESCRIPTOR_ENTITY, .index = 0, .data = {}}});
    EXPECT_EQ(s.inputs.size(), 1U);
    EXPECT_TRUE(s.outputs.empty());
    EXPECT_EQ(s.inputs[0].uid, 4U);
    EXPECT_EQ(s.inputs[0].name, std::string{"AM824 Input"});
    EXPECT_EQ(s.inputs[0].formats.size(), 2U);
}

// ---- connections seen -------------------------------------------------------

// A connection any controller makes reaches every browser once; its removal
// too; a listener that says it is not connected drops a connection still held.
TEST(connection_model, connections_seen_on_the_bus_go_to_every_browser_once)
{
    auto model = model_with_two_entities();
    auto const first = model.observe(added(0, 0));
    EXPECT_EQ(first.messages.size(), 1U);
    EXPECT_FALSE(first.messages[0].slot.has_value());
    EXPECT_TRUE(contains(first.messages[0].message, R"("op":"connection")"));
    EXPECT_TRUE(model.observe(added(0, 0)).messages.empty());
    EXPECT_TRUE(model.talker_of(Endpoint{LISTENER, 0}) == (std::optional<Endpoint>{Endpoint{TALKER, 0}}));
}

TEST(connection_model, a_removal_or_a_listener_that_is_not_connected_unconnects_the_input)
{
    auto model = model_with_two_entities();
    (void)model.observe(added(0, 0));
    (void)model.observe(added(1, 2));
    auto const removed = model.observe(ConnectionRemovedEvent{.listener_entity_id = LISTENER, .listener_unique_id = 0});
    EXPECT_TRUE((removed.messages.size() == 1U) && contains(removed.messages[0].message, R"("op":"unconnected")"));
    auto const rx = model.observe(RxStateEvent{
        .listener_entity_id = LISTENER,
        .listener_unique_id = 2,
        .status = ACMP_STATUS_SUCCESS,
        .connected = false,
        .talker_entity_id = {},
        .talker_unique_id = 0});
    EXPECT_EQ(rx.messages.size(), 1U);
    EXPECT_FALSE(model.talker_of(Endpoint{LISTENER, 2}).has_value());
}

// ---- requests -----------------------------------------------------------------

// A compatible pair is connected with CONNECT_RX, and the asking browser gets
// the answer.
TEST(connection_model, a_compatible_pair_is_connected_and_the_browser_answered)
{
    auto model = model_with_two_entities();
    auto const sent = model.connect(request(1, 2, "crf"));
    EXPECT_EQ(sent.actions.size(), 1U);
    EXPECT_TRUE(sent.actions[0].kind == ControllerActionKind::ConnectStream);
    EXPECT_TRUE((sent.actions[0].request.talker_unique_id == 1) && (sent.actions[0].request.listener_unique_id == 2));
    // A probe's GET_RX_STATE answer for the same input is not the answer to this request.
    EXPECT_TRUE(
        model.observe(acmp_done(ACMP_MESSAGE_TYPE_GET_RX_STATE_RESPONSE, ACMP_STATUS_SUCCESS, 2)).messages.empty() &&
        model.busy(Endpoint{LISTENER, 2}));
    auto const answer = model.observe(acmp_done(ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE, ACMP_STATUS_SUCCESS, 2));
    EXPECT_TRUE((answer.messages.size() == 1U) && (answer.messages[0].slot == std::optional<std::size_t>{SLOT}));
    EXPECT_TRUE(contains(answer.messages[0].message, R"("req":"crf","ok":true)") && (!model.busy(Endpoint{LISTENER, 2})));
}

// A listener input that lists the talker's format but has another set gets
// SET_STREAM_FORMAT first, and CONNECT_RX once that is answered.
TEST(connection_model, a_listener_is_set_to_the_talkers_format_before_it_is_connected)
{
    auto model = model_with_two_entities();
    auto const sent = model.connect(request(0, 0));
    EXPECT_TRUE((sent.actions.size() == 1U) && (sent.actions[0].kind == ControllerActionKind::SetStreamFormat));
    EXPECT_TRUE((sent.actions[0].request.stream_format == AM824_8) && (sent.actions[0].request.desc_index == 0));
    EXPECT_TRUE(model.observe(acmp_done(ACMP_MESSAGE_TYPE_GET_RX_STATE_RESPONSE, ACMP_STATUS_SUCCESS, 0)).messages.empty());
    auto const next = model.observe(format_answered(AEM_STATUS_SUCCESS));
    EXPECT_TRUE((next.actions.size() == 1U) && (next.actions[0].kind == ControllerActionKind::ConnectStream));
}

// A listener that refuses the format ends the request with the reason.
TEST(connection_model, a_refused_format_ends_the_request)
{
    auto model = model_with_two_entities();
    (void)model.connect(request(0, 0));
    auto const answer = model.observe(format_answered(AEM_STATUS_NOT_SUPPORTED));
    EXPECT_TRUE(answer.actions.empty() && (answer.messages.size() == 1U));
    EXPECT_TRUE(contains(answer.messages[0].message, R"("ok":false)"));
    EXPECT_FALSE(model.busy(Endpoint{LISTENER, 0}));
}

// Refused without sending anything: a second request for a busy input, a pair
// that cannot fit, a stream that does not exist.
TEST(connection_model, a_busy_input_an_unfit_pair_or_an_unknown_stream_is_refused)
{
    auto model = model_with_two_entities();
    (void)model.connect(request(1, 2));
    auto const busy = model.connect(request(1, 2, "again"));
    EXPECT_TRUE(busy.actions.empty() && contains(busy.messages[0].message, "already running"));
    auto const unfit = model.connect(request(1, 1));  // CRF into the AAF input
    EXPECT_TRUE(unfit.actions.empty() && contains(unfit.messages[0].message, "takes no format"));
    EXPECT_TRUE(model.connect(request(7, 0)).actions.empty());
}

// A disconnect names the listener input only: it goes to the talker the model
// knows, and an input that is not connected is refused.
TEST(connection_model, a_disconnect_goes_to_the_known_talker_and_a_timeout_is_reported)
{
    auto model = model_with_two_entities();
    EXPECT_TRUE(model.disconnect(request(0, 2)).actions.empty());
    (void)model.observe(added(1, 2));
    auto const sent =
        model.disconnect(ConnectionRequest{.slot = SLOT, .req = "d", .talker = {}, .listener = Endpoint{LISTENER, 2}});
    EXPECT_TRUE((sent.actions.size() == 1U) && (sent.actions[0].kind == ControllerActionKind::DisconnectStream));
    EXPECT_TRUE((sent.actions[0].request.talker_entity_id == TALKER) && (sent.actions[0].request.talker_unique_id == 1));
    auto const answer = model.observe(acmp_done(ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, 0, 2, true));
    EXPECT_TRUE(contains(answer.messages[0].message, R"("ok":false,"text":"no answer")"));
}

// A new browser gets every stream and every connection.
TEST(connection_model, a_new_browser_gets_every_stream_and_connection)
{
    auto model = model_with_two_entities();
    (void)model.observe(added(1, 2));
    auto const replay = model.replay();
    EXPECT_EQ(replay.size(), 6U);  // 2 outputs, 3 inputs, 1 connection
    EXPECT_TRUE(contains(replay.back(), R"("op":"connection")"));
    EXPECT_TRUE(contains(replay.front(), R"("kind":"audio")") && contains(replay.front(), R"("formats":[)"));
}

// A departed listener takes its connections with it; a departed talker leaves
// the listeners bound to it, as a Milan listener stays bound.
TEST(connection_model, a_departed_listener_takes_its_connections_and_a_departed_talker_does_not)
{
    auto model = model_with_two_entities();
    (void)model.observe(added(1, 2));
    model.remove_entity(TALKER);
    EXPECT_TRUE(model.talker_of(Endpoint{LISTENER, 2}).has_value());
    model.remove_entity(LISTENER);
    EXPECT_FALSE(model.talker_of(Endpoint{LISTENER, 2}).has_value());
}

// A model that is full keeps what it has: a new input is refused and counted,
// a known one takes a new talker, and one that is removed makes room.
TEST(connection_model, a_connection_past_the_limit_is_refused_and_counted)
{
    ConnectionModel model{2};
    EXPECT_EQ(model.observe(added(0, 0)).messages.size(), 1U);
    EXPECT_EQ(model.observe(added(0, 1)).messages.size(), 1U);
    EXPECT_TRUE(model.observe(added(0, 2)).messages.empty());
    EXPECT_EQ(model.connection_count(), 2U);
    EXPECT_EQ(model.refused_connections(), 1U);

    EXPECT_EQ(model.observe(added(1, 0)).messages.size(), 1U);
    EXPECT_TRUE(model.talker_of(Endpoint{LISTENER, 0}) == (std::optional<Endpoint>{Endpoint{TALKER, 1}}));
    (void)model.observe(ConnectionRemovedEvent{.listener_entity_id = LISTENER, .listener_unique_id = 0});
    EXPECT_EQ(model.observe(added(0, 2)).messages.size(), 1U);
    EXPECT_EQ(model.refused_connections(), 1U);
}

TEST_MAIN(statusbar_widget_bridge, connection_model_test)
