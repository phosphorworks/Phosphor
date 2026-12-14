// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/DmabufTypes.h>
#include <core/AccessibilityState.h>
#include <core/ColorState.h>
#include <core/DamageRing.h>
#include <core/Effects.h>
#include <core/FrameArena.h>
#include <core/Handle.h>
#include <core/Scene.h>
#include <core/Visibility.h>

#include <array>
#include <cstdint>
#include <memory_resource>

namespace Phosphor {

class Compositor;

/// Debug render modes (workspace#32 section 1 & #6 section "Debugging").
enum class DebugRenderMode : std::uint8_t {
    None = 0,
    DamageRerender = 1u << 0, ///< Force full output damage every frame
    DamageHighlight = 1u << 1, ///< Draw fading highlight over damaged rects
    HighlightTransparent = 1u << 2 ///< Tint non-opaque draw entries
};

[[nodiscard]] constexpr DebugRenderMode operator|(DebugRenderMode a, DebugRenderMode b) noexcept
{
    return static_cast<DebugRenderMode>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}

[[nodiscard]] constexpr DebugRenderMode operator&(DebugRenderMode a, DebugRenderMode b) noexcept
{
    return static_cast<DebugRenderMode>(static_cast<std::uint8_t>(a) & static_cast<std::uint8_t>(b));
}

[[nodiscard]] constexpr bool hasDebugMode(DebugRenderMode flags, DebugRenderMode bit) noexcept
{
    return bit != DebugRenderMode::None && (flags & bit) == bit;
}

/// Software cursor state rendered at the top of each output pass when visible.
struct SoftwareCursorState
{
    std::int32_t logicalX = 0;
    std::int32_t logicalY = 0;
    std::int32_t hotspotX = 0;
    std::int32_t hotspotY = 0;
    std::int32_t width = 16;
    std::int32_t height = 16;
    SurfaceId surface; ///< Optional client cursor surface; built-in fallback when invalid
    std::array<float, 4> fallbackColor{1.0f, 1.0f, 1.0f, 1.0f};
    bool visible = false;
};

/// Pixel format hints for the textured quad shader.
enum class QuadFormatFlags : std::uint8_t {
    None = 0,
    IgnoreAlpha = 1u << 0, ///< Force alpha = 1.0 (XRGB8888 / XBGR8888 / XRGB2101010)
    SwizzleRB = 1u << 1, ///< Swap R and B channels (ARGB2101010 / XRGB2101010)
    YInvert = 1u << 2, ///< Flip buffer V coordinate (ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT)
};

[[nodiscard]] constexpr QuadFormatFlags operator|(QuadFormatFlags a, QuadFormatFlags b) noexcept
{
    return static_cast<QuadFormatFlags>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}

[[nodiscard]] constexpr bool hasQuadFormatFlag(QuadFormatFlags flags, QuadFormatFlags bit) noexcept
{
    return (static_cast<std::uint8_t>(flags) & static_cast<std::uint8_t>(bit)) != 0;
}

enum class DrawOpKind : std::uint8_t {
    TexturedSurface = 0,
    SolidRect = 1,
    OffscreenTexture = 2,
    ExternalTexture = 3,
    BlurBackdrop = 4,
    WobblySurface = 5,
};

/// 4x4 bicubic Bezier control points in output framebuffer pixels (stored in FrameArena).
struct WobblyMeshPixels
{
    std::array<float, 16> posX{};
    std::array<float, 16> posY{};
};

/// One flat draw item emitted in back-to-front execution order into FrameArena.
struct QuadDrawItem
{
    DrawOpKind op = DrawOpKind::TexturedSurface;
    NodeId node;
    SurfaceId surface;
    BufferId buffer;
    std::uint32_t offscreenTargetId = 0; ///< Non-zero for DrawOpKind::OffscreenTexture
    std::uint64_t externalTextureId = 0; ///< Non-zero for DrawOpKind::ExternalTexture

    /// Destination rectangle in output framebuffer pixels (top-left origin).
    RectI dstPixels;
    /// Optional inner rounded-rect cutout in output framebuffer pixels (empty = none).
    RectI cutoutPixels;
    /// Normalized source UV rectangle (u0, v0, u1, v1).
    std::array<float, 4> srcUv{0.0f, 0.0f, 1.0f, 1.0f};
    /// Premultiplied RGBA color (for SolidRect / cursor / debug tint).
    std::array<float, 4> colorRgba{1.0f, 1.0f, 1.0f, 1.0f};
    /// Per-corner radii in framebuffer pixels (clockwise TL, TR, BR, BL).
    std::array<std::uint16_t, 4> cornerRadiiPx{0, 0, 0, 0};
    /// Per-corner radii for the inner cutout in framebuffer pixels (clockwise TL, TR, BR, BL).
    std::array<std::uint16_t, 4> cutoutCornerRadiiPx{0, 0, 0, 0};

    float opacity = 1.0f;
    float shadowSoftnessPx = 0.0f;
    std::array<float, 2> shadowOffsetPx{0.0f, 0.0f};
    BlurParams blur{};
    std::int32_t wobblyMeshIndex = -1; ///< Index into OutputFramePlan::wobblyMeshes when op == WobblySurface
    std::int32_t bufferTransform = 0; ///< wl_output_transform 0..7
    QuadFormatFlags formatFlags = QuadFormatFlags::None;
    std::uint32_t drmFormat = 0;
    bool hasColorDescription = false;
    ColorImageDescription colorDescription = makeDefaultSdrImageDescription(80.0f, 1);
    RenderIntent renderIntent = RenderIntent::Perceptual;
    ColorRepresentationState colorRepresentation{};
    bool opaque = false; ///< True -> disable GPU alpha blending (BLEND_MODE_NONE)
    bool analyticShadow = true; ///< True -> render shadow with single-pass analytical erf shader
};

/// Offscreen pass entry in the minimal frame graph (runs before output passes;
/// ready for Phase 7 overlays and Phase 12 transformer captures).
struct OffscreenPassPlan
{
    std::uint32_t targetId = 0;
    std::int32_t pixelWidth = 0;
    std::int32_t pixelHeight = 0;
    std::array<float, 4> clearColor{0.0f, 0.0f, 0.0f, 0.0f};
    std::pmr::vector<QuadDrawItem> draws;

    explicit OffscreenPassPlan(std::pmr::memory_resource* mr)
        : draws(mr)
    {
    }
};

/// Direct scanout query result for one output draw list (workspace#32 section 1 & 2).
enum class DirectScanoutStatus : std::uint8_t {
    Ineligible = 0,
    Candidate = 1,
    Success = 2,
};

/// Direct scanout candidate parameters derived from an output draw list.
struct DirectScanoutPlan
{
    DirectScanoutStatus status = DirectScanoutStatus::Ineligible;
    SurfaceId surface;
    BufferId buffer;
    std::int32_t bufferTransform = 0;
    std::uint32_t drmFormat = 0;
    std::uint64_t dmabufModifier = kDrmFormatModInvalid;
    YuvCoefficients yuvCoefficients = YuvCoefficients::Identity;
    ColorRange colorRange = ColorRange::Full;
    /// Destination rectangle on the output primary plane in framebuffer pixels (CRTC_X/Y/W/H).
    RectI dstPixels;
    /// Source crop rectangle in buffer pixels (converted to 16.16 fixed point for SRC_X/Y/W/H).
    double srcX = 0.0;
    double srcY = 0.0;
    double srcW = 0.0;
    double srcH = 0.0;
    bool isDmabuf = false;
    bool transformMatchesOutput = false;
    bool elidedBlackBackground = false;
};

/// Hardware KMS overlay plane promotion candidate (Phase 13b).
struct OverlayPlanePlan
{
    bool eligible = false;
    SurfaceId surface;
    BufferId buffer;
    std::int32_t bufferTransform = 0;
    std::uint32_t drmFormat = 0;
    std::uint64_t dmabufModifier = kDrmFormatModInvalid;
    RectI dstPixels;
    double srcX = 0.0;
    double srcY = 0.0;
    double srcW = 0.0;
    double srcH = 0.0;
    YuvCoefficients yuvCoefficients = YuvCoefficients::Identity;
    ColorRange colorRange = ColorRange::Full;
};

/// Planned work for one output render pass, allocated entirely in FrameArena.
struct OutputFramePlan
{
    OutputId output;
    std::int32_t pixelWidth = 0;
    std::int32_t pixelHeight = 0;
    double scale = 1.0;
    std::int32_t transform = 0;
    bool hdrEnabled = false;
    float sdrBrightnessNits = kDefaultSdrBrightnessNits;
    ColorImageDescription colorDescription = makeDefaultSdrImageDescription(kDefaultSdrBrightnessNits, 1);
    float accessibilityZoom = kMinZoomFactor;
    float accessibilityCenterX = 0.5f;
    float accessibilityCenterY = 0.5f;
    bool accessibilityInvertColors = false;
    bool accessibilityGrayscale = false;
    std::array<float, 4> backgroundColor{0.05f, 0.06f, 0.09f, 1.0f};

    [[nodiscard]] bool isAccessibilityZoomed() const noexcept
    {
        return std::isfinite(accessibilityZoom) && accessibilityZoom > kZoomActiveEpsilon;
    }

    [[nodiscard]] bool hasAccessibilityPostPass() const noexcept
    {
        return isAccessibilityZoomed() || accessibilityInvertColors || accessibilityGrayscale;
    }

    [[nodiscard]] std::uint32_t accessibilityFilterFlags() const noexcept
    {
        std::uint32_t flags = 0;
        if (accessibilityInvertColors) {
            flags |= kAccessibilityFlagInvert;
        }
        if (accessibilityGrayscale) {
            flags |= kAccessibilityFlagGrayscale;
        }
        return flags;
    }

    /// Final output damage in framebuffer pixels (for scissor clipping).
    OutputDamageRing::DamageList renderDamagePx;
    /// Expanded damage pushed to KMS FB_DAMAGE_CLIPS (includes two-step live blur damage).
    OutputDamageRing::DamageList fbDamageClipsPx;
    /// Second-step blur padding region saved before and restored after live blur.
    OutputDamageRing::DamageList blurPaddingPx;
    /// Uncovered background damage in framebuffer pixels (after opaque culling).
    OutputDamageRing::DamageList clearDamagePx;
    bool needsBackgroundClear = false;
    bool directScanoutEligible = false;
    bool hasLiveBlur = false;
    bool hasStaticBlur = false;
    bool rebuildStaticBlurCache = false;
    std::uint16_t maxStaticBlurRadiusPx = 0;
    std::uint64_t staticBlurCacheRevision = 0;
    DirectScanoutPlan directScanout;
    OverlayPlanePlan overlayPlane;

    /// BACKGROUND + BOTTOM draws emitted when rebuildStaticBlurCache is true.
    std::pmr::vector<QuadDrawItem> staticBackdropDraws;
    /// Per-frame wobbly Bezier meshes referenced by QuadDrawItem::wobblyMeshIndex.
    std::pmr::vector<WobblyMeshPixels> wobblyMeshes;
    /// Back-to-front scene draws (including software cursor if visible).
    std::pmr::vector<QuadDrawItem> draws;
    /// Debug overlays drawn on top (damage=highlight / highlight-transparent).
    std::pmr::vector<QuadDrawItem> debugOverlays;

    explicit OutputFramePlan(std::pmr::memory_resource* mr)
        : staticBackdropDraws(mr)
        , wobblyMeshes(mr)
        , draws(mr)
        , debugOverlays(mr)
    {
    }
};

/// Complete arena-backed frame plan executed by the QRhi renderer.
struct FramePlan
{
    std::pmr::vector<OffscreenPassPlan> offscreenPasses;
    std::pmr::vector<OutputFramePlan> outputPasses;

    explicit FramePlan(std::pmr::memory_resource* mr)
        : offscreenPasses(mr)
        , outputPasses(mr)
    {
    }
};

/// Convert a logical rectangle relative to an output's origin into framebuffer
/// pixels, rounding outward and expanding by 1 pixel when scale is fractional
/// (workspace#32 section 2 "Scale and transforms").
[[nodiscard]] RectI logicalToOutputPixels(const RectI& logicalRect, const RectI& outputLogicalBounds,
                                          std::int32_t outputPixelW, std::int32_t outputPixelH, double scale,
                                          bool expandForFractionalFilter = false) noexcept;

/// Query direct scanout eligibility for one output's flattened draw list,
/// applying pure-black opaque background elision for letterboxed surfaces
/// when fractional-scale edge expansion allows it (workspace#32 section 2).
[[nodiscard]] DirectScanoutPlan queryDirectScanout(const Compositor& compositor, OutputId outputId,
                                                   const std::pmr::vector<DrawListEntry>& drawList,
                                                   const std::pmr::vector<DrawVisibilityInfo>& visInfo,
                                                   bool cursorOnOutput, bool gammaLutActive, DebugRenderMode debugMode,
                                                   const std::array<float, 4>& backgroundColor) noexcept;

/// Query hardware KMS overlay plane eligibility for an unobstructed dma-buf surface
/// when primary-plane direct scanout is not active (Phase 13b).
[[nodiscard]] OverlayPlanePlan queryOverlayPlane(const Compositor& compositor, OutputId outputId,
                                                 const std::pmr::vector<DrawListEntry>& drawList,
                                                 const std::pmr::vector<DrawVisibilityInfo>& visInfo,
                                                 bool cursorOnOutput, bool gammaLutActive,
                                                 DebugRenderMode debugMode) noexcept;

/// Build one OutputFramePlan into @p arena from the compositor's current
/// flattened draw list, visibility, buffer-keyed damage, cursor, and debug mode.
void buildOutputFramePlan(const Compositor& compositor, OutputId outputId,
                          const OutputDamageRing::DamageList& bufferDamageLogical, const SoftwareCursorState& cursor,
                          DebugRenderMode debugMode, const std::array<float, 4>& backgroundColor, FrameArena& arena,
                          OutputFramePlan& outPlan) noexcept;

} // namespace Phosphor
