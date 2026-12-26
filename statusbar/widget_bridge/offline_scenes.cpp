// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/widget_bridge/offline_scenes.hpp"

#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/controlplane/controlplane_scene.hpp"
#include "statusbar/galaxy_proxy/galaxy_aem_model.hpp"
#include "statusbar/http/http_server.hpp"
#include "statusbar/widget_bridge/widget_controls.hpp"

#include <array>
#include <chrono>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace statusbar::widget_bridge {

using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using controlplane::AemRef;
using controlplane::ControlPointId;

namespace {

constexpr std::size_t MATRIX_WIDTH = 16;

/// Boolean points travel as true/false on the schema side, 0/255 in AEM.
auto is_boolean_point(controlplane_devices::GalaxyNamespace const& ns, ControlPointId h) -> bool
{
    auto const& def = ns.defaults[h];
    return (def == "true") || (def == "false");
}

/// The (value_type, count) of a CONTROL descriptor, from the blob.
struct ControlShape
{
    std::uint16_t value_type{0};
    std::uint16_t count{0};
};

/// The blob of one descriptor of configuration 0; nothing when the
/// model has no store or the store has no such descriptor.
auto descriptor_blob(nanoavb::AemEntityModel const& model, std::uint16_t type, std::uint16_t index)
    -> std::optional<std::span<std::uint8_t const>>
{
    auto const* storage = model.static_store();
    if (storage == nullptr) {
        return std::nullopt;
    }
    auto const blob = storage->get_descriptor(0, type, index);
    if (!blob.has_value()) {
        return std::nullopt;
    }
    return *blob;
}

auto control_shape(nanoavb::AemEntityModel const& model, std::uint16_t index) -> std::optional<ControlShape>
{
    auto const blob = descriptor_blob(model, DESCRIPTOR_CONTROL, index);
    if ((!blob.has_value()) || (blob->size() < DescriptorControl::LENGTH)) {
        return std::nullopt;
    }
    DescriptorControl d{};
    span_load_padded(d, *blob);
    auto const bits = unpack_control_value_type(d.control_value_type.get());
    return ControlShape{bits.value_type, d.number_of_values.get()};
}

/// The value type of a MATRIX descriptor's cells, from the blob.
auto matrix_value_type(nanoavb::AemEntityModel const& model, std::uint16_t index) -> std::optional<std::uint16_t>
{
    auto const blob = descriptor_blob(model, DESCRIPTOR_MATRIX, index);
    if ((!blob.has_value()) || (blob->size() < DescriptorMatrix::LENGTH)) {
        return std::nullopt;
    }
    DescriptorMatrix m{};
    span_load_padded(m, *blob);
    auto const bits = unpack_control_value_type(m.control_value_type.get());
    return bits.value_type;
}

/// A wire value in schema units: a boolean point reads 1 for any
/// nonzero wire value. Nothing stays nothing.
auto schema_value(controlplane_devices::GalaxyNamespace const& ns, ControlPointId h, std::optional<double> wire)
    -> std::optional<double>
{
    if (!wire.has_value()) {
        return std::nullopt;
    }
    return is_boolean_point(ns, h) ? (*wire != 0.0 ? 1.0 : 0.0) : *wire;
}

/// A schema value in wire units: a boolean point's nonzero travels as 255.
auto wire_value(controlplane_devices::GalaxyNamespace const& ns, ControlPointId h, double value) -> double
{
    return is_boolean_point(ns, h) ? (value != 0.0 ? 255.0 : 0.0) : value;
}

/// Appends @p v to @p body, most significant octet first.
void push_u16(std::vector<std::uint8_t>& body, std::uint16_t v)
{
    body.push_back(std::uint8_t(v >> 8));
    body.push_back(std::uint8_t(v & 0xFF));
}

/// Appends the descriptor type and index a GET or SET body starts with.
void push_header(std::vector<std::uint8_t>& body, std::uint16_t type, std::uint16_t index)
{
    push_u16(body, type);
    push_u16(body, index);
}

/// Appends the region of one cell of a matrix MATRIX_WIDTH wide: the
/// cell's column and row, then the 1, 1, 1, 0 that a single-cell
/// GET_MATRIX and SET_MATRIX both carry.
void push_cell_region(std::vector<std::uint8_t>& body, std::uint16_t value_index)
{
    push_u16(body, std::uint16_t(value_index % MATRIX_WIDTH));
    push_u16(body, std::uint16_t(value_index / MATRIX_WIDTH));
    push_u16(body, 1);
    push_u16(body, 1);
    push_u16(body, 1);
    push_u16(body, 0);
}

/// The head a GET_MATRIX or SET_MATRIX body for the bound cell alone
/// starts with: the descriptor type and index, then the 1x1 region.
auto cell_body(AemRef const& ref) -> std::vector<std::uint8_t>
{
    std::vector<std::uint8_t> body;
    push_header(body, DESCRIPTOR_MATRIX, ref.descriptor_index);
    push_cell_region(body, ref.value_index);
    return body;
}

/// Every current value of a CONTROL, decoded as @p value_type; nothing
/// when the model answers no GET_CONTROL for it or the values do not
/// decode.
auto control_values(nanoavb::AemEntityModel const& model, std::uint16_t index, std::uint16_t value_type)
    -> std::optional<std::vector<double>>
{
    std::array<std::uint8_t, 4> header{0x00, 0x1A, std::uint8_t(index >> 8), std::uint8_t(index & 0xFF)};
    std::array<std::uint8_t, 2048> out{};
    auto const n = model.get_descriptor_value_for_wire(AEM_COMMAND_GET_CONTROL, header, out);
    if (n < 4) {
        return std::nullopt;
    }
    return decode_linear_elements(value_type, std::span<std::uint8_t const>{out}.subspan(4, n - 4));
}

/// The bound value of a CONTROL in wire units.
auto read_control_wire(nanoavb::AemEntityModel const& model, AemRef const& ref) -> std::optional<double>
{
    auto const shape = control_shape(model, ref.descriptor_index);
    if ((!shape.has_value()) || (ref.value_index >= shape->count)) {
        return std::nullopt;
    }
    auto const values = control_values(model, ref.descriptor_index, shape->value_type);
    if ((!values.has_value()) || (ref.value_index >= values->size())) {
        return std::nullopt;
    }
    return (*values)[ref.value_index];
}

/// The cell values of a GET_MATRIX @p response, which follow its 16
/// octet head, decoded as the MATRIX descriptor's cell type.
auto matrix_response_values(nanoavb::AemEntityModel const& model, std::uint16_t index, std::span<std::uint8_t const> response)
    -> std::optional<std::vector<double>>
{
    auto const value_type = matrix_value_type(model, index);
    if (!value_type.has_value()) {
        return std::nullopt;
    }
    return decode_linear_elements(*value_type, response.subspan(16));
}

/// GET_MATRIX of the bound cell alone into @p out; the size of the
/// response the model wrote there.
auto get_cell(nanoavb::AemEntityModel const& model, AemRef const& ref, std::span<std::uint8_t> out) -> std::size_t
{
    auto const request = cell_body(ref);
    return model.get_descriptor_value_for_wire(AEM_COMMAND_GET_MATRIX, request, out);
}

/// The bound cell of a MATRIX in wire units, by a 1x1 region read.
auto read_matrix_wire(nanoavb::AemEntityModel const& model, AemRef const& ref) -> std::optional<double>
{
    std::array<std::uint8_t, 64> out{};
    auto const n = get_cell(model, ref, out);
    if (n < (4 + 12 + 1)) {
        return std::nullopt;
    }
    auto const values = matrix_response_values(model, ref.descriptor_index, std::span<std::uint8_t const>{out}.first(n));
    if ((!values.has_value()) || values->empty()) {
        return std::nullopt;
    }
    return values->front();
}

/// The input mode a SIGNAL_SELECTOR currently selects, as a number;
/// nothing when the blob has no such selector or its source is not an
/// input mode.
auto read_selector_mode(nanoavb::DescriptorStorageHandler const& handler, std::uint16_t index) -> std::optional<double>
{
    auto const current = handler.current_selector_source(
        {.configuration_index = 0, .descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR, .descriptor_index = index});
    if (!current.has_value()) {
        return std::nullopt;
    }
    auto const mode = galaxy_proxy::galaxy_input_mode_of(*current);
    return mode.has_value() ? std::optional{double(*mode)} : std::nullopt;
}

/// Applies one SET body to the model; true when the model accepts it.
auto apply_set(nanoavb::AemEntityModel& model, std::uint16_t command, std::span<std::uint8_t const> body) -> bool
{
    std::array<std::uint8_t, 2048> echo{};
    return model.apply_set_descriptor_value(command, body, echo).status == AEM_STATUS_SUCCESS;
}

/// Every current value of the bound CONTROL with the bound one replaced
/// by @p wire; nothing when the values cannot be read or the binding
/// points past them.
auto control_values_with(nanoavb::AemEntityModel const& model, AemRef const& ref, std::uint16_t value_type, double wire)
    -> std::optional<std::vector<double>>
{
    auto values = control_values(model, ref.descriptor_index, value_type);
    if ((!values.has_value()) || (ref.value_index >= values->size())) {
        return std::nullopt;
    }
    (*values)[ref.value_index] = wire;
    return values;
}

/// A SET_CONTROL body carrying @p values, each encoded as
/// @p value_type; nothing when a value does not encode.
auto set_control_body(std::uint16_t index, std::uint16_t value_type, std::vector<double> const& values)
    -> std::optional<std::vector<std::uint8_t>>
{
    std::vector<std::uint8_t> body;
    push_header(body, DESCRIPTOR_CONTROL, index);
    for (auto const v : values) {
        auto const encoded = encode_linear_element(value_type, v);
        if (!encoded.has_value()) {
            return std::nullopt;
        }
        body.insert(body.end(), encoded->begin(), encoded->end());
    }
    return body;
}

/// Read-modify-write of the bound CONTROL value: SET_CONTROL carries
/// every value of the control.
auto write_control(nanoavb::AemEntityModel& model, AemRef const& ref, double wire) -> bool
{
    auto const shape = control_shape(model, ref.descriptor_index);
    if ((!shape.has_value()) || (ref.value_index >= shape->count)) {
        return false;
    }
    auto const values = control_values_with(model, ref, shape->value_type, wire);
    if (!values.has_value()) {
        return false;
    }
    auto const body = set_control_body(ref.descriptor_index, shape->value_type, *values);
    return body.has_value() && apply_set(model, AEM_COMMAND_SET_CONTROL, *body);
}

/// @p wire encoded as one cell of a MATRIX descriptor; nothing when
/// the blob has no such matrix or the value does not encode.
auto encoded_cell(nanoavb::AemEntityModel const& model, std::uint16_t index, double wire)
    -> std::optional<statusbar::sg14::inplace_vector<std::uint8_t, 8>>
{
    auto const value_type = matrix_value_type(model, index);
    if (!value_type.has_value()) {
        return std::nullopt;
    }
    return encode_linear_element(*value_type, wire);
}

/// SET_MATRIX of the bound cell alone.
auto write_matrix(nanoavb::AemEntityModel& model, AemRef const& ref, double wire) -> bool
{
    auto const encoded = encoded_cell(model, ref.descriptor_index, wire);
    if (!encoded.has_value()) {
        return false;
    }
    auto body = cell_body(ref);
    body.insert(body.end(), encoded->begin(), encoded->end());
    return apply_set(model, AEM_COMMAND_SET_MATRIX, body);
}

/// Appends the six octets of a signal source triple.
void push_source(std::vector<std::uint8_t>& body, SignalSource const& source)
{
    auto const triple = make_const_span(source);
    body.insert(body.end(), triple.begin(), triple.end());
}

/// A SET_SIGNAL_SELECTOR body choosing @p source: the descriptor head,
/// the source triple and two zero octets.
auto set_selector_body(std::uint16_t index, SignalSource const& source) -> std::vector<std::uint8_t>
{
    std::vector<std::uint8_t> body;
    push_header(body, DESCRIPTOR_SIGNAL_SELECTOR, index);
    push_source(body, source);
    body.push_back(0);
    body.push_back(0);
    return body;
}

/// SET_SIGNAL_SELECTOR to the input mode numbered @p value; false for
/// a number that is no input mode.
auto write_selector(nanoavb::AemEntityModel& model, std::uint16_t index, double value) -> bool
{
    if ((value < 0.0) || (value >= double(galaxy_proxy::GALAXY_INPUT_MODE_COUNT))) {
        return false;
    }
    auto const source = galaxy_proxy::galaxy_input_mode_source(std::uint16_t(value));
    auto const body = set_selector_body(index, source);
    return apply_set(model, AEM_COMMAND_SET_SIGNAL_SELECTOR, body);
}

/// A scene named for the present second, with room for @p points and
/// none of them set.
auto empty_capture(std::size_t points) -> controlplane::Scene
{
    controlplane::Scene scene;
    scene.name = std::format(
        "offline-capture-{}",
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    scene.mask.resize(points);
    scene.values.assign(points, 0);
    return scene;
}

}  // namespace

// ---- HTTP handlers ----------------------------------------------------------

class OfflineGalaxyScenes::CaptureHandler final : public http::HttpHandler
{
  public:
    explicit CaptureHandler(OfflineGalaxyScenes& owner)
        : owner_{owner}
    {}
    auto on_headers(http::HttpRequest const&, http::ResponseWriter&) -> http::Disposition override
    {
        return http::Disposition::buffer();
    }
    void on_complete(http::HttpRequest const&, http::ResponseWriter& writer) override
    {
        // A full scene (~100 KiB) exceeds the inline tx buffer, so the
        // body goes out by reference; the per-slot slot in bodies_ keeps
        // it alive until the response finishes (replaced only by the same
        // slot's next request, after that response completed).
        auto& text = bodies_[writer.slot()];
        text = owner_.capture_text();
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        (void)writer.send_external(
            200, "text/plain; charset=utf-8", {reinterpret_cast<std::uint8_t const*>(text.data()), text.size()});
    }

  private:
    OfflineGalaxyScenes& owner_;
    std::map<std::size_t, std::string> bodies_;
};

class OfflineGalaxyScenes::RecallHandler final : public http::HttpHandler
{
  public:
    explicit RecallHandler(OfflineGalaxyScenes& owner)
        : owner_{owner}
    {}
    auto on_headers(http::HttpRequest const&, http::ResponseWriter&) -> http::Disposition override
    {
        return http::Disposition::buffer();
    }
    void on_body_chunk(http::HttpRequest const&, std::span<std::uint8_t const> chunk) override
    {
        body_.assign(chunk.begin(), chunk.end());
    }
    void on_complete(http::HttpRequest const&, http::ResponseWriter& writer) override
    {
        auto const report = owner_.recall_text(std::string_view{body_});
        body_.clear();
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        (void)writer.send(200, "text/plain; charset=utf-8", {reinterpret_cast<std::uint8_t const*>(report.data()), report.size()});
    }

  private:
    OfflineGalaxyScenes& owner_;
    std::string body_;
};

// ---- component --------------------------------------------------------------

OfflineGalaxyScenes::OfflineGalaxyScenes(
    controlplane_devices::GalaxyNamespace const& ns,
    controlplane::AemBinding const& binding,
    OfflineControllerService& service,
    WidgetBridge& bridge)
    : ns_{ns}
    , binding_{binding}
    , service_{service}
    , bridge_{bridge}
    , capture_{std::make_unique<CaptureHandler>(*this)}
    , recall_{std::make_unique<RecallHandler>(*this)}
{}

auto OfflineGalaxyScenes::register_routes() -> bool
{
    auto const ok = bridge_.http_server().add_route(http::HttpMethod::get, "/scene/capture", *capture_) &&
        bridge_.http_server().add_route(http::HttpMethod::post, "/scene/recall", *recall_);
    if (ok) {
        bridge_.set_scene_endpoints();
    }
    return ok;
}

auto OfflineGalaxyScenes::read_point(ControlPointId h) -> std::optional<double>
{
    auto const& ref = binding_.address_of(h);
    auto const& model = service_.model();
    if (ref.descriptor_type == DESCRIPTOR_CONTROL) {
        return schema_value(ns_, h, read_control_wire(model, ref));
    }
    if (ref.descriptor_type == DESCRIPTOR_MATRIX) {
        return schema_value(ns_, h, read_matrix_wire(model, ref));
    }
    if (ref.descriptor_type == DESCRIPTOR_SIGNAL_SELECTOR) {
        return read_selector_mode(service_.handler(), ref.descriptor_index);
    }
    return std::nullopt;
}

auto OfflineGalaxyScenes::write_point(ControlPointId h, double value) -> bool
{
    auto const& ref = binding_.address_of(h);
    auto& model = service_.model();
    if (ref.descriptor_type == DESCRIPTOR_CONTROL) {
        return write_control(model, ref, wire_value(ns_, h, value));
    }
    if (ref.descriptor_type == DESCRIPTOR_MATRIX) {
        return write_matrix(model, ref, wire_value(ns_, h, value));
    }
    if (ref.descriptor_type == DESCRIPTOR_SIGNAL_SELECTOR) {
        return write_selector(model, ref.descriptor_index, value);
    }
    return false;
}

auto OfflineGalaxyScenes::capture_text() -> std::string
{
    auto const points = ns_.size();
    auto scene = empty_capture(points);
    for (ControlPointId h = 0; h < points; ++h) {
        if (ns_.model->read_only(h) || (binding_.address_of(h).descriptor_type == AemRef::NO_DESCRIPTOR)) {
            continue;
        }
        auto const value = read_point(h);
        if (!value.has_value()) {
            continue;
        }
        scene.mask.set(h);
        scene.values[h] = controlplane::value_bits(*value);
    }
    return controlplane::scene_to_text(scene, ns_.adaptor, "galaxy-816");
}

auto OfflineGalaxyScenes::recall_text(std::string_view text) -> std::string
{
    auto resolution = controlplane::scene_from_text(text, ns_.adaptor);
    std::size_t applied = 0;
    std::size_t failed = 0;
    std::size_t read_only = 0;
    for (ControlPointId h = 0; h < resolution.scene.mask.size(); ++h) {
        if (!resolution.scene.mask.test(h)) {
            continue;
        }
        if (ns_.model->read_only(h)) {
            ++read_only;
            continue;
        }
        if (write_point(h, controlplane::value_double(resolution.scene.values[h]))) {
            ++applied;
        } else {
            ++failed;
        }
    }
    bridge_.refresh_entity_values(0);
    return std::format(
        "recall: matched {} applied {} read-only {} failed {} missing {}\n",
        resolution.matched,
        applied,
        read_only,
        failed,
        resolution.missing.size());
}

}  // namespace statusbar::widget_bridge
