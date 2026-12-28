// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/controlplane/controlplane_scene.hpp"

#include "statusbar/controlplane/controlplane.hpp"
#include "statusbar/controlplane/controlplane_number.hpp"

#include <algorithm>
#include <cstdio>

namespace statusbar::controlplane {

Scene capture_scene(Instance const& instance, Selector const& mask, std::string name)
{
    Scene scene;
    scene.name = std::move(name);
    scene.mask = mask;
    scene.values.assign(instance.size(), 0);
    mask.for_each_set([&](ControlPointId h) { scene.values[h] = instance.read(h).reported; });
    return scene;
}

Selector recall_scene(Instance& instance, Scene const& scene, std::uint64_t now_ns)
{
    Selector clamped(instance.size());
    auto const& model = instance.model();
    scene.mask.for_each_set([&](ControlPointId h) {
        auto bits = scene.values[h];
        // Offline validation uses the model's range exactly as the
        // device would clamp — but only where the model declares one;
        // min == max means "no range authored", not "pin to a point".
        if (model.min(h) < model.max(h)) {
            auto v = value_double(bits);
            auto limited = v < model.min(h) ? model.min(h) : v > model.max(h) ? model.max(h) : v;
            if (limited != v) {
                clamped.set(h);
                bits = value_bits(limited);
            }
        }
        instance.set_local(h, bits, now_ns);
    });
    return clamped;
}

Selector diff_scene(Instance const& instance, Scene const& scene)
{
    Selector out(instance.size());
    scene.mask.for_each_set([&](ControlPointId h) {
        if (instance.read(h).reported != scene.values[h]) {
            out.set(h);
        }
    });
    return out;
}

std::string scene_to_text(Scene const& scene, PathAdaptor const& adaptor, std::string_view model_id)
{
    std::string out = "# statusbar-scene v1\n# name ";
    out += scene.name;
    out += "\n# model ";
    out += model_id.empty() ? "-" : std::string(model_id);
    out += "\n";
    scene.mask.for_each_set([&](ControlPointId h) {
        auto const& path = adaptor.address_of(h);
        if (path.empty()) {
            return;
        }
        char value[48];
        snprintf(value, sizeof value, "%.12g", value_double(scene.values[h]));
        out += path;
        out += '\t';
        out += value;
        out += '\n';
    });
    return out;
}

namespace {

/// The line of @p text that starts at @p at, without its newline; moves
/// @p at past that newline.
std::string_view next_line(std::string_view text, std::size_t& at)
{
    auto end = text.find('\n', at);
    if (end == std::string_view::npos) {
        end = text.size();
    }
    auto line = text.substr(at, end - at);
    at = end + 1;
    return line;
}

/// Takes the scene's name or model id from a '#' header line; any other
/// comment is skipped.
void read_scene_header(std::string_view line, SceneResolution& out)
{
    if (line.rfind("# name ", 0) == 0) {
        out.scene.name.assign(line.substr(7));
    } else if ((line.rfind("# model ", 0) == 0) && (line.substr(8) != "-")) {
        out.model_id.assign(line.substr(8));
    }
}

/// @p text without the white space around it: a file edited on another
/// system ends its lines with a carriage return.
std::string_view without_outer_space(std::string_view text) noexcept
{
    constexpr std::string_view SPACE = " \t\r";
    auto const first = std::min(text.find_first_not_of(SPACE), text.size());
    text.remove_prefix(first);
    return text.substr(0, text.find_last_not_of(SPACE) + 1);
}

/// Stores the value @p value of control point @p h in the scene and counts
/// the match: once for a point, however many lines name it.
void store_scene_value(SceneResolution& out, ControlPointId h, double value)
{
    out.matched += out.scene.mask.test(h) ? 0U : 1U;
    out.scene.mask.set(h);
    out.scene.values[h] = value_bits(value);
}

/// Reads the value of control point @p h, which starts at @p at in @p line;
/// a line whose value is no number is recorded as missing.
void read_point_value(std::string_view line, std::size_t at, ControlPointId h, SceneResolution& out)
{
    auto const value = parse_real(without_outer_space(line.substr(at)));
    if (!value) {
        out.missing.emplace_back(line);
        return;
    }
    store_scene_value(out, h, *value);
}

/// Reads one "path<TAB>value" line; a line without a tab, with a path the
/// adaptor does not know, or with a value that is no number, is recorded as
/// missing.
void read_scene_value(std::string_view line, PathAdaptor const& adaptor, SceneResolution& out)
{
    auto tab = line.find('\t');
    if (tab == std::string_view::npos) {
        out.missing.emplace_back(line);
        return;
    }
    auto path = line.substr(0, tab);
    auto h = adaptor.resolve(path);
    if (!h) {
        out.missing.emplace_back(path);
        return;
    }
    read_point_value(line, tab + 1, *h, out);
}

}  // namespace

SceneResolution scene_from_text(std::string_view text, PathAdaptor const& adaptor)
{
    SceneResolution out;
    out.scene.mask = Selector(adaptor.handle_space());
    out.scene.values.assign(adaptor.handle_space(), 0);

    std::size_t at = 0;
    while (at < text.size()) {
        auto line = next_line(text, at);
        if (line.empty()) {
            continue;
        }
        if (line.front() == '#') {
            read_scene_header(line, out);
            continue;
        }
        read_scene_value(line, adaptor, out);
    }
    return out;
}

}  // namespace statusbar::controlplane
