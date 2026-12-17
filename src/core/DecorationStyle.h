// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/RectRegion.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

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

/// Server-side titlebar button identity for layout, hover, and press visual states.
enum class SsdButton : std::uint8_t {
    None = 0,
    Minimize = 1,
    Maximize = 2,
    Close = 3,
    Pin = 4,
    Shade = 5,
};

[[nodiscard]] constexpr const char* ssdButtonName(SsdButton btn) noexcept
{
    switch (btn) {
    case SsdButton::Minimize:
        return "minimize";
    case SsdButton::Maximize:
        return "maximize";
    case SsdButton::Close:
        return "close";
    case SsdButton::Pin:
        return "pin";
    case SsdButton::Shade:
        return "shade";
    case SsdButton::None:
    default:
        return "none";
    }
}

[[nodiscard]] inline bool parseSsdButton(std::string_view raw, SsdButton& outBtn) noexcept
{
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
        raw.remove_suffix(1);
    }
    if (raw == "minimize" || raw == "min") {
        outBtn = SsdButton::Minimize;
        return true;
    }
    if (raw == "maximize" || raw == "max") {
        outBtn = SsdButton::Maximize;
        return true;
    }
    if (raw == "close") {
        outBtn = SsdButton::Close;
        return true;
    }
    if (raw == "pin" || raw == "sticky" || raw == "keep-above") {
        outBtn = SsdButton::Pin;
        return true;
    }
    if (raw == "shade") {
        outBtn = SsdButton::Shade;
        return true;
    }
    return false;
}

/// Configurable action dispatched on titlebar double-click, middle-click, or scroll wheel.
enum class TitlebarAction : std::uint8_t {
    None = 0,
    Maximize = 1,
    Shade = 2,
    Minimize = 3,
    Close = 4,
    Pin = 5,
    Lower = 6,
    ToggleFullscreen = 7,
};

[[nodiscard]] constexpr const char* titlebarActionName(TitlebarAction action) noexcept
{
    switch (action) {
    case TitlebarAction::Maximize:
        return "maximize";
    case TitlebarAction::Shade:
        return "shade";
    case TitlebarAction::Minimize:
        return "minimize";
    case TitlebarAction::Close:
        return "close";
    case TitlebarAction::Pin:
        return "pin";
    case TitlebarAction::Lower:
        return "lower";
    case TitlebarAction::ToggleFullscreen:
        return "fullscreen";
    case TitlebarAction::None:
    default:
        return "none";
    }
}

[[nodiscard]] inline bool parseTitlebarAction(std::string_view raw, TitlebarAction& outAction) noexcept
{
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
        raw.remove_suffix(1);
    }
    if (raw == "none" || raw == "off") {
        outAction = TitlebarAction::None;
        return true;
    }
    if (raw == "maximize") {
        outAction = TitlebarAction::Maximize;
        return true;
    }
    if (raw == "shade") {
        outAction = TitlebarAction::Shade;
        return true;
    }
    if (raw == "minimize") {
        outAction = TitlebarAction::Minimize;
        return true;
    }
    if (raw == "close") {
        outAction = TitlebarAction::Close;
        return true;
    }
    if (raw == "pin" || raw == "sticky") {
        outAction = TitlebarAction::Pin;
        return true;
    }
    if (raw == "lower") {
        outAction = TitlebarAction::Lower;
        return true;
    }
    if (raw == "fullscreen" || raw == "toggle-fullscreen") {
        outAction = TitlebarAction::ToggleFullscreen;
        return true;
    }
    return false;
}

/// Initial placement policy for newly mapped floating windows.
enum class FloatingPlacementPolicy : std::uint8_t {
    Cascade = 0,
    Smart = 1,
    Centered = 2,
    UnderCursor = 3,
};

[[nodiscard]] constexpr const char* floatingPlacementPolicyName(FloatingPlacementPolicy policy) noexcept
{
    switch (policy) {
    case FloatingPlacementPolicy::Smart:
        return "smart";
    case FloatingPlacementPolicy::Centered:
        return "centered";
    case FloatingPlacementPolicy::UnderCursor:
        return "under-cursor";
    case FloatingPlacementPolicy::Cascade:
    default:
        return "cascade";
    }
}

[[nodiscard]] inline bool parseFloatingPlacementPolicy(std::string_view raw,
                                                       FloatingPlacementPolicy& outPolicy) noexcept
{
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
        raw.remove_suffix(1);
    }
    if (raw == "cascade" || raw == "cascading") {
        outPolicy = FloatingPlacementPolicy::Cascade;
        return true;
    }
    if (raw == "smart" || raw == "minimal-overlap") {
        outPolicy = FloatingPlacementPolicy::Smart;
        return true;
    }
    if (raw == "centered" || raw == "center") {
        outPolicy = FloatingPlacementPolicy::Centered;
        return true;
    }
    if (raw == "under-cursor" || raw == "under_cursor" || raw == "cursor") {
        outPolicy = FloatingPlacementPolicy::UnderCursor;
        return true;
    }
    return false;
}

/// Window interaction, placement, resize-border, snap, and inactive-dim settings (Tier 2D).
struct WindowBehaviorConfig
{
    TitlebarAction titlebarDoubleClick = TitlebarAction::Shade;
    TitlebarAction titlebarMiddleClick = TitlebarAction::None;
    TitlebarAction titlebarWheelUp = TitlebarAction::None;
    TitlebarAction titlebarWheelDown = TitlebarAction::None;
    FloatingPlacementPolicy floatingPlacement = FloatingPlacementPolicy::Cascade;
    std::int32_t resizeBorderPx = 8; ///< Invisible outer resize hit band in logical px (0..32)
    std::int32_t snapResistancePx = 12; ///< Edge/window snap threshold during move in logical px (0..64)
    float inactiveDimStrength = 0.0f; ///< Darkening overlay alpha for unfocused windows (0.0..0.85)
    std::uint32_t inactiveDimDurationMs = 160; ///< Inactive dim fade transition duration in ms (0..2000)

    [[nodiscard]] bool operator==(const WindowBehaviorConfig&) const noexcept = default;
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
    /// Titlebar button layout (up to 5 buttons per side).
    std::array<SsdButton, 5> leftButtons{SsdButton::None, SsdButton::None, SsdButton::None, SsdButton::None,
                                         SsdButton::None};
    std::uint8_t leftButtonCount = 0;
    std::array<SsdButton, 5> rightButtons{SsdButton::Minimize, SsdButton::Maximize, SsdButton::Close, SsdButton::None,
                                          SsdButton::None};
    std::uint8_t rightButtonCount = 3;
    /// Optional SVG decoration theme pack ID (empty = built-in design-language chrome).
    std::string decorationTheme;
    bool themeFollowsPalette = true;
    std::vector<std::string> themeSearchPaths;
    std::uint64_t themeRevision = 1; ///< Monotonic token bumped whenever palette, buttons, or theme changes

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

    [[nodiscard]] constexpr std::uint32_t totalButtonCount() const noexcept
    {
        return static_cast<std::uint32_t>(leftButtonCount) + static_cast<std::uint32_t>(rightButtonCount);
    }
};

/// Computed titlebar button slot in titlebar-local coordinates (origin at top-left of titlebar).
struct SsdButtonSlot
{
    SsdButton button = SsdButton::None;
    RectI localRect;
};

/// Fixed-capacity stack layout for up to 10 (5 left + 5 right) titlebar button slots (zero heap allocations).
struct SsdButtonLayout
{
    std::array<SsdButtonSlot, 10> slots{};
    std::uint8_t count = 0;

    [[nodiscard]] constexpr const SsdButtonSlot* begin() const noexcept
    {
        return slots.data();
    }
    [[nodiscard]] constexpr const SsdButtonSlot* end() const noexcept
    {
        return slots.data() + count;
    }
    [[nodiscard]] constexpr bool empty() const noexcept
    {
        return count == 0;
    }
    [[nodiscard]] constexpr std::size_t size() const noexcept
    {
        return static_cast<std::size_t>(count);
    }
    [[nodiscard]] constexpr const SsdButtonSlot& operator[](std::size_t i) const noexcept
    {
        return slots[i];
    }
};

/// Compute exact titlebar button rectangles and remaining title span shared by hit-testing and rasterization.
[[nodiscard]] inline SsdButtonLayout computeSsdButtonLayout(std::int32_t titleWidth, std::int32_t titleHeight,
                                                            const DecorationStyle& style, std::int32_t& outTitleLeft,
                                                            std::int32_t& outTitleRight) noexcept
{
    SsdButtonLayout layout{};
    outTitleLeft = 16;
    outTitleRight = std::max(16, titleWidth - 8);
    if (titleWidth <= 0 || titleHeight <= 0) {
        return layout;
    }

    const std::int32_t btnSize = std::clamp<std::int32_t>(titleHeight - 10, 12, 28);
    const std::int32_t btnGap = 2;
    const std::int32_t edgeMargin = 8;
    const std::int32_t btnY = (titleHeight - btnSize) / 2;
    const std::uint8_t leftCount = std::min<std::uint8_t>(style.leftButtonCount, 5u);
    const std::uint8_t rightCount = std::min<std::uint8_t>(style.rightButtonCount, 5u);
    const std::int32_t totalBtns = static_cast<std::int32_t>(leftCount) + static_cast<std::int32_t>(rightCount);
    if (totalBtns == 0) {
        return layout;
    }
    const std::int32_t minNeededWidth = totalBtns * btnSize + std::max(0, totalBtns - 1) * btnGap + edgeMargin * 2;
    if (titleWidth < minNeededWidth) {
        return layout;
    }

    if (leftCount > 0) {
        std::int32_t x = edgeMargin;
        for (std::uint8_t i = 0; i < leftCount; ++i) {
            const SsdButton btn = style.leftButtons[i];
            if (btn == SsdButton::None || layout.count >= layout.slots.size()) {
                continue;
            }
            layout.slots[layout.count++] = SsdButtonSlot{btn, RectI{x, btnY, btnSize, btnSize}};
            x += btnSize + btnGap;
        }
        outTitleLeft = x + 6;
    }
    if (rightCount > 0) {
        // Place rightButtons left-to-right ending at (titleWidth - edgeMargin).
        std::int32_t validRight = 0;
        for (std::uint8_t i = 0; i < rightCount; ++i) {
            if (style.rightButtons[i] != SsdButton::None) {
                ++validRight;
            }
        }
        if (validRight > 0) {
            const std::int32_t groupWidth = validRight * btnSize + (validRight - 1) * btnGap;
            std::int32_t x = titleWidth - edgeMargin - groupWidth;
            outTitleRight = std::max(outTitleLeft, x - 8);
            for (std::uint8_t i = 0; i < rightCount; ++i) {
                const SsdButton btn = style.rightButtons[i];
                if (btn == SsdButton::None || layout.count >= layout.slots.size()) {
                    continue;
                }
                layout.slots[layout.count++] = SsdButtonSlot{btn, RectI{x, btnY, btnSize, btnSize}};
                x += btnSize + btnGap;
            }
        }
    }
    return layout;
}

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
    ButtonPin = 13,
    ButtonShade = 14,
};

[[nodiscard]] constexpr DecorationHitPart hitPartForSsdButton(SsdButton btn) noexcept
{
    switch (btn) {
    case SsdButton::Close:
        return DecorationHitPart::ButtonClose;
    case SsdButton::Maximize:
        return DecorationHitPart::ButtonMaximize;
    case SsdButton::Minimize:
        return DecorationHitPart::ButtonMinimize;
    case SsdButton::Pin:
        return DecorationHitPart::ButtonPin;
    case SsdButton::Shade:
        return DecorationHitPart::ButtonShade;
    case SsdButton::None:
    default:
        return DecorationHitPart::None;
    }
}

[[nodiscard]] constexpr SsdButton ssdButtonForHitPart(DecorationHitPart part) noexcept
{
    switch (part) {
    case DecorationHitPart::ButtonClose:
        return SsdButton::Close;
    case DecorationHitPart::ButtonMaximize:
        return SsdButton::Maximize;
    case DecorationHitPart::ButtonMinimize:
        return SsdButton::Minimize;
    case DecorationHitPart::ButtonPin:
        return SsdButton::Pin;
    case DecorationHitPart::ButtonShade:
        return SsdButton::Shade;
    default:
        return SsdButton::None;
    }
}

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
