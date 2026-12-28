// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/widget_bridge/widget_bridge.hpp"

#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/nanoavb/nanoavb_aem_symbols.hpp"
#include "statusbar/widget_bridge/widget_json.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <expected>
#include <format>
#include <utility>

#include <netinet/in.h>
#include <sys/socket.h>

namespace statusbar::widget_bridge {

using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::atdecc_tools;
using ieee::Eui64;

namespace {

/// Whether a new IPv6 socket here also takes IPv4 connections. False where
/// IPv6 sockets cannot be made at all.
auto ipv6_socket_takes_ipv4() -> bool
{
    int const fd = ::socket(AF_INET6, SOCK_STREAM, 0);
    int v6only = 1;
    socklen_t len = sizeof(v6only);
    bool const asked = (fd >= 0) && (::getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, &len) == 0);
    if (fd >= 0) {
        ::close(fd);
    }
    return asked && (v6only == 0);
}

/// An action of @p kind on descriptor @p desc_index of @p entity_id.
auto action_on(ControllerActionKind const kind, Eui64 const& entity_id, std::uint16_t const desc_index) -> ControllerAction
{
    ControllerAction action{};
    action.kind = kind;
    action.request.talker_entity_id = entity_id;
    action.request.desc_index = desc_index;
    return action;
}

}  // namespace

auto all_interfaces_address(std::uint16_t const port) -> net::SocketAddress
{
    return ipv6_socket_takes_ipv4() ? net::SocketAddress::ipv6_any(port) : net::SocketAddress::ipv4_any(port);
}

auto EntityWidgets::find(std::uint16_t control_index) -> WidgetSpec*
{
    for (auto& w : widgets) {
        if ((!w.is_selector) && (!w.is_matrix) && (w.control_index == control_index)) {
            return &w;
        }
    }
    return nullptr;
}

auto EntityWidgets::find_selector(std::uint16_t selector_index) -> WidgetSpec*
{
    for (auto& w : widgets) {
        if (w.is_selector && (w.control_index == selector_index)) {
            return &w;
        }
    }
    return nullptr;
}

auto EntityWidgets::find_matrix(std::uint16_t matrix_index) -> WidgetSpec*
{
    for (auto& w : widgets) {
        if (w.is_matrix && (w.control_index == matrix_index)) {
            return &w;
        }
    }
    return nullptr;
}

auto WidgetBridge::create(std::unique_ptr<ControllerService> service, WidgetBridgeConfig config)
    -> StatusValue<std::unique_ptr<WidgetBridge>>
{
    auto bridge = std::make_unique<WidgetBridge>(std::move(service), std::move(config));
    if (!bridge->open_status()) {
        return forward_failure(bridge->open_status());
    }
    return bridge;
}

WidgetBridge::WidgetBridge(std::unique_ptr<ControllerService> service, WidgetBridgeConfig config)
    : ctrl_{std::move(service), config.controller_limits}
    , limits_{config.bridge_limits}
    , connections_{config.bridge_limits.connections}
    , http_{config.bind, config.limits, config.site}
    , ws_path_{std::move(config.ws_path)}
    , labels_{config.labels}  // 10 bytes covers the largest server frame header (unmasked, 64-bit
    // length); a little extra slack costs one short frame, never a wedge.
    , max_ws_payload_{config.limits.max_response_head > 16 ? config.limits.max_response_head - 16 : 0}
{
    bool const routed = http_.add_ws_route(ws_path_, *this);
    opened_ = routed ? http_.open_status() : Status{failure(std::errc::invalid_argument)};
    // Read each new listener's inputs at discovery (GET_RX_STATE), so its
    // connections are known before any controller changes them.
    ctrl_.set_auto_probe_rx_state(true);
}

auto WidgetBridge::valid() const -> bool
{
    return opened_.has_value();
}

// ---- pump -------------------------------------------------------------------

void WidgetBridge::pump(std::int64_t now_ns)
{
    for (auto const& event : ctrl_.drain_events()) {
        observe_connections(event, now_ns);
        handle_event(event, now_ns);
    }
    reconcile_entities(now_ns);
    pump_control_sweeps(now_ns);
    pump_live_state(now_ns);
    pump_connections();
    flush_outboxes();
}

// ---- stream connections -----------------------------------------------------

void WidgetBridge::observe_connections(ControllerEvent const& event, std::int64_t now_ns)
{
    carry_out(connections_.observe(event), now_ns);
}

void WidgetBridge::pump_connections()
{
    sync_connection_entities();
    replay_connections();
}

void WidgetBridge::sync_connection_entities()
{
    for (auto const& [id, entity] : entities_) {
        if (!connections_.knows(id)) {
            for (auto const& message : connections_.add_entity(id, streams_of(ctrl_.cached_descriptors(id)))) {
                broadcast(message);
            }
        }
    }
    for (auto const& id : connections_.entity_ids()) {
        if (!entities_.contains(id)) {
            connections_.remove_entity(id);
        }
    }
}

void WidgetBridge::replay_connections()
{
    for (auto& [slot, client] : clients_) {
        if (!client.connections_replayed) {
            client.connections_replayed = true;
            for (auto& message : connections_.replay()) {
                push_to(client, std::move(message));
            }
        }
    }
}

void WidgetBridge::carry_out(ModelOutput const& output, std::int64_t now_ns)
{
    for (auto const& out : output.messages) {
        if (out.slot.has_value()) {
            send_to(*out.slot, out.message);
        } else {
            broadcast(out.message);
        }
    }
    for (auto const& action : output.actions) {
        ctrl_.dispatch(action, now_ns);
    }
}

namespace {

/// The stream a message names by the entity at @p entity_key and the
/// unique id at @p uid_key; nothing when either is missing or the unique id
/// is not a whole number from 0 to MOST_CLIENT_INDEX.
auto endpoint_of(JsonMessage const& msg, std::string_view entity_key, std::string_view uid_key) -> std::optional<Endpoint>
{
    auto const entity = msg.hex64_of(entity_key);
    auto const uid = msg.whole_of(uid_key, 0, MOST_CLIENT_INDEX);
    if ((!entity.has_value()) || (!uid.has_value())) {
        return std::nullopt;
    }
    return Endpoint{Eui64{}.from_uint64(*entity), std::uint16_t(*uid)};
}

}  // namespace

auto WidgetBridge::connection_request(std::size_t slot, JsonMessage const& msg) -> std::optional<ConnectionRequest>
{
    auto const listener = endpoint_of(msg, "listener", "l_uid");
    // A request may leave the talker's stream out, and then it is stream 0.
    auto const talker_uid =
        (msg.find("t_uid") == nullptr) ? std::optional<std::int64_t>{0} : msg.whole_of("t_uid", 0, MOST_CLIENT_INDEX);
    if ((!listener.has_value()) || (!talker_uid.has_value())) {
        return std::nullopt;
    }
    return ConnectionRequest{
        .slot = slot,
        .req = std::string{msg.string_of("req").value_or("")},
        .talker = Endpoint{Eui64{}.from_uint64(msg.hex64_of("talker").value_or(0)), std::uint16_t(*talker_uid)},
        .listener = *listener};
}

auto WidgetBridge::handle_connection_op(std::size_t slot, JsonMessage const& msg) -> bool
{
    auto const op = msg.string_of("op").value_or("");
    if ((op != "connect") && (op != "disconnect")) {
        return false;
    }
    auto const request = connection_request(slot, msg);
    if (!request.has_value()) {
        send_to(slot, message_result(msg.string_of("req").value_or(""), false, "incomplete request"));
    } else {
        carry_out(op == "connect" ? connections_.connect(*request) : connections_.disconnect(*request), 0);
    }
    return true;
}

void WidgetBridge::refresh_entity_values(std::int64_t now_ns)
{
    for (auto& [entity_id, entity] : entities_) {
        for (auto& w : entity.widgets) {
            if (w.is_matrix) {
                w.grid_next_row = 0;
                w.grid_loaded = false;
                request_matrix_chunk(entity_id, w, now_ns);
            } else if (w.is_selector) {
                ControllerAction action{};
                action.kind = ControllerActionKind::GetSignalSelector;
                action.request.talker_entity_id = entity_id;
                action.request.desc_index = w.control_index;
                ctrl_.dispatch(action, now_ns);
            }
        }
        start_control_sweep(entity);
    }
}

void WidgetBridge::start_control_sweep(EntityWidgets& entity)
{
    entity.sweep_queue.clear();
    entity.sweep_in_flight = -1;
    entity.sweep_retries = 0;
    for (auto const& w : entity.widgets) {
        if (w.is_selector || w.is_matrix) {
            continue;  // selectors and matrices have their own reads
        }
        auto const kind = w.projection.kind;
        if ((kind == WidgetKind::text) || (kind == WidgetKind::opaque)) {
            continue;  // no value decoder for these in v1
        }
        entity.sweep_queue.push_back(w.control_index);
    }
}

void WidgetBridge::pump_control_sweeps(std::int64_t now_ns)
{
    for (auto& [entity_id, entity] : entities_) {
        if ((entity.sweep_in_flight >= 0) || entity.sweep_queue.empty()) {
            continue;
        }
        entity.sweep_in_flight = entity.sweep_queue.front();
        entity.sweep_queue.pop_front();
        ctrl_.dispatch(action_on(ControllerActionKind::GetControl, entity_id, std::uint16_t(entity.sweep_in_flight)), now_ns);
    }
}

void WidgetBridge::handle_event(ControllerEvent const& event, std::int64_t now_ns)
{
    route_event(event, now_ns);
    follow_control_knowledge(event, now_ns);
    follow_clock_sources(event, now_ns);
}

void WidgetBridge::follow_control_knowledge(ControllerEvent const& event, std::int64_t const now_ns)
{
    if (auto const* completed = std::get_if<CommandCompletedEvent>(&event)) {
        if ((completed->command_type == AEM_COMMAND_READ_DESCRIPTOR) && completed->ok()) {
            handle_control_descriptor_response(completed->entity_id, completed->response);
        }
    }
    if (auto const* unsolicited = std::get_if<UnsolicitedEvent>(&event)) {
        bool const of_a_control =
            (unsolicited->command_type == AEM_COMMAND_SET_CONTROL) || (unsolicited->command_type == AEM_COMMAND_GET_CONTROL);
        if (of_a_control && (unsolicited->aem_status == AEM_STATUS_SUCCESS)) {
            reread_unknown_control(unsolicited->entity_id, unsolicited->response, now_ns);
        }
    }
}

void WidgetBridge::route_event(ControllerEvent const& event, std::int64_t now_ns)
{
    if (auto const* reached = std::get_if<LimitReachedEvent>(&event)) {
        fprintf(stderr, "[bridge] %s\n", to_string(*reached).c_str());
        return;
    }
    if (auto const* completed = std::get_if<CommandCompletedEvent>(&event)) {
        route_completed(*completed, now_ns);
        return;
    }
    if (auto const* unsolicited = std::get_if<UnsolicitedEvent>(&event)) {
        route_unsolicited(*unsolicited, now_ns);
        return;
    }
}

auto WidgetBridge::route_state_answer(CommandCompletedEvent const& completed) -> bool
{
    if (completed.command_type == AEM_COMMAND_GET_AVB_INFO) {
        if (completed.ok()) {
            handle_avb_info_response(completed.entity_id, completed.response);
        }
        return true;
    }
    if (completed.command_type == AEM_COMMAND_READ_DESCRIPTOR) {
        if (completed.ok()) {
            handle_interface_descriptor_response(completed.entity_id, completed.response);
        }
        return true;
    }
    if ((completed.command_type == AEM_COMMAND_GET_SIGNAL_SELECTOR) ||
        (completed.command_type == AEM_COMMAND_SET_SIGNAL_SELECTOR)) {
        if (completed.ok()) {
            handle_selector_response(completed.entity_id, completed.response);
        }
        return true;
    }
    if ((completed.command_type == AEM_COMMAND_GET_MATRIX) || (completed.command_type == AEM_COMMAND_SET_MATRIX)) {
        if (completed.ok()) {
            handle_matrix_response(completed.entity_id, completed.response, completed.command_type == AEM_COMMAND_GET_MATRIX);
        }
        return true;
    }
    return false;
}

void WidgetBridge::route_completed(CommandCompletedEvent const& completed, std::int64_t now_ns)
{
    if (route_state_answer(completed)) {
        return;
    }
    if ((completed.command_type == AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION) && completed.ok()) {
        reread_after_registration(completed.entity_id, now_ns);
        return;
    }
    if ((completed.command_type == AEM_COMMAND_SET_NAME) && completed.ok()) {
        handle_name_response(completed.entity_id, completed.response);
        return;
    }
    if ((completed.command_type != AEM_COMMAND_GET_CONTROL) && (completed.command_type != AEM_COMMAND_SET_CONTROL)) {
        return;
    }
    if (completed.command_type == AEM_COMMAND_GET_CONTROL) {
        follow_sweep(completed);
    }
    route_control_answer(completed);
}

void WidgetBridge::reread_after_registration(Eui64 const& entity_id, std::int64_t const now_ns)
{
    // Registration confirmed: every later change arrives as an
    // unsolicited push, so grids re-read NOW form a consistent
    // snapshot. (The build-time load can race a freshly started
    // entity that is still applying its own initial state — seen
    // live against the proxy mid-dump.)
    auto const entity_it = entities_.find(entity_id);
    if (entity_it != entities_.end()) {
        for (auto& w : entity_it->second.widgets) {
            if (w.is_matrix) {
                w.grid_next_row = 0;
                w.grid_loaded = false;
                request_matrix_chunk(entity_id, w, now_ns);
            }
        }
        // ...and sweep every control's live value the same way.
        start_control_sweep(entity_it->second);
        // ...and read each AVB interface's live gPTP state, plus
        // the descriptor itself: a proxy mirrors its gPTP port
        // fields in after it starts advertising, so the crawl's
        // copy may be the pre-mirror one.
        for (auto& iface : entity_it->second.interfaces) {
            request_avb_info(entity_id, iface, now_ns);
            request_interface_descriptor(entity_id, iface, now_ns);
        }
    }
}

void WidgetBridge::follow_sweep(CommandCompletedEvent const& completed)
{
    // Sweep bookkeeping. A successful response names its control
    // in the payload header; a failure names nothing, so with one
    // in flight the awaited index is retried (bounded) or dropped.
    auto const entity_it = entities_.find(completed.entity_id);
    if ((entity_it != entities_.end()) && (entity_it->second.sweep_in_flight >= 0)) {
        auto& entity = entity_it->second;
        if (completed.ok() && (completed.response.size() >= AemControlPayloadHeader::LENGTH)) {
            AemControlPayloadHeader hdr{};
            span_load(hdr, make_const_span(completed.response).first(AemControlPayloadHeader::LENGTH));
            if (hdr.descriptor_index.get() == std::uint16_t(entity.sweep_in_flight)) {
                entity.sweep_in_flight = -1;
                entity.sweep_retries = 0;
            }
        } else if (!completed.ok()) {
            ++entity.sweep_retries;
            if (entity.sweep_retries >= 3) {
                entity.sweep_in_flight = -1;  // give this control up
                entity.sweep_retries = 0;
            } else {
                entity.sweep_queue.push_front(std::uint16_t(entity.sweep_in_flight));
                entity.sweep_in_flight = -1;
            }
        }
    }
}

void WidgetBridge::route_control_answer(CommandCompletedEvent const& completed)
{
    if (completed.ok()) {
        handle_control_response(
            completed.entity_id,
            completed.aem_status,
            completed.response,
            completed.command_type == AEM_COMMAND_GET_CONTROL ? ValueSource::get_result : ValueSource::set_echo);
    } else {
        // A refused or lost SET/GET: tell the clients which control so a
        // widget can snap back to its confirmed state.
        std::int64_t control_index = -1;
        if (completed.response.size() >= AemControlPayloadHeader::LENGTH) {
            AemControlPayloadHeader hdr{};
            span_load(hdr, make_const_span(completed.response).first(AemControlPayloadHeader::LENGTH));
            control_index = hdr.descriptor_index.get();
            // The error is the answer a client refresh gets.
            auto const entity_it = entities_.find(completed.entity_id);
            if (entity_it != entities_.end()) {
                if (auto* const spec = entity_it->second.find(hdr.descriptor_index.get()); spec != nullptr) {
                    spec->refresh_pending = false;
                }
            }
        }
        char const* const reason = completed.delivery == atdecc::AemCommandDelivery::Responded ? "rejected" : "unreachable";
        broadcast(message_error(reason, completed.entity_id, control_index));
    }
}

void WidgetBridge::route_unsolicited(UnsolicitedEvent const& unsolicited, std::int64_t const now_ns)
{
    // A control's value changed at the entity. IEEE 1722.1-2021 7.5.2: the notification is a
    // SET_CONTROL response, and "If the object, such as a CONTROL, is read only then the GET version
    // of the response is sent": a reading the entity measures comes as GET_CONTROL. The two carry
    // the control and its values alike.
    bool const control_changed =
        (unsolicited.command_type == AEM_COMMAND_SET_CONTROL) || (unsolicited.command_type == AEM_COMMAND_GET_CONTROL);
    if (control_changed && (unsolicited.aem_status == AEM_STATUS_SUCCESS)) {
        handle_control_response(unsolicited.entity_id, unsolicited.aem_status, unsolicited.response, ValueSource::unsolicited);
    }
    if ((unsolicited.command_type == AEM_COMMAND_SET_SIGNAL_SELECTOR) && (unsolicited.aem_status == AEM_STATUS_SUCCESS)) {
        handle_selector_response(unsolicited.entity_id, unsolicited.response);
    }
    if ((unsolicited.command_type == AEM_COMMAND_SET_MATRIX) && (unsolicited.aem_status == AEM_STATUS_SUCCESS)) {
        handle_matrix_response(unsolicited.entity_id, unsolicited.response, false);
    }
    if ((unsolicited.command_type == AEM_COMMAND_SET_NAME) && (unsolicited.aem_status == AEM_STATUS_SUCCESS)) {
        handle_name_response(unsolicited.entity_id, unsolicited.response);
    }
    if ((unsolicited.command_type == AEM_COMMAND_GET_AVB_INFO) && (unsolicited.aem_status == AEM_STATUS_SUCCESS)) {
        handle_avb_info_response(unsolicited.entity_id, unsolicited.response);
        // An entity that pushes its AVB info may have changed the
        // descriptor's gPTP fields with it (the proxies do, when their
        // mirror reads the device): re-read it.
        auto const entity_it = entities_.find(unsolicited.entity_id);
        if ((entity_it != entities_.end()) && (unsolicited.response.size() >= AemAvbInfoPayload::LENGTH)) {
            AemAvbInfoPayload p{};
            span_load(p, make_const_span(unsolicited.response).first(AemAvbInfoPayload::LENGTH));
            auto const index = p.descriptor_index.get();
            for (auto const& iface : entity_it->second.interfaces) {
                if (iface.index == index) {
                    request_interface_descriptor(unsolicited.entity_id, iface, now_ns);
                }
            }
        }
    }
}

namespace {

/// The CONTROL a GET_CONTROL or SET_CONTROL body is of; nullopt for a body
/// that is too short or of another descriptor type.
auto control_of(std::span<std::uint8_t const> const response) -> std::optional<std::uint16_t>
{
    if (response.size() < AemControlPayloadHeader::LENGTH) {
        return std::nullopt;
    }
    AemControlPayloadHeader hdr{};
    span_load(hdr, response.first(AemControlPayloadHeader::LENGTH));
    return hdr.descriptor_type.get() == DESCRIPTOR_CONTROL ? std::optional{hdr.descriptor_index.get()} : std::nullopt;
}

}  // namespace

void WidgetBridge::handle_control_response(
    Eui64 const& entity_id, std::uint8_t aem_status, std::span<std::uint8_t const> response, ValueSource source)
{
    (void)aem_status;
    auto const index = control_of(response);
    auto* const spec = index.has_value() ? widget_of_control(entity_id, *index) : nullptr;
    if (spec == nullptr) {
        return;
    }
    auto const values = decode_control_values(spec->descriptor, response.subspan(AemControlPayloadHeader::LENGTH));
    if (values.has_value()) {
        take_control_values(entity_id, *spec, *values, source);
    }
}

void WidgetBridge::take_control_values(
    Eui64 const& entity_id, WidgetSpec& spec, std::vector<double> const& values, ValueSource const source)
{
    // The sweep and unsolicited streams would otherwise flood clients
    // with values they already hold; a SET's confirmation never
    // suppresses (the setter deserves the echo even when nothing moved),
    // and neither does the GET result a client asked for by name — a
    // refresh that answers with silence is indistinguishable from one
    // that was lost.
    bool const requested = (source == ValueSource::get_result) && spec.refresh_pending;
    if (source == ValueSource::get_result) {
        spec.refresh_pending = false;
    }
    if ((source != ValueSource::set_echo) && (!requested) && (spec.projection.current == values)) {
        return;
    }
    spec.projection.current = values;
    broadcast_scoped(entity_id, spec, message_value(entity_id, spec));
}

auto WidgetBridge::widget_of_control(Eui64 const& entity_id, std::uint16_t const control_index) -> WidgetSpec*
{
    auto const entity_it = entities_.find(entity_id);
    return entity_it == entities_.end() ? nullptr : entity_it->second.find(control_index);
}

void WidgetBridge::request_control_descriptor(Eui64 const& entity_id, std::uint16_t const control_index, std::int64_t const now_ns)
{
    ControllerAction action{};
    action.kind = ControllerActionKind::ReadDescriptor;
    action.request.talker_entity_id = entity_id;
    action.request.desc_type = DESCRIPTOR_CONTROL;
    action.request.desc_index = control_index;
    ctrl_.dispatch(action, now_ns);
}

void WidgetBridge::reread_unknown_control(Eui64 const& entity_id, std::span<std::uint8_t const> response, std::int64_t const now_ns)
{
    auto const index = control_of(response);
    auto* const spec = index.has_value() ? widget_of_control(entity_id, *index) : nullptr;
    if ((spec == nullptr) || (!spec->projection.unknown)) {
        return;
    }
    if (spec->descriptor_asked_ns.has_value() && ((now_ns - *spec->descriptor_asked_ns) < UNKNOWN_REREAD_NS)) {
        return;
    }
    spec->descriptor_asked_ns = now_ns;
    request_control_descriptor(entity_id, spec->control_index, now_ns);
}

void WidgetBridge::handle_control_descriptor_response(Eui64 const& entity_id, std::span<std::uint8_t const> response)
{
    // AemReadDescriptorResponsePayload header, then the descriptor, which
    // names its own type and index.
    if (response.size() < (AemReadDescriptorResponsePayload::LENGTH + DescriptorControl::LENGTH)) {
        return;
    }
    DescriptorControl d{};
    span_load_padded(d, response.subspan(AemReadDescriptorResponsePayload::LENGTH));
    auto* const spec =
        d.descriptor_type.get() == DESCRIPTOR_CONTROL ? widget_of_control(entity_id, d.descriptor_index.get()) : nullptr;
    bool const unknown = unpack_control_value_type(d.control_value_type.get()).unknown;
    if ((spec != nullptr) && (spec->projection.unknown != unknown)) {
        // The bit alone: the values come by GET_CONTROL and its notifications,
        // and the rest of a descriptor does not change while an entity runs.
        spec->descriptor.control_value_type = d.control_value_type;
        spec->projection.unknown = unknown;
        spec->unknown_seen = true;
        broadcast_scoped(entity_id, *spec, message_value(entity_id, *spec));
    }
}

namespace {

/// The payload of a GET_SIGNAL_SELECTOR or SET_SIGNAL_SELECTOR body; nullopt
/// for a body that is too short or of another descriptor type.
auto selector_payload_of(std::span<std::uint8_t const> const response) -> std::optional<AemSignalSelectorPayload>
{
    // GET/SET_SIGNAL_SELECTOR responses and unsolicited notifications all
    // carry AemSignalSelectorPayload (reserved doublet may be absent).
    if (response.size() < (AemSignalSelectorPayload::LENGTH - 2)) {
        return std::nullopt;
    }
    AemSignalSelectorPayload payload{};
    span_load_padded(payload, response);
    return payload.descriptor_type.get() == DESCRIPTOR_SIGNAL_SELECTOR ? std::optional{payload} : std::nullopt;
}

/// The value of selector @p spec becomes the place of @p source in its
/// authored list; it has no value when the list does not hold the source.
void set_current_source(WidgetSpec& spec, SignalSource const& source)
{
    spec.projection.current.clear();
    for (std::size_t i = 0; i < spec.sources.size(); ++i) {
        if (spec.sources[i] == source) {
            spec.projection.current.push_back(double(i));
            break;
        }
    }
}

}  // namespace

void WidgetBridge::handle_selector_response(Eui64 const& entity_id, std::span<std::uint8_t const> response)
{
    auto const payload = selector_payload_of(response);
    if (!payload.has_value()) {
        return;
    }
    auto const entity_it = entities_.find(entity_id);
    if (entity_it == entities_.end()) {
        return;
    }
    auto* const spec = entity_it->second.find_selector(payload->descriptor_index.get());
    if (spec != nullptr) {
        set_current_source(*spec, payload->source);
        broadcast_scoped(entity_id, *spec, message_value(entity_id, *spec));
    }
}

void WidgetBridge::request_matrix_chunk(Eui64 const& entity_id, WidgetSpec& spec, std::int64_t now_ns)
{
    if (spec.grid_next_row >= spec.matrix_height) {
        spec.grid_loaded = true;
        return;
    }
    // Row-sliced region that fits the AECP payload budget (~450 bytes of
    // values after the two headers).
    auto const elem = control_value_element_size(spec.matrix_value_type);
    auto const rows_per_chunk =
        std::max<std::uint16_t>(1, std::uint16_t(450 / std::max<std::size_t>(1, std::size_t(spec.matrix_width) * elem)));
    auto const rows = std::min<std::uint16_t>(rows_per_chunk, std::uint16_t(spec.matrix_height - spec.grid_next_row));

    ControllerAction action{};
    action.kind = ControllerActionKind::GetMatrix;
    action.request.talker_entity_id = entity_id;
    action.request.desc_index = spec.control_index;
    auto push16 = [&](std::uint16_t v) {
        action.request.control_values.push_back(std::uint8_t(v >> 8));
        action.request.control_values.push_back(std::uint8_t(v & 0xFF));
    };
    push16(0);                   // column
    push16(spec.grid_next_row);  // row
    push16(spec.matrix_width);   // width
    push16(rows);                // height
    push16(0);                   // rep off, horizontal, count 0 = whole region
    push16(0);                   // item_offset
    ctrl_.dispatch(action, now_ns);
}

namespace {

/// Octets of the region header that follows the descriptor header in a
/// GET_MATRIX or SET_MATRIX body.
constexpr std::size_t MATRIX_REGION_HEADER = 12;

/// The MATRIX a GET_MATRIX or SET_MATRIX body is of; nullopt for a body too
/// short to hold its region header or of another descriptor type.
auto matrix_of(std::span<std::uint8_t const> const response) -> std::optional<std::uint16_t>
{
    // 4-byte descriptor header + 12-byte region header + values.
    if (response.size() < (AemControlPayloadHeader::LENGTH + MATRIX_REGION_HEADER)) {
        return std::nullopt;
    }
    AemControlPayloadHeader hdr{};
    span_load(hdr, response.first(AemControlPayloadHeader::LENGTH));
    return hdr.descriptor_type.get() == DESCRIPTOR_MATRIX ? std::optional{hdr.descriptor_index.get()} : std::nullopt;
}

/// The region header of a GET_MATRIX or SET_MATRIX body: the cells the
/// values that follow it are for, and the order they are walked in.
struct MatrixRegion
{
    std::uint16_t column;
    std::uint16_t row;
    std::uint16_t width;
    std::uint16_t height;
    std::uint16_t item_offset;
    bool rep;                 ///< the values repeat to fill the region
    std::uint16_t direction;  ///< 0 walks along rows, 1 along columns
    std::uint16_t count;      ///< values to take; 0 = the whole region
};

/// The region header at the start of @p region, which holds at least
/// MATRIX_REGION_HEADER octets.
auto matrix_region_of(std::span<std::uint8_t const> const region) -> MatrixRegion
{
    auto read16 = [&](std::size_t at) { return std::uint16_t((region[at] << 8) | region[at + 1]); };
    auto const rep_dir_count = read16(8);
    return MatrixRegion{
        .column = read16(0),
        .row = read16(2),
        .width = read16(4),
        .height = read16(6),
        .item_offset = read16(10),
        .rep = (rep_dir_count & 0x8000U) != 0,
        .direction = std::uint16_t((rep_dir_count >> 14) & 0x1U),
        .count = std::uint16_t(rep_dir_count & 0x3FFFU)};
}

/// Where cell @p i of @p region, counted in its walk order, sits in the
/// grid of a matrix @p matrix_width cells wide.
auto region_cell(MatrixRegion const& region, std::size_t const i, std::uint16_t const matrix_width) -> std::size_t
{
    std::uint16_t col;
    std::uint16_t r;
    if (region.direction == 0) {
        col = std::uint16_t(region.column + (i % region.width));
        r = std::uint16_t(region.row + (i / region.width));
    } else {
        r = std::uint16_t(region.row + (i % region.height));
        col = std::uint16_t(region.column + (i / region.height));
    }
    return (std::size_t(r) * matrix_width) + col;
}

/// The grid of matrix @p spec, first set to its default value throughout
/// when it does not have the matrix's number of cells.
auto sized_grid(WidgetSpec& spec) -> std::vector<double>&
{
    auto& grid = spec.projection.current;
    if (grid.size() != (std::size_t(spec.matrix_width) * spec.matrix_height)) {
        grid.assign(std::size_t(spec.matrix_width) * spec.matrix_height, spec.projection.default_value);
    }
    return grid;
}

/// Put @p values into the cells of @p region in the grid of @p spec, and
/// return how many cells were written.
auto fill_matrix_region(WidgetSpec& spec, MatrixRegion const& region, std::vector<double> const& values) -> std::size_t
{
    auto& grid = sized_grid(spec);
    // Walk the region in `direction` order (Clause 7-146), skipping
    // item_offset cells; with rep the values repeat to fill the region.
    std::size_t const region_cells = std::size_t(region.width) * region.height;
    std::size_t const limit = (region.count == 0) ? region_cells : region.count;
    std::size_t value_at = 0;
    for (std::size_t i = region.item_offset; i < region_cells; ++i) {
        if ((!region.rep) && (value_at >= values.size())) {
            break;
        }
        if (value_at >= limit) {
            break;
        }
        grid[region_cell(region, i, spec.matrix_width)] = values[value_at % values.size()];
        ++value_at;
    }
    return value_at;
}

/// The @p n cells from @p at of the grid of @p spec.
auto matrix_run(WidgetSpec const& spec, std::size_t const at, std::size_t const n) -> std::span<double const>
{
    return std::span<double const>{spec.projection.current.data() + at, n};
}

}  // namespace

void WidgetBridge::handle_matrix_response(Eui64 const& entity_id, std::span<std::uint8_t const> response, bool from_get)
{
    auto const index = matrix_of(response);
    if (!index.has_value()) {
        return;
    }
    auto const entity_it = entities_.find(entity_id);
    if (entity_it == entities_.end()) {
        return;
    }
    auto* const spec = entity_it->second.find_matrix(*index);
    if ((spec != nullptr) && (spec->matrix_width != 0)) {
        take_matrix_region(entity_id, *spec, response.subspan(AemControlPayloadHeader::LENGTH), from_get);
    }
}

void WidgetBridge::take_matrix_region(
    Eui64 const& entity_id, WidgetSpec& spec, std::span<std::uint8_t const> const region_bytes, bool const from_get)
{
    auto const region = matrix_region_of(region_bytes);
    auto const values = decode_linear_elements(spec.matrix_value_type, region_bytes.subspan(MATRIX_REGION_HEADER));
    if ((!values.has_value()) || values->empty() || (region.width == 0) || (region.height == 0) ||
        ((region.column + region.width) > spec.matrix_width) || ((region.row + region.height) > spec.matrix_height)) {
        return;
    }
    auto const value_at = fill_matrix_region(spec, region, *values);

    // Fan the region out as contiguous runs (full-width regions collapse
    // to one run; anything else goes row by row).
    if ((region.column == 0) && (region.width == spec.matrix_width) && (region.direction == 0) && (!region.rep) &&
        (region.item_offset == 0)) {
        auto const at = std::size_t(region.row) * spec.matrix_width;
        auto const n = std::min<std::size_t>(value_at, std::size_t(region.width) * region.height);
        broadcast(message_matrix_run(entity_id, spec, at, matrix_run(spec, at, n)));
    } else {
        for (std::uint16_t r = region.row; r < (region.row + region.height); ++r) {
            auto const at = (std::size_t(r) * spec.matrix_width) + region.column;
            broadcast_scoped(entity_id, spec, message_matrix_run(entity_id, spec, at, matrix_run(spec, at, region.width)));
        }
    }

    // A GET chunk advances the initial load cursor.
    if (from_get && (!spec.grid_loaded) && (region.row == spec.grid_next_row)) {
        spec.grid_next_row = std::uint16_t(region.row + region.height);
        request_matrix_chunk(entity_id, spec, 0);
    }
}

void WidgetBridge::reconcile_entities(std::int64_t now_ns)
{
    auto const display = ctrl_.get_display_entities();

    std::set<Eui64> live;
    for (auto const& info : display) {
        live.insert(info.entity_id);
        if ((!entities_.contains(info.entity_id)) && (!pending_.contains(info.entity_id))) {
            pending_.insert(info.entity_id);
        }
    }
    forget_departed(live);
    build_pending(now_ns);
}

void WidgetBridge::forget_departed(std::set<Eui64> const& live)
{
    // Departures: announce and drop (pending ones just drop).
    for (auto it = entities_.begin(); it != entities_.end();) {
        if (!live.contains(it->first)) {
            broadcast(message_departed(it->first));
            it = entities_.erase(it);
        } else {
            ++it;
        }
    }
    std::erase_if(pending_, [&](Eui64 const& id) { return !live.contains(id); });
    std::erase_if(strings_deadline_, [&](auto const& entry) { return !live.contains(entry.first); });
    std::erase_if(crawl_waits_, [&](auto const& entry) { return !live.contains(entry.first); });
}

void WidgetBridge::build_pending(std::int64_t now_ns)
{
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (try_build_entity(*it, now_ns)) {
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }
}

auto WidgetBridge::try_build_entity(Eui64 const& entity_id, std::int64_t now_ns) -> bool
{
    if ((!crawl_settled(entity_id, now_ns)) || (!build_entity(entity_id, now_ns))) {
        return false;
    }
    crawl_waits_.erase(entity_id);
    build_clocks(entity_id);
    return true;
}

auto WidgetBridge::crawl_settled(Eui64 const& entity_id, std::int64_t now_ns) -> bool
{
    std::size_t const queued = ctrl_.queued_descriptor_reads(entity_id);
    if (queued == 0) {
        return true;
    }
    auto& wait = crawl_waits_[entity_id];
    if (wait.queued != queued) {
        wait = CrawlWait{.queued = queued, .deadline_ns = now_ns + CRAWL_GRACE_NS};
    }
    return now_ns >= wait.deadline_ns;
}

namespace {

/// The descriptor of type @p T that @p raw holds, zero filled where @p raw
/// is shorter than it.
template <typename T>
auto descriptor_as(RawDescriptor const& raw) -> T
{
    T d{};
    span_load_padded(d, make_const_span(raw.data));
    return d;
}

/// The authored source list in the trailer of SIGNAL_SELECTOR @p desc, whose
/// octets are @p data. It ends at the first source @p data does not hold
/// whole.
auto selector_sources(DescriptorSignalSelector const& desc, std::span<std::uint8_t const> const data) -> std::vector<SignalSource>
{
    std::vector<SignalSource> sources;
    // The authored source trailer; options index into it.
    auto const offset = std::max<std::size_t>(desc.sources_offset.get(), DescriptorSignalSelector::LENGTH);
    for (std::size_t i = 0; i < desc.number_of_sources.get(); ++i) {
        auto const at = offset + (i * SignalSource::LENGTH);
        if ((at + SignalSource::LENGTH) > data.size()) {
            break;
        }
        SignalSource source{};
        span_load(source, data.subspan(at, SignalSource::LENGTH));
        sources.push_back(source);
    }
    return sources;
}

/// The value_details of MATRIX @p desc, whose octets are @p data, copied
/// into @p staged as far as it has room for them.
void copy_value_details(DescriptorControl& staged, DescriptorMatrix const& desc, std::span<std::uint8_t const> const data)
{
    auto const values_at = std::max<std::size_t>(desc.values_offset.get(), DescriptorMatrix::LENGTH);
    if (data.size() > values_at) {
        auto const n = std::min<std::size_t>(data.size() - values_at, DescriptorControl::MAX_VALUE_DETAILS);
        std::memcpy(staged.value_details.data(), data.data() + values_at, n);
    }
}

/// A CONTROL that stands for one cell of MATRIX @p desc, whose octets are
/// @p data.
auto staged_cell_control(DescriptorMatrix const& desc, std::span<std::uint8_t const> const data) -> DescriptorControl
{
    // The value_details trailer is a linear entry (min/max/step/
    // default + unit) — stage it into a CONTROL shape and reuse the
    // linear projection for the cell metadata.
    DescriptorControl staged{};
    staged.control_value_type = desc.control_value_type.get();
    staged.number_of_values = desc.number_of_values.get();
    staged.values_offset = std::uint16_t(DescriptorControl::LENGTH);
    copy_value_details(staged, desc, data);
    return staged;
}

/// The range, step, default and unit of @p cell into @p p.
void take_cell_metadata(ControlProjection& p, ControlProjection const& cell)
{
    p.minimum = cell.minimum;
    p.maximum = cell.maximum;
    p.step = cell.step;
    p.default_value = cell.default_value;
    p.unit_code = cell.unit_code;
    p.unit_multiplier = cell.unit_multiplier;
}

/// The projection of matrix @p spec, whose size and cell value type are
/// set: every cell is as @p cell and holds its default value.
void set_matrix_projection(WidgetSpec& spec, bool const read_only, ControlProjection const& cell)
{
    spec.projection.kind = WidgetKind::matrix;
    spec.projection.value_type = spec.matrix_value_type;
    spec.projection.read_only = read_only;
    take_cell_metadata(spec.projection, cell);
    spec.projection.current.assign(std::size_t(spec.matrix_width) * spec.matrix_height, cell.default_value);
}

/// The size, cell value type and projection of matrix @p spec, from MATRIX
/// @p desc, whose octets are @p data.
void project_matrix(WidgetSpec& spec, DescriptorMatrix const& desc, std::span<std::uint8_t const> const data)
{
    spec.matrix_width = desc.width.get();
    spec.matrix_height = desc.height.get();
    auto const bits = unpack_control_value_type(desc.control_value_type.get());
    spec.matrix_value_type = bits.value_type;
    set_matrix_projection(spec, bits.read_only, project_control(staged_cell_control(desc, data)));
}

/// True when MATRIX descriptor @p raw came whole and its matrix is one
/// the bridge shows: no larger than matrix_fits() allows.
auto matrix_can_be_shown(RawDescriptor const& raw) -> bool
{
    if (raw.data.size() < DescriptorMatrix::LENGTH) {
        return false;
    }
    auto const desc = descriptor_as<DescriptorMatrix>(raw);
    return matrix_fits(desc.width.get(), desc.height.get());
}

/// The widget of MATRIX @p desc, read from @p raw, before it is named.
auto matrix_widget(DescriptorMatrix const& desc, RawDescriptor const& raw) -> WidgetSpec
{
    WidgetSpec spec;
    spec.control_index = raw.index;
    spec.is_matrix = true;
    project_matrix(spec, desc, make_const_span(raw.data));
    return spec;
}

/// The action that registers the bridge for the unsolicited notifications
/// of @p entity_id.
auto registration_of(Eui64 const& entity_id) -> ControllerAction
{
    ControllerAction reg{};
    reg.kind = ControllerActionKind::RegisterUnsolicited;
    reg.request.talker_entity_id = entity_id;
    return reg;
}

}  // namespace

/// What one build of an entity's widgets reads from the descriptors cached
/// for it: where its strings are, its descriptors by kind, the names of its
/// control blocks, the counts its CONFIGURATION lists, and its symbols.
struct WidgetBridge::EntityModel
{
    /// A CONTROL_BLOCK's name and the controls it spans.
    struct BlockRange
    {
        std::string name;
        std::uint16_t base;
        std::uint16_t count;
    };

    /// How many descriptors of each kind the CONFIGURATION lists.
    struct Advertised
    {
        std::size_t controls = 0;
        std::size_t selectors = 0;
        std::size_t matrices = 0;
        std::size_t blocks = 0;
        std::size_t locales = 0;
    };

    std::span<RawDescriptor const> raws;
    std::uint16_t strings_base = 0;
    std::size_t locale_strings = 0;  ///< STRINGS the first LOCALE advertises
    std::size_t strings_cached = 0;
    std::span<std::uint8_t const> entity_bytes;
    std::span<std::uint8_t const> config_bytes;
    std::vector<RawDescriptor const*> controls;
    std::vector<RawDescriptor const*> selectors;
    std::vector<RawDescriptor const*> matrices;
    // CONTROL_BLOCKs are the AEM grouping structure (a name spanning
    // [base_control, base_control + number_of_controls)); the UI's
    // channel hierarchy comes straight from them.
    std::vector<BlockRange> blocks;
    std::optional<Advertised> advertised;  ///< nullopt while the ENTITY or the CONFIGURATION is not cached whole
    std::vector<nanoavb::AemRawDescriptor> symbol_input;
    std::vector<nanoavb::AemSymbol> symbols;  ///< parallel to symbol_input, once derive_symbols() has run

    /// Reads everything but the symbols from @p descriptors, which have to
    /// outlive the model.
    explicit EntityModel(std::span<RawDescriptor const> const descriptors)
        : raws{descriptors}
    {
        read_locale();
        for (auto const& raw : raws) {
            sort_descriptor(raw);
        }
        read_advertised();
    }

    /// Where the localized strings are, and how many of them are cached.
    void read_locale()
    {
        // Localized-name resolution (Clause 7.3.7): the localized string is
        // the manufacturer's fixed name and object_name the user-relabelable
        // sticker, so the localized string wins whenever it is authored —
        // the GALAXY and JOYNED devices name nearly everything this way and
        // leave object_name empty. The first LOCALE's base_strings anchors
        // the reference's 13-bit STRINGS index.
        for (auto const& raw : raws) {
            if ((raw.type == DESCRIPTOR_LOCALE) && (locale_strings == 0) && (raw.data.size() >= DescriptorLocale::LENGTH)) {
                DescriptorLocale locale{};
                span_load_padded(locale, make_const_span(raw.data));
                strings_base = locale.base_strings.get();
                locale_strings = locale.number_of_strings.get();
            } else if (raw.type == DESCRIPTOR_STRINGS) {
                ++strings_cached;
            }
        }
    }

    /// One cached descriptor goes to the list of its kind.
    void sort_descriptor(RawDescriptor const& raw)
    {
        if ((raw.type == DESCRIPTOR_ENTITY) && (raw.index == 0)) {
            entity_bytes = make_const_span(raw.data);
        } else if ((raw.type == DESCRIPTOR_CONFIGURATION) && (raw.index == 0)) {
            config_bytes = make_const_span(raw.data);
        } else if (raw.type == DESCRIPTOR_CONTROL) {
            controls.push_back(&raw);
        } else if (raw.type == DESCRIPTOR_SIGNAL_SELECTOR) {
            selectors.push_back(&raw);
        } else if (raw.type == DESCRIPTOR_MATRIX) {
            matrices.push_back(&raw);
        } else if ((raw.type == DESCRIPTOR_CONTROL_BLOCK) && (raw.data.size() >= DescriptorControlBlock::MINIMUM_LENGTH)) {
            DescriptorControlBlock block{};
            span_load_padded(block, make_const_span(raw.data));
            blocks.push_back(
                {display_name(block.localized_description.get(), block.object_name.as_string_view()),
                 block.base_control.get(),
                 block.number_of_controls.get()});
        }
    }

    /// The counts @p config lists for the kinds a build waits for.
    [[nodiscard]] static auto advertised_in(DescriptorConfiguration const& config) -> Advertised
    {
        Advertised out{};
        auto const counts =
            std::min<std::size_t>(config.descriptor_counts_count.get(), DescriptorConfiguration::MAX_DESCRIPTOR_COUNTS);
        for (std::size_t i = 0; i < counts; ++i) {
            if (config.descriptor_counts[i].descriptor_type.get() == DESCRIPTOR_CONTROL) {
                out.controls = config.descriptor_counts[i].count.get();
            }
            if (config.descriptor_counts[i].descriptor_type.get() == DESCRIPTOR_SIGNAL_SELECTOR) {
                out.selectors = config.descriptor_counts[i].count.get();
            }
            if (config.descriptor_counts[i].descriptor_type.get() == DESCRIPTOR_MATRIX) {
                out.matrices = config.descriptor_counts[i].count.get();
            }
        }
        for (std::size_t i = 0; i < counts; ++i) {
            if (config.descriptor_counts[i].descriptor_type.get() == DESCRIPTOR_CONTROL_BLOCK) {
                out.blocks = config.descriptor_counts[i].count.get();
            }
            if (config.descriptor_counts[i].descriptor_type.get() == DESCRIPTOR_LOCALE) {
                out.locales = config.descriptor_counts[i].count.get();
            }
        }
        return out;
    }

    /// The counts the CONFIGURATION lists, once it and the ENTITY are cached
    /// whole.
    void read_advertised()
    {
        if ((entity_bytes.size() < DescriptorEntity::LENGTH) || (config_bytes.size() < DescriptorConfiguration::LENGTH)) {
            return;
        }
        // The CONFIGURATION's descriptor_counts table says how many CONTROLs
        // and SIGNAL_SELECTORs the crawl will eventually cache; wait for all.
        DescriptorConfiguration config{};
        span_load_padded(config, config_bytes);
        advertised = advertised_in(config);
    }

    /// Whether the ENTITY, the CONFIGURATION and every CONTROL,
    /// SIGNAL_SELECTOR, MATRIX and CONTROL_BLOCK the CONFIGURATION lists
    /// are cached. Where a limit @p cut_short what is read, the ENTITY and the
    /// CONFIGURATION are enough: the rest of what it lists never comes.
    [[nodiscard]] auto cached(bool const cut_short) const -> bool
    {
        if (cut_short || (!advertised.has_value())) {
            return advertised.has_value();
        }
        if ((controls.size() < advertised->controls) || (selectors.size() < advertised->selectors) ||
            (matrices.size() < advertised->matrices) || (blocks.size() < advertised->blocks)) {
            return false;
        }
        return true;
    }

    /// Whether a LOCALE the CONFIGURATION lists, or a STRINGS the first
    /// LOCALE lists, is not cached yet. For a model that is cached().
    [[nodiscard]] auto strings_pending() const -> bool
    {
        std::size_t locales_cached = 0;
        for (auto const& raw : raws) {
            if (raw.type == DESCRIPTOR_LOCALE) {
                ++locales_cached;
            }
        }
        return (locales_cached < advertised->locales) || ((locale_strings > 0) && (strings_cached < locale_strings));
    }

    /// The symbols of the cached descriptors, for symbol_of().
    void derive_symbols()
    {
        // Stable ids: the nanoavb symbol table over the full cached model.
        symbol_input.reserve(raws.size());
        for (auto const& raw : raws) {
            symbol_input.push_back({0, raw.type, raw.index, raw.data});
        }
        symbols = nanoavb::derive_aem_symbols(symbol_input);
    }

    /// The localized string @p localized_description refers to; empty when
    /// it refers to none or the STRINGS that holds it is not cached.
    [[nodiscard]] auto localized_of(std::uint16_t const localized_description) const -> std::string
    {
        auto const ref = parse_localized_description(localized_description);
        if (!ref.has_value()) {
            return {};
        }
        auto const index = std::uint16_t(strings_base + ref->strings_descriptor_index);
        for (auto const& raw : raws) {
            if ((raw.type == DESCRIPTOR_STRINGS) && (raw.index == index) && (raw.data.size() >= DescriptorStrings::LENGTH)) {
                DescriptorStrings str{};
                span_load_padded(str, make_const_span(raw.data));
                return std::string{str.as_string_array()[ref->string_offset]->as_string_view()};
            }
        }
        return {};
    }

    /// The display preference: object_name (the user's SET_NAME sticker)
    /// when non-blank, else the localized manufacturer name. Both travel
    /// in the widget spec so the site can toggle and show either.
    [[nodiscard]] auto display_name(std::uint16_t const localized_description, std::string_view const object_name) const
        -> std::string
    {
        if (!object_name.empty()) {
            return std::string{object_name};
        }
        return localized_of(localized_description);
    }

    /// The name of the CONTROL_BLOCK that spans CONTROL @p control_index;
    /// empty when none does.
    [[nodiscard]] auto group_of(std::uint16_t const control_index) const -> std::string
    {
        for (auto const& block : blocks) {
            if ((control_index >= block.base) && (control_index < (block.base + block.count))) {
                return block.name;
            }
        }
        return {};
    }

    /// The symbol of descriptor @p index of @p type; empty when it has none.
    [[nodiscard]] auto symbol_of(std::uint16_t const type, std::uint16_t const index) const -> std::string
    {
        for (std::size_t i = 0; i < symbol_input.size(); ++i) {
            if ((symbol_input[i].descriptor_type == type) && (symbol_input[i].descriptor_index == index) && (i < symbols.size())) {
                return symbols[i].symbol;
            }
        }
        return {};
    }

    /// A source's display label: the referenced descriptor's localized
    /// string, else its object_name (every named descriptor keeps
    /// object_name at offset 4 and localized_description right after it),
    /// else empty.
    [[nodiscard]] auto name_of_descriptor(std::uint16_t const type, std::uint16_t const index) const -> std::string
    {
        for (auto const& raw : raws) {
            if ((raw.type == type) && (raw.index == index) && (raw.data.size() >= (4 + AtdeccString::LENGTH + 2))) {
                AtdeccString name{};
                std::memcpy(&name, raw.data.data() + 4, sizeof name);
                auto const at = 4 + AtdeccString::LENGTH;
                auto const localized = std::uint16_t((raw.data[at] << 8) | raw.data[at + 1]);
                auto resolved = display_name(localized, name.as_string_view());
                if (!resolved.empty()) {
                    return resolved;
                }
            }
        }
        return {};
    }

    /// An entity of @p entity_id with the model id and the name of
    /// @p entity_desc; one without a name is named by its entity ID.
    [[nodiscard]] static auto identity(Eui64 const& entity_id, DescriptorEntity const& entity_desc) -> EntityWidgets
    {
        EntityWidgets entity;
        entity.entity_id = entity_id;
        entity.entity_model_id = entity_desc.entity_model_id.to_uint64();
        entity.name = std::string{entity_desc.entity_name.as_string_view()};
        if (entity.name.empty()) {
            entity.name = std::string{ieee::to_string(entity_id).view()};
        }
        return entity;
    }

    /// The stream and configuration counts of @p entity_desc into @p entity.
    static void fill_counts(EntityWidgets& entity, DescriptorEntity const& entity_desc)
    {
        entity.talker_sources = entity_desc.talker_stream_sources.get();
        entity.listener_sinks = entity_desc.listener_stream_sinks.get();
        entity.configurations = entity_desc.configurations_count.get();
        entity.current_config = entity_desc.current_configuration.get();
    }

    /// Extra ENTITY-descriptor detail for the client header. vendor/model
    /// are localized-string refs (resolved through this entity's LOCALE/
    /// STRINGS); the rest are inline AtdeccStrings / counts.
    void fill_detail(EntityWidgets& entity, DescriptorEntity const& entity_desc) const
    {
        entity.vendor = localized_of(entity_desc.vendor_name_string.get());
        entity.model = localized_of(entity_desc.model_name_string.get());
        entity.firmware = std::string{entity_desc.firmware_version.as_string_view()};
        entity.serial = std::string{entity_desc.serial_number.as_string_view()};
        entity.group = std::string{entity_desc.group_name.as_string_view()};
        fill_counts(entity, entity_desc);
    }

    /// The interface of one AVB_INTERFACE descriptor.
    [[nodiscard]] auto interface_of(RawDescriptor const& raw) const -> InterfaceInfo
    {
        auto const d = descriptor_as<DescriptorAvbInterface>(raw);
        InterfaceInfo iface{};
        iface.index = raw.index;
        iface.name = display_name(d.localized_description.get(), d.object_name.as_string_view());
        fill_interface_fields(iface, d);
        return iface;
    }

    /// AVB_INTERFACEs: the static half of the interface panel. The live
    /// half (GET_AVB_INFO) is read once unsolicited registration confirms.
    [[nodiscard]] auto interfaces() const -> std::vector<InterfaceInfo>
    {
        std::vector<InterfaceInfo> out;
        for (auto const& raw : raws) {
            if ((raw.type != DESCRIPTOR_AVB_INTERFACE) || (raw.data.size() < DescriptorAvbInterface::MINIMUM_LENGTH)) {
                continue;
            }
            out.push_back(interface_of(raw));
        }
        std::sort(out.begin(), out.end(), [](InterfaceInfo const& a, InterfaceInfo const& b) { return a.index < b.index; });
        return out;
    }

    /// The entity as its ENTITY and AVB_INTERFACE descriptors have it, with
    /// no widgets yet.
    [[nodiscard]] auto bare_entity(Eui64 const& entity_id) const -> EntityWidgets
    {
        DescriptorEntity entity_desc{};
        span_load_padded(entity_desc, entity_bytes);
        auto entity = identity(entity_id, entity_desc);
        fill_detail(entity, entity_desc);
        entity.interfaces = interfaces();
        return entity;
    }

    /// The names of widget @p spec, whose descriptor is of @p type: its
    /// symbol, the manufacturer's name, the authored object_name, and the
    /// one shown, which is the symbol when the descriptor has no name.
    void name_widget(
        WidgetSpec& spec,
        std::uint16_t const type,
        std::uint16_t const localized_description,
        std::string_view const object_name) const
    {
        spec.symbol = symbol_of(type, spec.control_index);
        spec.mfr_name = localized_of(localized_description);
        spec.authored_name = std::string{object_name};
        spec.name = display_name(localized_description, object_name);
        if (spec.name.empty()) {
            spec.name = spec.symbol;
        }
    }

    /// The names of the values of a control with more than one.
    void label_values(WidgetSpec& spec) const
    {
        // A multi-value linear control names its values through the
        // per-entry localized_string refs; ship them only when at least
        // one is authored (single-value controls name the control itself).
        if (spec.projection.count > 1) {
            bool any = false;
            for (auto const ref : spec.projection.value_string_refs) {
                spec.value_labels.push_back(localized_of(ref));
                any = any || (!spec.value_labels.back().empty());
            }
            if (!any) {
                spec.value_labels.clear();
            }
        }
    }

    /// The names, the group and the value names of control @p spec, whose
    /// descriptor is loaded.
    void describe_control(WidgetSpec& spec) const
    {
        name_widget(
            spec, DESCRIPTOR_CONTROL, spec.descriptor.localized_description.get(), spec.descriptor.object_name.as_string_view());
        spec.group = group_of(spec.control_index);
        label_values(spec);
    }

    /// The widget of one CONTROL descriptor.
    [[nodiscard]] auto control_spec(RawDescriptor const& raw) const -> WidgetSpec
    {
        WidgetSpec spec;
        spec.control_index = raw.index;
        span_load_padded(spec.descriptor, make_const_span(raw.data));
        spec.projection = project_control(spec.descriptor);
        describe_control(spec);
        return spec;
    }

    /// The projection of selector @p spec, whose sources are set: a select
    /// over the places in the source list, each labelled by the name of its
    /// source's descriptor or else "TYPE[i]", at @p current when the list
    /// holds it.
    void project_sources(WidgetSpec& spec, SignalSource const& current) const
    {
        auto& p = spec.projection;
        p.kind = WidgetKind::select;
        p.count = 1;
        p.read_only = spec.sources.empty();  // unauthored selector: nothing to choose
        for (std::size_t i = 0; i < spec.sources.size(); ++i) {
            auto const& source = spec.sources[i];
            p.options.push_back(double(i));
            auto label = name_of_descriptor(source.signal_type.get(), source.signal_index.get());
            if (label.empty()) {
                label =
                    std::format("{}[{}]", descriptor_type_name(source.signal_type.get()), std::size_t{source.signal_index.get()});
            }
            p.option_labels.push_back(std::move(label));
            if (source == current) {
                p.current.assign(1, double(i));
            }
        }
    }

    /// The widget of SIGNAL_SELECTOR @p desc, read from @p raw, before it
    /// is named.
    [[nodiscard]] auto selector_widget(DescriptorSignalSelector const& desc, RawDescriptor const& raw) const -> WidgetSpec
    {
        WidgetSpec spec;
        spec.control_index = raw.index;
        spec.is_selector = true;
        spec.sources = selector_sources(desc, make_const_span(raw.data));
        project_sources(spec, desc.current_signal);
        return spec;
    }

    /// The widget of one SIGNAL_SELECTOR descriptor that is cached whole.
    [[nodiscard]] auto selector_spec(RawDescriptor const& raw) const -> WidgetSpec
    {
        auto const desc = descriptor_as<DescriptorSignalSelector>(raw);
        auto spec = selector_widget(desc, raw);
        name_widget(spec, DESCRIPTOR_SIGNAL_SELECTOR, desc.localized_description.get(), desc.object_name.as_string_view());
        return spec;
    }

    /// The widget of one MATRIX descriptor that is cached whole.
    [[nodiscard]] auto matrix_spec(RawDescriptor const& raw) const -> WidgetSpec
    {
        auto const desc = descriptor_as<DescriptorMatrix>(raw);
        auto spec = matrix_widget(desc, raw);
        name_widget(spec, DESCRIPTOR_MATRIX, desc.localized_description.get(), desc.object_name.as_string_view());
        return spec;
    }
};

auto WidgetBridge::build_entity(Eui64 const& entity_id, std::int64_t now_ns) -> bool
{
    auto const raws = ctrl_.cached_descriptors(entity_id);
    EntityModel model{raws};
    if ((!model.cached(ctrl_.descriptors_cut_short(entity_id))) || (!strings_settled(entity_id, model.strings_pending(), now_ns))) {
        return false;
    }
    model.derive_symbols();
    install_entity(entity_id, widgets_of(model, entity_id), now_ns);
    return true;
}

auto WidgetBridge::strings_settled(Eui64 const& entity_id, bool const strings_pending, std::int64_t const now_ns) -> bool
{
    // Names prefer the localized strings, so also wait for an advertised
    // LOCALE and its chased STRINGS — grace-bounded once everything else
    // is cached, building anyway when it lapses (a refusing device would
    // otherwise never appear) with object_name fallbacks. Waiting for
    // the LOCALE itself matters: the GALAXY counts LOCALE after its
    // CONTROLs, so the main gate passes before the LOCALE is read and
    // locale_strings would still be zero here.
    if (strings_pending) {
        auto const [it, first] = strings_deadline_.try_emplace(entity_id, now_ns + STRINGS_GRACE_NS);
        if (first || (now_ns < it->second)) {
            return false;
        }
    }
    strings_deadline_.erase(entity_id);
    return true;
}

auto WidgetBridge::widgets_of(EntityModel const& model, Eui64 const& entity_id) -> EntityWidgets
{
    auto entity = model.bare_entity(entity_id);
    for (auto const* raw : model.controls) {
        auto spec = model.control_spec(*raw);
        apply_labels(entity.entity_model_id, spec);
        entity.widgets.push_back(std::move(spec));
    }
    for (auto const* raw : model.selectors) {
        if (raw->data.size() < DescriptorSignalSelector::LENGTH) {
            continue;
        }
        auto spec = model.selector_spec(*raw);
        apply_labels(entity.entity_model_id, spec);
        entity.widgets.push_back(std::move(spec));
    }
    for (auto const* raw : model.matrices) {
        if (!matrix_can_be_shown(*raw)) {
            continue;
        }
        auto spec = model.matrix_spec(*raw);
        if (labels_ != nullptr) {
            spec.row_labels = labels_->matrix_row_labels(entity.entity_model_id, spec.control_index, spec.matrix_height);
        }
        entity.widgets.push_back(std::move(spec));
    }
    std::sort(entity.widgets.begin(), entity.widgets.end(), [](WidgetSpec const& a, WidgetSpec const& b) {
        auto const rank = [](WidgetSpec const& w) { return w.is_matrix ? 2 : (w.is_selector ? 1 : 0); };
        if (rank(a) != rank(b)) {
            return rank(a) < rank(b);  // controls, then selectors, then matrices
        }
        return a.control_index < b.control_index;
    });
    return entity;
}

void WidgetBridge::install_entity(Eui64 const& entity_id, EntityWidgets entity, std::int64_t const now_ns)
{
    auto& installed = entities_.insert_or_assign(entity_id, std::move(entity)).first->second;

    // Live updates from other controllers, from now on.
    ctrl_.dispatch(registration_of(entity_id), now_ns);

    // Start the chunked grid loads (one region in flight per matrix).
    for (auto& w : installed.widgets) {
        if (w.is_matrix) {
            request_matrix_chunk(entity_id, w, now_ns);
        }
    }
    announce_entity(installed);
}

void WidgetBridge::announce_entity(EntityWidgets const& entity)
{
    broadcast(message_entity(entity));
    for (auto const& iface : entity.interfaces) {
        broadcast(message_interface(entity, iface));
    }
    if (entity.jumbo()) {
        // A rebuilt jumbo entity invalidates whatever groups clients had
        // open (indices may have renumbered) — they re-open on demand.
        for (auto& [slot, client] : clients_) {
            client.open_groups.erase(entity.entity_id.to_uint64());
        }
        for (auto const& frame : message_groups(entity)) {
            broadcast(frame);
        }
    } else {
        for (auto const& w : entity.widgets) {
            broadcast(message_widget(entity, w));
        }
    }
    broadcast(message_entity_done(entity));
}

namespace {

/// The option labels of selector @p spec, from @p labels where it has one
/// for the option's place.
void label_selector_options(WidgetLabelProvider& labels, std::uint64_t const entity_model_id, WidgetSpec& spec)
{
    auto& p = spec.projection;
    // Selector options are source-list positions; the provider labels
    // them positionally (option value == position).
    if (p.options.empty()) {
        return;
    }
    auto const enumerated = labels.options_for(entity_model_id, spec.control_index, true);
    if (enumerated.empty()) {
        return;
    }
    for (std::size_t position = 0; (position < p.options.size()) && (position < p.option_labels.size()); ++position) {
        for (auto const& option : enumerated) {
            if (option.value == double(position)) {
                p.option_labels[position] = option.label;
                break;
            }
        }
    }
}

/// @p p becomes a select over exactly the values of @p enumerated.
void set_enumerated_options(ControlProjection& p, std::span<WidgetOption const> const enumerated)
{
    // An authoritative enumeration beats the range heuristic: this
    // control is a select over exactly these values, however wide the
    // range looked (the GALAXY's delay-integration type has 162).
    p.kind = WidgetKind::select;
    p.options.clear();
    p.option_labels.clear();
    p.options.reserve(enumerated.size());
    p.option_labels.reserve(enumerated.size());
    for (auto const& option : enumerated) {
        p.options.push_back(option.value);
        p.option_labels.push_back(option.label);
    }
}

/// Control @p spec becomes a labelled select when @p labels enumerates its
/// values.
void label_enumerated_control(WidgetLabelProvider& labels, std::uint64_t const entity_model_id, WidgetSpec& spec)
{
    auto& p = spec.projection;
    if (p.count != 1) {
        return;
    }
    // Only single-value integer linear projections (slider, toggle, or a
    // grid-derived select) can carry a schema enumeration; selector-family
    // controls already own their options.
    bool const linear_integer = p.value_type <= atdecc::aem::CONTROL_LINEAR_UINT64;
    if ((!linear_integer) || (p.kind == WidgetKind::opaque) || (p.kind == WidgetKind::text)) {
        return;
    }
    auto const enumerated = labels.options_for(entity_model_id, spec.control_index, false);
    if (!enumerated.empty()) {
        set_enumerated_options(p, enumerated);
    }
}

}  // namespace

void WidgetBridge::apply_labels(std::uint64_t entity_model_id, WidgetSpec& spec)
{
    if (labels_ == nullptr) {
        return;
    }
    if (spec.is_selector) {
        label_selector_options(*labels_, entity_model_id, spec);
        return;
    }
    label_enumerated_control(*labels_, entity_model_id, spec);
}

// ---- WS ---------------------------------------------------------------------

void WidgetBridge::on_ws_open(std::size_t slot, http::HttpRequest const& request)
{
    (void)request;
    clients_[slot];  // create
    send_to(slot, message_hello());
    replay_entities_to(slot);
}

void WidgetBridge::on_ws_closed(std::size_t slot)
{
    clients_.erase(slot);
}

void WidgetBridge::on_ws_message(std::size_t slot, std::span<std::uint8_t const> payload, bool is_text)
{
    if (!is_text) {
        return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    auto const msg = json_scan(std::string_view{reinterpret_cast<char const*>(payload.data()), payload.size()});
    if (!msg.has_value()) {
        send_to(slot, message_error("malformed message", Eui64{}, -1));
    } else if ((!handle_connection_op(slot, *msg)) && (!handle_clock_op(slot, *msg))) {
        handle_widget_op(slot, *msg);
    }
    flush_outboxes();
}

auto WidgetBridge::address_of(JsonMessage const& msg) -> WidgetAddress
{
    auto const d = msg.string_of("d").value_or("ctl");
    return d == "sel" ? WidgetAddress::selector : (d == "mx" ? WidgetAddress::matrix : WidgetAddress::control);
}

auto client_control_refusal(JsonMessage const& msg) -> std::optional<std::string_view>
{
    constexpr std::array<std::string_view, 3> CONTROL_OPS{"get", "set", "rename"};
    auto const op = msg.string_of("op").value_or("");
    auto const control = msg.number_of("control");
    bool const named = control.has_value() && std::ranges::contains(CONTROL_OPS, op);
    if ((!named) || whole_number(*control, 0, MOST_CLIENT_INDEX).has_value()) {
        return std::nullopt;
    }
    return (op == "rename") ? "unknown widget" : "unknown control";
}

void WidgetBridge::handle_widget_op(std::size_t slot, JsonMessage const& msg)
{
    if (auto const refusal = client_control_refusal(msg); refusal.has_value()) {
        send_to(slot, message_error(*refusal, Eui64{}.from_uint64(msg.hex64_of("entity").value_or(0)), -1));
        return;
    }
    auto const op = msg.string_of("op").value_or("");
    auto const entity = msg.hex64_of("entity");
    auto const control = msg.whole_of("control", 0, MOST_CLIENT_INDEX);
    auto const address = address_of(msg);

    if (op == "refresh") {
        replay_entities_to(slot);
        clients_[slot].connections_replayed = false;  // and the streams and connections, next pump
    } else if (((op == "open") || (op == "close")) && entity.has_value() && msg.string_of("group").has_value()) {
        Eui64 group_target{};
        group_target.from_uint64(*entity);
        handle_client_group(slot, group_target, std::string(*msg.string_of("group")), op == "open");
    } else if ((op == "get") && entity.has_value() && control.has_value()) {
        handle_client_get(slot, *entity, *control, address, 0);
    } else if ((op == "set") && entity.has_value() && control.has_value() && (msg.array_of("values") != nullptr)) {
        // No matrix has a cell -1: that stands for no cell and for a number that is no cell.
        auto const cell = msg.whole_of("at", 0, MOST_MATRIX_CELL).value_or(-1);
        handle_client_set(slot, *entity, *control, address, cell, msg.array_of("values")->numbers, 0);
    } else if ((op == "rename") && entity.has_value() && control.has_value() && msg.string_of("name").has_value()) {
        handle_client_rename(slot, *entity, *control, address, *msg.string_of("name"), 0);
    } else {
        send_to(slot, message_error("unknown or incomplete op", Eui64{}, -1));
    }
}

void WidgetBridge::handle_client_get(
    std::size_t slot, std::uint64_t entity_id, std::int64_t control_index, WidgetAddress address, std::int64_t now_ns)
{
    Eui64 id{};
    id.from_uint64(entity_id);
    auto const it = entities_.find(id);
    WidgetSpec* spec = nullptr;
    if (it != entities_.end()) {
        switch (address) {
            case WidgetAddress::control:
                spec = it->second.find(std::uint16_t(control_index));
                break;
            case WidgetAddress::selector:
                spec = it->second.find_selector(std::uint16_t(control_index));
                break;
            case WidgetAddress::matrix:
                spec = it->second.find_matrix(std::uint16_t(control_index));
                break;
        }
    }
    if (spec == nullptr) {
        send_to(slot, message_error("unknown control", id, control_index));
        return;
    }
    if (address == WidgetAddress::matrix) {
        // A matrix "get" restarts the chunked grid refresh.
        spec->grid_next_row = 0;
        spec->grid_loaded = false;
        request_matrix_chunk(id, *spec, now_ns);
        return;
    }
    if (address == WidgetAddress::control) {
        spec->refresh_pending = true;  // answer this one even if unchanged
    }
    ControllerAction action{};
    action.kind = address == WidgetAddress::selector ? ControllerActionKind::GetSignalSelector : ControllerActionKind::GetControl;
    action.request.talker_entity_id = id;
    action.request.desc_index = std::uint16_t(control_index);
    ctrl_.dispatch(action, now_ns);
}

auto WidgetBridge::widget_at(Eui64 const& entity_id, WidgetAddress const address, std::uint16_t const index) -> WidgetSpec*
{
    auto const it = entities_.find(entity_id);
    if (it == entities_.end()) {
        return nullptr;
    }
    switch (address) {
        case WidgetAddress::control:
            return it->second.find(index);
        case WidgetAddress::selector:
            return it->second.find_selector(index);
        case WidgetAddress::matrix:
            return it->second.find_matrix(index);
    }
    return nullptr;
}

namespace {

/// What a client's "set" comes to: the action to dispatch, or the reason it
/// is refused.
using SetOutcome = std::expected<ControllerAction, char const*>;

/// The octets a command carries after its header.
using CommandValues = decltype(StreamRequest::control_values);

/// @p v onto @p out, most significant octet first.
void push16(CommandValues& out, std::uint16_t const v)
{
    out.push_back(std::uint8_t(v >> 8));
    out.push_back(std::uint8_t(v & 0xFF));
}

/// The region header of the one cell at @p column and @p row onto @p out.
void push_cell_region(CommandValues& out, std::uint16_t const column, std::uint16_t const row)
{
    push16(out, column);
    push16(out, row);
    push16(out, 1);  // width
    push16(out, 1);  // height
    push16(out, 1);  // rep off, horizontal, count 1
    push16(out, 0);  // item_offset
}

/// The SET_MATRIX of cell @p cell (row * width + column) of matrix @p spec
/// to the value @p encoded holds.
auto matrix_cell_action(
    Eui64 const& id,
    WidgetSpec const& spec,
    std::size_t const cell,
    statusbar::sg14::inplace_vector<std::uint8_t, 8> const& encoded) -> ControllerAction
{
    auto action = action_on(ControllerActionKind::SetMatrix, id, spec.control_index);
    push_cell_region(
        action.request.control_values, std::uint16_t(cell % spec.matrix_width), std::uint16_t(cell / spec.matrix_width));
    for (auto const b : encoded) {
        action.request.control_values.push_back(b);
    }
    return action;
}

/// A client's "set" of one cell of matrix @p spec.
auto matrix_set_action(Eui64 const& id, WidgetSpec const& spec, std::int64_t const cell, std::span<double const> const values)
    -> SetOutcome
{
    // One crosspoint: `at` addresses the cell (row * width + column),
    // one value, range-checked against the cell metadata.
    auto const cells = std::size_t(spec.matrix_width) * spec.matrix_height;
    if ((values.size() != 1) || (cell < 0) || (std::size_t(cell) >= cells) || (values[0] < spec.projection.minimum) ||
        (values[0] > spec.projection.maximum)) {
        return std::unexpected{"cell or value out of range"};
    }
    auto const encoded = encode_linear_element(spec.matrix_value_type, values[0]);
    if (!encoded.has_value()) {
        return std::unexpected{"unsupported matrix value type"};
    }
    return matrix_cell_action(id, spec, std::size_t(cell), *encoded);
}

/// The SET_SIGNAL_SELECTOR of selector @p spec to @p source.
auto source_action(Eui64 const& id, WidgetSpec const& spec, SignalSource const& source) -> ControllerAction
{
    auto action = action_on(ControllerActionKind::SetSignalSelector, id, spec.control_index);
    action.request.signal_type = source.signal_type.get();
    action.request.signal_index = source.signal_index.get();
    action.request.signal_output = source.signal_output.get();
    return action;
}

/// A client's "set" of selector @p spec.
auto selector_set_action(Eui64 const& id, WidgetSpec const& spec, std::span<double const> const values) -> SetOutcome
{
    // The value is an index into the authored source list.
    auto const last = std::int64_t(spec.sources.size()) - 1;
    auto const index = (values.size() == 1) ? whole_number(values[0], 0, last) : std::nullopt;
    if (!index.has_value()) {
        return std::unexpected{"not an authored source index"};
    }
    return source_action(id, spec, spec.sources[std::size_t(*index)]);
}

/// A client's "set" of control @p spec.
auto control_set_action(Eui64 const& id, WidgetSpec const& spec, std::span<double const> const values) -> SetOutcome
{
    auto const encoded = encode_control_values(spec.descriptor, values);
    if (!encoded.has_value()) {
        return std::unexpected{"values out of range or wrong shape"};
    }
    auto action = action_on(ControllerActionKind::SetControl, id, spec.control_index);
    action.request.control_values = *encoded;
    return action;
}

/// A client's "set" of widget @p spec of entity @p id to @p values; @p cell
/// is the cell meant when the widget is a matrix.
auto set_action(Eui64 const& id, WidgetSpec const& spec, std::int64_t const cell, std::span<double const> const values)
    -> SetOutcome
{
    if (spec.projection.read_only) {
        return std::unexpected{"read-only control"};
    }
    if (spec.is_matrix) {
        return matrix_set_action(id, spec, cell, values);
    }
    if (spec.is_selector) {
        return selector_set_action(id, spec, values);
    }
    return control_set_action(id, spec, values);
}

}  // namespace

void WidgetBridge::handle_client_set(
    std::size_t slot,
    std::uint64_t entity_id,
    std::int64_t control_index,
    WidgetAddress address,
    std::int64_t cell,
    std::span<double const> values,
    std::int64_t now_ns)
{
    Eui64 id{};
    id.from_uint64(entity_id);
    auto const* const spec = widget_at(id, address, std::uint16_t(control_index));
    if (spec == nullptr) {
        send_to(slot, message_error("unknown control", id, control_index));
        return;
    }
    auto const action = set_action(id, *spec, cell, values);
    if (action.has_value()) {
        // The confirming `value` broadcast comes from the SET response —
        // the device is the source of truth, not the request.
        ctrl_.dispatch(*action, now_ns);
    } else {
        send_to(slot, message_error(action.error(), id, control_index));
    }
}

void WidgetBridge::handle_client_rename(
    std::size_t slot,
    std::uint64_t entity_id,
    std::int64_t control_index,
    WidgetAddress address,
    std::string_view name,
    std::int64_t now_ns)
{
    Eui64 id{};
    id.from_uint64(entity_id);
    auto const it = entities_.find(id);
    WidgetSpec* spec = nullptr;
    if (it != entities_.end()) {
        switch (address) {
            case WidgetAddress::control:
                spec = it->second.find(std::uint16_t(control_index));
                break;
            case WidgetAddress::selector:
                spec = it->second.find_selector(std::uint16_t(control_index));
                break;
            case WidgetAddress::matrix:
                spec = it->second.find_matrix(std::uint16_t(control_index));
                break;
        }
    }
    if (spec == nullptr) {
        send_to(slot, message_error("unknown widget", id, control_index));
        return;
    }
    // SET_NAME on name_index 0 (object_name); an empty name asks the
    // entity to clear back to its authored name. The confirming widget
    // broadcast comes from the SET_NAME response, like every other SET.
    ControllerAction action{};
    action.kind = ControllerActionKind::SetName;
    action.request.talker_entity_id = id;
    action.request.desc_type =
        spec->is_selector ? DESCRIPTOR_SIGNAL_SELECTOR : (spec->is_matrix ? DESCRIPTOR_MATRIX : DESCRIPTOR_CONTROL);
    action.request.desc_index = spec->control_index;
    auto const n = std::min<std::size_t>(name.size(), AtdeccString::LENGTH);
    for (std::size_t i = 0; i < n; ++i) {
        action.request.control_values.push_back(std::uint8_t(name[i]));
    }
    ctrl_.dispatch(action, now_ns);
}

namespace {

/// The header of a SET_NAME body that names an object_name (name_index 0);
/// nullopt for a body too short to hold the header and the name, or of
/// another name.
auto name_header_of(std::span<std::uint8_t const> const response) -> std::optional<AemNameCommandPayload>
{
    // The SET_NAME echo: 8-byte name header + the 64-byte name.
    if (response.size() < (AemNameCommandPayload::LENGTH + AtdeccString::LENGTH)) {
        return std::nullopt;
    }
    AemNameCommandPayload hdr{};
    span_load(hdr, response.first(AemNameCommandPayload::LENGTH));
    return hdr.name_index.get() == 0 ? std::optional{hdr} : std::nullopt;
}

/// The name a SET_NAME body carries after its header.
auto object_name_of(std::span<std::uint8_t const> const response) -> std::string
{
    AtdeccString name{};
    std::memcpy(&name, response.data() + AemNameCommandPayload::LENGTH, sizeof name);
    return std::string{name.as_string_view()};
}

/// The widget of descriptor @p index of @p type in @p entity; nullptr when
/// it has none or @p type is not a kind a widget is made of.
auto widget_of_descriptor(EntityWidgets& entity, std::uint16_t const type, std::uint16_t const index) -> WidgetSpec*
{
    switch (type) {
        case DESCRIPTOR_CONTROL:
            return entity.find(index);
        case DESCRIPTOR_SIGNAL_SELECTOR:
            return entity.find_selector(index);
        case DESCRIPTOR_MATRIX:
            return entity.find_matrix(index);
        default:
            return nullptr;
    }
}

/// The object_name a SET_NAME answered with becomes that of @p spec; true
/// when the name the widget shows changed with it.
auto rename_widget(WidgetSpec& spec, std::string const& object_name) -> bool
{
    // An empty SET_NAME cleared the entity back to its authored name (the
    // response echoes the command, so the effective name is ours to know).
    auto const effective = object_name.empty() ? spec.authored_name : object_name;
    if ((!spec.is_selector) && (!spec.is_matrix)) {
        spec.descriptor.object_name = AtdeccString{effective};
    }
    // Re-resolve the display preference — sticker, else manufacturer
    // name, else the symbol. Unchanged stays quiet: a rename arrives
    // twice (the completion AND the entity's unsolicited echo of the
    // same command), and the second would otherwise re-broadcast an
    // identical spec.
    auto const display = !effective.empty() ? effective : (!spec.mfr_name.empty() ? spec.mfr_name : spec.symbol);
    if (display == spec.name) {
        return false;
    }
    spec.name = display;
    return true;
}

}  // namespace

void WidgetBridge::handle_name_response(Eui64 const& entity_id, std::span<std::uint8_t const> response)
{
    auto const hdr = name_header_of(response);
    if (!hdr.has_value()) {
        return;
    }
    auto const entity_it = entities_.find(entity_id);
    if (entity_it == entities_.end()) {
        return;
    }
    auto* const spec = widget_of_descriptor(entity_it->second, hdr->descriptor_type.get(), hdr->descriptor_index.get());
    if ((spec != nullptr) && rename_widget(*spec, object_name_of(response))) {
        // Fan the updated spec out.
        broadcast_scoped(entity_id, *spec, message_widget(entity_it->second, *spec));
    }
}

// ---- outbound ---------------------------------------------------------------

void WidgetBridge::send_to(std::size_t slot, std::string message)
{
    auto const it = clients_.find(slot);
    if (it != clients_.end()) {
        push_to(it->second, std::move(message));
    }
}

void WidgetBridge::broadcast(std::string const& message)
{
    for (auto& [slot, client] : clients_) {
        push_to(client, message);
    }
}

void WidgetBridge::flush_outboxes()
{
    for (auto& [slot, client] : clients_) {
        flush_outbox(slot, client);
    }
}

void WidgetBridge::push_to(Client& client, std::string message)
{
    bool const room = message.size() <= (limits_.outbox_octets - std::min(client.outbox_octets, limits_.outbox_octets));
    if (room && (client.missed == 0)) {
        client.outbox_octets += message.size();
        client.outbox.push_back(std::move(message));
        return;
    }
    if (client.missed == 0) {
        fprintf(stderr, "[bridge] a browser is %zu octets behind: it misses messages\n", client.outbox_octets);
    }
    ++client.missed;
}

void WidgetBridge::pop_from(Client& client)
{
    client.outbox_octets -= client.outbox.front().size();
    client.outbox.pop_front();
}

auto WidgetBridge::send_first(std::size_t const slot, Client& client) -> bool
{
    auto const& next = client.outbox.front();
    if (next.size() > max_ws_payload_) {
        // ws_send refuses an over-tx-buffer payload permanently, not
        // just while draining — retrying would wedge this client's
        // outbox forever (and spin the reactor). Drop it instead.
        fprintf(stderr, "[bridge] dropped %zu-byte ws message (> %zu tx capacity)\n", next.size(), max_ws_payload_);
        return true;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    auto const bytes = std::span<std::uint8_t const>{reinterpret_cast<std::uint8_t const*>(next.data()), next.size()};
    return http_.ws_send(slot, bytes, true);
}

void WidgetBridge::flush_outbox(std::size_t const slot, Client& client)
{
    // A message the socket is too busy for stays first, for the next pump.
    while ((!client.outbox.empty()) && send_first(slot, client)) {
        pop_from(client);
    }
    tell_missed(client);
}

void WidgetBridge::tell_missed(Client& client)
{
    if ((client.missed == 0) || (!client.outbox.empty())) {
        return;
    }
    auto message =
        message_error(std::format("this page fell behind and missed {} messages: reload it", client.missed), Eui64{}, -1);
    client.missed = 0;
    client.outbox_octets = message.size();
    client.outbox.push_back(std::move(message));
}

void WidgetBridge::replay_entities_to(std::size_t slot)
{
    for (auto const& [id, entity] : entities_) {
        send_to(slot, message_entity(entity));
        for (auto const& iface : entity.interfaces) {
            send_to(slot, message_interface(entity, iface));
            if (iface.live) {
                send_to(slot, message_avb_info(entity, iface));
            }
        }
        for (auto const& clock : entity.clocks) {
            send_to(slot, message_clock(id, clock));
        }
        if (entity.jumbo()) {
            if (auto client = clients_.find(slot); client != clients_.end()) {
                client->second.open_groups.erase(entity.entity_id.to_uint64());
            }
            for (auto& frame : message_groups(entity)) {
                send_to(slot, std::move(frame));
            }
        } else {
            for (auto const& w : entity.widgets) {
                send_to(slot, message_widget(entity, w));
            }
        }
        send_to(slot, message_entity_done(entity));
    }
}

void WidgetBridge::broadcast_scoped(Eui64 const& entity_id, WidgetSpec const& spec, std::string const& message)
{
    auto const it = entities_.find(entity_id);
    if ((it == entities_.end()) || (!it->second.jumbo())) {
        broadcast(message);
        return;
    }
    for (auto& [slot, client] : clients_) {
        auto const open = client.open_groups.find(entity_id.to_uint64());
        if ((open != client.open_groups.end()) && (open->second.count(spec.group) != 0)) {
            send_to(slot, message);
        }
    }
}

void WidgetBridge::replay_group_to(std::size_t slot, EntityWidgets const& entity, std::string const& group)
{
    for (auto const& w : entity.widgets) {
        if (w.group == group) {
            send_to(slot, message_widget(entity, w));
            if (!w.projection.current.empty()) {
                send_to(slot, message_value(entity.entity_id, w));
            }
        }
    }
    send_to(slot, message_entity_done(entity));
}

void WidgetBridge::handle_client_group(std::size_t slot, Eui64 const& entity_id, std::string const& group, bool open)
{
    auto const it = entities_.find(entity_id);
    if ((it == entities_.end()) || (!it->second.jumbo())) {
        send_to(slot, message_error("unknown or non-jumbo entity", entity_id, -1));
        return;
    }
    auto client = clients_.find(slot);
    if (client == clients_.end()) {
        return;
    }
    if (open) {
        client->second.open_groups[entity_id.to_uint64()].insert(group);
        replay_group_to(slot, it->second, group);
    } else {
        client->second.open_groups[entity_id.to_uint64()].erase(group);
    }
}

// ---- messages ---------------------------------------------------------------

auto WidgetBridge::message_hello() const -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    write_hello_fields(w);
    w.end_object();
    return out;
}

void WidgetBridge::write_hello_fields(JsonWriter& w) const
{
    w.field("op", "hello");
    w.field("version", std::int64_t{1});
    w.field("entities", std::int64_t(entities_.size()));
    w.field("connections", true);  // stream/connection ops and the connect/disconnect requests
    if (scene_endpoints_) {
        w.field("scenes", true);
    }
}

//
// AVB interfaces: static detail from the crawl, live GET_AVB_INFO
//

void WidgetBridge::request_avb_info(Eui64 const& entity_id, InterfaceInfo& iface, std::int64_t now_ns)
{
    ControllerAction action{};
    action.kind = ControllerActionKind::GetAvbInfo;
    action.request.talker_entity_id = entity_id;
    action.request.desc_index = iface.index;
    ctrl_.dispatch(action, now_ns);
    iface.last_poll_ns = now_ns;
}

void WidgetBridge::fill_interface_fields(InterfaceInfo& iface, DescriptorAvbInterface const& d)
{
    iface.mac = d.mac_address;
    iface.clock_identity = d.clock_identity;
    iface.interface_flags = d.interface_flags.get();
    iface.priority1 = static_cast<std::uint8_t>(d.priority1);
    iface.clock_class = static_cast<std::uint8_t>(d.clock_class);
    iface.offset_scaled_log_variance = d.offset_scaled_log_variance.get();
    iface.clock_accuracy = static_cast<std::uint8_t>(d.clock_accuracy);
    iface.priority2 = static_cast<std::uint8_t>(d.priority2);
    iface.domain_number = static_cast<std::uint8_t>(d.domain_number);
    iface.log_sync_interval = static_cast<std::int8_t>(static_cast<std::uint8_t>(d.log_sync_interval));
    iface.log_announce_interval = static_cast<std::int8_t>(static_cast<std::uint8_t>(d.log_announce_interval));
    iface.log_pdelay_interval = static_cast<std::int8_t>(static_cast<std::uint8_t>(d.log_pdelay_interval));
    iface.port_number = d.port_number.get();
}

void WidgetBridge::request_interface_descriptor(Eui64 const& entity_id, InterfaceInfo const& iface, std::int64_t now_ns)
{
    ControllerAction action{};
    action.kind = ControllerActionKind::ReadDescriptor;
    action.request.talker_entity_id = entity_id;
    action.request.desc_type = DESCRIPTOR_AVB_INTERFACE;
    action.request.desc_index = iface.index;
    ctrl_.dispatch(action, now_ns);
}

namespace {

/// The AVB_INTERFACE descriptor a READ_DESCRIPTOR body carries; nullopt for
/// a body that is too short or carries another descriptor.
auto interface_descriptor_of(std::span<std::uint8_t const> const response) -> std::optional<DescriptorAvbInterface>
{
    // AemReadDescriptorResponsePayload header, then the descriptor, which
    // names its own type and index.
    if (response.size() < (AemReadDescriptorResponsePayload::LENGTH + DescriptorAvbInterface::MINIMUM_LENGTH)) {
        return std::nullopt;
    }
    DescriptorAvbInterface d{};
    span_load_padded(d, response.subspan(AemReadDescriptorResponsePayload::LENGTH));
    return d.descriptor_type.get() == DESCRIPTOR_AVB_INTERFACE ? std::optional{d} : std::nullopt;
}

/// The interface of AVB_INTERFACE @p index of @p entity; nullptr when it
/// has none.
auto interface_at(EntityWidgets& entity, std::uint16_t const index) -> InterfaceInfo*
{
    auto const it = std::find_if(
        entity.interfaces.begin(), entity.interfaces.end(), [index](InterfaceInfo const& i) { return i.index == index; });
    return it == entity.interfaces.end() ? nullptr : &*it;
}

/// Whether a field the AVB_INTERFACE descriptor gives differs between
/// @p before and @p iface.
auto descriptor_fields_differ(InterfaceInfo const& before, InterfaceInfo const& iface) -> bool
{
    return (before.mac != iface.mac) || (before.clock_identity != iface.clock_identity) ||
        (before.interface_flags != iface.interface_flags) || (before.priority1 != iface.priority1) ||
        (before.clock_class != iface.clock_class) || (before.offset_scaled_log_variance != iface.offset_scaled_log_variance) ||
        (before.clock_accuracy != iface.clock_accuracy) || (before.priority2 != iface.priority2) ||
        (before.domain_number != iface.domain_number) || (before.log_sync_interval != iface.log_sync_interval) ||
        (before.log_announce_interval != iface.log_announce_interval) ||
        (before.log_pdelay_interval != iface.log_pdelay_interval) || (before.port_number != iface.port_number);
}

}  // namespace

auto WidgetBridge::refill_interface_fields(InterfaceInfo& iface, DescriptorAvbInterface const& d) -> bool
{
    InterfaceInfo const before = iface;
    fill_interface_fields(iface, d);
    return descriptor_fields_differ(before, iface);
}

void WidgetBridge::handle_interface_descriptor_response(Eui64 const& entity_id, std::span<std::uint8_t const> response)
{
    auto const d = interface_descriptor_of(response);
    if (!d.has_value()) {
        return;
    }
    auto const entity_it = entities_.find(entity_id);
    if (entity_it == entities_.end()) {
        return;
    }
    auto* const iface = interface_at(entity_it->second, d->descriptor_index.get());
    if ((iface != nullptr) && refill_interface_fields(*iface, *d)) {
        broadcast(message_interface(entity_it->second, *iface));
    }
}

void WidgetBridge::pump_avb_info(std::int64_t now_ns)
{
    // The live state is cheap to poll (one small command per interface) and
    // most third-party devices never push it, so re-read it periodically;
    // entities that do push unsolicited GET_AVB_INFO arrive sooner anyway.
    for (auto& [entity_id, entity] : entities_) {
        for (auto& iface : entity.interfaces) {
            if ((iface.last_poll_ns != 0) && ((now_ns - iface.last_poll_ns) >= AVB_INFO_POLL_NS)) {
                request_avb_info(entity_id, iface, now_ns);
            }
        }
    }
}

namespace {

/// The payload of a GET_AVB_INFO body; nullopt for a body too short for it.
auto avb_info_of(std::span<std::uint8_t const> const response) -> std::optional<AemAvbInfoPayload>
{
    if (response.size() < AemAvbInfoPayload::LENGTH) {
        return std::nullopt;
    }
    AemAvbInfoPayload p{};
    span_load(p, response.first(AemAvbInfoPayload::LENGTH));
    return p;
}

/// The live gPTP state @p p carries into @p iface.
void set_avb_info(InterfaceInfo& iface, AemAvbInfoPayload const& p)
{
    iface.live = true;
    iface.gptp_grandmaster_id = p.gptp_grandmaster_id.to_eui64();
    iface.propagation_delay = p.propagation_delay.get();
    iface.gptp_domain_number = static_cast<std::uint8_t>(p.gptp_domain_number);
    iface.avb_flags = static_cast<std::uint8_t>(p.flags);
}

/// The @p count MSRP mappings that follow the payload in the GET_AVB_INFO
/// body @p response become those of @p iface, as far as the body holds
/// them whole.
void read_msrp_mappings(InterfaceInfo& iface, std::span<std::uint8_t const> const response, std::size_t const count)
{
    iface.msrp_mappings.clear();
    for (std::size_t i = 0; i < count; ++i) {
        auto const at = AemAvbInfoPayload::LENGTH + (i * 4);
        if ((at + 4) > response.size()) {
            break;
        }
        iface.msrp_mappings.push_back(
            {.traffic_class = response[at],
             .priority = response[at + 1],
             .vlan_id = static_cast<std::uint16_t>((response[at + 2] << 8U) | response[at + 3])});
    }
}

/// @p iface takes the live state of the GET_AVB_INFO body @p response,
/// whose payload is @p p; true when the clients have to be told of it.
auto take_avb_info(InterfaceInfo& iface, AemAvbInfoPayload const& p, std::span<std::uint8_t const> const response) -> bool
{
    InterfaceInfo const before = iface;
    set_avb_info(iface, p);
    read_msrp_mappings(iface, response, p.msrp_mappings_count.get());
    return (!before.live) || (before.gptp_grandmaster_id != iface.gptp_grandmaster_id) ||
        (before.propagation_delay != iface.propagation_delay) || (before.gptp_domain_number != iface.gptp_domain_number) ||
        (before.avb_flags != iface.avb_flags) || (before.msrp_mappings.size() != iface.msrp_mappings.size());
}

}  // namespace

void WidgetBridge::handle_avb_info_response(Eui64 const& entity_id, std::span<std::uint8_t const> response)
{
    auto const p = avb_info_of(response);
    if (!p.has_value()) {
        return;
    }
    auto const entity_it = entities_.find(entity_id);
    if (entity_it == entities_.end()) {
        return;
    }
    auto* const iface = interface_at(entity_it->second, p->descriptor_index.get());
    if ((iface != nullptr) && take_avb_info(*iface, *p, response)) {
        broadcast(message_avb_info(entity_it->second, *iface));
    }
}

//
// Clock domains
//

void WidgetBridge::build_clocks(Eui64 const& entity_id)
{
    auto const it = entities_.find(entity_id);
    if (it == entities_.end()) {
        return;
    }
    it->second.clocks = clock_domains_of(ctrl_.cached_descriptors(entity_id));
    broadcast_clocks(entity_id, it->second);
}

void WidgetBridge::broadcast_clocks(Eui64 const& entity_id, EntityWidgets const& entity)
{
    for (auto const& clock : entity.clocks) {
        broadcast(message_clock(entity_id, clock));
    }
}

void WidgetBridge::request_clock_sources(Eui64 const& entity_id, EntityWidgets& entity, std::int64_t const now_ns)
{
    for (auto const& clock : entity.clocks) {
        ControllerAction action{};
        action.kind = ControllerActionKind::GetClockSource;
        action.request.talker_entity_id = entity_id;
        action.request.desc_index = clock.index;
        ctrl_.dispatch(action, now_ns);
    }
    entity.clocks_polled_ns = now_ns;
}

void WidgetBridge::pump_live_state(std::int64_t const now_ns)
{
    pump_avb_info(now_ns);
    for (auto& [entity_id, entity] : entities_) {
        if ((entity.clocks_polled_ns != 0) && ((now_ns - entity.clocks_polled_ns) >= AVB_INFO_POLL_NS)) {
            request_clock_sources(entity_id, entity, now_ns);
        }
    }
}

void WidgetBridge::follow_clock_sources(ControllerEvent const& event, std::int64_t const now_ns)
{
    if (auto const* completed = std::get_if<CommandCompletedEvent>(&event)) {
        handle_clock_command_completed(*completed, now_ns);
    }
    if (auto const* unsolicited = std::get_if<UnsolicitedEvent>(&event)) {
        if ((unsolicited->command_type == AEM_COMMAND_SET_CLOCK_SOURCE) && (unsolicited->aem_status == AEM_STATUS_SUCCESS)) {
            take_clock_source(unsolicited->entity_id, unsolicited->response, false);
        }
    }
}

void WidgetBridge::handle_clock_command_completed(CommandCompletedEvent const& completed, std::int64_t const now_ns)
{
    auto const it = entities_.find(completed.entity_id);
    if (it == entities_.end()) {
        return;
    }
    if ((completed.command_type == AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION) && completed.ok()) {
        // The descriptor has the source of when it was read: read the one
        // in force, now that every later change is told of.
        request_clock_sources(it->first, it->second, now_ns);
    }
    if ((completed.command_type == AEM_COMMAND_GET_CLOCK_SOURCE) && completed.ok()) {
        take_clock_source(completed.entity_id, completed.response, false);
    }
    if (completed.command_type == AEM_COMMAND_SET_CLOCK_SOURCE) {
        handle_set_clock_completed(completed, it->second);
    }
}

void WidgetBridge::handle_set_clock_completed(CommandCompletedEvent const& completed, EntityWidgets const& entity)
{
    if (completed.ok()) {
        take_clock_source(completed.entity_id, completed.response, true);
        return;
    }
    bool const refused = completed.delivery == atdecc::AemCommandDelivery::Responded;
    broadcast(message_error(refused ? "clock source refused" : "clock source: no answer", completed.entity_id, -1));
    // The browser shows the source it asked for: say which one is in force.
    broadcast_clocks(completed.entity_id, entity);
}

void WidgetBridge::take_clock_source(Eui64 const& entity_id, std::span<std::uint8_t const> const response, bool const confirm)
{
    auto const report = parse_clock_source(response);
    auto* const clock = report.has_value() ? find_clock(entity_id, report->domain) : nullptr;
    if (clock == nullptr) {
        return;
    }
    bool const changed = std::exchange(clock->current, report->source) != report->source;
    if (changed || confirm) {
        broadcast(message_clock(entity_id, *clock));
    }
}

auto WidgetBridge::find_clock(Eui64 const& entity_id, double const domain) -> ClockDomainInfo*
{
    auto const entity = entities_.find(entity_id);
    if (entity == entities_.end()) {
        return nullptr;
    }
    auto& clocks = entity->second.clocks;
    auto const it = std::ranges::find(clocks, domain, [](ClockDomainInfo const& c) { return double(c.index); });
    return it == clocks.end() ? nullptr : &*it;
}

auto WidgetBridge::clock_request(JsonMessage const& msg) -> std::optional<ControllerAction>
{
    auto const entity = Eui64{}.from_uint64(msg.hex64_of("entity").value_or(0));
    auto const source = msg.number_of("source").value_or(-1.0);
    // Compared as the numbers they came as, so half a source is no source.
    auto const* const clock = find_clock(entity, msg.number_of("domain").value_or(-1.0));
    if ((clock == nullptr) || (!std::ranges::contains(clock->sources, source, [](auto const& s) { return double(s.index); }))) {
        return std::nullopt;
    }
    return ControllerAction{
        .kind = ControllerActionKind::SetClockSource,
        .request = {.talker_entity_id = entity, .desc_index = clock->index, .clock_source_index = std::uint16_t(source)}};
}

auto WidgetBridge::handle_clock_op(std::size_t const slot, JsonMessage const& msg) -> bool
{
    if (msg.string_of("op").value_or("") != "set_clock") {
        return false;
    }
    if (auto const action = clock_request(msg); action.has_value()) {
        ctrl_.dispatch(*action, 0);
    } else {
        send_to(slot, message_error("unknown clock domain or source", Eui64{}, -1));
    }
    return true;
}

auto WidgetBridge::message_interface(EntityWidgets const& e, InterfaceInfo const& iface) -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("op", "interface");
    w.field_hex64("entity", e.entity_id.to_uint64());
    w.field("interface", std::int64_t{iface.index});
    w.field("name", iface.name);
    w.field(
        "mac",
        std::format(
            "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
            iface.mac.value[0],
            iface.mac.value[1],
            iface.mac.value[2],
            iface.mac.value[3],
            iface.mac.value[4],
            iface.mac.value[5]));
    w.field_hex64("clock_id", iface.clock_identity.to_uint64());
    w.field("flags", std::int64_t{iface.interface_flags});
    w.field("priority1", std::int64_t{iface.priority1});
    w.field("priority2", std::int64_t{iface.priority2});
    w.field("clock_class", std::int64_t{iface.clock_class});
    w.field("clock_accuracy", std::int64_t{iface.clock_accuracy});
    w.field("log_variance", std::int64_t{iface.offset_scaled_log_variance});
    w.field("domain", std::int64_t{iface.domain_number});
    w.field("log_sync", std::int64_t{iface.log_sync_interval});
    w.field("log_announce", std::int64_t{iface.log_announce_interval});
    w.field("log_pdelay", std::int64_t{iface.log_pdelay_interval});
    w.field("port", std::int64_t{iface.port_number});
    w.end_object();
    return out;
}

auto WidgetBridge::message_avb_info(EntityWidgets const& e, InterfaceInfo const& iface) -> std::string
{
    using namespace atdecc::aem::avb_info_flags;
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("op", "avb_info");
    w.field_hex64("entity", e.entity_id.to_uint64());
    w.field("interface", std::int64_t{iface.index});
    w.field_hex64("gm", iface.gptp_grandmaster_id.to_uint64());
    w.field("prop_delay", std::int64_t{iface.propagation_delay});
    w.field("domain", std::int64_t{iface.gptp_domain_number});
    w.field("as_capable", (iface.avb_flags & AS_CAPABLE) != 0);
    w.field("gptp_enabled", (iface.avb_flags & GPTP_ENABLED) != 0);
    w.field("srp_enabled", (iface.avb_flags & SRP_ENABLED) != 0);
    if ((iface.avb_flags & AVTP_DOWN_VALID) != 0) {
        w.field("avtp_down", (iface.avb_flags & AVTP_DOWN) != 0);
    }
    // The MSRP mappings as three parallel arrays (traffic class, PCP, VLAN):
    // the wire protocol's flat-array convention, one element per SR class.
    w.begin_array("msrp_tc");
    for (auto const& m : iface.msrp_mappings) {
        w.element(double(m.traffic_class));
    }
    w.end_array();
    w.begin_array("msrp_pcp");
    for (auto const& m : iface.msrp_mappings) {
        w.element(double(m.priority));
    }
    w.end_array();
    w.begin_array("msrp_vlan");
    for (auto const& m : iface.msrp_mappings) {
        w.element(double(m.vlan_id));
    }
    w.end_array();
    w.end_object();
    return out;
}

auto WidgetBridge::message_entity(EntityWidgets const& e) -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("op", "entity");
    w.field_hex64("entity", e.entity_id.to_uint64());
    w.field_hex64("model", e.entity_model_id);
    w.field("name", e.name);
    // Optional ENTITY detail — omit blanks so the client shows only what
    // the device actually authored.
    if (!e.vendor.empty()) {
        w.field("vendor", e.vendor);
    }
    if (!e.model.empty()) {
        w.field("model_name", e.model);
    }
    if (!e.firmware.empty()) {
        w.field("firmware", e.firmware);
    }
    if (!e.serial.empty()) {
        w.field("serial", e.serial);
    }
    if (!e.group.empty()) {
        w.field("group", e.group);
    }
    if (e.talker_sources > 0) {
        w.field("talkers", std::int64_t(e.talker_sources));
    }
    if (e.listener_sinks > 0) {
        w.field("listeners", std::int64_t(e.listener_sinks));
    }
    if (e.configurations > 0) {
        w.field("configs", std::int64_t(e.configurations));
        w.field("config", std::int64_t(e.current_config));
    }
    w.field("widgets", std::int64_t(e.widgets.size()));
    w.end_object();
    return out;
}

namespace {

/// Which control of which entity a "widget" or a "value" message is of.
void write_address(JsonWriter& w, std::string_view const op, Eui64 const& entity_id, WidgetSpec const& spec)
{
    w.field("op", op);
    w.field_hex64("entity", entity_id.to_uint64());
    w.field("control", std::int64_t{spec.control_index});
    if (spec.is_selector) {
        w.field("d", "sel");
    } else if (spec.is_matrix) {
        w.field("d", "mx");
    }
}

/// What a widget is called and where it is shown.
void write_widget_names(JsonWriter& w, WidgetSpec const& spec)
{
    if (!spec.group.empty()) {
        w.field("group", spec.group);
    }
    if ((!spec.is_selector) && (!spec.is_matrix)) {
        // The control_type EUI-64 — clients pick "primary" channel
        // controls (GAIN, MUTE) from it generically.
        w.field_hex64("ct", spec.descriptor.control_type.to_uint64());
    }
    w.field("symbol", spec.symbol);
    w.field("name", spec.name);
    if (!spec.mfr_name.empty()) {
        w.field("mfr", spec.mfr_name);
    }
}

/// The kind of widget, whether it is set, whether the entity knows its
/// values, and the range and units of the kinds that have them.
void write_widget_kind(JsonWriter& w, ControlProjection const& p)
{
    w.field("kind", widget_kind_name(p.kind));
    w.field("ro", p.read_only);
    if (p.unknown) {
        // The entity does not know the control's values (the u bit of its
        // value type): the numbers the widget carries are what the control
        // holds, not readings.
        w.field("unknown", true);
    }
    if ((p.kind == WidgetKind::slider) || (p.kind == WidgetKind::toggle) || (p.kind == WidgetKind::meter) ||
        (p.kind == WidgetKind::matrix) || (p.kind == WidgetKind::identify)) {
        w.field("min", p.minimum);
        w.field("max", p.maximum);
        w.field("step", p.step);
        w.field("default", p.default_value);
        w.field("unit", std::int64_t{p.unit_code});
        w.field("unit_multiplier", std::int64_t{p.unit_multiplier});
    }
}

/// @p labels as the array @p key.
void write_labels(JsonWriter& w, std::string_view const key, std::vector<std::string> const& labels)
{
    w.begin_array(key);
    for (auto const& label : labels) {
        w.element(std::string_view{label});
    }
    w.end_array();
}

/// A matrix's size and the names of its rows.
void write_matrix_shape(JsonWriter& w, WidgetSpec const& spec)
{
    w.field("width", std::int64_t{spec.matrix_width});
    w.field("height", std::int64_t{spec.matrix_height});
    if (!spec.row_labels.empty()) {
        write_labels(w, "rows", spec.row_labels);
    }
}

/// A select's options and their names.
void write_select_options(JsonWriter& w, ControlProjection const& p)
{
    w.begin_array("options");
    for (auto const v : p.options) {
        w.element(v);
    }
    w.end_array();
    if (!p.option_labels.empty()) {
        write_labels(w, "labels", p.option_labels);
    }
}

/// What the kinds with more to say than a range have: a slider's value
/// names, a matrix's size, a select's options, a text's text.
void write_widget_details(JsonWriter& w, WidgetSpec const& spec)
{
    auto const& p = spec.projection;
    if ((p.kind == WidgetKind::slider) && (!spec.value_labels.empty())) {
        // Multi-value sliders: one label per entry of `values`.
        write_labels(w, "labels", spec.value_labels);
    }
    if (p.kind == WidgetKind::matrix) {
        write_matrix_shape(w, spec);
    }
    if (p.kind == WidgetKind::select) {
        write_select_options(w, p);
    }
    if (p.kind == WidgetKind::text) {
        w.field("text", p.text);
    }
}

/// The values @p p holds, as the array "values".
void write_values(JsonWriter& w, ControlProjection const& p)
{
    w.begin_array("values");
    for (auto const v : p.current) {
        w.element(v);
    }
    w.end_array();
}

/// A widget's current values, when it has any.
void write_widget_current(JsonWriter& w, ControlProjection const& p)
{
    if (p.current.empty()) {
        return;
    }
    // JsonMessage allows one array per message; `options` wins for
    // selects, whose single current value travels as `value`.
    if (p.kind == WidgetKind::select) {
        w.field("value", p.current.front());
    } else {
        write_values(w, p);
    }
}

/// Everything a "widget" message says of @p spec, a control of @p entity_id.
void write_widget(JsonWriter& w, Eui64 const& entity_id, WidgetSpec const& spec)
{
    write_address(w, "widget", entity_id, spec);
    write_widget_names(w, spec);
    write_widget_kind(w, spec.projection);
    write_widget_details(w, spec);
    write_widget_current(w, spec.projection);
}

/// Everything a "value" message says of @p spec: its values, and, for a
/// control that is or has been not known, whether it is known now, so that
/// a client hears of it becoming known too.
void write_value(JsonWriter& w, Eui64 const& entity_id, WidgetSpec const& spec)
{
    write_address(w, "value", entity_id, spec);
    write_values(w, spec.projection);
    if (spec.projection.unknown || spec.unknown_seen) {
        w.field("unknown", spec.projection.unknown);
    }
}

}  // namespace

auto WidgetBridge::message_widget(EntityWidgets const& e, WidgetSpec const& spec) -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    write_widget(w, e.entity_id, spec);
    w.end_object();
    return out;
}

auto WidgetBridge::message_entity_done(EntityWidgets const& e) -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("op", "entity_done");
    w.field_hex64("entity", e.entity_id.to_uint64());
    w.end_object();
    return out;
}

auto WidgetBridge::message_departed(Eui64 const& entity_id) -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("op", "departed");
    w.field_hex64("entity", entity_id.to_uint64());
    w.end_object();
    return out;
}

namespace {

/// A group's name and how many widgets it holds.
using GroupCount = std::pair<std::string, std::size_t>;

/// Group names in first-widget order with their widget counts; the
/// block-less remainder rides under "" (the client's Misc bucket).
auto group_counts(EntityWidgets const& e) -> std::vector<GroupCount>
{
    std::vector<GroupCount> groups;
    std::map<std::string_view, std::size_t> at;  // views into groups' keys
    for (auto const& w : e.widgets) {
        auto const [it, inserted] = at.try_emplace(w.group, groups.size());
        if (inserted) {
            groups.push_back({w.group, 1});
        } else {
            ++groups[it->second].second;
        }
    }
    return groups;
}

/// The start of "groups" frame @p seq of @p entity_id, up to its open array
/// of groups.
void begin_groups_frame(JsonWriter& w, Eui64 const& entity_id, std::int64_t const seq)
{
    w.begin_object();
    w.field("op", "groups");
    w.field_hex64("entity", entity_id.to_uint64());
    w.field("seq", seq);
    w.begin_array("groups");
}

/// Groups from the front of @p rest into the open array of @p w, until
/// @p out, which @p w writes to, holds @p target octets; @p rest is left
/// at the first group not written.
void write_group_entries(JsonWriter& w, std::string const& out, std::span<GroupCount const>& rest, std::size_t const target)
{
    while ((!rest.empty()) && (out.size() < target)) {
        w.begin_object();
        w.field("name", rest.front().first);
        w.field("count", std::int64_t(rest.front().second));
        w.end_object();
        rest = rest.subspan(1);
    }
}

/// The end of a "groups" frame; @p last says no frame follows it.
void end_groups_frame(JsonWriter& w, bool const last)
{
    w.end_array();
    w.field("last", last);
    w.end_object();
}

/// "groups" frame @p seq of @p entity_id: groups from the front of @p rest
/// until the frame holds @p target octets. @p rest is left at the first
/// group the frame does not hold.
auto groups_frame(Eui64 const& entity_id, std::int64_t const seq, std::span<GroupCount const>& rest, std::size_t const target)
    -> std::string
{
    std::string out;
    JsonWriter w{out};
    begin_groups_frame(w, entity_id, seq);
    write_group_entries(w, out, rest, target);
    end_groups_frame(w, rest.empty());
    return out;
}

}  // namespace

auto WidgetBridge::message_groups(EntityWidgets const& e) const -> std::vector<std::string>
{
    auto const groups = group_counts(e);
    // A jumbo device's summary (the nadia-CP proxy: ~600 CONTROL_BLOCKs)
    // can far exceed the per-connection tx buffer, and ws_send refuses an
    // oversize payload permanently — so the summary ships as a sequence
    // of frames the buffer can always hold; the client accumulates until
    // "last". target stays well under the frame budget so the entry that
    // crosses it still fits.
    std::size_t const target = std::min<std::size_t>(2048, max_ws_payload_ > 512 ? max_ws_payload_ - 256 : 512);
    std::vector<std::string> frames;
    std::span<GroupCount const> rest{groups};
    while ((!rest.empty()) || frames.empty()) {
        frames.push_back(groups_frame(e.entity_id, std::int64_t(frames.size()), rest, target));
    }
    return frames;
}

auto WidgetBridge::message_value(Eui64 const& entity_id, WidgetSpec const& spec) -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    write_value(w, entity_id, spec);
    w.end_object();
    return out;
}

auto WidgetBridge::message_matrix_run(
    Eui64 const& entity_id, WidgetSpec const& spec, std::size_t at, std::span<double const> values) -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("op", "value");
    w.field_hex64("entity", entity_id.to_uint64());
    w.field("control", std::int64_t{spec.control_index});
    w.field("d", "mx");
    w.field("at", std::int64_t(at));
    w.begin_array("values");
    for (auto const v : values) {
        w.element(v);
    }
    w.end_array();
    w.end_object();
    return out;
}

auto WidgetBridge::message_error(std::string_view reason, Eui64 const& entity_id, std::int64_t control_index) -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("op", "error");
    w.field("reason", reason);
    if (entity_id.to_uint64() != 0) {
        w.field_hex64("entity", entity_id.to_uint64());
    }
    if (control_index >= 0) {
        w.field("control", control_index);
    }
    w.end_object();
    return out;
}

}  // namespace statusbar::widget_bridge
