// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The Nadia CP companion proxy entity (docs/history/PLAN.md §13).
//
//   statusbar-nadia-cp-proxy <nadia-host> <nadia-entity-id> <interface>
//       [--port n] (--shape inputs=N,buses=N,... | --discover [--max n])
//
//   nadia-host       IPv4/IPv6/mDNS of the Nadia (text-command port 28034)
//   nadia-entity-id  the Nadia's entity_id (hex, e.g. 0x000732fffe959361);
//                    the proxy's own entity_id derives from it and
//                    association_id links the two
//   interface        network interface for the ATDECC control plane
//   --shape          the loaded design's channel counts (see
//                    parse_nadia_shape); the AEM model is generated from it
//   --discover       count the channels with read-only probes instead
//                    (--max caps each family's probe range, default 128)
//
// The proxy advertises via ADP, serves the generated AEM model, and
// mirrors between AECP and the Core text-command protocol. Ctrl-C to
// stop.

#include "statusbar/atdecc/atdecc_addresses.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/controlplane_devices/nadia_discover.hpp"
#include "statusbar/controlplane_tools/controlplane_tools.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nadia_proxy/nadia_proxy.hpp"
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
using namespace statusbar::controlplane_devices;
using namespace statusbar::controlplane_tools;
using namespace statusbar::nadia_proxy;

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
    constexpr ieee::Eui64 PREFLIGHT_CONTROLLER_ID(0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x00, 0x00, 0x09);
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

// The device may be absent when the proxy starts - powered down, or not
// yet patched in - just as it may go absent later. Startup waits for it
// the way the run loop waits after a loss: a connect attempt every 5 s,
// one line on the first failure and one every ~10 min after, until the
// device answers or the proxy is told to stop. Returns false only on a
// stop request.
template <class Connect, class Error>
bool wait_for_southbound(char const* what, itc::StopToken const& stop, Connect&& connect, Error&& error)
{
    unsigned failed_attempts = 0;
    while (!stop.stop_requested()) {
        if (connect()) {
            if (failed_attempts != 0) {
                fprintf(stderr, "%s succeeded after %u failed attempt(s)\n", what, failed_attempts);
            }
            return true;
        }
        ++failed_attempts;
        if ((failed_attempts == 1) || ((failed_attempts % 120) == 0)) {
            fprintf(stderr, "%s failed (attempt %u): %s; retrying every 5 s\n", what, failed_attempts, error());
        }
        for (int i = 0; (i < 50) && (!stop.stop_requested()); ++i) {
            usleep(100000);
        }
    }
    return false;
}

int usage()
{
    fprintf(
        stderr,
        "usage: statusbar-nadia-cp-proxy <nadia-host> <nadia-entity-id> <interface> "
        "[--port n] (--shape inputs=N,buses=N,outputs=N,listens=N,vgroups=N,bands=N | --discover [--max n])\n"
        "       [--ping-quiet ms] [--ping-timeout ms]   southbound liveness: ping the Core after ms of\n"
        "       silence (default 10000), reconnect when the ping goes unanswered for ms (default 5000);\n"
        "       --ping-quiet 0 disables\n"
        "       A device that does not answer at startup is retried every 5 s until it does.\n");
    return 2;
}

/// One try at getting a lost southbound connection back. @p failed_attempts
/// counts the tries since the loss: the loss is reported on the first, a
/// failure on the first and then on every 120th, and the count returns
/// to zero when the connection is back. True when it is back.
bool reconnect_southbound(NadiaProxy& proxy, unsigned& failed_attempts)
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

}  // namespace

int main(int argc, char** argv)
{  // NOLINT(statusbar-block-statements) a long main that waits for a split
    if (argc < 4) {
        return usage();
    }
    NadiaProxyConfig config;
    config.nadia_host = argv[1];
    auto const entity_id = text::whole_number<std::uint64_t>(argv[2], text::Digits::hex);
    if (!entity_id) {
        fprintf(stderr, "'%s' is not an entity ID in hex digits\n", argv[2]);
        return usage();
    }
    config.nadia_entity_id = *entity_id;
    std::string interface_name = argv[3];
    bool have_shape = false;
    bool discover = false;
    unsigned max = 128;
    for (int i = 4; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> char const* { return (i + 1) < argc ? argv[++i] : nullptr; };
        if (arg == "--discover") {
            discover = true;
        } else if (arg == "--port") {
            if (!read_count_option("--port", next(), PORT_RANGE, config.nadia_port)) {
                return usage();
            }
        } else if (arg == "--max") {
            if (!read_count_option("--max", next(), NADIA_PROBE_RANGE, max)) {
                return usage();
            }
        } else if (arg == "--ping-quiet") {
            if (!read_count_option("--ping-quiet", next(), MILLISECONDS_RANGE, config.southbound_quiet_ms)) {
                return usage();
            }
        } else if (arg == "--ping-timeout") {
            if (!read_count_option("--ping-timeout", next(), MILLISECONDS_RANGE, config.southbound_ping_timeout_ms)) {
                return usage();
            }
        } else if (arg == "--shape") {
            auto v = next();
            if ((!v) || (!parse_nadia_shape(v, config.shape))) {
                fprintf(stderr, "bad --shape (expected inputs=N,buses=N,outputs=N,listens=N,vgroups=N,bands=N)\n");
                return 2;
            }
            have_shape = true;
        } else {
            return usage();
        }
    }
    if (config.nadia_entity_id == 0) {
        fprintf(stderr, "nadia-entity-id must be the device's non-zero entity_id\n");
        return 2;
    }
    if (have_shape == discover) {
        fprintf(stderr, "exactly one of --shape or --discover is required\n");
        return 2;
    }

    auto& stop = itc::install_stop_signal();

    if (discover) {
        // The proxy generates its AEM from the shape at construction, so
        // the probe runs on a throwaway connection first.
        GalaxyClient probe;
        if (!wait_for_southbound(
                "discover connect",
                stop,
                [&] { return probe.connect(config.nadia_host, config.nadia_port); },
                [&] { return probe.error().c_str(); })) {
            fprintf(stderr, "stopped\n");
            return 0;
        }
        config.shape = discover_nadia_shape(probe, max, stderr);
        probe.close();
    }
    if (!nadia_shape_fits(config.shape)) {
        fprintf(stderr, "nadia-cp-proxy: the design has more than %zu control points — refusing to start\n", NADIA_MOST_POINTS);
        return 1;
    }
    // The proxy is given a design only after its model is known to hold all
    // of it, so the model is generated once here to find out.
    if (!build_nadia_proxy_aem_model(build_nadia_namespace(config.shape)).whole) {
        fprintf(
            stderr,
            "nadia-cp-proxy: the design needs more CONTROL, CONTROL_BLOCK or STRINGS descriptors than an entity model "
            "numbers — refusing to start\n");
        return 1;
    }
    if ((config.shape.inputs + config.shape.buses + config.shape.outputs + config.shape.listens + config.shape.vgroups) == 0) {
        fprintf(stderr, "nadia-cp-proxy: the design has no channels (nothing loaded?) — refusing to start\n");
        return 1;
    }

    auto const derived = derive_proxy_entity_id(config.nadia_entity_id);
    if (entity_id_in_use(interface_name, derived)) {
        fprintf(
            stderr,
            "nadia-cp-proxy: refusing to start — entity_id 0x%016llx is already advertised on %s\n"
            "(another proxy instance for this device, or a low-24-bit entity-id collision; "
            "stop the other instance first)\n",
            (unsigned long long)derived,
            interface_name.c_str());
        return 1;
    }
    NadiaProxy proxy(config);
    auto id = proxy.proxy_entity_id().get();
    fprintf(
        stderr,
        "nadia-cp-proxy: entity_id 0x%016llx (mirroring 0x%016llx at %s), %zu control points in %zu CONTROL descriptors\n",
        (unsigned long long)id,
        (unsigned long long)config.nadia_entity_id,
        config.nadia_host.c_str(),
        proxy.ns().size(),
        proxy.aem().count_of(atdecc::aem::DESCRIPTOR_CONTROL));

    if (!wait_for_southbound(
            "southbound connect",
            stop,
            [&] { return proxy.connect_southbound(); },
            [&] { return proxy.client().error().c_str(); })) {
        fprintf(stderr, "stopped\n");
        return 0;
    }
    fprintf(stderr, "southbound connected; state requested\n");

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
        // sleeper, so AECP responses go out with no added latency.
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
