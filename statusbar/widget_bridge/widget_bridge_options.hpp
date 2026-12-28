// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#pragma once

/// @file widget_bridge_options.hpp
/// The command line of statusbar-widget-bridge: its options, the address
/// --listen names, and which site manifest is served. No socket and no file
/// is opened here; the tool tells these functions what it found.

#include "statusbar/atdecc_tools/atdecc_controller_limits.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_service.hpp"
#include "statusbar/net/net_address.hpp"
#include "statusbar/widget_bridge/widget_bridge_limits.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace statusbar::widget_bridge {

/// The command line of statusbar-widget-bridge.
struct BridgeOptions
{
    /// --listen's value for every address of the host.
    static constexpr std::string_view LISTEN_ANY = "any";
    /// --listen's value for the IPv4 loopback address.
    static constexpr std::string_view LISTEN_LOOPBACK = "loopback";

    std::string interface_name;
    std::uint16_t port = 8080;
    std::string listen{LISTEN_ANY};
    std::string manifest_path;
    bool no_site = false;
    std::string backend{atdecc_tools::default_controller_backend()};
    std::uint64_t controller_id_bits = 0x70B3D5EDC2100001ULL;  // JDKS OUI-36, widget-bridge block
    std::string offline_blob_path;
    std::string offline_store_dir;
    std::string offline_store_fingerprint;
    std::string offline_galaxy_model;
    bool offline_galaxy = false;
    BridgeLimits bridge_limits;
    atdecc_tools::ControllerLimits controller_limits;

    /// Whether the bridge serves a model in-process, with no network.
    [[nodiscard]] auto offline() const -> bool
    {
        return (!offline_blob_path.empty()) || (!offline_store_dir.empty()) || offline_galaxy;
    }
    /// Whether --listen asks for every address of the host.
    [[nodiscard]] auto listens_on_every_address() const -> bool { return listen == LISTEN_ANY; }
};

/// The options in @p args, the arguments after the program's name. Nothing
/// where they break the usage: an option the bridge does not have, an option
/// without its value, a --port that is not a number from 1 to 65535, a
/// --max-... limit that is no whole number in its range, no
/// interface outside offline mode, --manifest together with --no-site, or a
/// --listen value that is no address.
[[nodiscard]] auto parse_bridge_options(std::span<char const* const> args) -> std::optional<BridgeOptions>;

/// The address --listen's value @p listen names, on @p port: "any" is
/// @p every_address, "loopback" is 127.0.0.1, and anything else is read as a
/// numeric IPv4 or IPv6 address (a link-local one with its %scope). No name is
/// looked up. Nothing for text that is none of these.
[[nodiscard]] auto listen_address(std::string_view listen, std::uint16_t port, net::SocketAddress const& every_address)
    -> std::optional<net::SocketAddress>;

/// Whether @p listen is a value --listen takes.
[[nodiscard]] auto is_listen_value(std::string_view listen) -> bool;

/// The manifest of the site the bridge serves, empty for none (only /ws is
/// then served): the one --manifest names; else, unless --no-site was given,
/// @p installed_manifest when @p installed_is_there says the installed site
/// can be read.
[[nodiscard]] auto site_manifest_path(BridgeOptions const& o, std::string_view installed_manifest, bool installed_is_there)
    -> std::string;

/// Where a browser reaches a bridge bound to @p bind, as the start line says
/// it: "http://127.0.0.1:8080/  ws://127.0.0.1:8080/ws", with
/// " (every address)" after it when @p every_address.
[[nodiscard]] auto listen_urls(net::SocketAddress const& bind, bool every_address) -> std::string;

}  // namespace statusbar::widget_bridge
