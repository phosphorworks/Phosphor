// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace Phosphor {

enum class ZoomTrackingMode : std::uint8_t {
    Centered = 0,
    Proportional = 1,
    Push = 2,
};

inline constexpr float kMinZoomFactor = 1.0f;
inline constexpr float kMaxZoomFactor = 16.0f;
inline constexpr float kDefaultZoomStep = 0.25f;
inline constexpr double kMinZoomStepDouble = 0.05;
inline constexpr float kMinZoomStep = static_cast<float>(kMinZoomStepDouble);
inline constexpr float kMaxZoomStep = 4.0f;
inline constexpr float kZoomActiveEpsilon = 1.001f;
inline constexpr float kZoomPushMargin = 0.15f;
inline constexpr std::uint32_t kReducedMotionFadeMs = 160;

// Bitmask flags passed in QuadParams.flags.z (accessibility_zoom.frag),
// QuadParams.flags.w (gamma.frag), and ColorParams.flags.z (hdr_encode.frag).
inline constexpr std::uint32_t kAccessibilityFlagInvert = 1u << 0;
inline constexpr std::uint32_t kAccessibilityFlagGrayscale = 1u << 1;

struct ZoomSrcUv
{
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 1.0f;
    float v1 = 1.0f;

    bool operator==(const ZoomSrcUv&) const = default;
};

struct AccessibilityState
{
    float zoomFactor = kMinZoomFactor;
    float zoomStep = kDefaultZoomStep;
    ZoomTrackingMode trackingMode = ZoomTrackingMode::Centered;
    bool followPointer = true;
    float centerX = 0.5f;
    float centerY = 0.5f;
    bool invertColors = false;
    bool grayscale = false;
    bool reducedMotion = false;

    [[nodiscard]] bool isZoomed() const noexcept
    {
        return std::isfinite(zoomFactor) && zoomFactor > kZoomActiveEpsilon;
    }

    [[nodiscard]] bool hasPostPass() const noexcept
    {
        return isZoomed() || invertColors || grayscale;
    }

    [[nodiscard]] std::uint32_t filterFlags() const noexcept
    {
        std::uint32_t flags = 0;
        if (invertColors) {
            flags |= kAccessibilityFlagInvert;
        }
        if (grayscale) {
            flags |= kAccessibilityFlagGrayscale;
        }
        return flags;
    }

    bool operator==(const AccessibilityState&) const = default;
};

[[nodiscard]] inline float clampZoomFactor(float factor) noexcept
{
    if (!std::isfinite(factor)) {
        return kMinZoomFactor;
    }
    return std::clamp(factor, kMinZoomFactor, kMaxZoomFactor);
}

[[nodiscard]] inline float clampZoomStep(float step) noexcept
{
    if (!std::isfinite(step)) {
        return kDefaultZoomStep;
    }
    return std::clamp(step, kMinZoomStep, kMaxZoomStep);
}

[[nodiscard]] inline float clampNormalizedCoord(float value) noexcept
{
    if (!std::isfinite(value)) {
        return 0.5f;
    }
    return std::clamp(value, 0.0f, 1.0f);
}

[[nodiscard]] inline std::string_view zoomTrackingModeName(ZoomTrackingMode mode) noexcept
{
    switch (mode) {
    case ZoomTrackingMode::Centered:
        return "centered";
    case ZoomTrackingMode::Proportional:
        return "proportional";
    case ZoomTrackingMode::Push:
        return "push";
    }
    return "centered";
}

[[nodiscard]] inline std::optional<ZoomTrackingMode> parseZoomTrackingMode(std::string_view name) noexcept
{
    auto eqIgnoreAsciiCase = [](std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') {
                ca = static_cast<unsigned char>(ca - 'A' + 'a');
            }
            if (cb >= 'A' && cb <= 'Z') {
                cb = static_cast<unsigned char>(cb - 'A' + 'a');
            }
            if (ca != cb) {
                return false;
            }
        }
        return true;
    };

    if (eqIgnoreAsciiCase(name, "centered")) {
        return ZoomTrackingMode::Centered;
    }
    if (eqIgnoreAsciiCase(name, "proportional")) {
        return ZoomTrackingMode::Proportional;
    }
    if (eqIgnoreAsciiCase(name, "push")) {
        return ZoomTrackingMode::Push;
    }
    return std::nullopt;
}

[[nodiscard]] inline ZoomSrcUv computeZoomSrcUv(float zoomFactor, float centerX, float centerY) noexcept
{
    const float z = clampZoomFactor(zoomFactor);
    if (z <= kZoomActiveEpsilon) {
        return ZoomSrcUv{};
    }
    const float halfSpan = 0.5f / z;
    const float cx = std::clamp(clampNormalizedCoord(centerX), halfSpan, 1.0f - halfSpan);
    const float cy = std::clamp(clampNormalizedCoord(centerY), halfSpan, 1.0f - halfSpan);
    return ZoomSrcUv{
        .u0 = cx - halfSpan,
        .v0 = cy - halfSpan,
        .u1 = cx + halfSpan,
        .v1 = cy + halfSpan,
    };
}

inline void updateZoomCenterForPointer(AccessibilityState& state, float normX, float normY) noexcept
{
    if (!state.followPointer || !state.isZoomed()) {
        return;
    }
    const float z = clampZoomFactor(state.zoomFactor);
    const float invZ = 1.0f / z;
    const float halfSpan = 0.5f * invZ;
    const float px = clampNormalizedCoord(normX);
    const float py = clampNormalizedCoord(normY);

    switch (state.trackingMode) {
    case ZoomTrackingMode::Centered:
        state.centerX = std::clamp(px, halfSpan, 1.0f - halfSpan);
        state.centerY = std::clamp(py, halfSpan, 1.0f - halfSpan);
        break;
    case ZoomTrackingMode::Proportional: {
        const float travel = std::max(0.0f, 1.0f - invZ);
        state.centerX = std::clamp(halfSpan + px * travel, halfSpan, 1.0f - halfSpan);
        state.centerY = std::clamp(halfSpan + py * travel, halfSpan, 1.0f - halfSpan);
        break;
    }
    case ZoomTrackingMode::Push: {
        const float safeHalf = halfSpan * (1.0f - 2.0f * kZoomPushMargin);
        float cx = std::clamp(clampNormalizedCoord(state.centerX), halfSpan, 1.0f - halfSpan);
        float cy = std::clamp(clampNormalizedCoord(state.centerY), halfSpan, 1.0f - halfSpan);
        if (px < cx - safeHalf) {
            cx = px + safeHalf;
        } else if (px > cx + safeHalf) {
            cx = px - safeHalf;
        }
        if (py < cy - safeHalf) {
            cy = py + safeHalf;
        } else if (py > cy + safeHalf) {
            cy = py - safeHalf;
        }
        state.centerX = std::clamp(cx, halfSpan, 1.0f - halfSpan);
        state.centerY = std::clamp(cy, halfSpan, 1.0f - halfSpan);
        break;
    }
    }
}

} // namespace Phosphor
