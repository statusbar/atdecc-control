// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// discover_nadia_shape against a scripted fake device. The two designs
// mirror what real units serve: the RZ's loaded design (2026-09) answers
// `level` on populated strips and leaves `address` empty, while the
// pre-design behavior populated `address` — discovery must count either.

#include "statusbar/controlplane_devices/nadia_discover.hpp"

#include "statusbar/controlplane_devices/galaxy_client.hpp"
#include "statusbar/test/test.hpp"

#include <unistd.h>

#include <cstdio>
#include <map>
#include <sstream>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

using namespace statusbar::controlplane_devices;

TEST(nadia_discover, parses_design_level_shape_keys)
{
    NadiaShape shape;
    EXPECT_TRUE(parse_nadia_shape(
        "outputs=128,vras=12,vras_inputs=16,vras_returns=16,vras_outputs=8,reflections=16,monitors=24,agcs=16,master=1", shape));
    EXPECT_EQ(shape.vras, 12u);
    EXPECT_EQ(shape.vras_outputs, 8u);
    EXPECT_EQ(shape.monitors, 24u);
    EXPECT_TRUE(shape.master);
}

TEST(nadia_discover, a_shape_count_is_all_digits_and_fits_16_bits)
{
    NadiaShape shape;
    EXPECT_TRUE(parse_nadia_shape("inputs=65535,buses=0,bands=008", shape));
    EXPECT_EQ(shape.inputs, 65535u);
    EXPECT_EQ(shape.eq_bands, 8u);
    // 65537 is 1 in 16 bits and -1 is 65535; text that is no number is 0.
    for (char const* bad :
         {"inputs=65536", "inputs=65537", "inputs=-1", "inputs=abc", "inputs=", "inputs=1x", "inputs= 4", "inputs=4294967297"}) {
        NadiaShape untouched;
        EXPECT_FALSE(parse_nadia_shape(bad, untouched));
        EXPECT_EQ(untouched.inputs, 0u);
    }
}

TEST(nadia_discover, a_probe_counts_no_more_answers_than_it_asked_for)
{
    // 128 asked: 128 answers are 128 strips, a 129th makes the probe fail.
    unsigned answered = 0;
    for (unsigned line = 0; line < 128; ++line) {
        answered = nadia_probe_tally(answered, 128);
    }
    EXPECT_EQ(nadia_probe_count(answered, 128), 128);
    answered = nadia_probe_tally(answered, 128);
    EXPECT_EQ(nadia_probe_count(answered, 128), -1);
    // The tally stops there, however many more lines come.
    for (unsigned line = 0; line < 100000; ++line) {
        answered = nadia_probe_tally(answered, 128);
    }
    EXPECT_EQ(answered, 129u);
    EXPECT_EQ(nadia_probe_count(answered, 128), -1);
    EXPECT_EQ(nadia_probe_count(0, 128), 0);
}

TEST(nadia_discover, a_probe_counts_no_more_than_a_shape_holds)
{
    // 70000 answers to a probe that asked for 4294967295 are not the 4464
    // that 16 bits would keep of them.
    unsigned answered = 0;
    for (unsigned line = 0; line < 65535; ++line) {
        answered = nadia_probe_tally(answered, 4294967295u);
    }
    EXPECT_EQ(nadia_probe_count(answered, 4294967295u), 65535);
    for (unsigned line = 65535; line < 70000; ++line) {
        answered = nadia_probe_tally(answered, 4294967295u);
    }
    EXPECT_EQ(answered, 65536u);
    EXPECT_EQ(nadia_probe_count(answered, 4294967295u), -1);
}

TEST_MAIN(statusbar_controlplane_devices, nadia_discover_test)
