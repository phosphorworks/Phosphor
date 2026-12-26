// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace Phosphor {

/// Global and per-output Variable Refresh Rate policy (Phase 13a / Tier 2D).
enum class VrrMode : std::uint8_t {
    Off = 0,
    Fullscreen = 1,
    On = 2,
    OnDemand = 3,
};

[[nodiscard]] constexpr const char* vrrModeName(VrrMode mode) noexcept
{
    switch (mode) {
    case VrrMode::Off:
        return "off";
    case VrrMode::Fullscreen:
        return "fullscreen";
    case VrrMode::On:
        return "on";
    case VrrMode::OnDemand:
        return "on-demand";
    }
    return "off";
}

[[nodiscard]] inline bool parseVrrMode(std::string_view text, VrrMode& outMode) noexcept
{
    while (!text.empty()
           && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    auto eqLower = [](std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            if (ca != b[i]) {
                return false;
            }
        }
        return true;
    };
    if (eqLower(text, "off")) {
        outMode = VrrMode::Off;
        return true;
    }
    if (eqLower(text, "fullscreen")) {
        outMode = VrrMode::Fullscreen;
        return true;
    }
    if (eqLower(text, "on")) {
        outMode = VrrMode::On;
        return true;
    }
    if (eqLower(text, "on-demand") || eqLower(text, "on_demand") || eqLower(text, "ondemand")) {
        outMode = VrrMode::OnDemand;
        return true;
    }
    return false;
}

} // namespace Phosphor
