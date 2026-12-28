// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

// ConnectionModel: the widget bridge's view of stream connections. It
// keeps every built entity's STREAM_INPUTs and STREAM_OUTPUTs (from the
// descriptor crawl) and which talker output each listener input takes
// (from the controller's passive ACMP observation and its GET_RX_STATE
// probes), and turns a browser's connect or disconnect into the
// controller actions to send: SET_STREAM_FORMAT on the listener first
// when its current format does not take the talker's but a listed one
// does, then CONNECT_RX; or DISCONNECT_RX.
//
// It answers each request with a "result" for the asking browser, and
// every change it learns of (any controller's) as a "connection" or
// "unconnected" for every browser. One request at a time per listener
// input; a second one while it runs is refused.
//
// Pure model: it sends nothing and reads no clock. The bridge feeds it
// ControllerEvents and carries out the actions and messages it returns.

#include "statusbar/atdecc_tools/atdecc_aem_validate.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_model.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/widget_bridge/widget_bridge_limits.hpp"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace statusbar::widget_bridge {

/// What a stream carries, from its format's subtype.
enum class StreamKind : std::uint8_t
{
    audio,  ///< IEC 61883-6 (AM824) or AAF
    clock,  ///< CRF
    other,
};

/// One STREAM_INPUT or STREAM_OUTPUT as the browser sees it.
struct StreamEnd
{
    std::uint16_t uid = 0;  ///< the descriptor index: the ACMP unique ID
    std::string name;
    std::uint64_t format = 0;            ///< current_format
    std::vector<std::uint64_t> formats;  ///< the formats list
    StreamKind kind = StreamKind::other;
};

struct EntityStreams
{
    std::vector<StreamEnd> inputs;
    std::vector<StreamEnd> outputs;
};

/// One end of a connection: an entity and the unique ID of its stream.
struct Endpoint
{
    ieee::Eui64 entity{};
    std::uint16_t uid = 0;

    auto operator<=>(Endpoint const&) const = default;
};

[[nodiscard]] auto stream_kind_of(std::uint64_t format) noexcept -> StreamKind;
[[nodiscard]] auto stream_kind_name(StreamKind kind) noexcept -> std::string_view;

/// Whether a formats-list entry @p listed takes the format @p wanted. An AAF
/// or AM824 entry with its "up to" bit (AAF ut, AM824 ut) takes the same
/// format with from one to as many channels; any other entry takes itself.
[[nodiscard]] auto format_covers(std::uint64_t listed, std::uint64_t wanted) noexcept -> bool;

/// How a talker output fits a listener input.
enum class Fit : std::uint8_t
{
    compatible,             ///< the listener's current format takes the talker's
    needs_listener_format,  ///< a format in the listener's list takes it: set that first
    incompatible,           ///< nothing the listener lists takes it
};

[[nodiscard]] auto stream_fit(StreamEnd const& talker_output, StreamEnd const& listener_input) -> Fit;

/// The streams of a crawled model: its STREAM_INPUT and STREAM_OUTPUT descriptors.
[[nodiscard]] auto streams_of(std::vector<atdecc_tools::RawDescriptor> const& raws) -> EntityStreams;

/// A message for one browser (@p slot) or for every browser (no slot).
struct Outbound
{
    std::optional<std::size_t> slot;
    std::string message;
};

/// What the bridge carries out after a model call.
struct ModelOutput
{
    std::vector<Outbound> messages;
    std::vector<atdecc_tools::ControllerAction> actions;
};

/// A browser's connect or disconnect. A disconnect names only the listener
/// input; the model knows the talker.
struct ConnectionRequest
{
    std::size_t slot = 0;
    std::string req;  ///< the browser's request id, echoed in its result
    Endpoint talker{};
    Endpoint listener{};
};

class ConnectionModel
{
  public:
    /// A model that knows at most @p max_connections connections at once.
    explicit ConnectionModel(std::size_t const max_connections = BridgeLimits{}.connections)
        : max_connections_{max_connections}
    {}

    [[nodiscard]] auto knows(ieee::Eui64 const& entity) const -> bool;
    [[nodiscard]] auto entity_ids() const -> std::vector<ieee::Eui64>;
    [[nodiscard]] auto streams(ieee::Eui64 const& entity) const -> EntityStreams const*;

    /// A built entity's streams; returns their "stream" messages.
    auto add_entity(ieee::Eui64 const& entity, EntityStreams streams) -> std::vector<std::string>;
    /// A departed entity. Connections to its talker outputs stay: a Milan
    /// listener keeps its binding while its talker is away.
    void remove_entity(ieee::Eui64 const& entity);

    auto observe(atdecc_tools::ControllerEvent const& event) -> ModelOutput;

    auto connect(ConnectionRequest const& request) -> ModelOutput;
    auto disconnect(ConnectionRequest const& request) -> ModelOutput;

    /// Everything a newly connected browser needs: every stream, every connection.
    [[nodiscard]] auto replay() const -> std::vector<std::string>;

    [[nodiscard]] auto talker_of(Endpoint const& listener) const -> std::optional<Endpoint>;
    [[nodiscard]] auto connection_count() const noexcept -> std::size_t { return connections_.size(); }
    /// Connections of listener inputs that were not kept because the limit was reached.
    [[nodiscard]] auto refused_connections() const noexcept -> std::uint64_t { return refused_connections_; }
    [[nodiscard]] auto busy(Endpoint const& listener) const -> bool { return pending_.contains(listener); }

  private:
    enum class Step : std::uint8_t
    {
        set_format,  ///< SET_STREAM_FORMAT sent to the listener
        connect,     ///< CONNECT_RX sent
        disconnect,  ///< DISCONNECT_RX sent
    };
    struct Pending
    {
        std::size_t slot = 0;
        std::string req;
        Endpoint talker{};
        Step step = Step::connect;
    };

    [[nodiscard]] auto find_input(Endpoint const& listener) const -> StreamEnd const*;
    [[nodiscard]] auto find_output(Endpoint const& talker) const -> StreamEnd const*;
    [[nodiscard]] auto refusal(ConnectionRequest const& request) const -> std::optional<std::string>;
    auto start_connect(ConnectionRequest const& request, Fit fit) -> ModelOutput;
    auto on_added(Endpoint const& talker, Endpoint const& listener) -> ModelOutput;
    auto on_removed(Endpoint const& listener) -> ModelOutput;
    auto on_acmp_done(atdecc_tools::AcmpCommandCompletedEvent const& done) -> ModelOutput;
    auto on_format_done(atdecc_tools::CommandCompletedEvent const& done) -> ModelOutput;
    auto finish(Endpoint const& listener, bool ok, std::string_view text) -> ModelOutput;

    std::map<ieee::Eui64, EntityStreams> streams_;
    std::size_t max_connections_;
    std::uint64_t refused_connections_{0};
    std::map<Endpoint, Endpoint> connections_;  ///< listener input -> talker output
    std::map<Endpoint, Pending> pending_;       ///< by listener input
};

// The model's WS messages (statusbar.widgets.v1 additions).
[[nodiscard]] auto message_stream(ieee::Eui64 const& entity, bool input, StreamEnd const& stream) -> std::string;
[[nodiscard]] auto message_connection(Endpoint const& talker, Endpoint const& listener) -> std::string;
[[nodiscard]] auto message_unconnected(Endpoint const& listener) -> std::string;
[[nodiscard]] auto message_result(std::string_view req, bool ok, std::string_view text) -> std::string;

}  // namespace statusbar::widget_bridge
