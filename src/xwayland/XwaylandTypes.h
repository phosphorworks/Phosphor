// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace Phosphor {

/// Scaling policy for X11 clients on HiDPI, fractional, and mixed-scale outputs.
///
/// - AppScale (default): XWayland reports outputs scaled by ceil(maxOutputScale)
///   and sets Xft.dpi on the root window so X11 apps render natively at HiDPI
///   resolution while Phosphor maps X11 coordinates back to logical space.
/// - CompositorScale: XWayland reports 1x logical output coordinates and Phosphor
///   scales X11 window surfaces up in the GPU renderer.
/// - Unscaled (zero-scaling): XWayland runs at the exact physical output scale
///   (1 X11 pixel = 1 physical pixel) without inflating Xft.dpi or upscaling.
enum class XwaylandScaleMode : std::uint8_t {
    AppScale = 0,
    CompositorScale = 1,
    Unscaled = 2,
};

[[nodiscard]] inline bool parseXwaylandScaleMode(std::string_view raw, XwaylandScaleMode& outMode) noexcept
{
    if (raw == "app" || raw == "app-scale" || raw == "client") {
        outMode = XwaylandScaleMode::AppScale;
        return true;
    }
    if (raw == "compositor" || raw == "compositor-scale" || raw == "system") {
        outMode = XwaylandScaleMode::CompositorScale;
        return true;
    }
    if (raw == "unscaled" || raw == "zero" || raw == "zero-scaling" || raw == "none") {
        outMode = XwaylandScaleMode::Unscaled;
        return true;
    }
    return false;
}

[[nodiscard]] inline const char* xwaylandScaleModeName(XwaylandScaleMode mode) noexcept
{
    switch (mode) {
    case XwaylandScaleMode::AppScale:
        return "app";
    case XwaylandScaleMode::CompositorScale:
        return "compositor";
    case XwaylandScaleMode::Unscaled:
        return "unscaled";
    }
    return "app";
}

/// Configuration for the XWayland server, rootless WM, and selection bridge.
struct XwaylandOptions
{
    std::string xwaylandBinary = "Xwayland";
    XwaylandScaleMode scaleMode = XwaylandScaleMode::AppScale;
    std::uint32_t maxCrashRestarts = 3;
    std::uint32_t initialBackoffMs = 500;
    std::size_t incrChunkThresholdBytes = 65536;
    std::int32_t displayNumberStart = 0;
    bool enableAbstractSocket = true;
};

/// Lifecycle state of the managed XWayland server process.
enum class XwaylandState : std::uint8_t {
    Stopped = 0,
    Starting = 1,
    Ready = 2,
    RestartBackoff = 3,
    Failed = 4,
};

/// Compute effective XWayland global scale factor from the active outputs' max scale.
[[nodiscard]] inline double computeXwaylandScaleFactor(XwaylandScaleMode mode, double maxOutputScale) noexcept
{
    if (mode == XwaylandScaleMode::CompositorScale) {
        return 1.0;
    }
    if (!(maxOutputScale > 1.0)) {
        return 1.0;
    }
    if (mode == XwaylandScaleMode::Unscaled) {
        return std::clamp(maxOutputScale, 1.0, 4.0);
    }
    double ceilScale = 1.0;
    while (ceilScale < maxOutputScale && ceilScale < 4.0) {
        ceilScale += 1.0;
    }
    return ceilScale;
}

/// Compute exponential crash-restart backoff delay in milliseconds for 1-based @p attempt.
[[nodiscard]] inline std::uint32_t computeXwaylandBackoffMs(std::uint32_t initialBackoffMs,
                                                            std::uint32_t attempt) noexcept
{
    constexpr std::uint64_t kMaxBackoffMs = 60'000u;
    const std::uint64_t base = (initialBackoffMs > 0) ? static_cast<std::uint64_t>(initialBackoffMs) : 100u;
    const std::uint32_t shift = (attempt > 1) ? std::min<std::uint32_t>(attempt - 1, 6u) : 0u;
    const std::uint64_t delay = std::min<std::uint64_t>(base << shift, kMaxBackoffMs);
    return static_cast<std::uint32_t>(delay);
}

} // namespace Phosphor
