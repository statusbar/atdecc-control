// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/widget_bridge/widget_bridge_options.hpp"

#include "statusbar/text/text_number.hpp"

#include <charconv>
#include <cstdlib>
#include <format>

#include <sys/socket.h>

namespace statusbar::widget_bridge {

namespace {

/// The arguments not yet read.
struct Arguments
{
    std::span<char const* const> rest;

    [[nodiscard]] auto empty() const noexcept -> bool { return rest.empty(); }
    /// The next argument, taken; null when there is none.
    auto take() noexcept -> char const*
    {
        if (rest.empty()) {
            return nullptr;
        }
        char const* const front = rest.front();
        rest = rest.subspan(1);
        return front;
    }
    /// The next argument, taken, when it is not an option; else null.
    auto take_value_if_plain() noexcept -> char const*
    {
        bool const plain = (!rest.empty()) && (!std::string_view{rest.front()}.starts_with("--"));
        return plain ? take() : nullptr;
    }
};

/// @p arg's value taken from @p args into @p into. False when there is none.
auto take_text(Arguments& args, std::string& into) -> bool
{
    char const* const value = args.take();
    if (value != nullptr) {
        into = value;
    }
    return value != nullptr;
}

/// The TCP port @p text names. Nothing when it is not a whole number from 1 to 65535.
auto port_of(std::string_view const text) -> std::optional<std::uint16_t>
{
    std::uint16_t port = 0;
    char const* const end = text.data() + text.size();
    auto const read = std::from_chars(text.data(), end, port, 10);
    bool const whole = (read.ec == std::errc{}) && (read.ptr == end);
    return (whole && (port != 0)) ? std::optional{port} : std::nullopt;
}

/// A TCP port taken from @p args into @p into. False when there is none or it is not a number from 1 to 65535.
auto take_port(Arguments& args, std::uint16_t& into) -> bool
{
    char const* const value = args.take();
    auto const port = port_of(value == nullptr ? std::string_view{} : std::string_view{value});
    into = port.value_or(into);
    return port.has_value();
}

/// An entity ID in hex taken from @p args into @p into. False when there is none, and when it is not
/// hex digits that 64 bits hold, with or without "0x" before them.
auto take_hex64(Arguments& args, std::uint64_t& into) -> bool
{
    char const* const value = args.take();
    std::string_view const text{value == nullptr ? std::string_view{} : std::string_view{value}};
    auto const id = statusbar::text::whole_number<std::uint64_t>(text, statusbar::text::Digits::hex);
    into = id.value_or(into);
    return id.has_value();
}

/// The options that say what is served and where. Nothing when @p arg is not one of them.
auto parse_serving_option(BridgeOptions& o, std::string_view const arg, Arguments& args) -> std::optional<bool>
{
    if (arg == "--port") {
        return take_port(args, o.port);
    }
    if (arg == "--listen") {
        return take_text(args, o.listen);
    }
    if (arg == "--manifest") {
        return take_text(args, o.manifest_path);
    }
    if (arg == "--no-site") {
        o.no_site = true;
        return true;
    }
    return std::nullopt;
}

/// The options that say which controller runs. Nothing when @p arg is not one of them.
auto parse_controller_option(BridgeOptions& o, std::string_view const arg, Arguments& args) -> std::optional<bool>
{
    if (arg == "--backend") {
        return take_text(args, o.backend);
    }
    if (arg == "--controller-id") {
        return take_hex64(args, o.controller_id_bits);
    }
    return std::nullopt;
}

/// The offline options. Nothing when @p arg is not one of them.
auto parse_offline_option(BridgeOptions& o, std::string_view const arg, Arguments& args) -> std::optional<bool>
{
    if (arg == "--offline") {
        return take_text(args, o.offline_blob_path);
    }
    if (arg == "--offline-store") {
        return take_text(args, o.offline_store_dir) && take_text(args, o.offline_store_fingerprint);
    }
    if (arg == "--offline-galaxy") {
        o.offline_galaxy = true;
        char const* const model = args.take_value_if_plain();
        o.offline_galaxy_model = model == nullptr ? std::string{} : std::string{model};
        return true;
    }
    return std::nullopt;
}

/// The interface, the one argument that is not an option. False for a second one or an unknown option.
auto parse_interface(BridgeOptions& o, std::string_view const arg) -> bool
{
    if ((!o.interface_name.empty()) || arg.starts_with("--")) {
        return false;
    }
    o.interface_name = arg;
    return true;
}

/// The argument @p arg, and its values from @p args, taken into @p o. False for one the usage does not allow.
auto parse_option(BridgeOptions& o, std::string_view const arg, Arguments& args) -> bool
{
    if (auto const taken = parse_serving_option(o, arg, args)) {
        return *taken;
    }
    if (auto const taken = parse_controller_option(o, arg, args)) {
        return *taken;
    }
    if (auto const taken = parse_offline_option(o, arg, args)) {
        return *taken;
    }
    return parse_interface(o, arg);
}

/// Whether the options, each well formed, also make sense together.
auto consistent(BridgeOptions const& o) -> bool
{
    bool const has_source = (!o.interface_name.empty()) || o.offline();
    bool const one_site_choice = o.manifest_path.empty() || (!o.no_site);
    return has_source && one_site_choice && is_listen_value(o.listen);
}

}  // namespace

auto parse_bridge_options(std::span<char const* const> const args) -> std::optional<BridgeOptions>
{
    BridgeOptions o;
    Arguments rest{args};
    while (!rest.empty()) {
        std::string_view const arg = rest.take();
        if (!parse_option(o, arg, rest)) {
            return std::nullopt;
        }
    }
    return consistent(o) ? std::optional{o} : std::nullopt;
}

auto listen_address(std::string_view const listen, std::uint16_t const port, net::SocketAddress const& every_address)
    -> std::optional<net::SocketAddress>
{
    if (listen == BridgeOptions::LISTEN_ANY) {
        return every_address;
    }
    if (listen == BridgeOptions::LISTEN_LOOPBACK) {
        return net::SocketAddress::ipv4_loopback(port);
    }
    // An empty host would be the wildcard: only "any" asks for that.
    if (listen.empty()) {
        return std::nullopt;
    }
    auto const parsed = net::SocketAddress::from_string(listen, std::to_string(port), SOCK_STREAM);
    return parsed ? std::optional{*parsed} : std::nullopt;
}

auto is_listen_value(std::string_view const listen) -> bool
{
    return listen_address(listen, 0, net::SocketAddress::ipv4_any(0)).has_value();
}

auto site_manifest_path(BridgeOptions const& o, std::string_view const installed_manifest, bool const installed_is_there)
    -> std::string
{
    if (!o.manifest_path.empty()) {
        return o.manifest_path;
    }
    bool const use_installed = (!o.no_site) && installed_is_there && (!installed_manifest.empty());
    return use_installed ? std::string{installed_manifest} : std::string{};
}

auto listen_urls(net::SocketAddress const& bind, bool const every_address) -> std::string
{
    auto const host_and_port = bind.to_string();
    return std::format(
        "http://{}/  ws://{}/ws{}",
        host_and_port,
        host_and_port,
        every_address ? std::string_view{" (every address)"} : std::string_view{});
}

}  // namespace statusbar::widget_bridge
