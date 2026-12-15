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

/// Server-side titlebar button identity for hover and press visual states.
enum class SsdButton : std::uint8_t {
    None = 0,
    Minimize = 1,
    Maximize = 2,
    Close = 3,
};

/// Visual style for compositor-native scrolling tab indicators (TabIndicator.qml spec).
enum class TabIndicatorStyle : std::uint8_t {
    Bar = 0, ///< 4 px rounded capsule segments along the column edge
    Chips = 1, ///< 28 px pills carrying elided window titles
};

/// Edge placement for compositor-native scrolling tab indicators.
enum class TabIndicatorEdge : std::uint8_t {
    Left = 0,
    Top = 1,
};

/// Configuration for compositor-native scrolling tab indicators.
struct TabIndicatorConfig
{
    bool enabled = true;
    TabIndicatorStyle style = TabIndicatorStyle::Bar;
    TabIndicatorEdge edge = TabIndicatorEdge::Left;
    float fraction = 0.5f; ///< Share of the column edge covered by the indicator (0.1..1.0)
    std::int32_t spacingPx = 4;
    std::int32_t barThicknessPx = 4;
    std::int32_t chipThicknessPx = 28;
    std::uint16_t chipRadiusPx = 6;
};

/// Visual geometry and palette for server-side decorations matching WindowFrame.qml.
/// Qt-free POD for Phosphor's DOD core.
struct DecorationStyle
{
    bool enabled = true;
    bool compact = false; ///< Switches default title bar height between 42 px and 38 px
    std::int32_t titleBarHeight = 42;
    std::int32_t borderWidth = 2; ///< Focused border width in logical px (Metrics.focusWidth)
    std::int32_t inactiveBorderWidth = 1; ///< Unfocused border width in logical px (Metrics.lineWidth)
    std::uint32_t focusFadeMs = 160; ///< Focus tint transition duration in ms
    /// Per-corner radii in logical px, clockwise: TL, TR, BR, BL.
    std::array<std::uint16_t, 4> cornerRadii{14, 14, 14, 14};

    /// Straight (non-premultiplied) RGBA colors matching Phosphor Design Theme dark defaults.
    /// Compositor premultiplies RGB by alpha when writing premultiplied Scene and QuadDrawItem colors.
    std::array<float, 4> activeTitleColor{11.0f / 255.0f, 23.0f / 255.0f, 48.0f / 255.0f, 1.0f}; // #0B1730
    std::array<float, 4> inactiveTitleColor{7.0f / 255.0f, 15.0f / 255.0f, 34.0f / 255.0f, 1.0f}; // #070F22
    std::array<float, 4> activeBorderColor{34.0f / 255.0f, 211.0f / 255.0f, 238.0f / 255.0f, 1.0f}; // #22D3EE
    std::array<float, 4> inactiveBorderColor{148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f,
                                             36.0f / 255.0f}; // #2494A3B8
    std::array<float, 4> textColor{230.0f / 255.0f, 237.0f / 255.0f, 1.0f, 1.0f}; // #E6EDFF
    std::array<float, 4> mutedTextColor{148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f, 1.0f}; // #94A3B8
    std::array<float, 4> hoverFillColor{230.0f / 255.0f, 237.0f / 255.0f, 1.0f, 18.0f / 255.0f}; // #12E6EDFF
    std::array<float, 4> accentColor{59.0f / 255.0f, 130.0f / 255.0f, 246.0f / 255.0f, 1.0f}; // #3B82F6
    std::array<float, 4> dangerColor{244.0f / 255.0f, 63.0f / 255.0f, 94.0f / 255.0f, 1.0f}; // #F43F5E
    std::array<float, 4> inkColor{5.0f / 255.0f, 9.0f / 255.0f, 22.0f / 255.0f, 1.0f}; // #050916
    std::array<float, 4> shellSurfaceColor{11.0f / 255.0f, 23.0f / 255.0f, 48.0f / 255.0f, 1.0f}; // #0B1730
    std::array<float, 4> closeButtonColor{230.0f / 255.0f, 237.0f / 255.0f, 1.0f, 1.0f};
    std::array<float, 4> maximizeButtonColor{230.0f / 255.0f, 237.0f / 255.0f, 1.0f, 1.0f};
    std::array<float, 4> minimizeButtonColor{230.0f / 255.0f, 237.0f / 255.0f, 1.0f, 1.0f};

    bool shadowEnabled = false; ///< Default-off shadow per WindowFrame.qml design language
    std::int32_t shadowRadius = 16;
    std::int32_t shadowOffsetX = 0;
    std::int32_t shadowOffsetY = 4;
    std::array<float, 4> shadowColor{0.0f, 0.0f, 0.0f, 0.45f};
    std::uint64_t themeRevision = 1; ///< Monotonic token bumped whenever palette or density changes

    [[nodiscard]] constexpr std::int32_t resolvedTitleBarHeight() const noexcept
    {
        if (titleBarHeight <= 0) {
            return 0;
        }
        if (compact && titleBarHeight == 42) {
            return 38;
        }
        return std::clamp<std::int32_t>(titleBarHeight, 0, 128);
    }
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
