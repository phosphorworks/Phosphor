// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Input.h>

#include <xkbcommon/xkbcommon.h>

#include <cctype>
#include <cstdint>
#include <string_view>

// What the parsers of the settings words (inputwords.cpp) share with the input code.

namespace Phosphor {

[[nodiscard]] inline bool iequalsAscii(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::string_view trimAscii(std::string_view s) noexcept
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

[[nodiscard]] inline std::uint32_t normalizeBindKeysym(std::uint32_t sym) noexcept
{
    return static_cast<std::uint32_t>(xkb_keysym_to_lower(static_cast<xkb_keysym_t>(sym)));
}

[[nodiscard]] inline std::uint32_t modifierBitForToken(std::string_view tok) noexcept
{
    if (iequalsAscii(tok, "shift")) {
        return ModShift;
    }
    if (iequalsAscii(tok, "ctrl") || iequalsAscii(tok, "control")) {
        return ModCtrl;
    }
    if (iequalsAscii(tok, "alt") || iequalsAscii(tok, "mod1")) {
        return ModAlt;
    }
    if (iequalsAscii(tok, "super") || iequalsAscii(tok, "meta") || iequalsAscii(tok, "logo")
        || iequalsAscii(tok, "mod4")) {
        return ModSuper;
    }
    return ModNone;
}

[[nodiscard]] inline std::uint32_t modifierBitForKeysym(std::uint32_t sym) noexcept
{
    switch (sym) {
    case XKB_KEY_Super_L:
    case XKB_KEY_Super_R:
    case XKB_KEY_Meta_L:
    case XKB_KEY_Meta_R:
        return ModSuper;
    case XKB_KEY_Alt_L:
    case XKB_KEY_Alt_R:
        return ModAlt;
    case XKB_KEY_Control_L:
    case XKB_KEY_Control_R:
        return ModCtrl;
    case XKB_KEY_Shift_L:
    case XKB_KEY_Shift_R:
        return ModShift;
    default:
        return ModNone;
    }
}

} // namespace Phosphor
