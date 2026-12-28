// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#pragma once

/// @file unknown_names.hpp
/// @brief The names a device reported that its schema does not have, up to a limit.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace statusbar::controlplane_devices {

/// The most a mirror keeps of the names it does not know.
struct UnknownNameLimits
{
    std::size_t names{1'024};
    std::size_t octets_per_name{1'024};
};

/// Names in the order they were first seen, each once. A name that is too
/// long, or new when the list is full, is counted and not kept.
class UnknownNames
{
  public:
    explicit UnknownNames(UnknownNameLimits limits = {})
        : limits_{limits}
    {}

    void note(std::string_view const name)
    {
        if (std::ranges::find(names_, name) != names_.end()) {
            return;
        }
        if ((names_.size() >= limits_.names) || (name.size() > limits_.octets_per_name)) {
            ++refused_;
            return;
        }
        names_.emplace_back(name);
    }

    [[nodiscard]] auto names() const noexcept -> std::vector<std::string> const& { return names_; }
    /// Reports of a name that was not kept.
    [[nodiscard]] auto refused() const noexcept -> std::uint64_t { return refused_; }

  private:
    UnknownNameLimits limits_;
    std::vector<std::string> names_;
    std::uint64_t refused_{0};
};

}  // namespace statusbar::controlplane_devices
