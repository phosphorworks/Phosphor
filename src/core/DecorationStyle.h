// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/RectRegion.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

namespace Phosphor {

/// Negotiation policy for zxdg_toplevel_decoration_v1 and server-side decorations.
enum class DecorationMode : std::uint8_t {
    ServerSide = 0, ///< Prefer server-side decorations (Phase 11 default)
    ClientSide = 1, ///< Prefer client-side decorations
    Auto = 2, ///< Honor client set_mode(), default server-side on unset_mode
};

[[nodiscard]] inline bool parseDecorationMode(std::string_view raw, DecorationMode& outMode) noexcept
{
    if (raw == "server" || raw == "ssd" || raw == "server-side") {
        outMode = DecorationMode::ServerSide;
        return true;
    }
    if (raw == "client" || raw == "csd" || raw == "client-side") {
        outMode = DecorationMode::ClientSide;
        return true;
    }
    if (raw == "auto") {
        outMode = DecorationMode::Auto;
        return true;
    }
    return false;
}

[[nodiscard]] inline const char* decorationModeName(DecorationMode mode) noexcept
{
    switch (mode) {
    case DecorationMode::ServerSide:
        return "server";
    case DecorationMode::ClientSide:
        return "client";
    case DecorationMode::Auto:
        return "auto";
    }
    return "server";
}

/// Visual geometry and palette for basic server-side decorations (resolved from
/// surface packs or built-in defaults). Qt-free POD for Phosphor's DOD core.
struct DecorationStyle
{
    bool enabled = true;
    std::int32_t titleBarHeight = 28;
    std::int32_t borderWidth = 2;
    /// Per-corner radii in logical px, clockwise: TL, TR, BR, BL.
    std::array<std::uint16_t, 4> cornerRadii{10, 10, 10, 10};

    /// Premultiplied RGBA colors.
    std::array<float, 4> activeTitleColor{0.14f, 0.16f, 0.22f, 1.0f};
    std::array<float, 4> inactiveTitleColor{0.10f, 0.11f, 0.15f, 1.0f};
    std::array<float, 4> activeBorderColor{0.42f, 0.56f, 0.92f, 1.0f};
    std::array<float, 4> inactiveBorderColor{0.24f, 0.27f, 0.34f, 1.0f};
    std::array<float, 4> closeButtonColor{0.85f, 0.32f, 0.34f, 1.0f};
    std::array<float, 4> maximizeButtonColor{0.34f, 0.72f, 0.48f, 1.0f};
    std::array<float, 4> minimizeButtonColor{0.86f, 0.68f, 0.28f, 1.0f};

    bool shadowEnabled = true;
    std::int32_t shadowRadius = 16;
    std::int32_t shadowOffsetX = 0;
    std::int32_t shadowOffsetY = 4;
    std::array<float, 4> shadowColor{0.0f, 0.0f, 0.0f, 0.45f};
};

/// Interactive hit-test region of a server-side window decoration.
enum class DecorationHitPart : std::uint8_t {
    None = 0,
    TitleBar = 1,
    ButtonClose = 2,
    ButtonMaximize = 3,
    ButtonMinimize = 4,
    ResizeTop = 5,
    ResizeBottom = 6,
    ResizeLeft = 7,
    ResizeRight = 8,
    ResizeTopLeft = 9,
    ResizeTopRight = 10,
    ResizeBottomLeft = 11,
    ResizeBottomRight = 12,
};

/// Transform 4 clockwise corner radii [TL, TR, BR, BL] by a wl_output_transform
/// value (0..7, matching WL_OUTPUT_TRANSFORM_* constants from wayland-server-protocol.h).
[[nodiscard]] constexpr std::array<std::uint16_t, 4> rotateCornerRadii(const std::array<std::uint16_t, 4>& r,
                                                                       std::int32_t transform) noexcept
{
    // r[0]=TL, r[1]=TR, r[2]=BR, r[3]=BL
    switch (transform) {
    case 1: // WL_OUTPUT_TRANSFORM_90 (90 deg CCW -> logical TL maps to physical BL)
        return {r[1], r[2], r[3], r[0]};
    case 2: // WL_OUTPUT_TRANSFORM_180
        return {r[2], r[3], r[0], r[1]};
    case 3: // WL_OUTPUT_TRANSFORM_270 (270 deg CCW / 90 deg CW -> logical TL maps to physical TR)
        return {r[3], r[0], r[1], r[2]};
    case 4: // WL_OUTPUT_TRANSFORM_FLIPPED (horizontal flip)
        return {r[1], r[0], r[3], r[2]};
    case 5: // WL_OUTPUT_TRANSFORM_FLIPPED_90
        return {r[0], r[3], r[2], r[1]};
    case 6: // WL_OUTPUT_TRANSFORM_FLIPPED_180
        return {r[3], r[2], r[1], r[0]};
    case 7: // WL_OUTPUT_TRANSFORM_FLIPPED_270
        return {r[2], r[1], r[0], r[3]};
    case 0: // WL_OUTPUT_TRANSFORM_NORMAL
    default:
        return r;
    }
}

/// Compute an axis-aligned interior rectangle strictly inside a rounded cutout
/// rectangle so CPU scissor subtraction can skip interior overdraw without
/// clipping any anti-aliased rounded corner pixels.
[[nodiscard]] inline RectI inscribedCutoutInterior(const RectI& cutout,
                                                   const std::array<std::uint16_t, 4>& radii) noexcept
{
    if (cutout.isEmpty()) {
        return {};
    }
    const std::int32_t maxR = std::min(cutout.width, cutout.height) / 2;
    const std::int32_t rTL = std::min<std::int32_t>(radii[0], maxR);
    const std::int32_t rTR = std::min<std::int32_t>(radii[1], maxR);
    const std::int32_t rBR = std::min<std::int32_t>(radii[2], maxR);
    const std::int32_t rBL = std::min<std::int32_t>(radii[3], maxR);

    // Leave a 1px margin around corner curves so smoothstep anti-aliasing at
    // rounded cutout edges is never clipped by the CPU interior subtraction.
    const std::int32_t insetL = (std::max(rTL, rBL) > 0) ? (std::max(rTL, rBL) + 1) : 1;
    const std::int32_t insetR = (std::max(rTR, rBR) > 0) ? (std::max(rTR, rBR) + 1) : 1;
    const std::int32_t insetT = (std::max(rTL, rTR) > 0) ? (std::max(rTL, rTR) + 1) : 1;
    const std::int32_t insetB = (std::max(rBL, rBR) > 0) ? (std::max(rBL, rBR) + 1) : 1;

    // Pick whichever inscribed strip (horizontal full-width band vs vertical
    // full-height band vs inset core) covers the largest guaranteed-interior area.
    const RectI horiz{cutout.x + 1, cutout.y + insetT, cutout.width - 2, cutout.height - insetT - insetB};
    const RectI vert{cutout.x + insetL, cutout.y + 1, cutout.width - insetL - insetR, cutout.height - 2};
    const std::int64_t horizArea =
        horiz.isEmpty() ? 0 : (static_cast<std::int64_t>(horiz.width) * static_cast<std::int64_t>(horiz.height));
    const std::int64_t vertArea =
        vert.isEmpty() ? 0 : (static_cast<std::int64_t>(vert.width) * static_cast<std::int64_t>(vert.height));
    if (horizArea >= vertArea && horizArea > 0) {
        return horiz;
    }
    if (vertArea > 0) {
        return vert;
    }
    return {};
}

} // namespace Phosphor
