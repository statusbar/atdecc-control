// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for the galaxy_proxy entity module.

#include "statusbar/galaxy_proxy/galaxy_proxy.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>

using namespace statusbar;

TEST(galaxy_proxy, module_links)
{
    EXPECT_TRUE(!controlplane::version().empty());
}

// A control of four floats takes sixteen octets of values; a body with
// fewer is not read.
TEST(galaxy_proxy, a_control_value_body_holds_every_value_or_is_not_read)
{
    using galaxy_proxy::control_values_fit;
    EXPECT_TRUE(control_values_fit(16, 4, 4));
    EXPECT_TRUE(control_values_fit(17, 4, 4));
    EXPECT_TRUE(control_values_fit(1, 1, 1));
    EXPECT_TRUE(control_values_fit(0, 0, 4));
    EXPECT_FALSE(control_values_fit(15, 4, 4));
    EXPECT_FALSE(control_values_fit(0, 1, 1));
    EXPECT_FALSE(control_values_fit(3, 1, 4));
    // A product no size holds fits nothing.
    EXPECT_FALSE(control_values_fit(SIZE_MAX, 65535, SIZE_MAX));
}

//
// Test Runner
//

TEST_MAIN(statusbar_galaxy_proxy, galaxy_proxy_test)
