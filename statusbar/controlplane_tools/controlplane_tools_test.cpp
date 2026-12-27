// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for the controlplane_tools module.

#include "statusbar/controlplane_tools/controlplane_tools.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>

using namespace statusbar;

TEST(controlplane_tools, module_links)
{
    EXPECT_TRUE(!controlplane::version().empty());
}

TEST(controlplane_tools, an_option_number_in_range_is_taken)
{
    std::uint16_t port = 5000;
    EXPECT_TRUE(controlplane_tools::read_count_option("--port", "4464", controlplane_tools::PORT_RANGE, port));
    EXPECT_EQ(port, std::uint16_t{4464});
    unsigned quiet_ms = 10000;
    EXPECT_TRUE(controlplane_tools::read_count_option("--ping-quiet", "0", controlplane_tools::MILLISECONDS_RANGE, quiet_ms));
    EXPECT_EQ(quiet_ms, 0U);
    EXPECT_TRUE(
        controlplane_tools::read_count_option("--ping-quiet", "86400000", controlplane_tools::MILLISECONDS_RANGE, quiet_ms));
    EXPECT_EQ(quiet_ms, 86'400'000U);
}

TEST(controlplane_tools, an_option_number_out_of_range_is_refused_and_changes_nothing)
{
    // 70000 is 4464 in 16 bits; -1 as unsigned milliseconds is 49 days and a
    // negative timeout once poll() has it.
    std::uint16_t port = 5000;
    EXPECT_FALSE(controlplane_tools::read_count_option("--port", "70000", controlplane_tools::PORT_RANGE, port));
    EXPECT_FALSE(controlplane_tools::read_count_option("--port", "0", controlplane_tools::PORT_RANGE, port));
    EXPECT_FALSE(controlplane_tools::read_count_option("--port", "http", controlplane_tools::PORT_RANGE, port));
    EXPECT_FALSE(controlplane_tools::read_count_option("--port", nullptr, controlplane_tools::PORT_RANGE, port));
    EXPECT_EQ(port, std::uint16_t{5000});
    unsigned timeout_ms = 5000;
    EXPECT_FALSE(controlplane_tools::read_count_option("--ping-timeout", "-1", controlplane_tools::MILLISECONDS_RANGE, timeout_ms));
    EXPECT_FALSE(
        controlplane_tools::read_count_option("--ping-timeout", "86400001", controlplane_tools::MILLISECONDS_RANGE, timeout_ms));
    EXPECT_FALSE(controlplane_tools::read_count_option("--ping-timeout", "", controlplane_tools::MILLISECONDS_RANGE, timeout_ms));
    EXPECT_EQ(timeout_ms, 5000U);
}

//
// Test Runner
//

TEST_MAIN(statusbar_controlplane_tools, controlplane_tools_test)
