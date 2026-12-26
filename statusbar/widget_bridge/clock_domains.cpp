// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/widget_bridge/clock_domains.hpp"

#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/widget_bridge/widget_json.hpp"

#include <algorithm>
#include <format>
#include <optional>

namespace statusbar::widget_bridge {

using namespace statusbar::atdecc::aem;
using atdecc_tools::RawDescriptor;

namespace {

/// The descriptor of @p type and @p index as a @p D, when it was read whole.
template <typename D>
auto descriptor_of(std::vector<RawDescriptor> const& raws, std::uint16_t type, std::uint16_t index) -> std::optional<D>
{
    auto const it =
        std::ranges::find_if(raws, [&](RawDescriptor const& raw) { return (raw.type == type) && (raw.index == index); });
    if ((it == raws.end()) || (it->data.size() < D::LENGTH)) {
        return std::nullopt;
    }
    D d{};
    span_load_padded(d, make_const_span(it->data));
    return d;
}

/// A localized string reference (7.3.7) in the first LOCALE's strings.
auto localized_name(std::vector<RawDescriptor> const& raws, std::uint16_t reference) -> std::string
{
    auto const ref = parse_localized_description(reference);
    auto const locale = descriptor_of<DescriptorLocale>(raws, DESCRIPTOR_LOCALE, 0);
    if ((!ref.has_value()) || (!locale.has_value())) {
        return {};
    }
    auto const index = std::uint16_t(locale->base_strings.get() + ref->strings_descriptor_index);
    auto const strings = descriptor_of<DescriptorStrings>(raws, DESCRIPTOR_STRINGS, index);
    return strings.has_value() ? std::string{strings->as_string_array()[ref->string_offset]->as_string_view()} : std::string{};
}

template <typename D>
auto name_of(std::vector<RawDescriptor> const& raws, D const& d) -> std::string
{
    auto const own = d.object_name.as_string_view();
    return own.empty() ? localized_name(raws, d.localized_description.get()) : std::string{own};
}

auto type_name(DescriptorClockSource const& source) -> std::string
{
    switch (source.clock_source_type.get()) {
        case CLOCK_SOURCE_TYPE_INTERNAL:
            return "Internal";
        case CLOCK_SOURCE_TYPE_EXTERNAL:
            return "External";
        case CLOCK_SOURCE_TYPE_INPUT_STREAM:
        case CLOCK_SOURCE_TYPE_MEDIA_CLOCK_STREAM:
            return std::format("Stream input {}", source.clock_source_location_index.get());
        default:
            return {};
    }
}

auto source_name(std::vector<RawDescriptor> const& raws, std::uint16_t index) -> std::string
{
    auto const source = descriptor_of<DescriptorClockSource>(raws, DESCRIPTOR_CLOCK_SOURCE, index);
    std::string name;
    if (source.has_value()) {
        name = name_of(raws, *source);
        name = name.empty() ? type_name(*source) : name;
    }
    return name.empty() ? std::format("Source {}", index) : name;
}

auto clock_domain_of(DescriptorClockDomain const& d, std::vector<RawDescriptor> const& raws) -> ClockDomainInfo
{
    ClockDomainInfo out{
        .index = d.descriptor_index.get(), .name = name_of(raws, d), .sources = {}, .current = d.clock_source_index.get()};
    for (auto const& listed : d.used_clock_sources()) {
        out.sources.push_back({.index = listed.get(), .name = source_name(raws, listed.get())});
    }
    return out;
}

void write_clock_fields(JsonWriter& w, ieee::Eui64 const& entity, ClockDomainInfo const& domain)
{
    w.field("op", "clock");
    w.field_hex64("entity", entity.to_uint64());
    w.field("domain", std::int64_t{domain.index});
    w.field("name", domain.name);
    w.field("source", std::int64_t{domain.current});
}

/// The sources as two arrays side by side, the protocol's flat convention.
void write_clock_sources(JsonWriter& w, ClockDomainInfo const& domain)
{
    w.begin_array("source_ids");
    for (auto const& s : domain.sources) {
        w.element(double(s.index));
    }
    w.end_array();
    w.begin_array("source_names");
    for (auto const& s : domain.sources) {
        w.element(std::string_view{s.name});
    }
    w.end_array();
}

void write_clock(JsonWriter& w, ieee::Eui64 const& entity, ClockDomainInfo const& domain)
{
    write_clock_fields(w, entity, domain);
    write_clock_sources(w, domain);
}

}  // namespace

auto clock_domains_of(std::vector<RawDescriptor> const& raws) -> std::vector<ClockDomainInfo>
{
    std::vector<ClockDomainInfo> out;
    for (auto const& raw : raws) {
        if (raw.type != DESCRIPTOR_CLOCK_DOMAIN) {
            continue;
        }
        if (auto const d = descriptor_of<DescriptorClockDomain>(raws, raw.type, raw.index); d.has_value()) {
            out.push_back(clock_domain_of(*d, raws));
        }
    }
    std::ranges::sort(out, {}, &ClockDomainInfo::index);
    return out;
}

auto parse_clock_source(std::span<std::uint8_t const> const response) -> std::optional<ClockSourceReport>
{
    if (response.size() < AemClockSourcePayload::LENGTH) {
        return std::nullopt;
    }
    AemClockSourcePayload p{};
    span_load(p, response.first(AemClockSourcePayload::LENGTH));
    if (p.descriptor_type.get() != DESCRIPTOR_CLOCK_DOMAIN) {
        return std::nullopt;
    }
    return ClockSourceReport{.domain = p.descriptor_index.get(), .source = p.clock_source_index.get()};
}

auto message_clock(ieee::Eui64 const& entity, ClockDomainInfo const& domain) -> std::string
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    write_clock(w, entity, domain);
    w.end_object();
    return out;
}

}  // namespace statusbar::widget_bridge
