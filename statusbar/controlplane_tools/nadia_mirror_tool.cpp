// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Live Nadia CP (Meyer LCS Core) state dump and watch tool over the Core
// text-command port — the NadiaMirror counterpart of statusbar-galaxy-mirror.
//
//   statusbar-nadia-mirror <host> [options]
//
//   --shape k=v,...        the loaded design's channel counts:
//                          inputs, buses, outputs, listens, vgroups, bands
//                          (parametric bands per strip); e.g.
//                          --shape inputs=16,buses=8,outputs=16,bands=8
//   --discover             probe the counts from the device instead
//                          (read-only gets of the per-channel "address"
//                          points); prints the shape it found on stderr
//   (default)              get every namespace pattern, print
//                          path<TAB>value for each reported point, then a
//                          reconciliation summary on stderr
//   --watch                subscribe to every namespace pattern and stream
//                          updates until interrupted
//   --get <addresses>      print raw response lines for one get, command
//                          form ("input 1-8 level")
//   --set <path> <value>   set one control point (canonical path), print
//                          the echo
//   --raw <line>           send one arbitrary command line, print the raw
//                          response
//   --port <n>             text-command port (default 28034)
//   --max <n>              --discover probe ceiling per family (default 64)
//
// <host> may be IPv4, IPv6 (link-local with %scope) or a hostname.
// Every value crosses the wire as text over the text-command port.

#include "statusbar/controlplane_devices/galaxy_client.hpp"
#include "statusbar/controlplane_devices/nadia_ascii.hpp"
#include "statusbar/controlplane_devices/nadia_discover.hpp"
#include "statusbar/controlplane_devices/nadia_mirror.hpp"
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
        "usage: statusbar-nadia-mirror <host> [--port n] [--shape inputs=N,buses=N,outputs=N,listens=N,vgroups=N,bands=N | "
        "--discover [--max n]]\n"
        "         [--watch | --get addresses | --set path value | --raw line]\n");
    return 2;
}

void print_raw(std::string_view line)
{
    fwrite(line.data(), 1, line.size(), stdout);
    fputc('\n', stdout);
}

/// Asks for every value and takes what comes back; false, having said why, when a request does not go out.
bool query_all(GalaxyClient& client, NadiaMirror& mirror)
{
    for (auto const& pattern : mirror.ns().patterns) {
        if (!client.send(nadia_get(pattern.addresses))) {
            fprintf(stderr, "send failed: %s\n", client.error().c_str());
            return false;
        }
        client.drain(300, 30000, [&](std::string_view line) { mirror.consume_line(line, now_ns()); });
    }
    return true;
}

void print_reported(NadiaMirror const& mirror)
{
    auto const& ns = mirror.ns();
    mirror.reported().for_each_set(
        [&](controlplane::ControlPointId h) { printf("%s\t%s\n", ns.adaptor.address_of(h).c_str(), mirror.value_of(h).c_str()); });
}

void print_summary(NadiaMirror const& mirror)
{
    auto const& ns = mirror.ns();
    auto missing = mirror.missing();
    fprintf(
        stderr,
        "\nreported %zu of %zu namespace points (%zu populated); %zu missing; %zu unknown addresses; %zu unknown names; %zu noise "
        "lines\n",
        mirror.reported().count(),
        ns.size(),
        mirror.populated().count(),
        missing.count(),
        mirror.unknown_address_count(),
        mirror.unknown_names().size(),
        mirror.other_count());
}

/// The first forty of the points the device did not report.
void print_missing(NadiaMirror const& mirror)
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

void print_unknown(NadiaMirror const& mirror)
{
    for (auto const& n : mirror.unknown_names()) {
        fprintf(stderr, "unknown: %s\n", n.c_str());
    }
    if (mirror.refused_unknown_names() != 0) {
        fprintf(
            stderr, "unknown: ... %llu more reports, not kept\n", static_cast<unsigned long long>(mirror.refused_unknown_names()));
    }
}

int dump_all(GalaxyClient& client, NadiaMirror& mirror)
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

int watch(GalaxyClient& client, NadiaMirror& mirror)
{
    for (auto const& pattern : mirror.ns().patterns) {
        if (!client.send(nadia_subscribe(pattern.addresses))) {
            fprintf(stderr, "send failed: %s\n", client.error().c_str());
            return 1;
        }
    }
    fprintf(stderr, "subscribed to %zu patterns (%zu points); ctrl-c to stop\n", mirror.ns().patterns.size(), mirror.ns().size());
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
    std::uint16_t port = NADIA_ASCII_PORT;
    unsigned max = 64;
    bool do_discover = false;
    NadiaShape shape;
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
/// false for an option the tool does not know, a number an option does not
/// take or a shape it cannot read.
bool read_option(Arguments& args, Options& options)
{
    std::string arg = args.argv[args.at];
    if (arg == "--port") {
        return controlplane_tools::read_count_option("--port", args.next(), controlplane_tools::PORT_RANGE, options.port);
    }
    if (arg == "--max") {
        return controlplane_tools::read_count_option("--max", args.next(), NADIA_PROBE_RANGE, options.max);
    }
    if (arg == "--shape") {
        if (!parse_nadia_shape(args.next(), options.shape)) {
            return false;
        }
    } else if (arg == "--discover") {
        options.do_discover = true;
    } else if (arg == "--watch") {
        options.mode = "watch";
    } else if ((arg == "--get") || (arg == "--raw")) {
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
/// when it holds something the tool cannot read.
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

/// dump / watch: mirrors the namespace of the shape the command line
/// gave, or of the shape the device answers to when asked to discover it.
int run_mirror(GalaxyClient& client, Options const& options)
{
    NadiaShape shape = options.shape;
    if (options.do_discover) {
        shape = discover_nadia_shape(client, options.max, stderr);
    }
    if (!nadia_shape_fits(shape)) {
        fprintf(stderr, "the design has more than %zu control points\n", NADIA_MOST_POINTS);
        return 1;
    }
    NadiaMirror mirror(build_nadia_namespace(shape));
    return options.mode == "dump" ? dump_all(client, mirror) : watch(client, mirror);
}

/// get / set / raw: sends one command and prints the raw response.
int send_one_command(GalaxyClient& client, Options const& options)
{
    std::string command = options.mode == "get" ? nadia_get(options.pattern)
        : options.mode == "set"                 ? nadia_set(nadia_command_address(options.pattern), options.set_value)
                                                : options.pattern + "\n";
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
    if ((options.mode == "dump") || (options.mode == "watch")) {
        return run_mirror(client, options);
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
