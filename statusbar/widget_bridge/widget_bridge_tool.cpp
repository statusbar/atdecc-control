// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The M8 widget bridge server (docs/history/PLAN.md §12).
//
//   statusbar-widget-bridge <interface> [--port n] [--listen address]
//       [--manifest path | --no-site] [--backend raw|avb]
//       [--controller-id 0x...]
//
//   interface      network interface for the ATDECC control plane
//   --port         HTTP/WS listen port (default 8080)
//   --listen       the address listened on: any (default, every IPv6 and
//                  IPv4 address), loopback (127.0.0.1), or a numeric address
//   --manifest     static site manifest (docs/history/PLAN.md §12.5); without it the
//                  installed site is served where it is installed
//   --no-site      serve only /ws
//   --backend      controller backend (default: platform default — the
//                  macOS AVB framework there, raw L2 socket elsewhere)
//   --controller-id  this controller's entity_id (default JDKS bridge id)
//
// Browsers connect to ws://host:port/ws (subprotocol
// "statusbar.widgets.v1"); discovered entities' CONTROL descriptors
// stream out as widget specs, SETs round-trip through AECP, and other
// controllers' changes arrive as unsolicited value pushes. Ctrl-C stops.

#include "statusbar/atdecc_tools/atdecc_controller_service.hpp"
#include "statusbar/controlplane_devices/galaxy_schema.hpp"
#include "statusbar/galaxy_proxy/galaxy_aem_model.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb_aem_model_store.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/widget_bridge/galaxy_widget_labels.hpp"
#include "statusbar/widget_bridge/offline_scenes.hpp"
#include "statusbar/widget_bridge/offline_service.hpp"
#include "statusbar/widget_bridge/widget_bridge.hpp"
#include "statusbar/widget_bridge/widget_bridge_options.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>

using namespace statusbar;
using namespace statusbar::widget_bridge;

namespace {

using Options = BridgeOptions;

/// The manifest of the site this build installs, empty when the build names none.
constexpr std::string_view INSTALLED_SITE_MANIFEST =
#ifdef STATUSBAR_WIDGET_BRIDGE_SITE_MANIFEST
    STATUSBAR_WIDGET_BRIDGE_SITE_MANIFEST;
#else
    "";
#endif

auto now_ns() -> std::int64_t
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// Reactor adapter for a Pollable the bridge owns.
class Borrowed final : public net::Pollable
{
  public:
    explicit Borrowed(net::Pollable* target)
        : target_{target}
    {}
    [[nodiscard]] auto fd() const noexcept -> int override { return target_->fd(); }
    void on_ready(std::int64_t now) override { target_->on_ready(now); }
    void tick(std::int64_t now) override { target_->tick(now); }
    [[nodiscard]] auto finished() const noexcept -> bool override { return target_->finished(); }

  private:
    net::Pollable* target_;
};

auto usage() -> int
{
    std::println(
        stderr,
        "usage: statusbar-widget-bridge <interface> [--port n] [--listen any|loopback|<address>]\n"
        "                               [--manifest path | --no-site]\n"
        "                               [--backend raw|avb] [--controller-id 0x...]\n"
        "                               [--max-connections n] [--max-outbox-octets n]\n"
        "                               [--max-descriptors-per-type n] [--max-descriptors-per-configuration n]\n"
        "                               [--max-streams-per-entity n]\n"
        "  offline (no interface, no network):\n"
        "       statusbar-widget-bridge --offline <blob.aem> [--port n] [--listen ...] [--manifest path]\n"
        "       statusbar-widget-bridge --offline-store <dir> <fingerprint> ...\n"
        "       statusbar-widget-bridge --offline-galaxy [GX-408|GX-816|GX-816-AES3] ...");
    return 2;
}

auto read_file(std::string const& path) -> std::vector<std::uint8_t>
{
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

/// The site manifest @p o asks for: its own, else this build's installed one when it is there.
auto chosen_manifest(Options const& o) -> std::string
{
    std::error_code ignored;
    bool const installed = (!INSTALLED_SITE_MANIFEST.empty()) && std::filesystem::exists(INSTALLED_SITE_MANIFEST, ignored);
    return site_manifest_path(o, INSTALLED_SITE_MANIFEST, installed);
}

/// Loads the static site manifest at @p path into @p manifest; an empty path
/// serves none. False, having said why, when it does not load.
auto load_manifest(std::string const& path, std::optional<http::StaticManifest>& manifest) -> bool
{
    if (path.empty()) {
        std::println(stderr, "No site: only /ws is served");
        return true;
    }
    auto loaded = http::StaticManifest::load(path);
    if (!loaded) {
        std::println(stderr, "Error: manifest '{}' failed to load", path);
        return false;
    }
    manifest.emplace(std::move(*loaded));
    std::println(stderr, "Serving {} static route(s) from {}", manifest->size(), path);
    return true;
}

/// What an offline bridge keeps alive: the GALAXY namespace and model the
/// scene endpoints use (--offline-galaxy only) and the service itself.
struct OfflineState
{
    std::optional<controlplane_devices::GalaxyNamespace> galaxy_ns;
    std::optional<galaxy_proxy::GalaxyAemModel> galaxy_model;
    OfflineControllerService* service = nullptr;
};

auto galaxy_blob(Options const& o, OfflineState& state) -> std::vector<std::uint8_t>
{
    state.galaxy_ns.emplace(controlplane_devices::build_galaxy_816_namespace());
    state.galaxy_model.emplace(galaxy_proxy::build_galaxy_proxy_aem_model(
        *state.galaxy_ns, galaxy_proxy::galaxy_model_banks(o.offline_galaxy_model.empty() ? "GX-816" : o.offline_galaxy_model)));
    return state.galaxy_model->blob;
}

/// Empty, having said why, when the store does not hold the fingerprint.
auto store_blob(Options const& o) -> std::vector<std::uint8_t>
{
    nanoavb::AemModelStore store{o.offline_store_dir};
    auto loaded = store.load_blob(o.offline_store_fingerprint);
    if (!loaded.has_value()) {
        std::println(stderr, "Error: fingerprint '{}' not in store '{}'", o.offline_store_fingerprint, o.offline_store_dir);
        return {};
    }
    return std::move(*loaded);
}

/// Empty, having said why, when the file cannot be read.
auto file_blob(std::string const& path) -> std::vector<std::uint8_t>
{
    auto blob = read_file(path);
    if (blob.empty()) {
        std::println(stderr, "Error: cannot read blob '{}'", path);
    }
    return blob;
}

/// The in-process service over the offline model; null, having said why,
/// when there is no valid model.
auto offline_service(Options const& o, OfflineState& state) -> std::unique_ptr<atdecc_tools::ControllerService>
{
    auto blob = o.offline_galaxy       ? galaxy_blob(o, state)
        : !o.offline_store_dir.empty() ? store_blob(o)
                                       : file_blob(o.offline_blob_path);
    if (blob.empty()) {
        return nullptr;
    }
    auto service = OfflineControllerService::create(std::move(blob));
    if (!service) {
        std::println(stderr, "Error: not a valid .aem descriptor image: {}", service.error().message());
        return nullptr;
    }
    state.service = service->get();
    return std::move(*service);
}

/// The controller on the network; null, having said why, when the backend
/// does not open.
auto network_service(Options const& o) -> std::unique_ptr<atdecc_tools::ControllerService>
{
    ieee::Eui64 controller_id{};
    controller_id.from_uint64(o.controller_id_bits);
    std::string backend_error;
    auto service = atdecc_tools::make_controller_service(o.backend, o.interface_name, controller_id, backend_error);
    if (service == nullptr) {
        std::println(stderr, "Error: {}", backend_error);
    }
    return service;
}

auto make_service(Options const& o, OfflineState& state) -> std::unique_ptr<atdecc_tools::ControllerService>
{
    if (!o.offline()) {
        return network_service(o);
    }
    auto service = offline_service(o, state);
    if (service != nullptr) {
        std::println(stderr, "widget bridge OFFLINE: serving the model in-process, no network");
    }
    return service;
}

auto bridge_limits() -> http::HttpLimits
{
    http::HttpLimits limits;
    limits.max_connections = 16;
    limits.max_body = 1U << 20U;  // a full-scene POST body is ~100 KiB
    return limits;
}

void set_limits(WidgetBridgeConfig& config, Options const& o)
{
    config.limits = bridge_limits();
    config.bridge_limits = o.bridge_limits;
    config.controller_limits = o.controller_limits;
}

/// The bridge on the address @p o asks for.
auto bridge_config(Options const& o, http::StaticManifest const* site, WidgetLabelProvider* labels) -> WidgetBridgeConfig
{
    WidgetBridgeConfig config;
    // parse_bridge_options() took only a --listen value that names an address.
    config.bind = listen_address(o.listen, o.port, all_interfaces_address(o.port)).value_or(config.bind);
    set_limits(config, o);
    config.site = site;
    config.labels = labels;
    return config;
}

/// Scene capture/recall against the offline state (docs/history/PLAN.md §12.8), where
/// the offline model is a GALAXY one. False when the routes do not register.
auto register_scenes(OfflineState& state, WidgetBridge& bridge, std::optional<OfflineGalaxyScenes>& scenes) -> bool
{
    if ((state.service == nullptr) || (!state.galaxy_ns.has_value())) {
        return true;
    }
    scenes.emplace(*state.galaxy_ns, state.galaxy_model->binding, *state.service, bridge);
    if (!scenes->register_routes()) {
        std::println(stderr, "Error: cannot register /scene routes");
        return false;
    }
    std::println(stderr, "scene endpoints: GET /scene/capture  POST /scene/recall");
    return true;
}

void announce(Options const& o, WidgetBridgeConfig const& config)
{
    std::println(
        stderr,
        "widget bridge on {}: {}",
        o.offline() ? "(offline)" : o.interface_name,
        listen_urls(config.bind, o.listens_on_every_address()));
}

/// Runs the bridge until a stop signal.
void serve(WidgetBridge& bridge)
{
    auto& stop = statusbar::itc::install_stop_signal();
    net::MessageReactor reactor{stop, now_ns, 10};
    // The reactor tolerates fd() == -1 (framework backends deliver via
    // their own marshalling; tick still runs) — add both unconditionally.
    reactor.add(std::make_unique<Borrowed>(&bridge.http_server()));
    reactor.add(std::make_unique<Borrowed>(&bridge.controller()));
    while (!stop.stop_requested()) {
        reactor.poll_once(50);
        bridge.pump(now_ns());
    }
}

/// Registers the scene routes, says where the bridge listens, and serves.
auto start_and_serve(Options const& o, OfflineState& state, WidgetBridge& bridge, WidgetBridgeConfig const& config) -> int
{
    std::optional<OfflineGalaxyScenes> scenes;
    if (!register_scenes(state, bridge, scenes)) {
        return 1;
    }
    announce(o, config);
    serve(bridge);
    std::println(stderr, "widget bridge stopped");
    return 0;
}

/// The bridge over @p service, served until a stop signal. 0, or 1 when it
/// cannot start.
auto run(
    Options const& o,
    OfflineState& state,
    std::unique_ptr<atdecc_tools::ControllerService> service,
    http::StaticManifest const* site) -> int
{
    // GALAXY proxy models get their schema enum labels (a non-galaxy
    // entity_model_id costs one map miss).
    static GalaxyWidgetLabels galaxy_labels;
    WidgetBridgeConfig const config = bridge_config(o, site, &galaxy_labels);
    auto const bridge = WidgetBridge::create(std::move(service), config);
    if (!bridge) {
        std::println(stderr, "Error: cannot serve on {}: {}", config.bind.to_string(), bridge.error().message());
        return 1;
    }
    return start_and_serve(o, state, **bridge, config);
}

}  // namespace

auto main(int argc, char** argv) -> int
{
    auto const options = parse_bridge_options(std::span<char const* const>{argv, static_cast<std::size_t>(argc)}.subspan(1));
    if (!options) {
        return usage();
    }
    static std::optional<http::StaticManifest> manifest;
    static OfflineState offline;  // kept alive for the scene endpoints
    auto service = load_manifest(chosen_manifest(*options), manifest) ? make_service(*options, offline) : nullptr;
    return service == nullptr ? 1 : run(*options, offline, std::move(service), manifest ? &*manifest : nullptr);
}
