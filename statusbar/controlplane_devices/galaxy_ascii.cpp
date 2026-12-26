// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/controlplane_devices/galaxy_ascii.hpp"

namespace statusbar::controlplane_devices {

std::string galaxy_get(std::string_view path_or_pattern)
{
    return std::string(path_or_pattern) + "\n";
}

std::string galaxy_set(std::string_view path, std::string_view value)
{
    std::string out(path);
    out += "='";
    out += value;
    out += "'\n";
    return out;
}

std::string galaxy_describe(std::string_view path_or_pattern)
{
    return "?" + std::string(path_or_pattern) + "\n";
}

std::string galaxy_subscribe(std::string_view path_or_pattern, unsigned throttle_ms)
{
    return "+" + std::string(path_or_pattern) + " " + std::to_string(throttle_ms) + "\n";
}

std::string galaxy_unsubscribe(std::string_view path_or_pattern)
{
    return "-" + std::string(path_or_pattern) + "\n";
}

namespace {

/// A parsed line of @p kind that carries no path and no value.
GalaxyParsedLine line_of_kind(GalaxyLineKind kind)
{
    GalaxyParsedLine out;
    out.kind = kind;
    return out;
}

/// Values arrive single-quoted; strips the outer quotes but leaves the
/// interior untouched (embedded double quotes are data).
std::string_view without_outer_quotes(std::string_view value)
{
    if ((value.size() >= 2) && (value.front() == '\'') && (value.back() == '\'')) {
        value = value.substr(1, value.size() - 2);
    }
    return value;
}

/// The value line whose '=' sits at @p eq in @p line.
GalaxyParsedLine value_line(std::string_view line, std::size_t eq)
{
    GalaxyParsedLine out;
    out.kind = GalaxyLineKind::value;
    out.path = line.substr(0, eq);
    out.value = without_outer_quotes(line.substr(eq + 1));
    return out;
}

}  // namespace

GalaxyParsedLine parse_galaxy_line(std::string_view line)
{
    if (line.empty()) {
        return line_of_kind(GalaxyLineKind::empty);
    }
    if (line.front() == '?') {
        return line_of_kind(GalaxyLineKind::describe);
    }
    if ((line.front() != '/') && (line.front() != '@')) {
        return line_of_kind(GalaxyLineKind::other);
    }
    auto eq = line.find('=');
    if (eq == std::string_view::npos) {
        return line_of_kind(GalaxyLineKind::other);
    }
    return value_line(line, eq);
}

}  // namespace statusbar::controlplane_devices
