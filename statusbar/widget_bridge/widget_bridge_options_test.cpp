// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The bridge's command line. Pure: argument text in, options, addresses and
// paths out. Nothing is opened, bound or looked up.

#include "statusbar/widget_bridge/widget_bridge_options.hpp"

#include "statusbar/test/test.hpp"

#include <initializer_list>
#include <string>
#include <vector>

#include <sys/socket.h>

using namespace statusbar;
using namespace statusbar::widget_bridge;

namespace {

auto parse(std::initializer_list<char const*> args) -> std::optional<BridgeOptions>
{
    std::vector<char const*> const list{args};
    return parse_bridge_options(list);
}

constexpr std::string_view INSTALLED = "/usr/local/share/statusbar-atdecc-control/widget-bridge-site/manifest.toml";

}  // namespace

TEST(widget_bridge_options, an_interface_alone_takes_every_default)
{
    auto const o = parse({"eth0"});
    EXPECT_TRUE(o.has_value());
    EXPECT_EQ(o->interface_name, std::string{"eth0"});
    EXPECT_EQ(o->port, 8080);
    EXPECT_EQ(o->listen, std::string{"any"});
    EXPECT_TRUE(o->listens_on_every_address());
    EXPECT_TRUE(o->manifest_path.empty());
    EXPECT_FALSE(o->no_site);
    EXPECT_FALSE(o->offline());
    EXPECT_TRUE(o->controller_id_bits == 0x70B3D5EDC2100001ULL);
}

TEST(widget_bridge_options, each_option_is_taken_with_its_value)
{
    auto const o = parse(
        {"en7",
         "--port",
         "8089",
         "--listen",
         "loopback",
         "--manifest",
         "/x/manifest.toml",
         "--backend",
         "raw",
         "--controller-id",
         "0x70B3D5EDC2100002"});
    EXPECT_TRUE(o.has_value());
    EXPECT_EQ(o->interface_name, std::string{"en7"});
    EXPECT_EQ(o->port, 8089);
    EXPECT_EQ(o->listen, std::string{"loopback"});
    EXPECT_FALSE(o->listens_on_every_address());
    EXPECT_EQ(o->manifest_path, std::string{"/x/manifest.toml"});
    EXPECT_EQ(o->backend, std::string{"raw"});
    EXPECT_TRUE(o->controller_id_bits == 0x70B3D5EDC2100002ULL);
}

TEST(widget_bridge_options, the_interface_may_follow_the_options)
{
    auto const o = parse({"--port", "81", "eth0"});
    EXPECT_TRUE(o.has_value());
    EXPECT_EQ(o->interface_name, std::string{"eth0"});
    EXPECT_EQ(o->port, 81);
}

TEST(widget_bridge_options, an_option_without_its_value_breaks_the_usage)
{
    EXPECT_FALSE(parse({"eth0", "--port"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--listen"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--manifest"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--backend"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--controller-id"}).has_value());
    EXPECT_FALSE(parse({"--offline"}).has_value());
    EXPECT_FALSE(parse({"--offline-store", "/store"}).has_value());
}

TEST(widget_bridge_options, a_controller_id_that_is_not_hex_digits_breaks_the_usage)
{
    EXPECT_FALSE(parse({"eth0", "--controller-id", "zz"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--controller-id", "70:b3:d5:ed:c2:10:00:02"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--controller-id", "70B3D5EDC2100002 "}).has_value());
    EXPECT_FALSE(parse({"eth0", "--controller-id", "170B3D5EDC2100002"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--controller-id", ""}).has_value());
    auto const prefixed = parse({"eth0", "--controller-id", "0x70b3d5edc2100002"});
    EXPECT_TRUE(prefixed.has_value());
    EXPECT_TRUE(prefixed.value_or(BridgeOptions{}).controller_id_bits == 0x70B3D5EDC2100002ULL);
}

TEST(widget_bridge_options, a_port_that_is_not_a_number_from_1_to_65535_breaks_the_usage)
{
    EXPECT_TRUE(parse({"eth0", "--port", "1"}).has_value());
    EXPECT_EQ(parse({"eth0", "--port", "65535"})->port, 65535);
    EXPECT_FALSE(parse({"eth0", "--port", "0"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--port", "65536"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--port", "-1"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--port", "80x"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--port", ""}).has_value());
    EXPECT_FALSE(parse({"eth0", "--port", "http"}).has_value());
}

TEST(widget_bridge_options, an_unknown_option_or_a_second_interface_breaks_the_usage)
{
    EXPECT_FALSE(parse({"eth0", "--bind", "loopback"}).has_value());
    EXPECT_FALSE(parse({"eth0", "eth1"}).has_value());
}

TEST(widget_bridge_options, no_interface_is_allowed_only_offline)
{
    EXPECT_FALSE(parse({}).has_value());
    EXPECT_FALSE(parse({"--port", "8080"}).has_value());
    EXPECT_TRUE(parse({"--offline", "model.aem"}).has_value());
    EXPECT_TRUE(parse({"--offline-store", "/store", "abcd"}).has_value());
    EXPECT_TRUE(parse({"--offline-galaxy"}).has_value());
}

TEST(widget_bridge_options, the_offline_options_keep_their_values)
{
    auto const blob = parse({"--offline", "model.aem", "--listen", "loopback"});
    EXPECT_TRUE(blob.has_value());
    EXPECT_TRUE(blob->offline());
    EXPECT_EQ(blob->offline_blob_path, std::string{"model.aem"});
    EXPECT_EQ(blob->listen, std::string{"loopback"});

    auto const store = parse({"--offline-store", "/store", "abcd"});
    EXPECT_TRUE(store.has_value());
    EXPECT_EQ(store->offline_store_dir, std::string{"/store"});
    EXPECT_EQ(store->offline_store_fingerprint, std::string{"abcd"});
}

TEST(widget_bridge_options, offline_galaxy_takes_a_model_only_when_the_next_argument_is_no_option)
{
    auto const named = parse({"--offline-galaxy", "GX-408", "--port", "81"});
    EXPECT_TRUE(named.has_value());
    EXPECT_TRUE(named->offline_galaxy);
    EXPECT_EQ(named->offline_galaxy_model, std::string{"GX-408"});
    EXPECT_EQ(named->port, 81);

    auto const bare = parse({"--offline-galaxy", "--port", "82"});
    EXPECT_TRUE(bare.has_value());
    EXPECT_TRUE(bare->offline_galaxy);
    EXPECT_TRUE(bare->offline_galaxy_model.empty());
    EXPECT_EQ(bare->port, 82);
}

TEST(widget_bridge_options, manifest_and_no_site_together_break_the_usage)
{
    EXPECT_TRUE(parse({"eth0", "--no-site"}).has_value());
    EXPECT_TRUE(parse({"eth0", "--no-site"})->no_site);
    EXPECT_FALSE(parse({"eth0", "--no-site", "--manifest", "/x/manifest.toml"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--manifest", "/x/manifest.toml", "--no-site"}).has_value());
}

TEST(widget_bridge_options, a_listen_value_that_is_no_address_breaks_the_usage)
{
    EXPECT_TRUE(parse({"eth0", "--listen", "any"}).has_value());
    EXPECT_TRUE(parse({"eth0", "--listen", "loopback"}).has_value());
    EXPECT_TRUE(parse({"eth0", "--listen", "192.0.2.7"}).has_value());
    EXPECT_TRUE(parse({"eth0", "--listen", "::1"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--listen", ""}).has_value());
    EXPECT_FALSE(parse({"eth0", "--listen", "localhost"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--listen", "host.example"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--listen", "192.0.2.300"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--listen", "127.0.0.1:8080"}).has_value());
}

TEST(widget_bridge_options, any_listens_on_the_address_the_caller_names_for_every_address)
{
    auto const v6 = listen_address("any", 8080, net::SocketAddress::ipv6_any(8080));
    EXPECT_TRUE(v6.has_value());
    EXPECT_EQ(v6->family(), AF_INET6);
    EXPECT_EQ(v6->to_string(), std::string{"[::]:8080"});

    auto const v4 = listen_address("any", 8080, net::SocketAddress::ipv4_any(8080));
    EXPECT_TRUE(v4.has_value());
    EXPECT_EQ(v4->to_string(), std::string{"0.0.0.0:8080"});
}

TEST(widget_bridge_options, loopback_listens_on_the_ipv4_loopback_address_whatever_every_address_is)
{
    auto const a = listen_address("loopback", 8089, net::SocketAddress::ipv6_any(8089));
    EXPECT_TRUE(a.has_value());
    EXPECT_EQ(a->family(), AF_INET);
    EXPECT_EQ(a->port(), 8089);
    EXPECT_EQ(a->to_string(), std::string{"127.0.0.1:8089"});
}

TEST(widget_bridge_options, a_numeric_address_listens_on_that_address_and_the_port)
{
    auto const every = net::SocketAddress::ipv6_any(81);
    auto const v4 = listen_address("192.0.2.7", 81, every);
    EXPECT_TRUE(v4.has_value());
    EXPECT_EQ(v4->to_string(), std::string{"192.0.2.7:81"});

    auto const v6 = listen_address("::1", 81, every);
    EXPECT_TRUE(v6.has_value());
    EXPECT_EQ(v6->family(), AF_INET6);
    EXPECT_EQ(v6->to_string(), std::string{"[::1]:81"});

    auto const doc = listen_address("2001:db8::7", 81, every);
    EXPECT_TRUE(doc.has_value());
    EXPECT_EQ(doc->to_string(), std::string{"[2001:db8::7]:81"});
}

TEST(widget_bridge_options, text_that_is_no_address_names_none)
{
    auto const every = net::SocketAddress::ipv6_any(81);
    EXPECT_FALSE(listen_address("", 81, every).has_value());
    EXPECT_FALSE(listen_address("localhost", 81, every).has_value());
    EXPECT_FALSE(listen_address("Any", 81, every).has_value());
    EXPECT_FALSE(is_listen_value("not an address"));
    EXPECT_TRUE(is_listen_value("any"));
    EXPECT_TRUE(is_listen_value("loopback"));
    EXPECT_TRUE(is_listen_value("127.0.0.1"));
}

TEST(widget_bridge_options, a_named_manifest_is_served_whether_or_not_a_site_is_installed)
{
    auto const o = parse({"eth0", "--manifest", "/x/manifest.toml"});
    EXPECT_TRUE(o.has_value());
    EXPECT_EQ(site_manifest_path(*o, INSTALLED, true), std::string{"/x/manifest.toml"});
    EXPECT_EQ(site_manifest_path(*o, INSTALLED, false), std::string{"/x/manifest.toml"});
    EXPECT_EQ(site_manifest_path(*o, "", false), std::string{"/x/manifest.toml"});
}

TEST(widget_bridge_options, with_no_manifest_named_the_installed_site_is_served_when_it_is_there)
{
    auto const o = parse({"eth0"});
    EXPECT_TRUE(o.has_value());
    EXPECT_EQ(site_manifest_path(*o, INSTALLED, true), std::string{INSTALLED});
}

TEST(widget_bridge_options, with_no_manifest_named_and_no_installed_site_none_is_served)
{
    auto const o = parse({"eth0"});
    EXPECT_TRUE(o.has_value());
    EXPECT_TRUE(site_manifest_path(*o, INSTALLED, false).empty());
    EXPECT_TRUE(site_manifest_path(*o, "", true).empty());
}

TEST(widget_bridge_options, no_site_serves_none_even_where_a_site_is_installed)
{
    auto const o = parse({"eth0", "--no-site"});
    EXPECT_TRUE(o.has_value());
    EXPECT_TRUE(site_manifest_path(*o, INSTALLED, true).empty());
}

TEST(widget_bridge_options, the_start_line_names_the_address_bound)
{
    EXPECT_EQ(
        listen_urls(net::SocketAddress::ipv6_any(8080), true), std::string{"http://[::]:8080/  ws://[::]:8080/ws (every address)"});
    EXPECT_EQ(
        listen_urls(net::SocketAddress::ipv4_any(80), true), std::string{"http://0.0.0.0:80/  ws://0.0.0.0:80/ws (every address)"});
    EXPECT_EQ(
        listen_urls(net::SocketAddress::ipv4_loopback(8089), false), std::string{"http://127.0.0.1:8089/  ws://127.0.0.1:8089/ws"});
    EXPECT_EQ(listen_urls(net::SocketAddress::ipv6_loopback(8089), false), std::string{"http://[::1]:8089/  ws://[::1]:8089/ws"});
}

//
// Test Runner
//

TEST(widget_bridge_options, each_limit_is_taken_and_the_others_keep_their_defaults)
{
    auto const plain = parse({"eth0"});
    EXPECT_TRUE(plain.has_value());
    EXPECT_EQ(plain->bridge_limits.connections, 4096U);
    EXPECT_EQ(plain->bridge_limits.outbox_octets, 4U * 1024U * 1024U);
    EXPECT_EQ(plain->controller_limits.descriptors_per_type, 60000U);
    EXPECT_EQ(plain->controller_limits.descriptors_per_configuration, 100000U);
    EXPECT_EQ(plain->controller_limits.streams_per_entity, 256U);

    auto const o = parse(
        {"eth0",
         "--max-connections",
         "7",
         "--max-outbox-octets",
         "65536",
         "--max-descriptors-per-type",
         "11",
         "--max-descriptors-per-configuration",
         "12",
         "--max-streams-per-entity",
         "13"});
    EXPECT_TRUE(o.has_value());
    EXPECT_EQ(o->bridge_limits.connections, 7U);
    EXPECT_EQ(o->bridge_limits.outbox_octets, 65536U);
    EXPECT_EQ(o->controller_limits.descriptors_per_type, 11U);
    EXPECT_EQ(o->controller_limits.descriptors_per_configuration, 12U);
    EXPECT_EQ(o->controller_limits.streams_per_entity, 13U);
}

TEST(widget_bridge_options, a_limit_out_of_its_range_breaks_the_usage)
{
    EXPECT_FALSE(parse({"eth0", "--max-connections"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--max-connections", "0"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--max-connections", "-1"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--max-connections", "1x"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--max-connections", "1000000001"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--max-connections", "99999999999999999999"}).has_value());
    EXPECT_TRUE(parse({"eth0", "--max-connections", "1000000000"}).has_value());
    EXPECT_FALSE(parse({"eth0", "--max-outbox-octets", "65535"}).has_value());
}

TEST_MAIN(statusbar_widget_bridge, widget_bridge_options_test)
