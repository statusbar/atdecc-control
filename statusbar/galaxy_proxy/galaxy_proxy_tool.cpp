// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The GALAXY companion proxy entity (M6).
//
//   statusbar-galaxy-proxy <galaxy-host> <galaxy-entity-id> <interface>
//       [--port n] [--throttle ms]
//
//   galaxy-host       IPv4/IPv6/mDNS of the GALAXY (ASCII port 25003)
//   galaxy-entity-id  the GALAXY's entity_id (hex, e.g. 0x001cabfffe00c8f0);
//                     the proxy's own entity_id derives from it and
//                     association_id links the two
//   interface         network interface for the ATDECC control plane
//
// The proxy advertises via ADP, serves the generated AEM model, and
// mirrors between AECP and the GALAXY ASCII protocol. Ctrl-C to stop.

#include "statusbar/atdecc/atdecc_addresses.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/controlplane_tools/controlplane_tools.hpp"
#include "statusbar/galaxy_proxy/galaxy_proxy.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb_controller.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_rawnet.hpp"
#include "statusbar/text/text_number.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>

using namespace statusbar;
using namespace statusbar::galaxy_proxy;

namespace {

std::uint64_t now_ns()
{
    return std::uint64_t(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// Preflight: is the derived proxy entity_id already advertised by a live
/// entity? Sends a targeted ENTITY_DISCOVER and listens briefly; a dead
/// instance answers nothing, so only a genuinely live holder (another
/// proxy for the same device, or a low-24-bit derivation collision with
/// an unrelated entity) refuses the launch.
bool entity_id_in_use(std::string const& interface_name, std::uint64_t id_bits)
{  // NOLINT(statusbar-block-statements) one preflight in order: the socket, a controller on it, the discover, the wait
    using namespace statusbar::atdecc;
    ieee::Eui64 const id{
        std::uint8_t(id_bits >> 56),
        std::uint8_t(id_bits >> 48),
        std::uint8_t(id_bits >> 40),
        std::uint8_t(id_bits >> 32),
        std::uint8_t(id_bits >> 24),
        std::uint8_t(id_bits >> 16),
        std::uint8_t(id_bits >> 8),
        std::uint8_t(id_bits)};
    constexpr ieee::Eui64 PREFLIGHT_CONTROLLER_ID(0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x00, 0x00, 0x08);
    net::RawnetContext context;
    if (!context.open(interface_name, avtp::AVTP_ETHERTYPE, &ATDECC_MULTICAST_MAC)) {
        return false;  // the proxy's own open will report the real error
    }
    nanoavb::NanoAvbAemController controller{PREFLIGHT_CONTROLLER_ID};
    nanoavb::AemControllerEntityCallbacks callbacks;
    callbacks.send_atdecc_multicast = [&](std::span<std::uint8_t const> packet) -> bool {
        return context.send(&ATDECC_MULTICAST_MAC, packet).has_value();
    };
    callbacks.send_atdecc_unicast = [&](ieee::Eui48 const& dest, std::span<std::uint8_t const> packet) -> bool {
        return context.send(&dest, packet).has_value();
    };
    controller.set_callbacks(std::move(callbacks));
    // A tool's start is the edge: it reads the clock and tells the controller.
    controller.start(statusbar::net::read_told_time());
    controller.discover(id, statusbar::net::read_told_time());

    std::array<std::uint8_t, 2048> buf{};
    auto const deadline = now_ns() + 2'500'000'000ull;
    while (now_ns() < deadline) {
        ieee::Eui48 src{};
        ieee::Eui48 dst{};
        while (true) {
            auto result = context.recv(&src, &dst, buf);
            if ((!result) || (*result <= 0)) {
                break;
            }
            auto payload = std::span<std::uint8_t const>{buf.data(), std::size_t(*result)};
            if ((!payload.empty()) && (payload[0] == avtp::AvtpSubtype::adp) && (payload.size() >= AdpDu::LENGTH)) {
                AdpDu adp{};
                span_load(adp, payload);
                controller.receive_adp(adp, src, std::int64_t(now_ns()));
            }
        }
        controller.tick(std::int64_t(now_ns()));
        if (controller.find_entity(id) != nullptr) {
            return true;
        }
        usleep(20000);
    }
    return false;
}

/// One try at getting a lost southbound connection back. @p failed_attempts
/// counts the tries since the loss: the loss is reported on the first, a
/// failure on the first and then on every 120th, and the count returns
/// to zero when the connection is back. True when it is back.
bool reconnect_southbound(GalaxyProxy& proxy, unsigned& failed_attempts)
{
    if (failed_attempts == 0) {
        fprintf(stderr, "southbound connection lost: %s — reconnecting\n", proxy.client().error().c_str());
    }
    if (proxy.connect_southbound()) {
        fprintf(stderr, "southbound reconnected after %u failed attempt(s); state requested\n", failed_attempts);
        failed_attempts = 0;
        return true;
    }
    ++failed_attempts;
    if ((failed_attempts == 1) || ((failed_attempts % 120) == 0)) {
        fprintf(stderr, "reconnect failed (attempt %u): %s; retrying every 5 s\n", failed_attempts, proxy.client().error().c_str());
    }
    return false;
}

/// Reads @p text into the number of @p config that the option @p arg
/// names. False, with the reason on stderr, when the text is not a number
/// the option takes; true for that and for an option that names no number.
bool read_number_option(std::string const& arg, char const* text, GalaxyProxyConfig& config)
{
    using namespace statusbar::controlplane_tools;
    if (arg == "--port") {
        return read_count_option("--port", text, PORT_RANGE, config.galaxy_port);
    }
    if (arg == "--throttle") {
        return read_count_option("--throttle", text, MILLISECONDS_RANGE, config.subscribe_throttle_ms);
    }
    if (arg == "--ping-quiet") {
        return read_count_option("--ping-quiet", text, MILLISECONDS_RANGE, config.southbound_quiet_ms);
    }
    if (arg == "--ping-timeout") {
        return read_count_option("--ping-timeout", text, MILLISECONDS_RANGE, config.southbound_ping_timeout_ms);
    }
    return true;
}

}  // namespace

int main(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) a long main that waits for a split
    if (argc < 4) {
        fprintf(
            stderr,
            "usage: statusbar-galaxy-proxy <galaxy-host> <galaxy-entity-id> <interface> "
            "[--port n] [--throttle ms] [--model GX-408|GX-816|GX-816-AES3]\n"
            "       [--ping-quiet ms] [--ping-timeout ms]   southbound liveness: ping the device after\n"
            "       ms of silence (default 10000), reconnect when the ping goes unanswered for ms (default\n"
            "       5000); --ping-quiet 0 disables\n");
        return 2;
    }
    GalaxyProxyConfig config;
    config.galaxy_host = argv[1];
    auto const entity_id = text::whole_number<std::uint64_t>(argv[2], text::Digits::hex);
    if (!entity_id) {
        fprintf(stderr, "'%s' is not an entity ID in hex digits\n", argv[2]);
        return 2;
    }
    config.galaxy_entity_id = *entity_id;
    std::string interface_name = argv[3];
    for (int i = 4; (i + 1) < argc; i += 2) {
        std::string arg = argv[i];
        if (arg == "--model") {
            config.model_string = argv[i + 1];
        } else if (!read_number_option(arg, argv[i + 1], config)) {
            return 2;
        }
    }
    if (config.galaxy_entity_id == 0) {
        fprintf(stderr, "galaxy-entity-id must be the device's non-zero entity_id\n");
        return 2;
    }

    auto const derived = derive_proxy_entity_id(config.galaxy_entity_id);
    if (entity_id_in_use(interface_name, derived)) {
        fprintf(
            stderr,
            "galaxy-proxy: refusing to start — entity_id 0x%016llx is already advertised on %s\n"
            "(another proxy instance for this device, or a low-24-bit entity-id collision; "
            "stop the other instance first)\n",
            (unsigned long long)derived,
            interface_name.c_str());
        return 1;
    }
    GalaxyProxy proxy(config);
    auto id = proxy.proxy_entity_id().get();
    fprintf(
        stderr,
        "galaxy-proxy: entity_id 0x%016llx (mirroring 0x%016llx at %s)\n",
        (unsigned long long)id,
        (unsigned long long)config.galaxy_entity_id,
        config.galaxy_host.c_str());

    if (!proxy.connect_southbound()) {
        fprintf(stderr, "southbound connect failed: %s\n", proxy.client().error().c_str());
        return 1;
    }
    fprintf(stderr, "southbound connected; state requested\n");

    auto& stop = itc::install_stop_signal();
    net::MessageReactor reactor{stop, net::monotonic_ns, 10};
    if (auto st = proxy.start(reactor, interface_name, statusbar::net::read_told_time()); !st) {
        fprintf(stderr, "control plane start failed on %s\n", interface_name.c_str());
        return 1;
    }
    fprintf(stderr, "advertising on %s\n", interface_name.c_str());

    // Southbound loss — a closed socket, a write error, or the liveness
    // check giving up on a silent device — is logged once, then the proxy
    // keeps serving the last mirrored state northbound while it retries
    // every 5 s (one progress line every ~10 min) until the device is
    // back, when the full state is re-requested and re-subscribed. No
    // manual restart is needed after a network outage or a device reboot.
    unsigned failed_attempts = 0;
    while (!stop.stop_requested()) {
        (void)reactor.poll_once(10);
        // Southbound drain is non-blocking: the reactor is the only
        // sleeper, so AECP responses go out with no added latency (a full
        // 1121-descriptor crawl must fit a controller's budget).
        if (proxy.poll(0, now_ns()) >= 0) {
            continue;
        }
        if (reconnect_southbound(proxy, failed_attempts)) {
            continue;
        }
        for (int i = 0; (i < 500) && (!stop.stop_requested()); ++i) {
            (void)reactor.poll_once(10);
        }
    }
    // The proxy was started above, and not running is all stop() refuses: nothing is left to undo.
    (void)proxy.stop();
    fprintf(stderr, "stopped\n");
    return 0;
}
