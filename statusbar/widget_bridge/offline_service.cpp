// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/widget_bridge/offline_service.hpp"

#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/buffer/span_utils.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

namespace statusbar::widget_bridge {

using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using ieee::Eui64;

namespace {
constexpr std::size_t MAX_RESPONSE = 2048;  ///< descriptors incl. trailers fit comfortably

/// The blob's own ENTITY descriptor; nothing when the blob has none or
/// a short one.
auto entity_descriptor(DescriptorStorage const& storage) -> std::optional<DescriptorEntity>
{
    auto const entity_blob = storage.get_descriptor(0, DESCRIPTOR_ENTITY, 0);
    if ((!entity_blob.has_value()) || (entity_blob->size() < DescriptorEntity::LENGTH)) {
        return std::nullopt;
    }
    DescriptorEntity desc{};
    span_load_padded(desc, *entity_blob);
    return desc;
}

/// The identity the offline entity is known by. Generated blobs author
/// entity_id zero (a live entity patches its own in at serve time);
/// offline synthesizes a stable identity from the model id so clients
/// never see the invalid all-zero EUI-64.
auto offline_entity_id(DescriptorEntity const& desc) -> Eui64
{
    auto entity_id = desc.entity_id;
    if (entity_id.to_uint64() == 0) {
        entity_id.from_uint64(desc.entity_model_id.to_uint64());
    }
    return entity_id;
}

/// Fills in the "discovered" entity from the blob's ENTITY descriptor.
void fill_discovered(DiscoveredEntity& entity, DescriptorEntity const& desc)
{
    entity.adpdu.init_entity_available(offline_entity_id(desc), 31);
    entity.adpdu.entity_model_id = desc.entity_model_id;
    entity.valid = true;
}

/// The payload of a READ_DESCRIPTOR command for one descriptor.
auto read_descriptor_payload(std::uint16_t desc_type, std::uint16_t desc_index) -> std::vector<std::uint8_t>
{
    AemReadDescriptorCommandPayload sent{};
    sent.descriptor_type = desc_type;
    sent.descriptor_index = desc_index;
    std::vector<std::uint8_t> bytes(AemReadDescriptorCommandPayload::LENGTH);
    span_store(std::span<std::uint8_t>{bytes}, sent);
    return bytes;
}

/// Serves a READ_DESCRIPTOR against the model: the response goes into
/// @p response, the descriptor after the response's own head, and the
/// status comes back.
auto serve_read_descriptor(
    nanoavb::AemEntityModel const& model, std::uint16_t desc_type, std::uint16_t desc_index, std::vector<std::uint8_t>& response)
    -> std::uint8_t
{
    std::array<std::uint8_t, MAX_RESPONSE> out{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = desc_type, .descriptor_index = desc_index},
        std::span<std::uint8_t>{out}.subspan(AemReadDescriptorResponsePayload::LENGTH));
    response.assign(out.begin(), out.begin() + long(AemReadDescriptorResponsePayload::LENGTH + n));
    return n > 0 ? AEM_STATUS_SUCCESS : AEM_STATUS_NO_SUCH_DESCRIPTOR;
}

/// One source as the triple a selector command carries.
auto signal_source(std::uint16_t signal_type, std::uint16_t signal_index, std::uint16_t signal_output) -> SignalSource
{
    SignalSource source{};
    source.signal_type = signal_type;
    source.signal_index = signal_index;
    source.signal_output = signal_output;
    return source;
}

/// A SET_SIGNAL_SELECTOR payload choosing @p source for one selector.
auto selector_payload(std::uint16_t desc_index, SignalSource const& source) -> AemSignalSelectorPayload
{
    AemSignalSelectorPayload payload{};
    payload.descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR;
    payload.descriptor_index = desc_index;
    payload.source = source;
    return payload;
}

}  // namespace

auto OfflineControllerService::create(std::vector<std::uint8_t> blob) -> StatusValue<std::unique_ptr<OfflineControllerService>>
{
    // The storage reads the vector's bytes where they are, and a move of the vector leaves them there.
    auto const storage = DescriptorStorage::create(std::span<std::uint8_t const>{blob});
    if (!storage) {
        return forward_failure(storage);
    }
    auto const entity = entity_descriptor(*storage);
    if (!entity.has_value()) {
        return failure(std::errc::invalid_argument);
    }
    return std::make_unique<OfflineControllerService>(CreateKey{}, std::move(blob), *storage, *entity);
}

OfflineControllerService::OfflineControllerService(
    CreateKey, std::vector<std::uint8_t> blob, DescriptorStorage const& storage, DescriptorEntity const& entity)
    : blob_{std::move(blob)}
    , handler_{std::make_unique<nanoavb::DescriptorStorageHandler>(storage)}
    , model_{std::make_unique<nanoavb::AemEntityModel>(*handler_, storage)}
{
    handler_->manage_object_names();  // SET_NAME renames stick (RAM, like SETs)
    fill_discovered(entity_, entity);
}

OfflineControllerService::~OfflineControllerService() = default;

void OfflineControllerService::set_sink(atdecc_tools::ControllerServiceSink sink)
{
    sink_ = std::move(sink);
}

void OfflineControllerService::start()
{
    if ((!announced_) && sink_.on_entity_added) {
        announced_ = true;
        sink_.on_entity_added(entity_);
    }
}

auto OfflineControllerService::find_entity(Eui64 const& id) const -> DiscoveredEntity const*
{
    if (entity_.adpdu.entity_id == id) {
        return &entity_;
    }
    return nullptr;
}

void OfflineControllerService::queue_command(
    std::uint16_t command, std::span<std::uint8_t const> payload, atdecc::AemCommandCompletion completion)
{
    Pending pending;
    pending.command = command;
    pending.sent_payload.assign(payload.begin(), payload.end());
    pending.completion = std::move(completion);

    std::array<std::uint8_t, MAX_RESPONSE> out{};
    switch (command) {
        case AEM_COMMAND_SET_CONTROL:
        case AEM_COMMAND_SET_MATRIX:
        case AEM_COMMAND_SET_SIGNAL_SELECTOR: {
            auto const r = model_->apply_set_descriptor_value(command, payload, out);
            pending.status = r.status;
            pending.response.assign(out.begin(), out.begin() + long(r.size));
            break;
        }
        case AEM_COMMAND_GET_CONTROL:
        case AEM_COMMAND_GET_MATRIX:
        case AEM_COMMAND_GET_SIGNAL_SELECTOR: {
            auto const n = model_->get_descriptor_value_for_wire(command, payload, out);
            pending.status = n > 0 ? AEM_STATUS_SUCCESS : AEM_STATUS_NO_SUCH_DESCRIPTOR;
            pending.response.assign(out.begin(), out.begin() + long(n));
            break;
        }
        case AEM_COMMAND_SET_NAME: {
            pending.status = model_->apply_set_name(payload);
            if (pending.status == AEM_STATUS_SUCCESS) {
                pending.response.assign(payload.begin(), payload.end());  // SET_NAME echoes the command
            }
            break;
        }
        case AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION:
            pending.status = AEM_STATUS_SUCCESS;  // there is nobody else to hear from
            break;
        default:
            pending.status = AEM_STATUS_NOT_IMPLEMENTED;
            break;
    }
    pending_.push_back(std::move(pending));
}

auto OfflineControllerService::send_aem_command(
    Eui64 const& target, std::uint16_t command_code, std::span<std::uint8_t const> payload, atdecc::AemCommandCompletion completion)
    -> bool
{
    if (target != entity_.adpdu.entity_id) {
        return false;
    }
    queue_command(command_code, payload, std::move(completion));
    return true;
}

auto OfflineControllerService::read_descriptor(Eui64 const& target, std::uint16_t desc_type, std::uint16_t desc_index) -> bool
{
    if (target != entity_.adpdu.entity_id) {
        return false;
    }
    queue_read_descriptor(desc_type, desc_index);
    return true;
}

void OfflineControllerService::queue_read_descriptor(std::uint16_t desc_type, std::uint16_t desc_index)
{
    Pending pending;
    pending.is_read_descriptor = true;
    pending.command = AEM_COMMAND_READ_DESCRIPTOR;
    pending.sent_payload = read_descriptor_payload(desc_type, desc_index);
    pending.status = serve_read_descriptor(*model_, desc_type, desc_index, pending.response);
    pending_.push_back(std::move(pending));
}

auto OfflineControllerService::register_unsolicited(Eui64 const& target, atdecc::AemCommandCompletion completion) -> bool
{
    if (target != entity_.adpdu.entity_id) {
        return false;
    }
    queue_command(AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, {}, std::move(completion));
    return true;
}

auto OfflineControllerService::set_signal_selector(
    Eui64 const& target,
    std::uint16_t desc_index,
    std::uint16_t signal_type,
    std::uint16_t signal_index,
    std::uint16_t signal_output,
    atdecc::AemCommandCompletion completion) -> bool
{
    if (target != entity_.adpdu.entity_id) {
        return false;
    }
    auto const payload = selector_payload(desc_index, signal_source(signal_type, signal_index, signal_output));
    queue_command(AEM_COMMAND_SET_SIGNAL_SELECTOR, make_const_span(payload), std::move(completion));
    return true;
}

auto OfflineControllerService::get_signal_selector(
    Eui64 const& target, std::uint16_t desc_index, atdecc::AemCommandCompletion completion) -> bool
{
    if (target != entity_.adpdu.entity_id) {
        return false;
    }
    AemControlPayloadHeader header{};
    header.descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR;
    header.descriptor_index = desc_index;
    queue_command(AEM_COMMAND_GET_SIGNAL_SELECTOR, make_const_span(header), std::move(completion));
    return true;
}

auto OfflineControllerService::clock_domain(std::uint16_t const desc_index) -> std::optional<DescriptorClockDomain>
{
    std::array<std::uint8_t, MAX_RESPONSE> out{};
    auto const n = model_->get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = desc_index}, out);
    if (n < DescriptorClockDomain::LENGTH) {
        return std::nullopt;
    }
    DescriptorClockDomain d{};
    span_load_padded(d, make_const_span(out).first(n));
    return d;
}

auto OfflineControllerService::clock_source_in_force(std::uint16_t const desc_index) -> std::uint16_t
{
    if (auto const picked = clock_sources_.find(desc_index); picked != clock_sources_.end()) {
        return picked->second;
    }
    auto const domain = clock_domain(desc_index);
    return domain.has_value() ? domain->clock_source_index.get() : std::uint16_t{0};
}

void OfflineControllerService::queue_clock_source(
    std::uint16_t const command, std::uint8_t const status, std::uint16_t const desc_index, atdecc::AemCommandCompletion completion)
{
    AemClockSourcePayload p{};
    p.descriptor_type = DESCRIPTOR_CLOCK_DOMAIN;
    p.descriptor_index = desc_index;
    p.clock_source_index = clock_source_in_force(desc_index);
    auto const bytes = make_const_span(p);
    pending_.push_back(
        {.command = command,
         .sent_payload = {},
         .response = {bytes.begin(), bytes.end()},
         .status = status,
         .completion = std::move(completion)});
}

auto OfflineControllerService::set_clock_source(
    Eui64 const& target,
    std::uint16_t const desc_index,
    std::uint16_t const clock_source_index,
    atdecc::AemCommandCompletion completion) -> bool
{
    if (target != entity_.adpdu.entity_id) {
        return false;
    }
    auto const domain = clock_domain(desc_index);
    bool const listed = domain.has_value() &&
        std::ranges::any_of(domain->used_clock_sources(),
                            [clock_source_index](auto const& s) { return s.get() == clock_source_index; });
    if (listed) {
        clock_sources_[desc_index] = clock_source_index;
    }
    queue_clock_source(
        AEM_COMMAND_SET_CLOCK_SOURCE, listed ? AEM_STATUS_SUCCESS : AEM_STATUS_BAD_ARGUMENTS, desc_index, std::move(completion));
    return true;
}

auto OfflineControllerService::get_clock_source(
    Eui64 const& target, std::uint16_t const desc_index, atdecc::AemCommandCompletion completion) -> bool
{
    if (target != entity_.adpdu.entity_id) {
        return false;
    }
    std::uint8_t const status = clock_domain(desc_index).has_value() ? AEM_STATUS_SUCCESS : AEM_STATUS_NO_SUCH_DESCRIPTOR;
    queue_clock_source(AEM_COMMAND_GET_CLOCK_SOURCE, status, desc_index, std::move(completion));
    return true;
}

void OfflineControllerService::tick(std::int64_t /*now_ns*/)
{
    // Deliver everything queued, in order — the seam's asynchronous
    // contract, one tick late instead of one network round trip.
    while (!pending_.empty()) {
        auto pending = std::move(pending_.front());
        pending_.pop_front();
        if (pending.is_read_descriptor) {
            if (sink_.on_aem_response) {
                sink_.on_aem_response(
                    entity_.adpdu.entity_id,
                    pending.command,
                    pending.status,
                    make_const_span(pending.sent_payload),
                    make_const_span(pending.response));
            }
            continue;
        }
        if (pending.completion) {
            pending.completion(atdecc::AemCommandResult{
                .delivery = atdecc::AemCommandDelivery::Responded,
                .status = pending.status,
                .command_type = pending.command,
                .target_entity_id = entity_.adpdu.entity_id,
                .sent_payload = make_const_span(pending.sent_payload),
                .response = make_const_span(pending.response)});
        }
    }
}

}  // namespace statusbar::widget_bridge
