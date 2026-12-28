// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/controlplane_devices/galaxy_mirror.hpp"

#include "statusbar/controlplane_devices/galaxy_ascii.hpp"

#include <algorithm>
#include <cstdlib>

namespace statusbar::controlplane_devices {

using controlplane::ControlPointId;

namespace {

/// True when every character of @p value is one a plain decimal number
/// is written with: a digit, a sign, a point or an exponent letter.
bool has_only_decimal_characters(std::string const& value)
{
    for (char c : value) {
        if (((c < '0') || (c > '9')) && (c != '-') && (c != '+') && (c != '.') && (c != 'e') && (c != 'E')) {
            return false;
        }
    }
    return true;
}

/// The bit pattern of @p value read as a decimal number; nullopt when the
/// number does not take up all of @p value.
std::optional<std::uint64_t> decimal_bits(std::string const& value)
{
    char* end = nullptr;
    double num = std::strtod(value.c_str(), &end);
    if (end != (value.c_str() + value.size())) {
        return std::nullopt;
    }
    return controlplane::value_bits(num);
}

/// Scalar encoding for the Instance's flat value array: booleans become
/// 0/1, plain decimal numbers their bit pattern; anything else (strings,
/// hex ids, dates) lives only in the mirror's string store.
std::optional<std::uint64_t> scalar_bits(std::string const& value)
{
    if (value == "true") {
        return controlplane::value_bits(1.0);
    }
    if (value == "false") {
        return controlplane::value_bits(0.0);
    }
    if (value.empty()) {
        return std::nullopt;
    }
    if (!has_only_decimal_characters(value)) {
        return std::nullopt;
    }
    return decimal_bits(value);
}

}  // namespace

GalaxyMirror::GalaxyMirror()
    : GalaxyMirror(build_galaxy_816_namespace())
{}

GalaxyMirror::GalaxyMirror(GalaxyNamespace ns, UnknownNameLimits const unknown_limits)
    : ns_(std::move(ns))
    , instance_(ns_.model, controlplane::Role::controller)
    , values_(ns_.size())
    , reported_(ns_.size())
    , unknown_paths_(unknown_limits)
{}

std::optional<ControlPointId> GalaxyMirror::consume_line(std::string_view line, std::uint64_t now_ns)
{
    auto parsed = parse_galaxy_line(line);
    switch (parsed.kind) {
        case GalaxyLineKind::empty:
            return std::nullopt;
        case GalaxyLineKind::describe:
            ++describe_count_;
            return std::nullopt;
        case GalaxyLineKind::other:
            ++other_count_;
            return std::nullopt;
        case GalaxyLineKind::value:
            break;
    }
    return take_report(parsed.path, parsed.value, now_ns);
}

std::optional<ControlPointId> GalaxyMirror::take_report(
    std::string_view const path, std::string_view const value, std::uint64_t const now_ns)
{
    ++value_report_count_;
    auto h = ns_.resolve_address(path);
    if (!h) {
        unknown_paths_.note(path);
        return std::nullopt;
    }
    store(*h, value, now_ns);
    return h;
}

void GalaxyMirror::store(ControlPointId const h, std::string_view const value, std::uint64_t const now_ns)
{
    values_[h].assign(value);
    reported_.set(h);
    if (auto bits = scalar_bits(values_[h])) {
        instance_.set_reported(h, *bits, now_ns);
    }
}

void GalaxyMirror::record_local_set(ControlPointId h, std::string_view value, std::uint64_t now_ns)
{
    values_[h].assign(value);
    reported_.set(h);
    if (auto bits = scalar_bits(values_[h])) {
        instance_.set_reported(h, *bits, now_ns);
    }
}

controlplane::Bitset GalaxyMirror::missing() const
{
    // missing = all & ~reported
    controlplane::Bitset out(ns_.size());
    out.set_all();
    reported_.for_each_set([&](ControlPointId h) { out.reset(h); });
    return out;
}

}  // namespace statusbar::controlplane_devices
