// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The M8 widget bridge server (docs/history/PLAN.md §12).
//
//   statusbar-widget-bridge <interface> [--port n] [--manifest path]
//       [--backend raw|avb] [--controller-id 0x...]
//
//   interface      network interface for the ATDECC control plane
//   --port         HTTP/WS listen port (default 8080, every IPv6 and IPv4
//                  address)
//   --manifest     static site manifest (docs/history/PLAN.md §12.5); without it only
//                  /ws is served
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

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <optional>
#include <print>
#include <string>

#include <sys/socket.h>

using namespace statusbar;
using namespace statusbar::widget_bridge;

namespace {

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
        "usage: statusbar-widget-bridge <interface> [--port n] [--manifest path]\n"
        "                               [--backend raw|avb] [--controller-id 0x...]\n"
        "  offline (no interface, no network):\n"
        "       statusbar-widget-bridge --offline <blob.aem> [--port n] [--manifest path]\n"
        "       statusbar-widget-bridge --offline-store <dir> <fingerprint> ...\n"
        "       statusbar-widget-bridge --offline-galaxy [GX-408|GX-816|GX-816-AES3] ...");
    return 2;
}

auto read_file(std::string const& path) -> std::vector<std::uint8_t>
{
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

/// The command line.
struct Options
{
    std::string interface_name;
    std::uint16_t port = 8080;
    std::string manifest_path;
    std::string backend{atdecc_tools::default_controller_backend()};
    std::uint64_t controller_id_bits = 0x70B3D5EDC2100001ULL;  // JDKS OUI-36, widget-bridge block
    std::string offline_blob_path;
    std::string offline_store_dir;
    std::string offline_store_fingerprint;
    std::string offline_galaxy_model;
    bool offline_galaxy = false;

    [[nodiscard]] auto offline() const -> bool
    {
        return !offline_blob_path.empty() || !offline_store_dir.empty() || offline_galaxy;
    }
};

/// Takes the argument at argv[i] (and its values, advancing @p i) into @p o.
/// False for one the usage does not allow.
auto parse_option(Options& o, int argc, char** argv, int& i) -> bool
{
    std::string const arg = argv[i];
    auto next = [&]() -> char const* { return (i + 1 < argc) ? argv[++i] : nullptr; };
    if (arg == "--port") {
        auto const* v = next();
        if (v == nullptr) {
            return false;
        }
        o.port = std::uint16_t(std::strtoul(v, nullptr, 10));
    } else if (arg == "--manifest") {
        auto const* v = next();
        if (v == nullptr) {
            return false;
        }
        o.manifest_path = v;
    } else if (arg == "--backend") {
        auto const* v = next();
        if (v == nullptr) {
            return false;
        }
        o.backend = v;
    } else if (arg == "--controller-id") {
        auto const* v = next();
        if (v == nullptr) {
            return false;
        }
        o.controller_id_bits = std::strtoull(v, nullptr, 16);
    } else if (arg == "--offline") {
        auto const* v = next();
        if (v == nullptr) {
            return false;
        }
        o.offline_blob_path = v;
    } else if (arg == "--offline-store") {
        auto const* dir = next();
        auto const* fp = next();
        if (dir == nullptr || fp == nullptr) {
            return false;
        }
        o.offline_store_dir = dir;
        o.offline_store_fingerprint = fp;
    } else if (arg == "--offline-galaxy") {
        o.offline_galaxy = true;
        if (i + 1 < argc && !std::string_view{argv[i + 1]}.starts_with("--")) {
            o.offline_galaxy_model = argv[++i];
        }
    } else if (o.interface_name.empty() && !arg.starts_with("--")) {
        o.interface_name = arg;
    } else {
        return false;
    }
    return true;
}

/// The command line, or nothing where it breaks the usage.
auto parse_options(int argc, char** argv) -> std::optional<Options>
{
    Options o;
    for (int i = 1; i < argc; ++i) {
        if (!parse_option(o, argc, argv, i)) {
            return std::nullopt;
        }
    }
    if (o.interface_name.empty() && !o.offline()) {
        return std::nullopt;
    }
    return o;
}

/// Loads the static site manifest at @p path into @p manifest; an empty path
/// serves none. False, having said why, when it does not load.
auto load_manifest(std::string const& path, std::optional<http::StaticManifest>& manifest) -> bool
{
    if (path.empty()) {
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
    auto service = std::make_unique<OfflineControllerService>(std::move(blob));
    if (!service->valid()) {
        std::println(stderr, "Error: not a valid .aem descriptor image");
        return nullptr;
    }
    state.service = service.get();
    return service;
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

/// The bridge on every address of the host on @p port.
auto bridge_config(std::uint16_t port, http::StaticManifest const* site, WidgetLabelProvider* labels) -> WidgetBridgeConfig
{
    WidgetBridgeConfig config;
    config.bind = all_interfaces_address(port);
    config.limits = bridge_limits();
    config.site = site;
    config.labels = labels;
    return config;
}

/// Scene capture/recall against the offline state (docs/history/PLAN.md §12.8), where
/// the offline model is a GALAXY one. False when the routes do not register.
auto register_scenes(OfflineState& state, WidgetBridge& bridge, std::optional<OfflineGalaxyScenes>& scenes) -> bool
{
    if (state.service == nullptr || !state.galaxy_ns.has_value()) {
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
    char const* const any_host = config.bind.family() == AF_INET6 ? "[::]" : "0.0.0.0";
    std::println(
        stderr,
        "widget bridge on {}: http://{}:{}/  ws://{}:{}/ws (every address)",
        o.offline() ? "(offline)" : o.interface_name,
        any_host,
        o.port,
        any_host,
        o.port);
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
    WidgetBridgeConfig const config = bridge_config(o.port, site, &galaxy_labels);
    WidgetBridge bridge{std::move(service), config};
    if (!bridge.valid()) {
        std::println(stderr, "Error: cannot bind HTTP server on port {}", o.port);
        return 1;
    }
    return start_and_serve(o, state, bridge, config);
}

}  // namespace

auto main(int argc, char** argv) -> int
{
    auto const options = parse_options(argc, argv);
    if (!options) {
        return usage();
    }
    static std::optional<http::StaticManifest> manifest;
    static OfflineState offline;  // kept alive for the scene endpoints
    auto service = load_manifest(options->manifest_path, manifest) ? make_service(*options, offline) : nullptr;
    return service == nullptr ? 1 : run(*options, offline, std::move(service), manifest ? &*manifest : nullptr);
}
