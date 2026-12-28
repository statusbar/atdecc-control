// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

// WidgetBridge (docs/history/PLAN.md §12): the M8 HTTP+WebSocket control
// surface. One ControllerSimple discovers 1722.1 entities and crawls
// their descriptors; one HttpServer serves the web app and the
// "statusbar.widgets.v1" WS subprotocol; this class is the registry and
// translator between them.
//
// Threading: everything runs on the reactor thread. The tool's main
// loop is `reactor.poll_once(...)` + `bridge.pump(now_ns)`; tests call
// pump() by hand with a fake ControllerService.
//
// Entity lifecycle: ControllerSimple's background crawl caches every
// descriptor the CONFIGURATION counts and every one a descriptor it
// reads names as its own (a control block's controls, a unit's blocks).
// The bridge watches the entity directory each pump: a new entity is
// "pending" until the crawl has no read of it left to be answered and
// its ENTITY + CONFIGURATION + every counted CONTROL descriptor is
// cached, then its widgets are built (symbols from derive_aem_symbols
// as stable ids), REGISTER_UNSOLICITED_NOTIFICATION is dispatched, and
// the specs are pushed to every connected client. A crawl that stands
// still for CRAWL_GRACE_NS is taken as it is. A departed entity is
// announced and dropped.
//
// Outbound WS discipline: every message goes through a per-client
// outbox flushed in order while ws_send() accepts — the refusal-based
// send never silently drops or reorders a replay.

#include "statusbar/atdecc_tools/atdecc_controller_service.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_simple.hpp"
#include "statusbar/http/http_server.hpp"
#include "statusbar/http/http_static.hpp"
#include "statusbar/widget_bridge/clock_domains.hpp"
#include "statusbar/widget_bridge/connection_model.hpp"
#include "statusbar/widget_bridge/widget_bridge_limits.hpp"
#include "statusbar/widget_bridge/widget_controls.hpp"
#include "statusbar/widget_bridge/widget_json.hpp"
#include "statusbar/widget_bridge/widget_labels.hpp"

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace statusbar::widget_bridge {

struct WidgetBridgeConfig
{
    net::SocketAddress bind = net::SocketAddress::ipv4_loopback(0);
    http::HttpLimits limits{};
    BridgeLimits bridge_limits{};
    atdecc_tools::ControllerLimits controller_limits{};
    http::StaticManifest const* site = nullptr;  ///< borrowed; may be null
    std::string ws_path = "/ws";

    /// Optional per-option label source (docs/history/PLAN.md §12.2); borrowed. A
    /// control it enumerates is upgraded to a labeled select.
    WidgetLabelProvider* labels = nullptr;
};

/// Every address of the host on @p port, for a bridge that serves the
/// network: the IPv6 wildcard (::) where an IPv6 socket also takes IPv4
/// connections (IPV6_V6ONLY off, the usual default), so a browser
/// reaches it by either address of a .local name; otherwise, and on a host
/// without IPv6, the IPv4 wildcard (0.0.0.0).
[[nodiscard]] auto all_interfaces_address(std::uint16_t port) -> net::SocketAddress;

/// The largest number a client names a control, a selector, a matrix or a
/// stream by: descriptor indexes and stream unique ids are 16 bits.
inline constexpr std::int64_t MOST_CLIENT_INDEX = 65535;

/// The largest cell (row * width + column) a matrix of 16-bit width and
/// height has.
inline constexpr std::int64_t MOST_MATRIX_CELL = (std::int64_t{65535} * 65535) - 1;

/// The most cells a matrix is shown with, 1024 by 1024: the bridge keeps a
/// value for each one, and a MATRIX descriptor's 16-bit width and height
/// can say 65535 by 65535.
inline constexpr std::size_t MOST_MATRIX_CELLS = std::size_t{1} << 20;

/// True when a matrix @p width cells by @p height has no more cells than
/// MOST_MATRIX_CELLS.
[[nodiscard]] constexpr auto matrix_fits(std::uint16_t width, std::uint16_t height) noexcept -> bool
{
    return (std::size_t{width} * height) <= MOST_MATRIX_CELLS;
}

/// The error for a client's "get", "set" or "rename" whose `control` is a
/// number but not a whole one from 0 to MOST_CLIENT_INDEX: what the op
/// answers for a control the entity does not have. Nothing for any other
/// message.
[[nodiscard]] auto client_control_refusal(JsonMessage const& msg) -> std::optional<std::string_view>;

/// One CONTROL or SIGNAL_SELECTOR descriptor projected for the widget
/// layer. A selector widget is always a select: its options index the
/// descriptor's authored source list (labels resolved from the source
/// descriptors' names), its value is the current source's position, and
/// an unauthored selector (no sources) is shown read-only.
struct WidgetSpec
{
    std::uint16_t control_index = 0;  ///< descriptor_index (of its type)
    bool is_selector = false;         ///< SIGNAL_SELECTOR, not CONTROL
    bool is_matrix = false;           ///< MATRIX, not CONTROL
    std::string symbol;               ///< derive_aem_symbols id — stable across renumbering
    std::string name;                 ///< display name: object_name, else localized, else the symbol
    std::string mfr_name;             ///< the fixed localized (manufacturer) name, "" when unauthored
    std::string authored_name;        ///< the blob's authored object_name (what an empty SET_NAME resets to)
    std::string group;                ///< containing CONTROL_BLOCK's name, "" = block-less
    ControlProjection projection;
    std::vector<std::string> value_labels{};  ///< multi-value linear only: per-value localized names, "" where unauthored
    bool refresh_pending = false;             ///< a client "get" awaits its GET_CONTROL result — answer even if unchanged
    bool unknown_seen = false;                ///< the control has been held as not known: its value messages say which it is now
    std::optional<std::int64_t> descriptor_asked_ns{};  ///< CONTROL held as not known: when its descriptor was last asked for again
    atdecc::aem::DescriptorControl descriptor{};        ///< CONTROL only: parsed copy for the value codecs
    std::vector<atdecc::aem::SignalSource> sources{};   ///< selector only: the authored source list

    // Matrix only: grid shape, cell wire type, and the chunked-read
    // cursor (a full grid exceeds one AECP payload, so it loads as
    // row-sliced GET_MATRIX regions; projection.current is the grid).
    std::uint16_t matrix_width = 0;
    std::uint16_t matrix_height = 0;
    std::uint16_t matrix_value_type = 0;
    std::uint16_t grid_next_row = 0;
    bool grid_loaded = false;
    std::vector<std::string> row_labels{};  ///< provider-supplied source names
};

/// Above this widget count an entity is "jumbo": clients get a group
/// summary instead of every widget spec, and open groups on demand (the
/// nadia-CP proxy serves 55k+ CONTROLs — no browser wants those pushed).
inline constexpr std::size_t JUMBO_WIDGET_THRESHOLD = 512;

/// One AVB_INTERFACE descriptor (IEEE 1722.1 7.2.8) projected for the
/// client: the fields the crawl read (identity, gPTP priorities, clock
/// quality, domain, intervals) and the live GET_AVB_INFO state (7.4.40) —
/// the grandmaster it follows, the measured propagation delay, asCapable
/// and the SRP/gPTP flags — polled every AVB_INFO_POLL_NS and refreshed by
/// the entity's unsolicited GET_AVB_INFO notifications.
struct InterfaceInfo
{
    std::uint16_t index = 0;
    std::string name;
    ieee::Eui48 mac{};
    ieee::Eui64 clock_identity{};
    std::uint16_t interface_flags = 0;
    std::uint8_t priority1 = 0;
    std::uint8_t clock_class = 0;
    std::uint16_t offset_scaled_log_variance = 0;
    std::uint8_t clock_accuracy = 0;
    std::uint8_t priority2 = 0;
    std::uint8_t domain_number = 0;
    std::int8_t log_sync_interval = 0;
    std::int8_t log_announce_interval = 0;
    std::int8_t log_pdelay_interval = 0;
    std::uint16_t port_number = 0;

    struct MsrpMapping
    {
        std::uint8_t traffic_class = 0;
        std::uint8_t priority = 0;
        std::uint16_t vlan_id = 0;
    };

    bool live = false;  ///< a GET_AVB_INFO answer has arrived
    ieee::Eui64 gptp_grandmaster_id{};
    std::uint32_t propagation_delay = 0;
    std::uint8_t gptp_domain_number = 0;
    std::uint8_t avb_flags = 0;  ///< atdecc::aem::avb_info_flags
    std::vector<MsrpMapping> msrp_mappings;
    std::int64_t last_poll_ns = 0;
};

struct EntityWidgets
{
    ieee::Eui64 entity_id{};
    std::uint64_t entity_model_id = 0;
    std::string name;

    // Extra ENTITY-descriptor detail for the client's entity header
    // (docs/history/PLAN.md §12.5); all optional — empty/zero fields are omitted.
    std::string vendor;                ///< vendor_name_string, resolved via LOCALE/STRINGS
    std::string model;                 ///< model_name_string, resolved
    std::string firmware;              ///< firmware_version (AtdeccString)
    std::string serial;                ///< serial_number (AtdeccString)
    std::string group;                 ///< group_name (AtdeccString)
    std::uint16_t talker_sources = 0;  ///< talker_stream_sources
    std::uint16_t listener_sinks = 0;  ///< listener_stream_sinks
    std::uint16_t configurations = 0;  ///< configurations_count
    std::uint16_t current_config = 0;  ///< current_configuration

    std::vector<WidgetSpec> widgets;        ///< controls sorted first, then selectors
    std::vector<InterfaceInfo> interfaces;  ///< AVB_INTERFACEs, by descriptor index
    std::vector<ClockDomainInfo> clocks;    ///< CLOCK_DOMAINs, by descriptor index
    std::int64_t clocks_polled_ns = 0;      ///< the last GET_CLOCK_SOURCE; 0 before the first

    /// The live-value sweep (docs/history/PLAN.md §12.2): crawled CONTROL descriptors
    /// carry authored currents, not runtime state, so after unsolicited
    /// registration confirms the bridge GET_CONTROLs every decodable
    /// control. Strictly one in flight per entity — the AEM window is
    /// shared with the crawl, grid reads, and other entities, and a
    /// failed send's completion carries no control index, so serializing
    /// is what makes every control retryable instead of silently skipped.
    std::deque<std::uint16_t> sweep_queue;
    std::int32_t sweep_in_flight = -1;  ///< control index awaited, -1 = none
    int sweep_retries = 0;              ///< consecutive failures for sweep_in_flight

    [[nodiscard]] auto find(std::uint16_t control_index) -> WidgetSpec*;

    [[nodiscard]] auto jumbo() const -> bool { return widgets.size() > JUMBO_WIDGET_THRESHOLD; }
    [[nodiscard]] auto find_selector(std::uint16_t selector_index) -> WidgetSpec*;
    [[nodiscard]] auto find_matrix(std::uint16_t matrix_index) -> WidgetSpec*;
};

class WidgetBridge : public http::WsEndpoint
{
  public:
    /// Listen on the address @p config names and make the bridge there: what the constructor does,
    /// with the error in place of a bridge no page can reach.
    /// @return The bridge, never null, or why it cannot listen; invalid_argument when the
    /// WebSocket path is refused (it does not begin with '/').
    [[nodiscard]] static auto create(std::unique_ptr<atdecc_tools::ControllerService> service, WidgetBridgeConfig config)
        -> StatusValue<std::unique_ptr<WidgetBridge>>;

    /// create() is the way to make one. After this, read open_status() before the bridge is run.
    WidgetBridge(std::unique_ptr<atdecc_tools::ControllerService> service, WidgetBridgeConfig config);

    /// Success when pages can reach the bridge, else why not, as create() gives it.
    [[nodiscard]] auto open_status() const noexcept -> Status const& { return opened_; }
    /// open_status() as a bool.
    [[nodiscard]] auto valid() const -> bool;

    /// The two Pollables to register with the MessageReactor.
    [[nodiscard]] auto http_server() -> http::HttpServer& { return http_; }
    [[nodiscard]] auto controller() -> atdecc_tools::ControllerSimple& { return ctrl_; }

    /// Drive the bridge: drain controller events, reconcile the entity
    /// directory, build newly-complete entities, flush client outboxes.
    /// Call after every reactor poll (and from tests, by hand).
    void pump(std::int64_t now_ns);

    /// Re-read every entity's live values — the control sweep, selector
    /// GETs, and matrix grid loads restart, and changes fan out to the
    /// clients (unchanged values stay quiet). Used after out-of-band
    /// state changes (an offline scene recall).
    void refresh_entity_values(std::int64_t now_ns);

    /// Advertise the offline scene endpoints (docs/history/PLAN.md §12.8) in the
    /// hello frame ("scenes": true) so the site shows its scene
    /// capture/recall buttons only where GET/POST /scene/* exist.
    void set_scene_endpoints() { scene_endpoints_ = true; }

    [[nodiscard]] auto entities() const -> std::map<ieee::Eui64, EntityWidgets> const& { return entities_; }
    /// The stream connections the bridge knows (docs: connection management).
    [[nodiscard]] auto connections() const -> ConnectionModel const& { return connections_; }
    [[nodiscard]] auto client_count() const -> std::size_t { return clients_.size(); }

    // -- WsEndpoint --
    void on_ws_open(std::size_t slot, http::HttpRequest const& request) override;
    void on_ws_message(std::size_t slot, std::span<std::uint8_t const> payload, bool is_text) override;
    void on_ws_closed(std::size_t slot) override;

  private:
    struct Client
    {
        std::deque<std::string> outbox;
        std::size_t outbox_octets = 0;  ///< of the messages in outbox
        /// Messages this client missed since its outbox was full; while there
        /// are any, it gets no others until it has read what waits.
        std::uint64_t missed = 0;
        /// Jumbo entities only: the CONTROL_BLOCK groups this client has
        /// open (entity id -> group names). Widget specs and value pushes
        /// for a jumbo entity reach only clients with the group open.
        std::map<std::uint64_t, std::set<std::string>> open_groups;
        /// The streams and connections have been replayed to this client.
        bool connections_replayed = false;
    };

    /// One event of the controller: routed to what handles its command,
    /// then looked at for what it says of a control held as not known.
    void handle_event(atdecc_tools::ControllerEvent const& event, std::int64_t now_ns);
    /// A completed command or an unsolicited notification, to the handler
    /// of its command.
    void route_event(atdecc_tools::ControllerEvent const& event, std::int64_t now_ns);
    /// A completed command, to the handler of its command.
    void route_completed(atdecc_tools::CommandCompletedEvent const& completed, std::int64_t now_ns);
    /// A completed GET_AVB_INFO, READ_DESCRIPTOR, selector or matrix
    /// command, to its handler when it succeeded; false for any other
    /// command.
    auto route_state_answer(atdecc_tools::CommandCompletedEvent const& completed) -> bool;
    /// Unsolicited registration is confirmed: the entity's grids, control
    /// values and AVB interfaces are read again.
    void reread_after_registration(ieee::Eui64 const& entity_id, std::int64_t now_ns);
    /// What a completed GET_CONTROL means for the entity's sweep: the
    /// control it waits for is done, asked for again, or given up.
    void follow_sweep(atdecc_tools::CommandCompletedEvent const& completed);
    /// A completed GET_CONTROL or SET_CONTROL: its values are taken, or
    /// the clients are told which control was refused or not reached.
    void route_control_answer(atdecc_tools::CommandCompletedEvent const& completed);
    /// An unsolicited notification, to the handler of its command.
    void route_unsolicited(atdecc_tools::UnsolicitedEvent const& unsolicited, std::int64_t now_ns);
    /// What an event means for a control held as not known: an unsolicited
    /// value has its descriptor read again (reread_unknown_control), and a
    /// CONTROL descriptor that was read is taken
    /// (handle_control_descriptor_response).
    void follow_control_knowledge(atdecc_tools::ControllerEvent const& event, std::int64_t now_ns);

    // -- stream connections (ConnectionModel) --
    void observe_connections(atdecc_tools::ControllerEvent const& event, std::int64_t now_ns);
    /// Keep the model's entities in step with the built ones, and replay
    /// streams and connections to clients that have not had them.
    void pump_connections();
    void sync_connection_entities();
    void replay_connections();
    /// Send the model's messages and dispatch its actions.
    void carry_out(ModelOutput const& output, std::int64_t now_ns);
    /// A client's "connect" or "disconnect"; false for any other op.
    auto handle_connection_op(std::size_t slot, JsonMessage const& msg) -> bool;
    [[nodiscard]] static auto connection_request(std::size_t slot, JsonMessage const& msg) -> std::optional<ConnectionRequest>;
    void handle_widget_op(std::size_t slot, JsonMessage const& msg);
    /// Where a CONTROL value payload came from — decides whether an
    /// unchanged value still broadcasts (see the definition).
    enum class ValueSource : std::uint8_t
    {
        set_echo,     ///< a SET_CONTROL completion: always broadcasts
        get_result,   ///< a GET_CONTROL completion (sweep or client "get")
        unsolicited,  ///< an entity push
    };
    void handle_control_response(
        ieee::Eui64 const& entity_id, std::uint8_t aem_status, std::span<std::uint8_t const> response, ValueSource source);
    /// The values a CONTROL answered with become the widget's and the
    /// clients are told, unless @p source lets an unchanged value stay
    /// quiet.
    void take_control_values(ieee::Eui64 const& entity_id, WidgetSpec& spec, std::vector<double> const& values, ValueSource source);
    void start_control_sweep(EntityWidgets& entity);
    void pump_control_sweeps(std::int64_t now_ns);
    void handle_selector_response(ieee::Eui64 const& entity_id, std::span<std::uint8_t const> response);
    void handle_matrix_response(ieee::Eui64 const& entity_id, std::span<std::uint8_t const> response, bool from_get);
    /// The region of a GET_MATRIX or SET_MATRIX body (@p region_bytes: the
    /// region header, then the values) goes into the grid of @p spec, the
    /// clients are told its cells, and a chunk of the first load asks for
    /// the next.
    void take_matrix_region(
        ieee::Eui64 const& entity_id, WidgetSpec& spec, std::span<std::uint8_t const> region_bytes, bool from_get);
    void request_matrix_chunk(ieee::Eui64 const& entity_id, WidgetSpec& spec, std::int64_t now_ns);
    void reconcile_entities(std::int64_t now_ns);
    /// Entities no longer in @p live are announced as departed and dropped.
    void forget_departed(std::set<ieee::Eui64> const& live);
    /// Each discovered entity whose model is in hand gets its widgets.
    void build_pending(std::int64_t now_ns);
    /// Build the entity's widgets once the whole of its model is read
    /// (crawl_settled) and build_entity() has what it needs.
    auto try_build_entity(ieee::Eui64 const& entity_id, std::int64_t now_ns) -> bool;
    /// Whether the controller has no READ_DESCRIPTOR of the entity left to
    /// be answered, or what it has left has not changed for CRAWL_GRACE_NS.
    /// A configuration's descriptor_counts may count only the descriptors
    /// the configuration owns itself (IEEE 1722.1-2021 7.2.2), so the counts
    /// do not say how many CONTROLs an entity has: a control block's are
    /// read when the block is. The crawl having nothing left says it.
    auto crawl_settled(ieee::Eui64 const& entity_id, std::int64_t now_ns) -> bool;
    /// The widgets of an entity from the descriptors cached for it; false
    /// while a descriptor it waits for (ENTITY, CONFIGURATION, what the
    /// counts list, the strings) is not cached.
    auto build_entity(ieee::Eui64 const& entity_id, std::int64_t now_ns) -> bool;
    /// What one build of an entity's widgets reads from the descriptors
    /// cached for it. It is defined beside build_entity().
    struct EntityModel;
    /// Whether a build may go on: true when @p strings_pending is false,
    /// and when the wait for the entity's LOCALE and STRINGS, which starts
    /// when they are first found missing, has lasted STRINGS_GRACE_NS.
    auto strings_settled(ieee::Eui64 const& entity_id, bool strings_pending, std::int64_t now_ns) -> bool;
    /// The entity and its widgets as @p model has them, with the labels of
    /// the label provider: controls, then selectors, then matrices.
    auto widgets_of(EntityModel const& model, ieee::Eui64 const& entity_id) -> EntityWidgets;
    /// A built entity takes its place among the entities: the bridge
    /// registers for its unsolicited notifications, its grids start to
    /// load, and the clients are told of it.
    void install_entity(ieee::Eui64 const& entity_id, EntityWidgets entity, std::int64_t now_ns);
    /// Every client is told of @p entity: the entity, its interfaces, its
    /// widgets (or its groups when it is jumbo), and that it is done.
    void announce_entity(EntityWidgets const& entity);
    void apply_labels(std::uint64_t entity_model_id, WidgetSpec& spec);

    void send_to(std::size_t slot, std::string message);
    void broadcast(std::string const& message);
    void flush_outboxes();
    /// @p message into @p client's outbox, or counted as missed when it has no room.
    void push_to(Client& client, std::string message);
    /// The first message of @p client's outbox, taken out.
    static void pop_from(Client& client);
    /// What waits for the client at @p slot, sent until the socket is busy.
    void flush_outbox(std::size_t slot, Client& client);
    /// Sends the first message of @p client's outbox; false while the socket is busy.
    auto send_first(std::size_t slot, Client& client) -> bool;
    /// A client that has read all that waited is told how many messages it missed.
    static void tell_missed(Client& client);
    /// Fans a widget-scoped message: to everyone for a regular entity, to
    /// clients with the widget's group open for a jumbo one.
    void broadcast_scoped(ieee::Eui64 const& entity_id, WidgetSpec const& spec, std::string const& message);
    void replay_group_to(std::size_t slot, EntityWidgets const& entity, std::string const& group);
    void handle_client_group(std::size_t slot, ieee::Eui64 const& entity_id, std::string const& group, bool open);
    void replay_entities_to(std::size_t slot);

    [[nodiscard]] auto message_hello() const -> std::string;
    void write_hello_fields(JsonWriter& w) const;
    [[nodiscard]] static auto message_entity(EntityWidgets const& e) -> std::string;
    [[nodiscard]] static auto message_widget(EntityWidgets const& e, WidgetSpec const& w) -> std::string;
    [[nodiscard]] auto message_groups(EntityWidgets const& e) const -> std::vector<std::string>;
    [[nodiscard]] static auto message_entity_done(EntityWidgets const& e) -> std::string;
    [[nodiscard]] static auto message_departed(ieee::Eui64 const& entity_id) -> std::string;
    [[nodiscard]] static auto message_value(ieee::Eui64 const& entity_id, WidgetSpec const& w) -> std::string;
    [[nodiscard]] static auto message_matrix_run(
        ieee::Eui64 const& entity_id, WidgetSpec const& w, std::size_t at, std::span<double const> values) -> std::string;
    [[nodiscard]] static auto message_error(std::string_view reason, ieee::Eui64 const& entity_id, std::int64_t control_index)
        -> std::string;

    enum class WidgetAddress : std::uint8_t
    {
        control,
        selector,
        matrix,
    };
    [[nodiscard]] static auto address_of(JsonMessage const& msg) -> WidgetAddress;
    void handle_client_get(
        std::size_t slot, std::uint64_t entity_id, std::int64_t control_index, WidgetAddress address, std::int64_t now_ns);
    /// The widget @p address and @p index name in @p entity_id; nullptr
    /// when the bridge has built no such entity or it has no such widget.
    [[nodiscard]] auto widget_at(ieee::Eui64 const& entity_id, WidgetAddress address, std::uint16_t index) -> WidgetSpec*;
    void handle_client_set(
        std::size_t slot,
        std::uint64_t entity_id,
        std::int64_t control_index,
        WidgetAddress address,
        std::int64_t cell,
        std::span<double const> values,
        std::int64_t now_ns);
    void handle_client_rename(
        std::size_t slot,
        std::uint64_t entity_id,
        std::int64_t control_index,
        WidgetAddress address,
        std::string_view name,
        std::int64_t now_ns);
    void handle_name_response(ieee::Eui64 const& entity_id, std::span<std::uint8_t const> response);

    // -- AVB interfaces: static detail from the crawl, live GET_AVB_INFO --
    /// How often each interface's GET_AVB_INFO is re-read (an entity that
    /// pushes unsolicited GET_AVB_INFO refreshes sooner).
    static constexpr std::int64_t AVB_INFO_POLL_NS = 5'000'000'000;
    void request_avb_info(ieee::Eui64 const& entity_id, InterfaceInfo& iface, std::int64_t now_ns);
    /// Re-read one AVB_INTERFACE descriptor: a proxy fills its gPTP fields
    /// in moments after it starts advertising (mirrored from its device),
    /// so the crawl's copy can predate them.
    void request_interface_descriptor(ieee::Eui64 const& entity_id, InterfaceInfo const& iface, std::int64_t now_ns);
    void handle_interface_descriptor_response(ieee::Eui64 const& entity_id, std::span<std::uint8_t const> response);

    // -- clock domains: the sources from the crawl, the one in force live --
    /// The clock domains of an entity just built, and the clients told.
    void build_clocks(ieee::Eui64 const& entity_id);
    void broadcast_clocks(ieee::Eui64 const& entity_id, EntityWidgets const& entity);
    /// GET_CLOCK_SOURCE of every clock domain of the entity.
    void request_clock_sources(ieee::Eui64 const& entity_id, EntityWidgets& entity, std::int64_t now_ns);
    /// What is read again every AVB_INFO_POLL_NS, for the devices that tell
    /// nobody of a change: the gPTP state and the clock sources.
    void pump_live_state(std::int64_t now_ns);
    /// What an event says of a clock source.
    void follow_clock_sources(atdecc_tools::ControllerEvent const& event, std::int64_t now_ns);
    void handle_clock_command_completed(atdecc_tools::CommandCompletedEvent const& completed, std::int64_t now_ns);
    void handle_set_clock_completed(atdecc_tools::CommandCompletedEvent const& completed, EntityWidgets const& entity);
    /// The source in force as the entity states it; the clients are told
    /// when it changed, and always when @p confirm (their own SET).
    void take_clock_source(ieee::Eui64 const& entity_id, std::span<std::uint8_t const> response, bool confirm);
    /// The clock domain of index @p domain, a number as a message has it;
    /// nullptr for none.
    [[nodiscard]] auto find_clock(ieee::Eui64 const& entity_id, double domain) -> ClockDomainInfo*;
    /// The SET_CLOCK_SOURCE a "set_clock" asks for; nullopt when it names no
    /// such domain or a source the domain does not list.
    [[nodiscard]] auto clock_request(JsonMessage const& msg) -> std::optional<atdecc_tools::ControllerAction>;
    /// A client's "set_clock"; false for any other op.
    auto handle_clock_op(std::size_t slot, JsonMessage const& msg) -> bool;

    // -- a control the entity says it does not know (the u bit, 7.3.6.1) --
    // The bit is in the CONTROL descriptor alone: no command carries it and
    // no notification tells of its change. A control held as not known is
    // one whose values the entity is expected to learn, so when the entity
    // tells of a value for it the bridge reads its descriptor again, no
    // more often than UNKNOWN_REREAD_NS, and tells the clients when the
    // bit has changed. A control that turns not known later is found when
    // the entity is next read as a whole.
    static constexpr std::int64_t UNKNOWN_REREAD_NS = 2'000'000'000;
    /// The widget of CONTROL @p control_index of @p entity_id; nullptr when
    /// the bridge has built no such entity or it has no such control.
    [[nodiscard]] auto widget_of_control(ieee::Eui64 const& entity_id, std::uint16_t control_index) -> WidgetSpec*;
    /// One READ_DESCRIPTOR of CONTROL @p control_index, outside the crawl.
    void request_control_descriptor(ieee::Eui64 const& entity_id, std::uint16_t control_index, std::int64_t now_ns);
    /// The control @p response (a GET/SET_CONTROL body) is of, when the
    /// bridge holds it as not known and has not asked lately: its
    /// descriptor is asked for again.
    void reread_unknown_control(ieee::Eui64 const& entity_id, std::span<std::uint8_t const> response, std::int64_t now_ns);
    /// A CONTROL descriptor read again: the widget's u bit follows it, and
    /// the clients are told when it changed.
    void handle_control_descriptor_response(ieee::Eui64 const& entity_id, std::span<std::uint8_t const> response);
    /// The descriptor's gPTP port fields (everything but the name) into @p iface.
    static void fill_interface_fields(InterfaceInfo& iface, atdecc::aem::DescriptorAvbInterface const& d);
    /// fill_interface_fields(), and whether a field changed with it.
    static auto refill_interface_fields(InterfaceInfo& iface, atdecc::aem::DescriptorAvbInterface const& d) -> bool;
    void pump_avb_info(std::int64_t now_ns);
    void handle_avb_info_response(ieee::Eui64 const& entity_id, std::span<std::uint8_t const> response);
    [[nodiscard]] static auto message_interface(EntityWidgets const& e, InterfaceInfo const& iface) -> std::string;
    [[nodiscard]] static auto message_avb_info(EntityWidgets const& e, InterfaceInfo const& iface) -> std::string;

    atdecc_tools::ControllerSimple ctrl_;
    BridgeLimits limits_;
    ConnectionModel connections_;
    http::HttpServer http_;
    std::string ws_path_;
    Status opened_{};  ///< what the constructor's listen and WebSocket route gave
    WidgetLabelProvider* labels_ = nullptr;
    /// The largest WS payload the server's per-connection tx buffer can
    /// stage (ws_send refuses a bigger one FOREVER, not just while
    /// draining). Messages are built under it; flush_outboxes drops any
    /// that slipped through rather than wedging the outbox behind them.
    std::size_t max_ws_payload_ = 0;

    std::map<ieee::Eui64, EntityWidgets> entities_;
    std::set<ieee::Eui64> pending_;  ///< discovered, crawl not yet complete
    std::map<std::size_t, Client> clients_;
    bool scene_endpoints_ = false;

    /// Grace period for LOCALE-chased STRINGS reads once every other
    /// descriptor is cached (names prefer localized strings); on expiry
    /// the entity builds anyway with object_name fallbacks.
    static constexpr std::int64_t STRINGS_GRACE_NS = 10'000'000'000;
    std::map<ieee::Eui64, std::int64_t> strings_deadline_;

    /// How long an entity's crawl may stand still, reads queued and none
    /// answered, before its widgets are built from what was read: a device
    /// that never answers for a descriptor is shown late, not never.
    static constexpr std::int64_t CRAWL_GRACE_NS = 3'000'000'000;
    /// The reads an entity's crawl had left when that number last changed,
    /// and when the grace for it runs out.
    struct CrawlWait
    {
        std::size_t queued = 0;
        std::int64_t deadline_ns = 0;
    };
    std::map<ieee::Eui64, CrawlWait> crawl_waits_;
};

}  // namespace statusbar::widget_bridge
