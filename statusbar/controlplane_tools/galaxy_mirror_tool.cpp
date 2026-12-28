// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Live GALAXY state dump and watch tool (M4 acceptance: dump live values
// to compare against Compass).
//
//   statusbar-galaxy-mirror <host> [options]
//
//   (default)              query every schema category, print path<TAB>value
//                          for each reported point, then a reconciliation
//                          summary (missing / unknown paths) on stderr
//   --watch <pattern>      subscribe to a path or server-side regex and
//                          stream updates until interrupted
//   --describe <pattern>   print the raw `?` describe response
//   --get <pattern>        print raw response lines for one get
//   --set <path> <value>   set one control point, print the echo
//   --port <n>             ASCII port (default 25003)
//   --throttle <ms>        subscription throttle (default 100)
//
// <host> may be IPv4, IPv6, or mDNS (mslg-gx-816-<serial>.local).

#include "statusbar/controlplane_devices/galaxy_client.hpp"
#include "statusbar/controlplane_devices/galaxy_mirror.hpp"
#include "statusbar/controlplane_tools/controlplane_tools.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

using namespace statusbar;
using namespace statusbar::controlplane_devices;

namespace {

std::uint64_t now_ns()
{
    return std::uint64_t(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

int usage()
{
    fprintf(
        stderr,
        "usage: statusbar-galaxy-mirror <host> [--port n] [--throttle ms]\n"
        "         [--watch pattern | --describe pattern | --get pattern | --set path value]\n");
    return 2;
}

void print_raw(std::string_view line)
{
    fwrite(line.data(), 1, line.size(), stdout);
    fputc('\n', stdout);
}

/// Asks for every value and takes what comes back; false, having said why, when a request does not go out.
bool query_all(GalaxyClient& client, GalaxyMirror& mirror)
{
    static char const* CATEGORIES[] = {
        "/processing/.*",
        "/device/.*",
        "/system/.*",
        "/project/.*",
        "/entity/.*",
        "/status/.*",
    };
    for (auto* pattern : CATEGORIES) {
        if (!client.send(galaxy_get(pattern))) {
            fprintf(stderr, "send failed: %s\n", client.error().c_str());
            return false;
        }
        client.drain(1000, 30000, [&](std::string_view line) { mirror.consume_line(line, now_ns()); });
    }
    return true;
}

void print_reported(GalaxyMirror const& mirror)
{
    auto const& ns = mirror.ns();
    mirror.reported().for_each_set(
        [&](controlplane::ControlPointId h) { printf("%s\t%s\n", ns.adaptor.address_of(h).c_str(), mirror.value_of(h).c_str()); });
}

void print_summary(GalaxyMirror const& mirror)
{
    auto const& ns = mirror.ns();
    auto missing = mirror.missing();
    fprintf(
        stderr,
        "\nreported %zu of %zu schema points; %zu missing; %zu unknown paths; %zu noise lines\n",
        mirror.reported().count(),
        ns.size(),
        missing.count(),
        mirror.unknown_paths().size(),
        mirror.other_count());
}

/// The first forty of the points the device did not report.
void print_missing(GalaxyMirror const& mirror)
{
    auto const& ns = mirror.ns();
    std::size_t listed = 0;
    mirror.missing().for_each_set([&](controlplane::ControlPointId h) {
        if (listed++ < 40) {
            fprintf(stderr, "missing: %s\n", ns.adaptor.address_of(h).c_str());
        }
    });
    if (listed > 40) {
        fprintf(stderr, "missing: ... %zu more\n", listed - 40);
    }
}

void print_unknown(GalaxyMirror const& mirror)
{
    for (auto const& p : mirror.unknown_paths()) {
        fprintf(stderr, "unknown: %s\n", p.c_str());
    }
    if (mirror.refused_unknown_paths() != 0) {
        fprintf(
            stderr, "unknown: ... %llu more reports, not kept\n", static_cast<unsigned long long>(mirror.refused_unknown_paths()));
    }
}

int dump_all(GalaxyClient& client, GalaxyMirror& mirror)
{
    if (!query_all(client, mirror)) {
        return 1;
    }
    print_reported(mirror);
    print_summary(mirror);
    print_missing(mirror);
    print_unknown(mirror);
    return 0;
}

int watch(GalaxyClient& client, GalaxyMirror& mirror, std::string const& pattern, unsigned throttle_ms)
{
    if (!client.send(galaxy_subscribe(pattern, throttle_ms))) {
        fprintf(stderr, "send failed: %s\n", client.error().c_str());
        return 1;
    }
    fprintf(stderr, "subscribed to %s (throttle %u ms); ctrl-c to stop\n", pattern.c_str(), throttle_ms);
    for (;;) {
        int got = client.poll_lines(1000, [&](std::string_view line) {
            auto h = mirror.consume_line(line, now_ns());
            if (h) {
                printf("%s\t%s\n", mirror.ns().adaptor.address_of(*h).c_str(), mirror.value_of(*h).c_str());
                fflush(stdout);
            }
        });
        if (got < 0) {
            fprintf(stderr, "connection lost: %s\n", client.error().c_str());
            return 1;
        }
    }
}

/// What the command line asked for.
struct Options
{
    std::string host;
    std::uint16_t port = GALAXY_ASCII_PORT;
    unsigned throttle_ms = 100;
    std::string mode = "dump";
    std::string pattern;
    std::string set_value;
};

/// The command line as it is read: its arguments and the index of the one
/// in hand.
struct Arguments
{
    int argc;
    char** argv;
    int at;

    /// Moves to the next argument and returns it. A command line that
    /// ends before it prints the usage text and exits.
    char const* next()
    {
        if ((at + 1) >= argc) {
            exit(usage());
        }
        return argv[++at];
    }
};

/// Reads the option in hand, with the values it takes, into @p options;
/// false for an option the tool does not know and for a number an option
/// does not take.
bool read_option(Arguments& args, Options& options)
{
    std::string arg = args.argv[args.at];
    if (arg == "--port") {
        return controlplane_tools::read_count_option("--port", args.next(), controlplane_tools::PORT_RANGE, options.port);
    }
    if (arg == "--throttle") {
        return controlplane_tools::read_count_option(
            "--throttle", args.next(), controlplane_tools::MILLISECONDS_RANGE, options.throttle_ms);
    }
    if ((arg == "--watch") || (arg == "--describe") || (arg == "--get")) {
        options.mode = arg.substr(2);
        options.pattern = args.next();
    } else if (arg == "--set") {
        options.mode = "set";
        options.pattern = args.next();
        options.set_value = args.next();
    } else {
        return false;
    }
    return true;
}

/// Reads the whole command line, which names at least the host; nullopt
/// when it holds an option the tool does not know.
std::optional<Options> read_options(int argc, char** argv)
{
    Options options;
    options.host = argv[1];
    for (Arguments args{argc, argv, 2}; args.at < argc; ++args.at) {
        if (!read_option(args, options)) {
            return std::nullopt;
        }
    }
    return options;
}

/// describe / get / set: sends one command and prints the raw response.
int send_one_command(GalaxyClient& client, Options const& options)
{
    std::string command = options.mode == "describe" ? galaxy_describe(options.pattern)
        : options.mode == "get"                      ? galaxy_get(options.pattern)
                                                     : galaxy_set(options.pattern, options.set_value);
    if (!client.send(command)) {
        fprintf(stderr, "send failed: %s\n", client.error().c_str());
        return 1;
    }
    client.drain(1500, 30000, print_raw);
    return 0;
}

/// Runs the mode the command line chose over the connected @p client.
int run_mode(GalaxyClient& client, Options const& options)
{
    GalaxyMirror mirror;
    if (options.mode == "dump") {
        return dump_all(client, mirror);
    }
    if (options.mode == "watch") {
        return watch(client, mirror, options.pattern, options.throttle_ms);
    }
    return send_one_command(client, options);
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        return usage();
    }
    auto const options = read_options(argc, argv);
    if (!options) {
        return usage();
    }
    GalaxyClient client;
    if (!client.connect(options->host, options->port)) {
        fprintf(stderr, "connect to %s:%u failed: %s\n", options->host.c_str(), options->port, client.error().c_str());
        return 1;
    }
    return run_mode(client, *options);
}
