// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/RectRegion.h>

#include <algorithm>
#include <array>
#include <cmath>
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
    TitlebarAction titlebarDoubleClick = TitlebarAction::Maximize;
    TitlebarAction titlebarMiddleClick = TitlebarAction::Lower;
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
    /// The space between the edge of the column and the indicator.
    std::int32_t edgeGapPx = 2;
    /// The space between the indicator and the window, for each style.
    std::int32_t barGapPx = 12;
    std::int32_t chipGapPx = 5;

    bool operator==(const TabIndicatorConfig&) const = default;

    [[nodiscard]] constexpr std::int32_t thicknessPx() const noexcept
    {
        return style == TabIndicatorStyle::Bar ? barThicknessPx : chipThicknessPx;
    }
    /// What the indicator takes from the window at its edge of the column.
    [[nodiscard]] constexpr std::int32_t insetPx() const noexcept
    {
        return edgeGapPx + thicknessPx() + (style == TabIndicatorStyle::Bar ? barGapPx : chipGapPx);
    }
};

/// Subpixel font antialiasing mode for Style -> Fonts and icons (workspace#119).
enum class SubpixelRendering : std::uint8_t {
    Rgb = 0,
    Bgr = 1,
    Grayscale = 2,
    Off = 3,
};

[[nodiscard]] constexpr const char* subpixelRenderingName(SubpixelRendering mode) noexcept
{
    switch (mode) {
    case SubpixelRendering::Bgr:
        return "bgr";
    case SubpixelRendering::Grayscale:
        return "grayscale";
    case SubpixelRendering::Off:
        return "off";
    case SubpixelRendering::Rgb:
    default:
        return "rgb";
    }
}

[[nodiscard]] inline bool parseSubpixelRendering(std::string_view raw, SubpixelRendering& outMode) noexcept
{
    auto trimWs = [](std::string_view s) noexcept -> std::string_view {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
            s.remove_prefix(1);
        }
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
            s.remove_suffix(1);
        }
        return s;
    };
    auto eqI = [](std::string_view a, std::string_view b) noexcept -> bool {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
            if (ca != cb) {
                return false;
            }
        }
        return true;
    };
    raw = trimWs(raw);
    if (eqI(raw, "rgb")) {
        outMode = SubpixelRendering::Rgb;
        return true;
    }
    if (eqI(raw, "bgr")) {
        outMode = SubpixelRendering::Bgr;
        return true;
    }
    if (eqI(raw, "grayscale") || eqI(raw, "gray")) {
        outMode = SubpixelRendering::Grayscale;
        return true;
    }
    if (eqI(raw, "off") || eqI(raw, "none")) {
        outMode = SubpixelRendering::Off;
        return true;
    }
    return false;
}

/// Font hinting strength for Style -> Fonts and icons (workspace#119).
enum class FontHinting : std::uint8_t {
    None = 0,
    Slight = 1,
    Medium = 2,
    Full = 3,
};

[[nodiscard]] constexpr const char* fontHintingName(FontHinting mode) noexcept
{
    switch (mode) {
    case FontHinting::None:
        return "none";
    case FontHinting::Medium:
        return "medium";
    case FontHinting::Full:
        return "full";
    case FontHinting::Slight:
    default:
        return "slight";
    }
}

[[nodiscard]] inline bool parseFontHinting(std::string_view raw, FontHinting& outMode) noexcept
{
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' || raw.front() == '\n')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n')) {
        raw.remove_suffix(1);
    }
    auto eqI = [](std::string_view a, std::string_view b) noexcept -> bool {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
            if (ca != cb) {
                return false;
            }
        }
        return true;
    };
    if (eqI(raw, "none") || eqI(raw, "off")) {
        outMode = FontHinting::None;
        return true;
    }
    if (eqI(raw, "slight")) {
        outMode = FontHinting::Slight;
        return true;
    }
    if (eqI(raw, "medium")) {
        outMode = FontHinting::Medium;
        return true;
    }
    if (eqI(raw, "full")) {
        outMode = FontHinting::Full;
        return true;
    }
    return false;
}

/// Portal color-scheme preference exposed to XDG desktop portals and child processes (workspace#119).
enum class PortalColorScheme : std::uint8_t {
    Follow = 0,
    Dark = 1,
    Light = 2,
};

[[nodiscard]] constexpr const char* portalColorSchemeName(PortalColorScheme scheme) noexcept
{
    switch (scheme) {
    case PortalColorScheme::Dark:
        return "dark";
    case PortalColorScheme::Light:
        return "light";
    case PortalColorScheme::Follow:
    default:
        return "follow";
    }
}

[[nodiscard]] inline bool parsePortalColorScheme(std::string_view raw, PortalColorScheme& outScheme) noexcept
{
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' || raw.front() == '\n')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n')) {
        raw.remove_suffix(1);
    }
    auto eqI = [](std::string_view a, std::string_view b) noexcept -> bool {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
            if (ca != cb) {
                return false;
            }
        }
        return true;
    };
    if (eqI(raw, "follow") || eqI(raw, "auto") || eqI(raw, "default")) {
        outScheme = PortalColorScheme::Follow;
        return true;
    }
    if (eqI(raw, "dark") || eqI(raw, "prefer-dark")) {
        outScheme = PortalColorScheme::Dark;
        return true;
    }
    if (eqI(raw, "light") || eqI(raw, "prefer-light")) {
        outScheme = PortalColorScheme::Light;
        return true;
    }
    return false;
}

/// Fonts, font rendering, icon theme, and portal color scheme settings (workspace#119 comment 2).
struct AppearanceConfig
{
    /// Empty, or a family that is not installed: the bundled Manrope of Phosphor.Design.
    std::string interfaceFont;
    std::int32_t interfaceFontSize = 10; ///< Clamped to [6, 36] pt
    /// Empty, or a family that is not installed: the bundled JetBrains Mono of Phosphor.Design.
    std::string fixedWidthFont;
    std::int32_t fixedWidthFontSize = 10; ///< Clamped to [6, 36] pt
    SubpixelRendering subpixelRendering = SubpixelRendering::Rgb;
    FontHinting fontHinting = FontHinting::Slight;
    std::string iconTheme = "breeze-dark";
    PortalColorScheme portalColorScheme = PortalColorScheme::Follow;

    [[nodiscard]] bool operator==(const AppearanceConfig&) const noexcept = default;
};

/// Canonical theme ID for the built-in formal Phosphor Window Chrome specification (design-language#22).
inline constexpr std::string_view kPhosphorChromeThemeId = "phosphor";

/// True when @p themeId selects the built-in formal Phosphor chrome preset (empty or "phosphor").
[[nodiscard]] inline bool isBuiltinPhosphorTheme(std::string_view themeId) noexcept
{
    while (!themeId.empty() && (themeId.front() == ' ' || themeId.front() == '\t')) {
        themeId.remove_prefix(1);
    }
    while (!themeId.empty() && (themeId.back() == ' ' || themeId.back() == '\t')) {
        themeId.remove_suffix(1);
    }
    if (themeId.empty()) {
        return true;
    }
    if (themeId.size() != kPhosphorChromeThemeId.size()) {
        return false;
    }
    for (std::size_t i = 0; i < themeId.size(); ++i) {
        const char c =
            (themeId[i] >= 'A' && themeId[i] <= 'Z') ? static_cast<char>(themeId[i] - 'A' + 'a') : themeId[i];
        if (c != kPhosphorChromeThemeId[i]) {
            return false;
        }
    }
    return true;
}

/// Manifest-driven titlebar padding and button layout / hit-test geometry from an active SVG theme pack.
/// Defaults match ChromeSpec.qml (design-language#22): 12 px content padding, 2 px button gap, 6 px edge margin.
struct DecorationThemeLayoutMetrics
{
    std::int32_t paddingLeft = 12;
    std::int32_t paddingTop = 0;
    std::int32_t paddingRight = 8;
    std::int32_t paddingBottom = 0;
    std::int32_t buttonSize = 0; ///< 0 = auto (28 px comfortable at 36 px bar, 24 px compact at 30 px bar)
    std::int32_t buttonGap = 2;
    std::int32_t buttonMargin = 6;
    bool hasCustomButtonRects = false;
    /// Optional explicit hit-test rectangles indexed by static_cast<std::size_t>(SsdButton) (1..5).
    /// Empty RectI falls back to automatic placement for that button.
    std::array<RectI, 6> buttonHitRects{};

    [[nodiscard]] bool operator==(const DecorationThemeLayoutMetrics&) const noexcept = default;
};

/// The colors that the shell gives to the parts that the compositor draws, as straight RGBA. Each one is a color of
/// the theme of the design system. The defaults are the dark theme.
struct DecorationPalette
{
    std::array<float, 4> card{11.0f / 255.0f, 23.0f / 255.0f, 48.0f / 255.0f, 1.0f}; ///< #0B1730
    std::array<float, 4> surface{7.0f / 255.0f, 15.0f / 255.0f, 34.0f / 255.0f, 1.0f}; ///< #070F22
    std::array<float, 4> accent{59.0f / 255.0f, 130.0f / 255.0f, 246.0f / 255.0f, 1.0f}; ///< #3B82F6
    std::array<float, 4> line{148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f, 36.0f / 255.0f}; ///< #2494A3B8
    std::array<float, 4> text{230.0f / 255.0f, 237.0f / 255.0f, 1.0f, 1.0f}; ///< #E6EDFF
    std::array<float, 4> muted{148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f, 1.0f}; ///< #94A3B8
    std::array<float, 4> hover{230.0f / 255.0f, 237.0f / 255.0f, 1.0f, 18.0f / 255.0f}; ///< #12E6EDFF
    std::array<float, 4> danger{244.0f / 255.0f, 63.0f / 255.0f, 94.0f / 255.0f, 1.0f}; ///< #F43F5E
    std::array<float, 4> ink{5.0f / 255.0f, 9.0f / 255.0f, 22.0f / 255.0f, 1.0f}; ///< #050916
    std::array<float, 4> shade{0.0f, 0.0f, 0.0f, 128.0f / 255.0f}; ///< #80000000
    std::array<float, 4> desktop{5.0f / 255.0f, 9.0f / 255.0f, 22.0f / 255.0f, 1.0f}; ///< #050916
    std::array<float, 4> shellSurface{7.0f / 255.0f, 15.0f / 255.0f, 34.0f / 255.0f, 0.93f}; ///< `surface` as glass

    bool operator==(const DecorationPalette&) const = default;
};

/// The border size that a rule gives one window. A negative value leaves the one of the style.
struct WindowBorderRule
{
    std::int16_t width = -1; ///< Logical px, 0 for no border
    std::int16_t radius = -1; ///< Logical px, for all four corners
    bool shown = false; ///< Show a border also where the style has none

    [[nodiscard]] bool operator==(const WindowBorderRule&) const noexcept = default;
};

/// The border of one window, from the style and the rule of the window.
struct WindowBorder
{
    std::int32_t width = 0; ///< Width of the band in logical px
    std::int32_t outside = 0; ///< The part of the band outside the frame. The rest covers the edge of the window.
    std::array<std::uint16_t, 4> radii{}; ///< Inner edge of the band: TL, TR, BR, BL
    std::array<std::uint16_t, 4> frameRadii{}; ///< Corners of the window, which follow the band that covers them

    [[nodiscard]] bool operator==(const WindowBorder&) const noexcept = default;
};

/// The corners of a frame with @p radii that the title bar shows, with @p bodyHeight of the window below it. The bottom
/// corners reach the title bar only in a window that is lower than the radius.
[[nodiscard]] constexpr std::array<std::uint16_t, 4> titleBarCornerRadii(const std::array<std::uint16_t, 4>& radii,
                                                                         std::int32_t bodyHeight) noexcept
{
    return {radii[0], radii[1], radii[2] > bodyHeight ? radii[2] : std::uint16_t{0},
            radii[3] > bodyHeight ? radii[3] : std::uint16_t{0}};
}

/// The corners of a frame with @p radii that the content shows, below a title bar of @p titleBarHeight.
[[nodiscard]] constexpr std::array<std::uint16_t, 4> contentCornerRadii(const std::array<std::uint16_t, 4>& radii,
                                                                        std::int32_t titleBarHeight) noexcept
{
    return {radii[0] > titleBarHeight ? radii[0] : std::uint16_t{0},
            radii[1] > titleBarHeight ? radii[1] : std::uint16_t{0}, radii[2], radii[3]};
}

/// The corners of a @p region of a content box with the size @p width x @p height and the corners @p radii. Only an
/// edge on the edge of the box gives round corners. The top edge is not here, see the reach of Scene::setCornerRadii().
[[nodiscard]] constexpr std::array<std::uint16_t, 4> regionCornerRadii(std::array<std::uint16_t, 4> radii,
                                                                       const RectI& region, std::int32_t width,
                                                                       std::int32_t height) noexcept
{
    const bool isAtLeft = region.x <= 0;
    const bool isAtRight = region.right64() >= width;
    const bool isAtBottom = region.bottom64() >= height;
    radii[0] = isAtLeft ? radii[0] : std::uint16_t{0};
    radii[1] = isAtRight ? radii[1] : std::uint16_t{0};
    radii[2] = isAtRight && isAtBottom ? radii[2] : std::uint16_t{0};
    radii[3] = isAtLeft && isAtBottom ? radii[3] : std::uint16_t{0};
    return radii;
}

/// @p top over @p bottom, as straight RGBA.
[[nodiscard]] constexpr std::array<float, 4> colorOver(const std::array<float, 4>& top,
                                                       const std::array<float, 4>& bottom) noexcept
{
    const float below = bottom[3] * (1.0f - top[3]);
    const float alpha = top[3] + below;
    if (alpha <= 0.0f) {
        return {0.0f, 0.0f, 0.0f, 0.0f};
    }
    return {(top[0] * top[3] + bottom[0] * below) / alpha, (top[1] * top[3] + bottom[1] * below) / alpha,
            (top[2] * top[3] + bottom[2] * below) / alpha, alpha};
}

/// Visual geometry and palette for server-side decorations matching the formal Phosphor Window Chrome spec
/// (ChromeSpec.qml / WindowFrame.qml / TitleBar.qml / TabStrip.qml in design-language#22).
/// Qt-free POD for Phosphor's DOD core.
struct DecorationStyle
{
    static constexpr std::int32_t kDefaultTitleBarHeight = 36; ///< ChromeSpec.titleBarComfortable
    static constexpr std::int32_t kCompactTitleBarHeight = 30; ///< ChromeSpec.titleBarCompact
    static constexpr std::int32_t kDefaultFloatingBorderWidth = 1; ///< ChromeSpec.floatingBorderWidth
    static constexpr std::int32_t kDefaultTiledBorderWidth = 2; ///< ChromeSpec.tiledFocusedBorderWidth
    static constexpr std::int32_t kDefaultInactiveBorderWidth = 1; ///< ChromeSpec.unfocusedBorderWidth
    static constexpr std::uint16_t kDefaultFloatingCornerRadius = 14; ///< ChromeSpec.floatingRadius
    static constexpr std::uint16_t kDefaultTiledCornerRadius = 10; ///< ChromeSpec.tiledRadius
    static constexpr std::uint16_t kDefaultMaximizedCornerRadius = 0; ///< ChromeSpec.maximizedRadius
    static constexpr float kUnfocusedTitleOpacity = 0.65f; ///< ChromeSpec.unfocusedTitleOpacity
    static constexpr float kUnfocusedButtonOpacity = 0.58f; ///< ChromeSpec.unfocusedButtonOpacity

    bool enabled = true;
    bool compact = false; ///< Switches default title bar height between 36 px comfortable and 30 px compact
    std::int32_t titleBarHeight = kDefaultTitleBarHeight;
    std::int32_t borderWidth = kDefaultFloatingBorderWidth; ///< Focused floating border width in logical px (1 px)
    std::int32_t inactiveBorderWidth = kDefaultInactiveBorderWidth; ///< Unfocused border width in logical px (1 px)
    std::uint32_t focusFadeMs = 160; ///< Focus tint transition duration in ms (ChromeSpec.focusFadeMs)
    /// Per-corner radii in logical px, clockwise: TL, TR, BR, BL (14 px floating default; 10 px tiled; 0 px maximized).
    std::array<std::uint16_t, 4> cornerRadii{kDefaultFloatingCornerRadius, kDefaultFloatingCornerRadius,
                                             kDefaultFloatingCornerRadius, kDefaultFloatingCornerRadius};

    /// The colors of the shell, which the compositor changes while it runs (Compositor::setDecorationPalette).
    /// The user can set the colors of the title bar and of the border.
    std::array<float, 4> activeTitleColor{11.0f / 255.0f, 23.0f / 255.0f, 48.0f / 255.0f, 1.0f}; // #0B1730 (Theme.card)
    std::array<float, 4> inactiveTitleColor{7.0f / 255.0f, 15.0f / 255.0f, 34.0f / 255.0f,
                                            1.0f}; // #070F22 (Theme.surface)
    std::array<float, 4> activeBorderColor{59.0f / 255.0f, 130.0f / 255.0f, 246.0f / 255.0f,
                                           1.0f}; // #3B82F6 (Theme.accent)
    std::array<float, 4> inactiveBorderColor{148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f,
                                             36.0f / 255.0f}; // #2494A3B8 (Theme.line)
    /// The border of a window without the focus. The line of the theme lies on the surface of the window, so the border
    /// does not take a color from what is behind the window. A color that the user set keeps its own alpha.
    /// withPalette() sets it.
    std::array<float, 4> inactiveFrameColor = colorOver(DecorationPalette{}.line, DecorationPalette{}.surface);
    std::array<float, 4> textColor{230.0f / 255.0f, 237.0f / 255.0f, 1.0f, 1.0f}; // #E6EDFF (Theme.text)
    std::array<float, 4> mutedTextColor{148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f,
                                        1.0f}; // #94A3B8 (Theme.muted)
    std::array<float, 4> hoverFillColor{230.0f / 255.0f, 237.0f / 255.0f, 1.0f,
                                        18.0f / 255.0f}; // #12E6EDFF (Theme.hover)
    std::array<float, 4> accentColor{59.0f / 255.0f, 130.0f / 255.0f, 246.0f / 255.0f, 1.0f}; // #3B82F6 (Theme.accent)
    std::array<float, 4> dangerColor{244.0f / 255.0f, 63.0f / 255.0f, 94.0f / 255.0f, 1.0f}; // #F43F5E (Theme.danger)
    std::array<float, 4> inkColor{5.0f / 255.0f, 9.0f / 255.0f, 22.0f / 255.0f, 1.0f}; // #050916 (Theme.ink)
    std::array<float, 4> shellSurfaceColor{11.0f / 255.0f, 23.0f / 255.0f, 48.0f / 255.0f,
                                           1.0f}; // #0B1730 (Theme.card)
    /// The chip of a tab that is not the current one. The compositor sets it from its palette: glass while it can blur,
    /// or else the solid color.
    std::array<float, 4> chipColor{7.0f / 255.0f, 15.0f / 255.0f, 34.0f / 255.0f, 1.0f};
    std::array<float, 4> shadeColor{0.0f, 0.0f, 0.0f, 128.0f / 255.0f}; // #80000000 (Theme.shade)
    std::array<float, 4> desktopColor{5.0f / 255.0f, 9.0f / 255.0f, 22.0f / 255.0f, 1.0f}; // #050916 (Theme.desktop)
    std::array<float, 4> closeButtonColor{148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f, 1.0f}; // #94A3B8 quiet
    std::array<float, 4> maximizeButtonColor{148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f, 1.0f}; // #94A3B8 quiet
    std::array<float, 4> minimizeButtonColor{148.0f / 255.0f, 163.0f / 255.0f, 184.0f / 255.0f, 1.0f}; // #94A3B8 quiet

    bool shadowEnabled = true; ///< Enabled for floating windows, and suppressed on tiled and maximized frames
    std::int32_t shadowRadius = 16;
    std::int32_t shadowOffsetX = 0;
    std::int32_t shadowOffsetY = 4;
    std::array<float, 4> shadowColor{0.0f, 0.0f, 0.0f, 0.42f};
    /// Titlebar button layout (up to 5 buttons per side).
    std::array<SsdButton, 5> leftButtons{SsdButton::None, SsdButton::None, SsdButton::None, SsdButton::None,
                                         SsdButton::None};
    std::uint8_t leftButtonCount = 0;
    std::array<SsdButton, 5> rightButtons{SsdButton::Minimize, SsdButton::Maximize, SsdButton::Close, SsdButton::None,
                                          SsdButton::None};
    std::uint8_t rightButtonCount = 3;
    /// Optional SVG decoration theme pack ID (empty or "phosphor" = built-in formal Phosphor chrome).
    std::string decorationTheme;
    bool themeFollowsPalette = true;
    std::vector<std::string> themeSearchPaths;
    /// Runtime metrics and optional paired surface shader pack populated from the active SVG theme pack manifest.
    DecorationThemeLayoutMetrics themeLayout{};
    std::string themeSurfaceShaderPack;
    std::uint64_t themeRevision = 1; ///< Monotonic token bumped whenever palette, buttons, or theme changes

    /// This style with the colors of @p palette. A color that the user set stays: it differs from its default.
    [[nodiscard]] DecorationStyle withPalette(const DecorationPalette& palette) const
    {
        const DecorationStyle defaults{};
        DecorationStyle out = *this;
        // Returns false for a color that the user set.
        const auto take = [&defaults](std::array<float, 4>& color, std::array<float, 4> DecorationStyle::* member,
                                      const std::array<float, 4>& next) {
            // The settings store a color as eight bits for each channel.
            const std::array<float, 4>& preset = defaults.*member;
            const bool isPreset = std::equal(color.begin(), color.end(), preset.begin(), [](float a, float b) {
                return std::abs(a - b) < 1.0f / 512.0f;
            });
            if (isPreset) {
                color = next;
            }
            return isPreset;
        };
        take(out.activeTitleColor, &DecorationStyle::activeTitleColor, palette.card);
        take(out.inactiveTitleColor, &DecorationStyle::inactiveTitleColor, palette.surface);
        take(out.activeBorderColor, &DecorationStyle::activeBorderColor, palette.accent);
        const bool isThemeLine = take(out.inactiveBorderColor, &DecorationStyle::inactiveBorderColor, palette.line);
        out.inactiveFrameColor = isThemeLine ? colorOver(palette.line, palette.surface) : out.inactiveBorderColor;
        take(out.textColor, &DecorationStyle::textColor, palette.text);
        take(out.mutedTextColor, &DecorationStyle::mutedTextColor, palette.muted);
        take(out.hoverFillColor, &DecorationStyle::hoverFillColor, palette.hover);
        take(out.accentColor, &DecorationStyle::accentColor, palette.accent);
        take(out.dangerColor, &DecorationStyle::dangerColor, palette.danger);
        take(out.inkColor, &DecorationStyle::inkColor, palette.ink);
        take(out.shellSurfaceColor, &DecorationStyle::shellSurfaceColor, palette.card);
        take(out.shadeColor, &DecorationStyle::shadeColor, palette.shade);
        take(out.desktopColor, &DecorationStyle::desktopColor, palette.desktop);
        take(out.closeButtonColor, &DecorationStyle::closeButtonColor, palette.muted);
        take(out.maximizeButtonColor, &DecorationStyle::maximizeButtonColor, palette.muted);
        take(out.minimizeButtonColor, &DecorationStyle::minimizeButtonColor, palette.muted);
        return out;
    }

    [[nodiscard]] static DecorationStyle phosphorPreset(bool compactMode = false) noexcept
    {
        DecorationStyle s{};
        s.compact = compactMode;
        return s;
    }

    [[nodiscard]] constexpr std::int32_t resolvedTitleBarHeight() const noexcept
    {
        if (titleBarHeight <= 0) {
            return 0;
        }
        if (compact && titleBarHeight == kDefaultTitleBarHeight) {
            return kCompactTitleBarHeight;
        }
        return std::clamp<std::int32_t>(titleBarHeight, 0, 128);
    }

    /// Resolved outer border width for floating, tiled, maximized, and urgent states (ChromeSpec.borderWidth).
    /// Honors explicit custom borderWidth overrides when customized away from the 1 px floating default.
    [[nodiscard]] constexpr std::int32_t resolvedBorderWidth(bool tiled, bool active, bool maximized,
                                                             bool urgent = false) const noexcept
    {
        if (maximized) {
            return 0;
        }
        const std::int32_t activeFloatingBw = std::clamp<std::int32_t>(borderWidth, 0, 32);
        const std::int32_t inactiveBw = std::clamp<std::int32_t>(inactiveBorderWidth, 0, 32);
        if (active || urgent) {
            if (tiled && activeFloatingBw == kDefaultFloatingBorderWidth) {
                return kDefaultTiledBorderWidth;
            }
            return activeFloatingBw;
        }
        return inactiveBw;
    }

    /// Resolved per-corner radii [TL, TR, BR, BL] for floating, tiled, and maximized modes (ChromeSpec.windowRadius).
    /// Uses 14 px floating, 10 px tiled, and 0 px maximized by default. Respects explicit custom radii.
    [[nodiscard]] constexpr std::array<std::uint16_t, 4> resolvedCornerRadii(bool tiled, bool maximized) const noexcept
    {
        if (maximized) {
            return {kDefaultMaximizedCornerRadius, kDefaultMaximizedCornerRadius, kDefaultMaximizedCornerRadius,
                    kDefaultMaximizedCornerRadius};
        }
        if (tiled
            && cornerRadii
                == std::array<std::uint16_t, 4>{kDefaultFloatingCornerRadius, kDefaultFloatingCornerRadius,
                                                kDefaultFloatingCornerRadius, kDefaultFloatingCornerRadius}) {
            return {kDefaultTiledCornerRadius, kDefaultTiledCornerRadius, kDefaultTiledCornerRadius,
                    kDefaultTiledCornerRadius};
        }
        return cornerRadii;
    }

    /// The border of a window with @p rule. The size of a window comes from the style alone, so a rule never moves or
    /// resizes one: a band that is wider than the border of the style covers the edge of the window.
    [[nodiscard]] constexpr WindowBorder resolvedBorder(const WindowBorderRule& rule, bool tiled, bool active,
                                                        bool maximized, bool urgent = false) const noexcept
    {
        WindowBorder border;
        border.width = std::clamp<std::int32_t>(resolvedBorderWidth(tiled, active, maximized, urgent), 0, 20);
        const bool isNew = rule.shown && border.width == 0 && !maximized;
        if (isNew) {
            border.width = tiled ? kDefaultTiledBorderWidth : kDefaultFloatingBorderWidth;
        }
        border.outside = border.width;
        border.radii = resolvedCornerRadii(tiled, maximized);
        border.frameRadii = border.radii;
        if (maximized) {
            return border;
        }
        if (rule.width >= 0 || isNew) {
            const std::int32_t room = std::clamp<std::int32_t>(resolvedBorderWidth(tiled, true, maximized), 0, 20);
            if (rule.width >= 0) {
                border.width = std::clamp<std::int32_t>(rule.width, 0, 20);
            }
            border.outside = std::min(border.width, room);
        }
        if (rule.radius >= 0) {
            // The shadow has the radius of the outer edge of the band, and its pack rounds by 64 px at most.
            border.radii.fill(static_cast<std::uint16_t>(std::clamp<std::int32_t>(rule.radius, 0, 64 - border.width)));
            border.frameRadii = border.radii;
        }
        if (rule.width >= 0 || isNew) {
            for (std::uint16_t& radius : border.frameRadii) {
                if (radius > 0) {
                    radius = static_cast<std::uint16_t>(radius + border.width - border.outside);
                }
            }
        }
        return border;
    }

    /// Floating elevation shadows render on floating windows only, never on tiled or maximized frames (ChromeSpec).
    [[nodiscard]] constexpr bool resolvedShadowEnabled(bool tiled, bool maximized) const noexcept
    {
        return shadowEnabled && !tiled && !maximized && shadowRadius > 0 && shadowColor[3] > 0.001f;
    }

    [[nodiscard]] constexpr std::uint32_t totalButtonCount() const noexcept
    {
        return static_cast<std::uint32_t>(leftButtonCount) + static_cast<std::uint32_t>(rightButtonCount);
    }
};

/// Button target corner radius from ChromeSpec.buttonRadius(compact): 8 px comfortable, 6 px compact.
[[nodiscard]] constexpr std::uint16_t ssdButtonCornerRadius(bool compact) noexcept
{
    return compact ? std::uint16_t{6} : std::uint16_t{8};
}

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
    std::uint8_t leftSlotCount = 0;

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
    const DecorationThemeLayoutMetrics& m = style.themeLayout;
    const bool isCompactBar = (titleHeight <= DecorationStyle::kCompactTitleBarHeight) || style.compact;
    const std::int32_t rawPadLeft = (isCompactBar && m.paddingLeft == 12) ? 10 : m.paddingLeft;
    const std::int32_t padLeft = std::clamp<std::int32_t>(rawPadLeft, 0, 128);
    const std::int32_t padRight = std::clamp<std::int32_t>(m.paddingRight, 0, 128);
    const std::int32_t padTop = std::clamp<std::int32_t>(m.paddingTop, 0, 64);
    const std::int32_t padBottom = std::clamp<std::int32_t>(m.paddingBottom, 0, 64);
    outTitleLeft = std::clamp<std::int32_t>(padLeft, 0, std::max<std::int32_t>(0, titleWidth));
    outTitleRight = std::max<std::int32_t>(outTitleLeft, titleWidth - padRight);
    if (titleWidth <= 0 || titleHeight <= 0) {
        return layout;
    }

    const std::int32_t innerHeight = std::max<std::int32_t>(8, titleHeight - padTop - padBottom);
    // ChromeSpec.qml: 28 px target inside 36 px bar (4 px inset), 24 px target inside 30 px compact bar (3 px inset).
    const std::int32_t autoBtnSize = (innerHeight <= DecorationStyle::kCompactTitleBarHeight)
        ? std::clamp<std::int32_t>(innerHeight - 6, 12, 24)
        : std::clamp<std::int32_t>(innerHeight - 8, 12, 28);
    const std::int32_t btnSize = (m.buttonSize > 0)
        ? std::clamp<std::int32_t>(m.buttonSize, 8, std::max<std::int32_t>(8, titleHeight))
        : std::min<std::int32_t>(innerHeight, autoBtnSize);
    const std::int32_t btnGap = std::clamp<std::int32_t>(m.buttonGap, 0, 32);
    const std::int32_t edgeMargin = std::clamp<std::int32_t>(m.buttonMargin, 0, 64);
    const std::int32_t btnY = std::clamp<std::int32_t>(padTop + (innerHeight - btnSize) / 2, 0,
                                                       std::max<std::int32_t>(0, titleHeight - btnSize));
    const std::uint8_t leftCount = std::min<std::uint8_t>(style.leftButtonCount, 5u);
    const std::uint8_t rightCount = std::min<std::uint8_t>(style.rightButtonCount, 5u);
    const std::int32_t totalBtns = static_cast<std::int32_t>(leftCount) + static_cast<std::int32_t>(rightCount);
    if (totalBtns == 0) {
        return layout;
    }

    auto customRectFor = [&](SsdButton btn, RectI& outRect) noexcept -> bool {
        if (!m.hasCustomButtonRects) {
            return false;
        }
        const std::size_t idx = static_cast<std::size_t>(btn);
        if (idx == 0 || idx >= m.buttonHitRects.size()) {
            return false;
        }
        const RectI& raw = m.buttonHitRects[idx];
        if (raw.width <= 0 || raw.height <= 0) {
            return false;
        }
        // Negative x coordinates anchor from the right edge of the title bar (e.g. -36 -> titleWidth - 36).
        const std::int32_t rx = (raw.x < 0) ? (titleWidth + raw.x) : raw.x;
        const std::int32_t ry = (raw.y < 0) ? (titleHeight + raw.y) : raw.y;
        const std::int32_t cx = std::clamp<std::int32_t>(rx, 0, std::max<std::int32_t>(0, titleWidth - 1));
        const std::int32_t cy = std::clamp<std::int32_t>(ry, 0, std::max<std::int32_t>(0, titleHeight - 1));
        const std::int32_t cw = std::min<std::int32_t>(raw.width, std::max<std::int32_t>(0, titleWidth - cx));
        const std::int32_t ch = std::min<std::int32_t>(raw.height, std::max<std::int32_t>(0, titleHeight - cy));
        if (cw <= 0 || ch <= 0) {
            return false;
        }
        outRect = RectI{cx, cy, cw, ch};
        return true;
    };

    const std::int32_t minNeededWidth = totalBtns * btnSize + std::max(0, totalBtns - 1) * btnGap + edgeMargin * 2;
    const bool allowAuto = (titleWidth >= minNeededWidth);

    if (leftCount > 0) {
        std::int32_t x = edgeMargin;
        for (std::uint8_t i = 0; i < leftCount; ++i) {
            const SsdButton btn = style.leftButtons[i];
            if (btn == SsdButton::None || layout.count >= layout.slots.size()) {
                continue;
            }
            RectI rect;
            if (customRectFor(btn, rect)) {
                layout.slots[layout.count++] = SsdButtonSlot{btn, rect};
                x = std::max<std::int32_t>(x, rect.x + rect.width + btnGap);
                outTitleLeft = std::max<std::int32_t>(outTitleLeft, rect.x + rect.width + 10);
            } else if (allowAuto) {
                // Skip past any custom-placed left button that would overlap the next auto slot.
                for (std::uint8_t j = 0; j < leftCount; ++j) {
                    RectI crect;
                    if (style.leftButtons[j] != SsdButton::None && customRectFor(style.leftButtons[j], crect)) {
                        if (x < crect.x + crect.width && x + btnSize > crect.x) {
                            x = crect.x + crect.width + btnGap;
                        }
                    }
                }
                layout.slots[layout.count++] = SsdButtonSlot{btn, RectI{x, btnY, btnSize, btnSize}};
                x += btnSize + btnGap;
                outTitleLeft = std::max<std::int32_t>(outTitleLeft, x + 8);
            }
        }
    }
    layout.leftSlotCount = layout.count;
    if (rightCount > 0) {
        // Place rightButtons left-to-right ending at (titleWidth - edgeMargin), avoiding custom-placed right buttons.
        std::int32_t autoRightCount = 0;
        std::int32_t rightAnchor = titleWidth - edgeMargin;
        for (std::uint8_t i = 0; i < rightCount; ++i) {
            const SsdButton btn = style.rightButtons[i];
            RectI crect;
            if (btn == SsdButton::None) {
                continue;
            }
            if (customRectFor(btn, crect)) {
                rightAnchor = std::min<std::int32_t>(rightAnchor, crect.x - btnGap);
            } else {
                ++autoRightCount;
            }
        }
        const std::int32_t groupWidth =
            (autoRightCount > 0) ? (autoRightCount * btnSize + (autoRightCount - 1) * btnGap) : 0;
        std::int32_t x = std::max<std::int32_t>(outTitleLeft, rightAnchor - groupWidth);
        if (allowAuto && autoRightCount > 0) {
            outTitleRight = std::min<std::int32_t>(outTitleRight, std::max(outTitleLeft, x - 8));
        }
        for (std::uint8_t i = 0; i < rightCount; ++i) {
            const SsdButton btn = style.rightButtons[i];
            if (btn == SsdButton::None || layout.count >= layout.slots.size()) {
                continue;
            }
            RectI rect;
            if (customRectFor(btn, rect)) {
                layout.slots[layout.count++] = SsdButtonSlot{btn, rect};
                if (rect.x >= outTitleLeft) {
                    outTitleRight = std::min<std::int32_t>(outTitleRight, std::max(outTitleLeft, rect.x - 8));
                }
            } else if (allowAuto) {
                layout.slots[layout.count++] = SsdButtonSlot{btn, RectI{x, btnY, btnSize, btnSize}};
                x += btnSize + btnGap;
            }
        }
    }
    outTitleRight = std::max<std::int32_t>(outTitleLeft, outTitleRight);
    return layout;
}

/// Computed tab slot in titlebar-local coordinates for an integrated SSD titlebar tab strip (TabStrip.qml).
struct SsdTabSlot
{
    std::size_t tabIndex = 0; ///< Index into the tab group's view list
    RectI tabRect;
    RectI closeButtonRect; ///< Empty when the tab is too narrow for an inline close button
};

/// Computed integrated SSD titlebar tab strip geometry shared between Compositor hit-testing and SsdChromeCache.
struct SsdTitlebarTabStripLayout
{
    RectI stripRect;
    std::vector<SsdTabSlot> tabs;
    RectI overflowChipRect;
    std::int32_t overflowCount = 0;
    std::size_t firstVisibleIndex = 0;
};

/// Compute exact integrated tab strip rectangles inside an SSD titlebar, matching TitleBar.qml & TabStrip.qml.
[[nodiscard]] inline SsdTitlebarTabStripLayout computeSsdTitlebarTabStripLayout(std::int32_t titleWidth,
                                                                                std::int32_t titleHeight,
                                                                                std::size_t tabCount, int currentIndex,
                                                                                const DecorationStyle& style)
{
    SsdTitlebarTabStripLayout result{};
    if (titleWidth <= 0 || titleHeight <= 0 || tabCount < 2) {
        return result;
    }

    std::int32_t titleLeft = 0;
    std::int32_t titleRight = 0;
    const SsdButtonLayout btnSlots = computeSsdButtonLayout(titleWidth, titleHeight, style, titleLeft, titleRight);
    const std::int32_t edgeMargin = std::clamp<std::int32_t>(style.themeLayout.buttonMargin, 0, 64);

    // TitleBar.qml: left margin is buttonRow.right + 8 when left buttons exist, else ChromeSpec.buttonMargin (6).
    const bool hasLeftBtns = (btnSlots.leftSlotCount > 0);
    const bool hasRightBtns = (btnSlots.count > btnSlots.leftSlotCount);
    std::int32_t stripLeft = edgeMargin;
    std::int32_t stripRight = std::max<std::int32_t>(stripLeft, titleWidth - 8);
    if (hasLeftBtns) {
        std::int32_t leftBtnsRight = edgeMargin;
        for (std::uint8_t i = 0; i < btnSlots.leftSlotCount; ++i) {
            leftBtnsRight = std::max<std::int32_t>(leftBtnsRight, btnSlots[i].localRect.right());
        }
        stripLeft = std::clamp<std::int32_t>(leftBtnsRight + 8, 0, titleWidth);
    }
    if (hasRightBtns) {
        stripRight = std::clamp<std::int32_t>(titleRight, stripLeft, titleWidth);
    }

    const std::int32_t stripWidth = std::max<std::int32_t>(0, stripRight - stripLeft);
    const std::int32_t stripHeight = std::max<std::int32_t>(14, titleHeight - 6);
    const std::int32_t stripY = (titleHeight - stripHeight) / 2;
    if (stripWidth < 24) {
        return result;
    }

    constexpr std::int32_t kGap = 4; // Metrics.space4
    constexpr std::int32_t kMinTabWidth = 44; // Readable pill width before overflowing
    constexpr std::int32_t kFloorTabWidth = 24; // TabStrip.qml absolute floor
    constexpr std::int32_t kMaxTabWidth = 188; // TabStrip.qml max tab width
    constexpr std::int32_t kOverflowChipW = 30; // TabStrip.qml overflow chip width

    const auto totalCount = static_cast<std::int32_t>(tabCount);
    std::int32_t visibleCount = totalCount;
    std::int32_t overflowCount = 0;
    std::int32_t availW = stripWidth;

    const std::int32_t neededAll = totalCount * kMinTabWidth + (totalCount - 1) * kGap;
    if (totalCount == 2 && stripWidth < 2 * kFloorTabWidth + kGap) {
        availW = std::max<std::int32_t>(kFloorTabWidth, stripWidth - (kOverflowChipW + kGap));
        visibleCount = 1;
        overflowCount = 1;
    } else if (neededAll > stripWidth && totalCount > 2) {
        availW = std::max<std::int32_t>(kFloorTabWidth, stripWidth - (kOverflowChipW + kGap));
        visibleCount = std::clamp<std::int32_t>((availW + kGap) / (kMinTabWidth + kGap), 1, totalCount - 1);
        overflowCount = totalCount - visibleCount;
    }

    const std::int32_t tabW = std::clamp<std::int32_t>((availW - std::max<std::int32_t>(0, visibleCount - 1) * kGap)
                                                           / std::max<std::int32_t>(1, visibleCount),
                                                       kFloorTabWidth, kMaxTabWidth);
    const bool isCompactBar = (titleHeight <= DecorationStyle::kCompactTitleBarHeight) || style.compact;
    const std::int32_t closeSize = isCompactBar ? 16 : 18;

    const std::size_t clampedCurrent = (currentIndex >= 0 && static_cast<std::size_t>(currentIndex) < tabCount)
        ? static_cast<std::size_t>(currentIndex)
        : std::size_t{0};
    std::size_t firstVis = 0;
    if (clampedCurrent >= static_cast<std::size_t>(visibleCount)) {
        firstVis = clampedCurrent - static_cast<std::size_t>(visibleCount) + 1;
    }

    result.stripRect = RectI{stripLeft, stripY, stripWidth, stripHeight};
    result.overflowCount = overflowCount;
    result.firstVisibleIndex = firstVis;
    result.tabs.reserve(static_cast<std::size_t>(visibleCount));

    std::int32_t curX = stripLeft;
    for (std::int32_t i = 0; i < visibleCount; ++i) {
        const std::int32_t clippedW = std::min<std::int32_t>(tabW, std::max<std::int32_t>(0, stripRight - curX));
        if (clippedW <= 0) {
            break;
        }
        SsdTabSlot slot;
        slot.tabIndex = firstVis + static_cast<std::size_t>(i);
        slot.tabRect = RectI{curX, stripY, clippedW, stripHeight};
        if (clippedW >= closeSize + 24 && stripHeight >= closeSize) {
            slot.closeButtonRect =
                RectI{curX + clippedW - 4 - closeSize, stripY + (stripHeight - closeSize) / 2, closeSize, closeSize};
        }
        result.tabs.push_back(slot);
        curX += clippedW + kGap;
    }

    if (overflowCount > 0 && curX < stripRight) {
        const std::int32_t chipW = std::min<std::int32_t>(kOverflowChipW, stripRight - curX);
        const std::int32_t chipH = std::max<std::int32_t>(12, stripHeight - 4);
        const std::int32_t chipY = stripY + (stripHeight - chipH) / 2;
        if (chipW > 0) {
            result.overflowChipRect = RectI{curX, chipY, chipW, chipH};
        }
    }

    return result;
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
