// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

#include "statusbar/controlplane/controlplane_number.hpp"
#include "statusbar/controlplane_devices/galaxy_client.hpp"
#include "statusbar/controlplane_devices/nadia_schema.hpp"

#include <cstdio>
#include <string_view>

// Shape (channel-count) handling shared by the Nadia tools: the
// `--shape k=v,...` option parser and the read-only live probe that counts
// a loaded design's channels over the text-command port.

namespace statusbar::controlplane_devices {

/// The ceilings a probe of a family's strips may be given: a shape counts
/// its strips in 16 bits.
inline constexpr controlplane::CountRange<unsigned> NADIA_PROBE_RANGE{1, 65535};

/// The most answers a probe that asked for @p asked strips counts: what
/// it asked for, and no more than a shape's 16 bits hold.
constexpr unsigned nadia_probe_most(unsigned asked) noexcept
{
    return (asked < NADIA_PROBE_RANGE.most) ? asked : NADIA_PROBE_RANGE.most;
}

/// One more answer to a probe that asked for @p asked strips, after
/// @p answered of them. The tally stops one past nadia_probe_most(): that
/// is enough to know the device answered with too many.
constexpr unsigned nadia_probe_tally(unsigned answered, unsigned asked) noexcept
{
    return (answered <= nadia_probe_most(asked)) ? (answered + 1U) : answered;
}

/// The strips a probe that asked for @p asked found, from its tally of
/// @p answered: the tally, or -1 when it passed nadia_probe_most().
constexpr int nadia_probe_count(unsigned answered, unsigned asked) noexcept
{
    return (answered <= nadia_probe_most(asked)) ? int(answered) : -1;
}

/// Parses "inputs=16,buses=8,outputs=16,listens=0,vgroups=0,bands=8"
/// (also "eq_bands", "system=0|1") into @p shape. Each value is a whole
/// number from 0 to 65535, all digits. False on a bad item.
bool parse_nadia_shape(std::string_view text, NadiaShape& shape);

/// Probes the loaded design's channel counts with read-only gets of the
/// per-channel "address" points (channels the design does not declare
/// answer empty or as unknown addresses) and the parametric band count
/// from input 1; @p max caps each family's probe range. Logs the result
/// to @p log when non-null.
NadiaShape discover_nadia_shape(GalaxyClient& client, unsigned max, FILE* log);

}  // namespace statusbar::controlplane_devices
