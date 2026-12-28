// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/widget_bridge/widget_controls.hpp"

#include "statusbar/atdecc/atdecc_aem_control_accessors.hpp"
#include "statusbar/atdecc/atdecc_aem_control_types.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"

#include <cmath>
#include <type_traits>

namespace statusbar::widget_bridge {

using namespace statusbar::atdecc::aem;

auto widget_kind_name(WidgetKind kind) noexcept -> std::string_view
{
    switch (kind) {
        case WidgetKind::slider:
            return "slider";
        case WidgetKind::toggle:
            return "toggle";
        case WidgetKind::select:
            return "select";
        case WidgetKind::text:
            return "text";
        case WidgetKind::meter:
            return "meter";
        case WidgetKind::matrix:
            return "matrix";
        case WidgetKind::identify:
            return "identify";
        case WidgetKind::opaque:
            return "opaque";
    }
    return "opaque";
}

namespace {

/// Calls f.template operator()<T>() with the element type of a linear or
/// selector value_type. Returns false for non-numeric types.
template <typename F>
auto dispatch_element_type(std::uint16_t value_type, F&& f) -> bool
{
    switch (value_type) {
        case CONTROL_LINEAR_INT8:
        case CONTROL_SELECTOR_INT8:
            f.template operator()<std::int8_t>();
            return true;
        case CONTROL_LINEAR_UINT8:
        case CONTROL_SELECTOR_UINT8:
            f.template operator()<std::uint8_t>();
            return true;
        case CONTROL_LINEAR_INT16:
        case CONTROL_SELECTOR_INT16:
            f.template operator()<std::int16_t>();
            return true;
        case CONTROL_LINEAR_UINT16:
        case CONTROL_SELECTOR_UINT16:
            f.template operator()<std::uint16_t>();
            return true;
        case CONTROL_LINEAR_INT32:
        case CONTROL_SELECTOR_INT32:
            f.template operator()<std::int32_t>();
            return true;
        case CONTROL_LINEAR_UINT32:
        case CONTROL_SELECTOR_UINT32:
            f.template operator()<std::uint32_t>();
            return true;
        case CONTROL_LINEAR_INT64:
        case CONTROL_SELECTOR_INT64:
            f.template operator()<std::int64_t>();
            return true;
        case CONTROL_LINEAR_UINT64:
        case CONTROL_SELECTOR_UINT64:
            f.template operator()<std::uint64_t>();
            return true;
        case CONTROL_LINEAR_FLOAT:
        case CONTROL_SELECTOR_FLOAT:
            f.template operator()<float>();
            return true;
        case CONTROL_LINEAR_DOUBLE:
        case CONTROL_SELECTOR_DOUBLE:
            f.template operator()<double>();
            return true;
        default:
            return false;
    }
}

/// The array-family counterpart of dispatch_element_type.
template <typename F>
auto dispatch_array_element_type(std::uint16_t value_type, F&& f) -> bool
{
    switch (value_type) {
        case CONTROL_ARRAY_INT8:
            f.template operator()<std::int8_t>();
            return true;
        case CONTROL_ARRAY_UINT8:
            f.template operator()<std::uint8_t>();
            return true;
        case CONTROL_ARRAY_INT16:
            f.template operator()<std::int16_t>();
            return true;
        case CONTROL_ARRAY_UINT16:
            f.template operator()<std::uint16_t>();
            return true;
        case CONTROL_ARRAY_INT32:
            f.template operator()<std::int32_t>();
            return true;
        case CONTROL_ARRAY_UINT32:
            f.template operator()<std::uint32_t>();
            return true;
        case CONTROL_ARRAY_INT64:
            f.template operator()<std::int64_t>();
            return true;
        case CONTROL_ARRAY_UINT64:
            f.template operator()<std::uint64_t>();
            return true;
        case CONTROL_ARRAY_FLOAT:
            f.template operator()<float>();
            return true;
        case CONTROL_ARRAY_DOUBLE:
            f.template operator()<double>();
            return true;
        default:
            return false;
    }
}

/// project_control() but for whether the entity knows the values: the
/// kind, the range and the numbers.
[[nodiscard]] auto project_control_shape(DescriptorControl const& d) -> ControlProjection;

}  // namespace

auto project_control(DescriptorControl const& d) -> ControlProjection
{
    auto out = project_control_shape(d);
    out.unknown = unpack_control_value_type(d.control_value_type.get()).unknown;
    return out;
}

namespace {

/// What every projection starts from: the value type, the read-only
/// bit and the number of values.
auto projection_base(DescriptorControl const& d) -> ControlProjection
{
    ControlProjection out;
    auto const bits = unpack_control_value_type(d.control_value_type.get());
    out.value_type = bits.value_type;
    out.read_only = bits.read_only;
    out.count = d.number_of_values.get();
    return out;
}

/// The range and the unit that a linear control's first entry gives
/// every one of its values.
template <typename Entry>
void set_linear_range(ControlProjection& out, Entry const& first)
{
    out.minimum = double(first.minimum());
    out.maximum = double(first.maximum());
    out.step = double(first.step());
    out.default_value = double(first.default_value());
    out.unit_code = first.unit.code.get();
    out.unit_multiplier = first.unit.signed_multiplier();
}

/// The current value and the localized string reference of each entry
/// of a linear control whose elements are T, up to the first one the
/// descriptor does not carry: number_of_values is 16 bits and can say 65535
/// of a descriptor that has room for a few.
template <typename T>
void append_linear_values(DescriptorControl const& d, ControlProjection& out)
{
    std::uint16_t carried = 0;
    for (auto e = linear_entry<T>(d, 0); e.has_value() && (carried < out.count); e = linear_entry<T>(d, carried)) {
        out.current.push_back(double(e->current()));
        out.value_string_refs.push_back(e->localized_string.get());
        ++carried;
    }
    out.count = carried;
}

/// The range, the unit and the values of a linear control whose
/// elements are T; false, with @p out as it was, when the descriptor
/// carries no first entry of that type.
template <typename T>
auto project_linear_as(DescriptorControl const& d, ControlProjection& out) -> bool
{
    auto const first = linear_entry<T>(d, 0);
    if (!first.has_value()) {
        return false;
    }
    set_linear_range(out, *first);
    append_linear_values<T>(d, out);
    return true;
}

/// The kind a decoded linear control is shown as: a slider, unless its
/// values or its control type say otherwise.
void set_linear_kind(DescriptorControl const& d, bool integral, ControlProjection& out)
{
    out.kind = WidgetKind::slider;
    // Single-value integer controls with a small, exact state grid
    // widget better than a continuous slider does: exactly two
    // reachable values (0/1, or the AEM 0/255 mute-and-identify
    // convention, step == span) is a toggle; a handful of steps
    // (a mode, a slope, a delay type) is a select over the grid.
    if ((out.count == 1) && integral && (out.step > 0.0) && (out.maximum > out.minimum)) {
        // Steps are counted only when a select could show them: a range
        // and a step can come to more than any integer counts.
        double const steps = (out.maximum - out.minimum) / out.step;
        bool const exact = (steps < double(MAX_SELECT_STATES)) && (std::abs(steps - std::round(steps)) < 1e-9);
        auto const states = exact ? std::llround(steps) + 1 : 0;
        if (states == 2) {
            out.kind = WidgetKind::toggle;
        } else if ((states >= 3) && (states <= MAX_SELECT_STATES)) {
            out.kind = WidgetKind::select;
            out.options.reserve(std::size_t(states));
            for (long long i = 0; i < states; ++i) {
                out.options.push_back(out.minimum + (double(i) * out.step));
            }
        }
    }
    if ((out.count == 1) && (out.minimum == 0.0) && (out.maximum == 1.0)) {
        out.kind = WidgetKind::toggle;  // 0/1 even with a degenerate step
    }
    // The standard IDENTIFY control (Milan mandates one per
    // entity) is momentary, not a state: write max to wink the
    // device's LED and it self-resets per reset_time. Shape-typed
    // by control_type, so it wins over the toggle heuristic.
    if ((out.count == 1) && (!out.read_only) && (d.control_type == CONTROL_TYPE_IDENTIFY)) {
        out.kind = WidgetKind::identify;
    }
}

/// A linear control: its range, unit, values and kind. One whose
/// entries do not decode stays opaque.
void project_linear(DescriptorControl const& d, ControlProjection& out)
{
    bool decoded = false;
    bool integral = false;
    (void)dispatch_element_type(out.value_type, [&]<typename T>() {
        decoded = project_linear_as<T>(d, out);
        integral = std::is_integral_v<T>;
    });
    if (decoded) {
        set_linear_kind(d, integral, out);
    }
}

/// The current value, the default, the options and the unit of a
/// selector, in that order.
template <typename View>
void set_selector_values(ControlProjection& out, View const& view)
{
    out.current.push_back(double(view.current));
    out.default_value = double(view.default_value);
    out.options.reserve(view.options.size());
    for (auto const v : view.options) {
        out.options.push_back(double(v));
    }
    out.unit_code = view.unit.code.get();
    out.unit_multiplier = view.unit.signed_multiplier();
}

/// The values of a selector whose elements are T; false, with @p out
/// as it was, when the descriptor is no selector of that type.
template <typename T>
auto project_selector_as(DescriptorControl const& d, ControlProjection& out) -> bool
{
    auto const view = selector_view<T>(d);
    if (!view.has_value()) {
        return false;
    }
    set_selector_values(out, *view);
    return true;
}

/// A numeric selector: a select over its options. One that does not
/// decode stays opaque.
void project_selector(DescriptorControl const& d, ControlProjection& out)
{
    bool decoded = false;
    (void)dispatch_element_type(out.value_type, [&]<typename T>() { decoded = project_selector_as<T>(d, out); });
    if (decoded) {
        out.kind = WidgetKind::select;
    }
}

/// The range and the unit of a value array.
template <typename View>
void set_array_range(ControlProjection& out, View const& view)
{
    out.minimum = double(view.minimum);
    out.maximum = double(view.maximum);
    out.step = double(view.step);
    out.default_value = double(view.default_value);
    out.unit_code = view.unit.code.get();
    out.unit_multiplier = view.unit.signed_multiplier();
}

/// The range, the unit and the current values of an array whose
/// elements are T; false, with @p out as it was, when the descriptor
/// is no array of that type.
template <typename T>
auto project_array_as(DescriptorControl const& d, ControlProjection& out) -> bool
{
    auto const view = array_view<T>(d);
    if (!view.has_value()) {
        return false;
    }
    set_array_range(out, *view);
    out.current.reserve(view->current.size());
    for (auto const v : view->current) {
        out.current.push_back(double(v));
    }
    return true;
}

/// Meter banks and other value arrays: a read-only display bank in v1
/// (arrays are never settable through the bridge). One that does not
/// decode stays opaque.
void project_array(DescriptorControl const& d, ControlProjection& out)
{
    bool decoded = false;
    (void)dispatch_array_element_type(out.value_type, [&]<typename T>() { decoded = project_array_as<T>(d, out); });
    if (decoded) {
        out.kind = WidgetKind::meter;
        out.read_only = true;
    }
}

/// A UTF8 control: its text, display-only.
void project_text(DescriptorControl const& d, ControlProjection& out)
{
    if (auto const text = control_utf8(d); text.has_value()) {
        out.text = *text;
        out.kind = WidgetKind::text;
        out.read_only = true;  // v1: UTF8 controls are display-only
    }
}

/// Fills in what the control's value type family gives; a family the
/// bridge does not show leaves @p out opaque.
void project_family(DescriptorControl const& d, ControlProjection& out)
{
    if (is_linear_value_type(out.value_type)) {
        project_linear(d, out);
        return;
    }
    if (is_selector_value_type(out.value_type) && (out.value_type != CONTROL_SELECTOR_STRING)) {
        project_selector(d, out);
        return;
    }
    if (is_array_value_type(out.value_type)) {
        project_array(d, out);
        return;
    }
    if (out.value_type == CONTROL_UTF8) {
        project_text(d, out);
    }
}

auto project_control_shape(DescriptorControl const& d) -> ControlProjection
{
    auto out = projection_base(d);
    project_family(d, out);
    return out;
}

/// The value body of a SET_CONTROL.
using ControlBody = statusbar::sg14::inplace_vector<std::uint8_t, 508>;

/// Appends @p v to @p out as one element of type T.
template <typename T, std::size_t N>
void append_element(statusbar::sg14::inplace_vector<std::uint8_t, N>& out, double v)
{
    std::array<std::uint8_t, sizeof(T)> bytes{};
    detail::encode_linear_field(T(v), bytes);
    for (auto const b : bytes) {
        out.push_back(b);
    }
}

/// True when linear control @p d has an entry @p i of type T and @p v
/// is a number within that entry's range.
template <typename T>
auto linear_value_fits(DescriptorControl const& d, std::size_t i, double v) -> bool
{
    auto const entry = linear_entry<T>(d, i);
    if (!entry.has_value()) {
        return false;
    }
    if (std::isnan(v) || (v < double(entry->minimum())) || (v > double(entry->maximum()))) {
        return false;
    }
    // The range is tested as doubles, and the nearest double to the largest
    // 64-bit integer is one past it.
    return element_holds<T>(v);
}

/// Encodes @p values as the elements of a linear control of type T,
/// stopping at the first one that does not fit; true when every value
/// went into @p out.
template <typename T>
auto encode_linear_as(DescriptorControl const& d, std::span<double const> values, ControlBody& out) -> bool
{
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (!linear_value_fits<T>(d, i, values[i])) {
            return false;
        }
        append_element<T>(out, values[i]);
    }
    return out.size() == (values.size() * sizeof(T));
}

/// The body for a linear control: exactly number_of_values values,
/// each within its entry's range.
auto encode_linear(DescriptorControl const& d, std::uint16_t value_type, std::span<double const> values)
    -> std::optional<ControlBody>
{
    if (values.size() != d.number_of_values.get()) {
        return std::nullopt;
    }
    ControlBody out;
    bool ok = false;
    (void)dispatch_element_type(value_type, [&]<typename T>() { ok = encode_linear_as<T>(d, values, out); });
    return ok ? std::optional{out} : std::nullopt;
}

/// True when @p v is one of @p options.
template <typename Options>
auto option_listed(Options const& options, double v) -> bool
{
    bool listed = false;
    for (auto const option : options) {
        listed = listed || (double(option) == v);
    }
    return listed;
}

/// Encodes @p v as the element of a selector of type T; false, with
/// @p out as it was, when the descriptor is no selector of that type
/// or @p v is not one of its options.
template <typename T>
auto encode_selector_as(DescriptorControl const& d, double v, ControlBody& out) -> bool
{
    auto const view = selector_view<T>(d);
    if (!view.has_value()) {
        return false;
    }
    if ((!element_holds<T>(v)) || (!option_listed(view->options, v))) {
        return false;
    }
    append_element<T>(out, v);
    return true;
}

/// The body for a numeric selector: one value, and one of its options.
auto encode_selector(DescriptorControl const& d, std::uint16_t value_type, std::span<double const> values)
    -> std::optional<ControlBody>
{
    if (values.size() != 1) {
        return std::nullopt;
    }
    ControlBody out;
    bool ok = false;
    (void)dispatch_element_type(value_type, [&]<typename T>() { ok = encode_selector_as<T>(d, values[0], out); });
    return ok ? std::optional{out} : std::nullopt;
}

/// The first @p n elements of type T in @p body, appended to @p out as
/// doubles; false, with @p out as it was, when the body is too short
/// for them.
template <typename T>
auto decode_elements_as(std::size_t n, std::span<std::uint8_t const> body, std::vector<double>& out) -> bool
{
    if (body.size() < (n * sizeof(T))) {
        return false;
    }
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        std::array<std::uint8_t, sizeof(T)> bytes{};
        std::memcpy(bytes.data(), body.data() + (i * sizeof(T)), sizeof(T));
        out.push_back(double(detail::decode_linear_field<T>(bytes)));
    }
    return true;
}

/// The first @p n elements of a linear or selector @p value_type in
/// @p body; nothing when the type is not numeric or the body is too
/// short.
auto decode_elements(std::uint16_t value_type, std::size_t n, std::span<std::uint8_t const> body)
    -> std::optional<std::vector<double>>
{
    std::vector<double> out;
    bool ok = false;
    (void)dispatch_element_type(value_type, [&]<typename T>() { ok = decode_elements_as<T>(n, body, out); });
    return ok ? std::optional{std::move(out)} : std::nullopt;
}

/// decode_elements() for an array @p value_type.
auto decode_array_elements(std::uint16_t value_type, std::size_t n, std::span<std::uint8_t const> body)
    -> std::optional<std::vector<double>>
{
    std::vector<double> out;
    bool ok = false;
    (void)dispatch_array_element_type(value_type, [&]<typename T>() { ok = decode_elements_as<T>(n, body, out); });
    return ok ? std::optional{std::move(out)} : std::nullopt;
}

}  // namespace

auto encode_control_values(DescriptorControl const& d, std::span<double const> values)
    -> std::optional<statusbar::sg14::inplace_vector<std::uint8_t, 508>>
{
    auto const bits = unpack_control_value_type(d.control_value_type.get());
    if (bits.read_only) {
        return std::nullopt;
    }
    if (is_linear_value_type(bits.value_type)) {
        return encode_linear(d, bits.value_type, values);
    }
    if (is_selector_value_type(bits.value_type) && (bits.value_type != CONTROL_SELECTOR_STRING)) {
        return encode_selector(d, bits.value_type, values);
    }
    return std::nullopt;
}

auto decode_control_values(DescriptorControl const& d, std::span<std::uint8_t const> body) -> std::optional<std::vector<double>>
{
    auto const bits = unpack_control_value_type(d.control_value_type.get());
    // Bodies are accepted with trailing padding: some devices (the JOYNED
    // MU16 pads a 1 x UINT8 IDENTIFY to 13 bytes) answer GET/SET_CONTROL
    // with more than number_of_values x element and dropping those left
    // every identify click unconfirmed. Too short is still rejected.
    if (is_linear_value_type(bits.value_type)) {
        return decode_elements(bits.value_type, d.number_of_values.get(), body);
    }
    if (is_selector_value_type(bits.value_type) && (bits.value_type != CONTROL_SELECTOR_STRING)) {
        return decode_elements(bits.value_type, 1, body);
    }
    if (is_array_value_type(bits.value_type)) {
        // GET/SET/unsolicited bodies for arrays carry the current values,
        // number_of_values x element — the same shape as linear.
        return decode_array_elements(bits.value_type, d.number_of_values.get(), body);
    }
    return std::nullopt;
}

auto decode_linear_elements(std::uint16_t value_type, std::span<std::uint8_t const> bytes) -> std::optional<std::vector<double>>
{
    if (!is_linear_value_type(value_type)) {
        return std::nullopt;
    }
    std::vector<double> out;
    bool ok = false;
    (void)dispatch_element_type(value_type, [&]<typename T>() {
        if ((bytes.size() % sizeof(T)) != 0) {
            return;
        }
        std::size_t const n = bytes.size() / sizeof(T);
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            std::array<std::uint8_t, sizeof(T)> b{};
            std::memcpy(b.data(), bytes.data() + (i * sizeof(T)), sizeof(T));
            out.push_back(double(detail::decode_linear_field<T>(b)));
        }
        ok = true;
    });
    return ok ? std::optional{std::move(out)} : std::nullopt;
}

auto encode_linear_element(std::uint16_t value_type, double value)
    -> std::optional<statusbar::sg14::inplace_vector<std::uint8_t, 8>>
{
    if ((!is_linear_value_type(value_type)) || std::isnan(value)) {
        return std::nullopt;
    }
    statusbar::sg14::inplace_vector<std::uint8_t, 8> out;
    bool ok = false;
    (void)dispatch_element_type(value_type, [&]<typename T>() {
        if (!element_holds<T>(value)) {
            return;
        }
        std::array<std::uint8_t, sizeof(T)> b{};
        detail::encode_linear_field(T(value), b);
        for (auto const byte : b) {
            out.push_back(byte);
        }
        ok = true;
    });
    return ok ? std::optional{out} : std::nullopt;
}

}  // namespace statusbar::widget_bridge
