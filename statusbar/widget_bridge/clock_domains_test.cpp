// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The clock domains of a crawled model and the messages about them. Pure:
// descriptors in, values and JSON out.

#include "statusbar/widget_bridge/clock_domains.hpp"

#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/widget_bridge/widget_json.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc::aem;
using namespace statusbar::widget_bridge;
using atdecc_tools::RawDescriptor;

namespace {

auto source_descriptor(
    std::uint16_t index, std::uint16_t type, std::uint16_t location, char const* name = "", std::uint16_t localized = 0xFFFF)
    -> RawDescriptor
{
    DescriptorClockSource d{};
    d.object_name.assign(name);
    d.localized_description = localized;
    d.descriptor_index = index;
    d.clock_source_type = type;
    d.clock_source_location_type = DESCRIPTOR_STREAM_INPUT;
    d.clock_source_location_index = location;
    auto const bytes = make_const_span(d);
    return {.type = DESCRIPTOR_CLOCK_SOURCE, .index = index, .data = {bytes.begin(), bytes.end()}};
}

auto domain_descriptor(std::uint16_t index, std::uint16_t current, std::vector<std::uint16_t> const& sources) -> RawDescriptor
{
    DescriptorClockDomain d{};
    d.descriptor_index = index;
    d.clock_source_index = current;
    d.object_name.assign(("domain " + std::to_string(index)).c_str());
    for (auto const s : sources) {
        EXPECT_TRUE(d.push_clock_source(s));
    }
    auto const bytes = make_const_span(d).first(d.wire_size());
    return {.type = DESCRIPTOR_CLOCK_DOMAIN, .index = index, .data = {bytes.begin(), bytes.end()}};
}

auto payload(std::uint16_t type, std::uint16_t domain, std::uint16_t source) -> std::vector<std::uint8_t>
{
    AemClockSourcePayload p{};
    p.descriptor_type = type;
    p.descriptor_index = domain;
    p.clock_source_index = source;
    auto const bytes = make_const_span(p);
    return {bytes.begin(), bytes.end()};
}

}  // namespace

// The sources come in the domain's order, which need not be theirs, and a
// source the domain does not list is left out.
TEST(clock_domains, a_domain_has_the_sources_it_lists_in_its_order)
{
    std::vector<RawDescriptor> const raws{
        source_descriptor(0, CLOCK_SOURCE_TYPE_INTERNAL, 0, "source 0"),
        source_descriptor(1, CLOCK_SOURCE_TYPE_INPUT_STREAM, 0, "source 1"),
        source_descriptor(2, CLOCK_SOURCE_TYPE_INPUT_STREAM, 5, "source 2"),
        domain_descriptor(0, 2, {2, 0})};
    auto const domains = clock_domains_of(raws);
    EXPECT_EQ(domains.size(), 1U);
    EXPECT_TRUE(domains[0].name == "domain 0");
    EXPECT_EQ(domains[0].current, 2U);
    EXPECT_EQ(domains[0].sources.size(), 2U);
    EXPECT_TRUE((domains[0].sources[0].index == 2) && (domains[0].sources[0].name == "source 2"));
    EXPECT_TRUE((domains[0].sources[1].index == 0) && (domains[0].sources[1].name == "source 0"));
}

// Devices leave the names blank: a source is then called by its type and the
// stream input it follows, or by its index when its descriptor was not read.
TEST(clock_domains, a_source_without_a_name_is_called_by_its_type_and_place)
{
    std::vector<RawDescriptor> const raws{
        domain_descriptor(0, 0, {0, 1, 2, 3, 9}),
        source_descriptor(0, CLOCK_SOURCE_TYPE_INTERNAL, 0),
        source_descriptor(1, CLOCK_SOURCE_TYPE_EXTERNAL, 0),
        source_descriptor(2, CLOCK_SOURCE_TYPE_INPUT_STREAM, 5),
        source_descriptor(3, CLOCK_SOURCE_TYPE_EXPANSION, 0)};
    auto const domains = clock_domains_of(raws);
    EXPECT_EQ(domains.size(), 1U);
    std::array<char const*, 5> const names{"Internal", "External", "Stream input 5", "Source 3", "Source 9"};
    EXPECT_EQ(domains[0].sources.size(), names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        EXPECT_TRUE(domains[0].sources[i].name == names[i]);
    }
}

// The manufacturer's name is in the STRINGS of the first LOCALE; a name the
// user gave goes before it.
TEST(clock_domains, a_localized_name_is_used_where_there_is_no_object_name)
{
    DescriptorLocale locale{};
    locale.number_of_strings = 1;
    locale.base_strings = 4;
    auto const locale_bytes = make_const_span(locale);
    DescriptorStrings strings{};
    strings.string_2.assign("Word Clock");
    auto const strings_bytes = make_const_span(strings);
    std::vector<RawDescriptor> const raws{
        {.type = DESCRIPTOR_LOCALE, .index = 0, .data = {locale_bytes.begin(), locale_bytes.end()}},
        {.type = DESCRIPTOR_STRINGS, .index = 4, .data = {strings_bytes.begin(), strings_bytes.end()}},
        source_descriptor(0, CLOCK_SOURCE_TYPE_EXTERNAL, 0, "", 2),
        source_descriptor(1, CLOCK_SOURCE_TYPE_EXTERNAL, 0, "Mine", 2),
        domain_descriptor(0, 0, {0, 1})};
    auto const domains = clock_domains_of(raws);
    EXPECT_EQ(domains.size(), 1U);
    EXPECT_TRUE(domains[0].sources[0].name == "Word Clock");
    EXPECT_TRUE(domains[0].sources[1].name == "Mine");
}

TEST(clock_domains, domains_come_by_index_and_a_cut_off_descriptor_is_no_domain)
{
    auto cut = domain_descriptor(2, 0, {0});
    cut.data.resize(DescriptorClockDomain::LENGTH - 1);
    std::vector<RawDescriptor> const raws{domain_descriptor(1, 0, {0}), cut, domain_descriptor(0, 0, {0})};
    auto const domains = clock_domains_of(raws);
    EXPECT_EQ(domains.size(), 2U);
    EXPECT_TRUE((domains[0].index == 0) && (domains[1].index == 1));
}

TEST(clock_domains, a_response_is_read_only_when_it_is_whole_and_of_a_clock_domain)
{
    auto const good = parse_clock_source(payload(DESCRIPTOR_CLOCK_DOMAIN, 3, 7));
    EXPECT_TRUE(good.has_value() && (good->domain == 3) && (good->source == 7));
    EXPECT_FALSE(parse_clock_source(payload(DESCRIPTOR_CONTROL, 3, 7)).has_value());
    auto cut = payload(DESCRIPTOR_CLOCK_DOMAIN, 3, 7);
    cut.pop_back();
    EXPECT_FALSE(parse_clock_source(cut).has_value());
}

TEST(clock_domains, the_message_carries_the_sources_and_the_one_in_force)
{
    ClockDomainInfo const domain{
        .index = 1, .name = "Media", .sources = {{.index = 4, .name = "Local \"A\""}, {.index = 2, .name = "Input"}}, .current = 2};
    auto const msg = json_scan(message_clock(ieee::Eui64{}.from_uint64(0x0102030405060708ULL), domain));
    EXPECT_TRUE(msg.has_value());
    if (!msg.has_value()) {
        return;
    }
    EXPECT_TRUE(msg->string_of("op") == "clock");
    EXPECT_TRUE(msg->hex64_of("entity") == 0x0102030405060708ULL);
    EXPECT_TRUE((msg->number_of("domain") == 1.0) && (msg->number_of("source") == 2.0));
    auto const* const ids = msg->array_of("source_ids");
    auto const* const names = msg->array_of("source_names");
    EXPECT_TRUE((ids != nullptr) && (ids->numbers == (std::vector<double>{4.0, 2.0})));
    EXPECT_TRUE((names != nullptr) && (names->strings == (std::vector<std::string>{"Local \"A\"", "Input"})));
}

TEST_MAIN(statusbar_widget_bridge, clock_domains_test)
