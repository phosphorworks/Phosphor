// SPDX-FileCopyrightText: 2008 Cédric Borgese <cedric.borgese@gmail.com>
// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/RectRegion.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace Phosphor {

/// Standard transformer z-orders (workspace#32 Section 3).
inline constexpr std::int32_t kTransformerZOrder2D = 1;
inline constexpr std::int32_t kTransformerZOrderWobbly = 500;
inline constexpr std::int32_t kTransformerZOrderBlur = 1000;

/// Discriminator tag for DOD view transformers (no virtual subclasses).
enum class TransformerKind : std::uint8_t {
    Transform2D = 1,
    Wobbly = 2,
    Blur = 3,
};

/// Global Phase 12 effects configuration (pure Qt-free POD).
struct EffectsConfig
{
    bool animationsEnabled = false; ///< Enabled by default in PhosphorConfig for live sessions
    bool blurEnabled = true;
    std::uint16_t blurRadiusPx = 12;
    float blurStrength = 1.0f;
    float blurNoise = 0.0f;
    float blurBrightness = 1.0f;
    float blurContrast = 1.0f;
    float blurSaturation = 1.0f;
    bool analyticShadows = true;
    bool wobblyEnabled = false;
    float wobblyStiffness = 0.15f;
    float wobblyDrag = 0.80f;
    std::uint32_t layoutTransitionMs = 200;
    std::uint32_t workspaceSwitchMs = 250;
    std::uint32_t windowAnimMs = 180;

    [[nodiscard]] bool operator==(const EffectsConfig&) const noexcept = default;
};

/// Per-node blur configuration carried on NodeKind::Blur nodes and draw items.
struct BlurParams
{
    float strength = 0.0f; ///< 0.0 = bypass, 1.0 = full blur
    std::uint16_t radiusPx = 12; ///< Target blur radius in logical pixels (1..64)
    float noise = 0.0f; ///< Optional post-blur film grain (0.0..0.25)
    float brightness = 1.0f; ///< Post-blur brightness multiplier (neutral = 1.0)
    float contrast = 1.0f; ///< Post-blur contrast multiplier (neutral = 1.0)
    float saturation = 1.0f; ///< Post-blur saturation multiplier (neutral = 1.0)
    float ignoreAlphaThreshold = 0.0f; ///< Skip blur where linked surface alpha <= threshold
    bool optimizedStaticBackdrop = false; ///< Sample per-output cached BACKGROUND+BOTTOM blur

    [[nodiscard]] bool operator==(const BlurParams&) const noexcept = default;

    [[nodiscard]] constexpr bool isActive() const noexcept
    {
        return strength > 0.001f && radiusPx > 0;
    }

    [[nodiscard]] constexpr bool hasGrading() const noexcept
    {
        return noise > 0.0005f || (brightness < 0.999f || brightness > 1.001f)
            || (contrast < 0.999f || contrast > 1.001f) || (saturation < 0.999f || saturation > 1.001f);
    }

    /// Number of Dual-Kawase down/up pyramid levels (1..4) for this blur radius.
    [[nodiscard]] constexpr std::uint32_t passCount() const noexcept
    {
        if (radiusPx <= 4) {
            return 1;
        }
        if (radiusPx <= 12) {
            return 2;
        }
        if (radiusPx <= 28) {
            return 3;
        }
        return 4;
    }

    /// Conservative pixel footprint for two-step live-blur damage expansion.
    [[nodiscard]] std::int32_t sampleExtentPx(double scale) const noexcept
    {
        if (!isActive()) {
            return 0;
        }
        const double scaledRadius = static_cast<double>(std::clamp<std::uint16_t>(radiusPx, 1, 64)) * scale;
        const auto levels = static_cast<double>(1u << passCount());
        const double extent = std::max(scaledRadius * 2.5, levels * 2.0);
        return std::clamp<std::int32_t>(static_cast<std::int32_t>(std::ceil(extent)), 4, 256);
    }
};

/// 2D view transformer (z = 1) for open, close, minimize, and shade animations.
struct Transform2DState
{
    ViewId view;
    float fromScaleX = 1.0f;
    float fromScaleY = 1.0f;
    float toScaleX = 1.0f;
    float toScaleY = 1.0f;
    float fromOffsetX = 0.0f;
    float fromOffsetY = 0.0f;
    float toOffsetX = 0.0f;
    float toOffsetY = 0.0f;
    float fromOpacity = 1.0f;
    float toOpacity = 1.0f;
    std::uint64_t startTimeNs = 0;
    std::uint64_t durationNs = 0;

    float curScaleX = 1.0f;
    float curScaleY = 1.0f;
    float curOffsetX = 0.0f;
    float curOffsetY = 0.0f;
    float curOpacity = 1.0f;
    std::int32_t zOrder = kTransformerZOrder2D;
    bool active = false;

    /// Advance animation to @p nowNs. Returns true while still running.
    bool step(std::uint64_t nowNs) noexcept;
};

/// Animated layout change transition: stretched snapshot crossfade from oldRect -> newRect.
/// Never active during an interactive drag (workspace#6 item 12).
struct LayoutCrossfadeState
{
    ViewId view;
    RectI fromRect;
    RectI toRect;
    std::uint64_t snapshotTextureId = 0; ///< Optional offscreen snapshot captured by Renderer
    std::uint64_t startTimeNs = 0;
    std::uint64_t durationNs = 0;
    float progress = 0.0f;
    bool active = false;

    /// Advance transition to @p nowNs. Returns true while still running.
    bool step(std::uint64_t nowNs) noexcept;

    [[nodiscard]] RectI interpolatedRect() const noexcept;
};

/**
 * @brief 4x4 damped spring-mass lattice for wobbly window dragging (z = 500).
 *
 * Ported from the KWin wobbly windows spring lattice (Cédric Borgese, GPL-3.0-or-later).
 * Stores 16 control points in flat fixed-size arrays with zero heap allocations.
 */
struct WobblyMesh
{
    static constexpr std::size_t GridW = 4;
    static constexpr std::size_t GridH = 4;
    static constexpr std::size_t VertexCount = GridW * GridH;

    ViewId view;
    RectI targetGeometry;
    std::array<float, VertexCount> posX{};
    std::array<float, VertexCount> posY{};
    std::array<float, VertexCount> velX{};
    std::array<float, VertexCount> velY{};
    std::array<float, VertexCount> restX{};
    std::array<float, VertexCount> restY{};
    std::array<bool, VertexCount> immobile{};

    float stiffness = 0.15f;
    float drag = 0.80f;
    std::size_t grabIndex = 0;
    std::uint64_t lastStepNs = 0;
    std::int32_t zOrder = kTransformerZOrderWobbly;
    bool grabbed = false;
    bool active = false;

    void init(ViewId viewId, const RectI& geom, float stiff, float damp) noexcept;
    void beginGrab(const RectI& geom, double pointerX, double pointerY, std::uint64_t nowNs) noexcept;
    void updateTarget(const RectI& newGeom) noexcept;
    void endGrab() noexcept;

    /// Advance spring physics to @p nowNs. Returns true while mesh is still moving.
    bool step(std::uint64_t nowNs) noexcept;

    [[nodiscard]] bool isAtRest() const noexcept;
    [[nodiscard]] RectI boundingBox() const noexcept;

    /// Evaluate the bicubic Bezier surface at normalized (u, v) in [0, 1]^2.
    void evaluateBicubic(float u, float v, float& outX, float& outY) const noexcept;
};

/// Active workspace stream mode (workspace#6 item 12 & #32 Section 3).
enum class WorkspaceStreamMode : std::uint8_t {
    None = 0,
    SwitchSlide = 1,
    Overview = 2,
};

/// One rendered workspace tile in a workspace stream (switch slide or overview wall).
struct WorkspaceStreamTile
{
    WorkspaceId workspace;
    RectI dstRect; ///< Destination logical rect on the output
    float zoomScale = 1.0f; ///< Render scale derived from the tile zoom
    std::uint32_t offscreenTargetId = 0;
    bool active = false;
};

/// Compositor workspace stream state for overview wall and animated workspace switches.
struct WorkspaceStreamState
{
    WorkspaceStreamMode mode = WorkspaceStreamMode::None;
    WorkspaceId fromWorkspace;
    WorkspaceId toWorkspace;
    std::int32_t slideDirection = 1; ///< +1 sliding left-to-right, -1 right-to-left
    std::uint64_t startTimeNs = 0;
    std::uint64_t durationNs = 0;
    float progress = 0.0f;
    bool overviewActive = false;

    /// Advance switch slide progress to @p nowNs. Returns true while sliding.
    bool step(std::uint64_t nowNs) noexcept;

    /// Compute overview grid tiles and zoom scale for @p workspaces inside @p outputBounds.
    static void computeOverviewLayout(std::span<const WorkspaceId> workspaces, WorkspaceId activeWorkspace,
                                      const RectI& outputBounds, std::vector<WorkspaceStreamTile>& outTiles);

    /// Compute horizontal slide tiles for an active SwitchSlide stream.
    void computeSwitchSlideLayout(const RectI& outputBounds, std::vector<WorkspaceStreamTile>& outTiles) const;
};

} // namespace Phosphor
