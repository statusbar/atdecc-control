// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// What OfflineControllerService::create() takes for a model, and what it refuses.

#include "statusbar/widget_bridge/offline_service.hpp"

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb_aem_blob_writer.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <span>
#include <system_error>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc::aem;
using statusbar::widget_bridge::OfflineControllerService;

namespace {

ieee::Eui64 const DEVICE{0x70, 0xB3, 0xD5, 0xED, 0xC2, 0x00, 0x00, 0x42};

/// An image whose ENTITY descriptor is @p entity_octets long; none at 0.
auto image(size_t const entity_octets) -> std::vector<uint8_t>
{
    DescriptorEntity d{};
    d.entity_id = DEVICE;
    auto const bytes = make_const_span(d).first(entity_octets);
    nanoavb::AemBlobWriter writer;
    writer.add(0, entity_octets > 0 ? DESCRIPTOR_ENTITY : DESCRIPTOR_CONFIGURATION, 0, {bytes.begin(), bytes.end()});
    return writer.write();
}

}  // namespace

TEST(offline_service, a_whole_image_gives_a_service_that_knows_its_entity)
{
    auto const service = OfflineControllerService::create(image(DescriptorEntity::LENGTH));
    EXPECT_TRUE(service.has_value());
    EXPECT_TRUE((*service)->entity_id() == DEVICE);
    EXPECT_TRUE((*service)->find_entity(DEVICE) != nullptr);
    EXPECT_TRUE((*service)->find_entity(ieee::Eui64{}) == nullptr);
    // The model reads the image the service took over.
    EXPECT_TRUE((*service)->read_descriptor(DEVICE, DESCRIPTOR_ENTITY, 0));
    EXPECT_EQ((*service)->aem_inflight_count(), size_t{1});
}

TEST(offline_service, what_is_not_an_image_is_refused_with_the_storage_error)
{
    for (auto const& blob : {std::vector<uint8_t>{}, std::vector<uint8_t>(64, 0xA5)}) {
        auto const service = OfflineControllerService::create(blob);
        EXPECT_FALSE(service.has_value());
        EXPECT_TRUE(service.error() == DescriptorStorage::create(blob).error());
    }
}

TEST(offline_service, an_image_without_a_whole_entity_descriptor_is_refused)
{
    for (size_t const octets : {size_t{0}, size_t{DescriptorEntity::LENGTH - 1}}) {
        auto const service = OfflineControllerService::create(image(octets));
        EXPECT_FALSE(service.has_value());
        EXPECT_TRUE(service.error() == std::make_error_code(std::errc::invalid_argument));
    }
}

TEST_MAIN(statusbar_widget_bridge, offline_service_test)
