// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/widget_bridge/connection_model.hpp"

#include "statusbar/atdecc/atdecc_acmp_types.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/avtp/avtp_stream_format.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/widget_bridge/widget_json.hpp"

#include <algorithm>
#include <format>
#include <utility>
#include <variant>

namespace statusbar::widget_bridge {

using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::atdecc_tools;
using ieee::Eui64;

namespace {

// IEC 61883-6 AM824 stream formats (IEEE 1722.1-2021 7.3.2): octet 0 the
// subtype (0x00), octet 1 sf and fmt (0xA0), octet 3 dbs, octet 4 b, nb, ut
// and sc, octet 6 label_mbla_cnt.
constexpr std::uint64_t AM824_UT_BIT = 0x0000'0000'2000'0000ULL;
constexpr std::uint64_t AM824_DBS_MASK = 0x0000'00FF'0000'0000ULL;
constexpr std::uint64_t AM824_MBLA_MASK = 0x0000'0000'0000'FF00ULL;

[[nodiscard]] auto is_am824(std::uint64_t const format) noexcept -> bool
{
    return ((format >> 48) & 0xFFFFU) == 0x00A0U;
}

[[nodiscard]] auto am824_dbs(std::uint64_t const format) noexcept -> std::uint64_t
{
    return (format & AM824_DBS_MASK) >> 32;
}

/// An AM824 entry with ut set takes the same format with from one to dbs
/// channels (dbs and the multi-bit linear audio count lower); one with ut
/// clear takes itself. A wanted format never has ut set.
[[nodiscard]] auto am824_covers(std::uint64_t const listed, std::uint64_t const wanted) noexcept -> bool
{
    if ((listed & AM824_UT_BIT) == 0) {
        return listed == wanted;
    }
    constexpr std::uint64_t apart = AM824_UT_BIT | AM824_DBS_MASK | AM824_MBLA_MASK;
    std::uint64_t const channels = am824_dbs(wanted);
    return ((wanted & AM824_UT_BIT) == 0) && ((listed & ~apart) == (wanted & ~apart)) && (channels >= 1) &&
        (channels <= am824_dbs(listed));
}

auto find_stream(std::vector<StreamEnd> const& streams, std::uint16_t const uid) -> StreamEnd const*
{
    auto const it = std::ranges::find(streams, uid, &StreamEnd::uid);
    return it == streams.end() ? nullptr : &*it;
}

auto stream_end_of(std::uint16_t const index, DescriptorStream const& d) -> StreamEnd
{
    StreamEnd s{
        .uid = index,
        .name = std::string{d.object_name.as_string_view()},
        .format = d.current_format.to_uint64(),
        .formats = {},
        .kind = stream_kind_of(d.current_format.to_uint64())};
    std::ranges::transform(d.used_stream_formats(), std::back_inserter(s.formats), [](Eui64 const& f) { return f.to_uint64(); });
    return s;
}

void add_stream(EntityStreams& out, RawDescriptor const& raw)
{
    if ((raw.type != DESCRIPTOR_STREAM_INPUT) && (raw.type != DESCRIPTOR_STREAM_OUTPUT)) {
        return;
    }
    auto const d = load_stream_descriptor(make_const_span(raw.data));
    if (d.has_value()) {
        auto& list = raw.type == DESCRIPTOR_STREAM_INPUT ? out.inputs : out.outputs;
        list.push_back(stream_end_of(raw.index, *d));
    }
}

auto connect_action(Endpoint const& talker, Endpoint const& listener) -> ControllerAction
{
    return ControllerAction{
        .kind = ControllerActionKind::ConnectStream,
        .request = StreamRequest{
            .talker_entity_id = talker.entity,
            .talker_unique_id = talker.uid,
            .listener_entity_id = listener.entity,
            .listener_unique_id = listener.uid}};
}

auto disconnect_action(Endpoint const& talker, Endpoint const& listener) -> ControllerAction
{
    ControllerAction action = connect_action(talker, listener);
    action.kind = ControllerActionKind::DisconnectStream;
    return action;
}

/// SET_STREAM_FORMAT of the listener input @p listener to @p format.
auto set_format_action(Endpoint const& listener, std::uint64_t const format) -> ControllerAction
{
    return ControllerAction{
        .kind = ControllerActionKind::SetStreamFormat,
        .request = StreamRequest{
            .talker_entity_id = listener.entity,
            .desc_type = DESCRIPTOR_STREAM_INPUT,
            .desc_index = listener.uid,
            .stream_format = format}};
}

auto refused(ConnectionRequest const& request, std::string_view const why) -> ModelOutput
{
    return ModelOutput{
        .messages = {Outbound{.slot = request.slot, .message = message_result(request.req, false, why)}}, .actions = {}};
}

auto broadcast_one(std::string message) -> ModelOutput
{
    return ModelOutput{.messages = {Outbound{.slot = std::nullopt, .message = std::move(message)}}, .actions = {}};
}

/// The ACMP messages that answer, or time out, a CONNECT_RX or DISCONNECT_RX.
[[nodiscard]] auto is_rx_connection_type(std::uint8_t const message_type) noexcept -> bool
{
    return (message_type == ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE) || (message_type == ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE) ||
        (message_type == ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND) || (message_type == ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND);
}

auto stream_messages(Eui64 const& entity, EntityStreams const& streams) -> std::vector<std::string>
{
    std::vector<std::string> out;
    for (auto const& in : streams.inputs) {
        out.push_back(message_stream(entity, true, in));
    }
    for (auto const& o : streams.outputs) {
        out.push_back(message_stream(entity, false, o));
    }
    return out;
}

void begin_message(JsonWriter& w, std::string_view const op)
{
    w.begin_object();
    w.field("op", op);
}

/// One flat object {"op": @p op, ...what @p fill writes}.
template <typename Fill>
auto object_message(std::string_view const op, Fill&& fill) -> std::string
{
    std::string out;
    JsonWriter w{out};
    begin_message(w, op);
    std::forward<Fill>(fill)(w);
    w.end_object();
    return out;
}

void write_endpoint(JsonWriter& w, std::string_view const entity_key, std::string_view const uid_key, Endpoint const& end)
{
    w.field_hex64(entity_key, end.entity.to_uint64());
    w.field(uid_key, std::int64_t{end.uid});
}

void write_stream_fields(JsonWriter& w, Eui64 const& entity, bool const input, StreamEnd const& stream)
{
    w.field_hex64("entity", entity.to_uint64());
    w.field("dir", input ? "in" : "out");
    w.field("uid", std::int64_t{stream.uid});
    w.field("name", stream.name);
    w.field_hex64("format", stream.format);
    w.field("kind", stream_kind_name(stream.kind));
}

void write_stream_formats(JsonWriter& w, StreamEnd const& stream)
{
    w.begin_array("formats");
    for (std::uint64_t const f : stream.formats) {
        w.element(std::format("0x{:016x}", f));
    }
    w.end_array();
}

}  // namespace

// ---- formats ------------------------------------------------------------------

auto stream_kind_of(std::uint64_t const format) noexcept -> StreamKind
{
    auto const subtype = static_cast<std::uint8_t>(format >> 56);
    if ((subtype == avtp::AvtpSubtype::aaf) || is_am824(format)) {
        return StreamKind::audio;
    }
    return subtype == avtp::AvtpSubtype::crf ? StreamKind::clock : StreamKind::other;
}

auto stream_kind_name(StreamKind const kind) noexcept -> std::string_view
{
    switch (kind) {
        case StreamKind::audio:
            return "audio";
        case StreamKind::clock:
            return "clock";
        case StreamKind::other:
            break;
    }
    return "other";
}

auto format_covers(std::uint64_t const listed, std::uint64_t const wanted) noexcept -> bool
{
    if (is_am824(listed) && is_am824(wanted)) {
        return am824_covers(listed, wanted);
    }
    return avtp::stream_format_covers(listed, wanted);
}

auto stream_fit(StreamEnd const& talker_output, StreamEnd const& listener_input) -> Fit
{
    if (talker_output.kind != listener_input.kind) {
        return Fit::incompatible;
    }
    if (format_covers(listener_input.format, talker_output.format)) {
        return Fit::compatible;
    }
    bool const listed =
        std::ranges::any_of(listener_input.formats, [&](std::uint64_t const f) { return format_covers(f, talker_output.format); });
    return listed ? Fit::needs_listener_format : Fit::incompatible;
}

auto streams_of(std::vector<RawDescriptor> const& raws) -> EntityStreams
{
    EntityStreams out;
    for (auto const& raw : raws) {
        add_stream(out, raw);
    }
    std::ranges::sort(out.inputs, {}, &StreamEnd::uid);
    std::ranges::sort(out.outputs, {}, &StreamEnd::uid);
    return out;
}

// ---- the model ----------------------------------------------------------------

auto ConnectionModel::knows(Eui64 const& entity) const -> bool
{
    return streams_.contains(entity);
}

auto ConnectionModel::entity_ids() const -> std::vector<Eui64>
{
    std::vector<Eui64> out;
    for (auto const& [id, s] : streams_) {
        out.push_back(id);
    }
    return out;
}

auto ConnectionModel::streams(Eui64 const& entity) const -> EntityStreams const*
{
    auto const it = streams_.find(entity);
    return it == streams_.end() ? nullptr : &it->second;
}

auto ConnectionModel::add_entity(Eui64 const& entity, EntityStreams streams) -> std::vector<std::string>
{
    auto const& kept = (streams_[entity] = std::move(streams));
    return stream_messages(entity, kept);
}

void ConnectionModel::remove_entity(Eui64 const& entity)
{
    streams_.erase(entity);
    std::erase_if(connections_, [&](auto const& kv) { return kv.first.entity == entity; });
    std::erase_if(pending_, [&](auto const& kv) { return kv.first.entity == entity; });
}

auto ConnectionModel::replay() const -> std::vector<std::string>
{
    std::vector<std::string> out;
    for (auto const& [entity, s] : streams_) {
        std::ranges::move(stream_messages(entity, s), std::back_inserter(out));
    }
    for (auto const& [listener, talker] : connections_) {
        out.push_back(message_connection(talker, listener));
    }
    return out;
}

auto ConnectionModel::talker_of(Endpoint const& listener) const -> std::optional<Endpoint>
{
    auto const it = connections_.find(listener);
    return it == connections_.end() ? std::nullopt : std::optional<Endpoint>{it->second};
}

auto ConnectionModel::find_input(Endpoint const& listener) const -> StreamEnd const*
{
    auto const* const s = streams(listener.entity);
    return s == nullptr ? nullptr : find_stream(s->inputs, listener.uid);
}

auto ConnectionModel::find_output(Endpoint const& talker) const -> StreamEnd const*
{
    auto const* const s = streams(talker.entity);
    return s == nullptr ? nullptr : find_stream(s->outputs, talker.uid);
}

// ---- requests -----------------------------------------------------------------

auto ConnectionModel::refusal(ConnectionRequest const& request) const -> std::optional<std::string>
{
    if (busy(request.listener)) {
        return "a request for this input is already running";
    }
    auto const* const input = find_input(request.listener);
    auto const* const output = find_output(request.talker);
    if ((input == nullptr) || (output == nullptr)) {
        return "no such talker output or listener input";
    }
    if (stream_fit(*output, *input) == Fit::incompatible) {
        return "the listener input takes no format of this talker output";
    }
    return std::nullopt;
}

auto ConnectionModel::connect(ConnectionRequest const& request) -> ModelOutput
{
    if (auto const why = refusal(request)) {
        return refused(request, *why);
    }
    return start_connect(request, stream_fit(*find_output(request.talker), *find_input(request.listener)));
}

auto ConnectionModel::start_connect(ConnectionRequest const& request, Fit const fit) -> ModelOutput
{
    bool const set_format_first = fit == Fit::needs_listener_format;
    pending_[request.listener] = Pending{
        .slot = request.slot,
        .req = request.req,
        .talker = request.talker,
        .step = set_format_first ? Step::set_format : Step::connect};
    ModelOutput out{};
    out.actions.push_back(
        set_format_first ? set_format_action(request.listener, find_output(request.talker)->format)
                         : connect_action(request.talker, request.listener));
    return out;
}

auto ConnectionModel::disconnect(ConnectionRequest const& request) -> ModelOutput
{
    auto const talker = talker_of(request.listener);
    if (busy(request.listener)) {
        return refused(request, "a request for this input is already running");
    }
    if (!talker.has_value()) {
        return refused(request, "the listener input is not connected");
    }
    pending_[request.listener] = Pending{.slot = request.slot, .req = request.req, .talker = *talker, .step = Step::disconnect};
    return ModelOutput{.messages = {}, .actions = {disconnect_action(*talker, request.listener)}};
}

// ---- what the controller saw --------------------------------------------------

auto ConnectionModel::observe(ControllerEvent const& event) -> ModelOutput
{
    if (auto const* added = std::get_if<ConnectionAddedEvent>(&event)) {
        auto const& c = added->connection;
        return on_added({c.talker_entity_id, c.talker_unique_id}, {c.listener_entity_id, c.listener_unique_id});
    }
    if (auto const* removed = std::get_if<ConnectionRemovedEvent>(&event)) {
        return on_removed({removed->listener_entity_id, removed->listener_unique_id});
    }
    if (auto const* rx = std::get_if<RxStateEvent>(&event);
        (rx != nullptr) && (rx->status == ACMP_STATUS_SUCCESS) && (!rx->connected)) {
        return on_removed({rx->listener_entity_id, rx->listener_unique_id});
    }
    if (auto const* done = std::get_if<AcmpCommandCompletedEvent>(&event)) {
        return on_acmp_done(*done);
    }
    auto const* completed = std::get_if<CommandCompletedEvent>(&event);
    return (completed != nullptr) && (completed->command_type == AEM_COMMAND_SET_STREAM_FORMAT) ? on_format_done(*completed)
                                                                                                : ModelOutput{};
}

auto ConnectionModel::on_added(Endpoint const& talker, Endpoint const& listener) -> ModelOutput
{
    auto const it = connections_.find(listener);
    if ((it != connections_.end()) && (it->second == talker)) {
        return {};
    }
    if ((it == connections_.end()) && (connections_.size() >= max_connections_)) {
        ++refused_connections_;
        return {};
    }
    connections_[listener] = talker;
    return broadcast_one(message_connection(talker, listener));
}

auto ConnectionModel::on_removed(Endpoint const& listener) -> ModelOutput
{
    if (connections_.erase(listener) == 0) {
        return {};
    }
    return broadcast_one(message_unconnected(listener));
}

auto ConnectionModel::on_acmp_done(AcmpCommandCompletedEvent const& done) -> ModelOutput
{
    Endpoint const listener{done.listener_entity_id, done.listener_unique_id};
    auto const it = pending_.find(listener);
    if ((!is_rx_connection_type(done.message_type)) || (it == pending_.end()) || (it->second.step == Step::set_format)) {
        return {};
    }
    std::string const why = done.timed_out ? std::string{"no answer"} : std::string{acmp_status_name(done.status)};
    return finish(listener, done.ok(), done.ok() ? std::string_view{"done"} : std::string_view{why});
}

auto ConnectionModel::on_format_done(CommandCompletedEvent const& done) -> ModelOutput
{
    // A SET_STREAM_FORMAT answer names its stream; a lost one names
    // nothing, and is the one this model awaits from that entity.
    auto const it = std::ranges::find_if(
        pending_, [&](auto const& kv) { return (kv.first.entity == done.entity_id) && (kv.second.step == Step::set_format); });
    if (it == pending_.end()) {
        return {};
    }
    Endpoint const listener = it->first;
    if (!done.ok()) {
        return finish(listener, false, "the listener refused the format");
    }
    it->second.step = Step::connect;
    return ModelOutput{.messages = {}, .actions = {connect_action(it->second.talker, listener)}};
}

auto ConnectionModel::finish(Endpoint const& listener, bool const ok, std::string_view const text) -> ModelOutput
{
    auto const it = pending_.find(listener);
    if (it == pending_.end()) {
        return {};
    }
    Outbound reply{.slot = it->second.slot, .message = message_result(it->second.req, ok, text)};
    pending_.erase(it);
    return ModelOutput{.messages = {std::move(reply)}, .actions = {}};
}

// ---- messages -----------------------------------------------------------------

auto message_stream(Eui64 const& entity, bool const input, StreamEnd const& stream) -> std::string
{
    return object_message("stream", [&](JsonWriter& w) {
        write_stream_fields(w, entity, input, stream);
        write_stream_formats(w, stream);
    });
}

auto message_connection(Endpoint const& talker, Endpoint const& listener) -> std::string
{
    return object_message("connection", [&](JsonWriter& w) {
        write_endpoint(w, "talker", "t_uid", talker);
        write_endpoint(w, "listener", "l_uid", listener);
    });
}

auto message_unconnected(Endpoint const& listener) -> std::string
{
    return object_message("unconnected", [&](JsonWriter& w) { write_endpoint(w, "listener", "l_uid", listener); });
}

auto message_result(std::string_view const req, bool const ok, std::string_view const text) -> std::string
{
    return object_message("result", [&](JsonWriter& w) {
        w.field("req", req);
        w.field("ok", ok);
        w.field("text", text);
    });
}

}  // namespace statusbar::widget_bridge
