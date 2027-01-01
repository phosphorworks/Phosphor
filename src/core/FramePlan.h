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

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <type_traits>
#include <utility>

namespace Phosphor {

class Compositor;
struct ViewHot;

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
    SurfaceId
        surface; ///< Optional client cursor surface. Falls back to compositor sprite or solid swatch when invalid.
    std::uint32_t shape = 0; ///< Non-zero wp_cursor_shape_device_v1 shape (1..34) for compositor sprite
    std::uint64_t spriteSerial = 0; ///< Content serial of the resolved compositor sprite for damage tracking
    std::array<float, 4> fallbackColor{1.0f, 1.0f, 1.0f, 1.0f};
    bool visible = false;
};

enum class DrawOpKind : std::uint8_t {
    TexturedSurface = 0,
    SolidRect = 1,
    OffscreenTexture = 2,
    ExternalTexture = 3,
    BlurBackdrop = 4,
    WobblySurface = 5,
    CustomShaderQuad = 6,
    SurfaceChainComposite = 7,
    FullscreenTransitionPass = 8,
    PointerTrailPass = 9,
    Quad3D = 10,
    CursorSprite = 11,
};

[[nodiscard]] constexpr bool isCustomShaderDrawOp(DrawOpKind op) noexcept
{
    return op == DrawOpKind::CustomShaderQuad || op == DrawOpKind::SurfaceChainComposite
        || op == DrawOpKind::FullscreenTransitionPass || op == DrawOpKind::PointerTrailPass;
}

/// Execution tier for a view's active shader packs (workspace#116).
enum class ShaderLiftTier : std::uint8_t {
    ZeroCopy = 0, ///< Tier 0: no active shader pack. Preserves direct scanout, KMS overlay, and main-pass cornerRadii.
    MainPass =
        1, ///< Tier 1: main-pass lifted packs or shared Dual-Kawase glass with zero per-window offscreen capture.
    OffscreenChain = 2, ///< Tier 2: multi-pack offscreen chain or UV-warping/distorting shader passes.
};

/// Color blending mode for custom shader pipelines.
enum class CustomShaderBlendMode : std::uint8_t {
    PremultipliedAlpha = 0,
    OpaqueReplace = 1,
};

/// Render extent mode for custom shader quads.
enum class CustomShaderFboExtent : std::uint8_t {
    Anchor = 0, ///< Draw strictly over the window or anchor rectangle
    Surface = 1, ///< Span the full output with anchor geometry in extension uniforms
};

/// UBO layout profile for custom shader draws.
enum class CustomShaderUniformProfile : std::uint8_t {
    Animation = 0, ///< BaseUniforms (672) + AnimationUniformExtension (848)
    Surface = 1, ///< SurfaceUniforms (736) for packs/surface/* shaders
    Pointer = 2, ///< BaseUniforms (672) + PointerUniformsTail (672) for packs/pointer/* shaders
};

/// Pure-POD pointer-tail payload for DrawOpKind::PointerTrailPass draws, stored in FrameArena.
struct PointerTrailDrawData
{
    std::array<float, 4> velocity{0.0f, 0.0f, 0.0f, 0.0f};
    std::array<float, 4> press{0.0f, 0.0f, 1.0e6f, 0.0f};
    std::array<float, 4> release{0.0f, 0.0f, 1.0e6f, 0.0f};
    std::array<float, 4> state{0.0f, 1.0e6f, 1.0f, 0.0f};
    std::array<float, 4> cursorRect{0.0f, 0.0f, 0.0f, 0.0f};
    std::array<float, 4> flags{0.0f, 64.0f, 0.0f, 0.0f};
    std::array<std::array<float, 4>, 32> trail{};
    bool hasSprite = false;
    float reachLogicalPx = 64.0f;
};
static_assert(std::is_trivially_copyable_v<PointerTrailDrawData>);

/// Pure-POD per-draw payload for custom shader ops, stored in FrameArena.
struct CustomShaderDrawData
{
    static constexpr std::uint16_t kMaxBundledGridSubdivisions = 48;
    static constexpr std::uint16_t kMaxGridSubdivisions = 255;

    std::uint64_t programId = 0; ///< Baked shader program ID from AsyncShaderBaker
    std::uint64_t programGeneration = 0; ///< Hot-reload generation for cache validation
    std::uint64_t instanceKey = 0; ///< Stable per-leg or per-output identity for multipass buffers
    std::uint16_t gridSubdivisions = 1; ///< Tessellated NxN mesh subdivisions (1..255)
    CustomShaderBlendMode blendMode = CustomShaderBlendMode::PremultipliedAlpha;
    CustomShaderFboExtent fboExtent = CustomShaderFboExtent::Anchor;
    CustomShaderUniformProfile uniformProfile = CustomShaderUniformProfile::Animation;
    std::uint8_t bufferCount = 0; ///< Multipass buffer stage count (0 = single-pass)
    std::uint8_t bufferScaleCount = 0; ///< Number of valid per-pass scales in bufferScales
    bool bufferFeedback = false; ///< True for single-pass ping-pong feedback
    bool halfFloatBuffers = true; ///< True for RGBA16F multipass targets
    float bufferScale = 1.0f; ///< Default resolution multiplier for multipass targets
    std::array<float, 8> bufferScales{1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};

    bool needsBackdrop = false; ///< Bind backdrop texture at binding 15
    bool hasBackdrop = false; ///< SurfaceUniforms uHasBackdrop gate (1.0 when backdrop is live)
    bool useStaticBackdrop = false; ///< Bind output static backdrop texture when true
    bool useSharedBlurredBackdrop =
        false; ///< Bind output shared Dual-Kawase blur texture to iChannel6 (Tier 1 glass lift)
    bool usesHighlights = false; ///< The pack can draw light that is brighter than white
    bool needsAudio = false; ///< Bind audio spectrum texture at binding 10
    bool isReversed = false; ///< iIsReversed (1 on reverse legs)
    bool hasOldWindow = false; ///< iHasOldWindow (1 when uOldWindow is bound)
    bool hasSurfaceLayer = false; ///< iHasSurfaceLayer (1 when uSurfaceLayer is bound)

    float time = 0.0f; ///< iTime
    float timeDelta = 0.0f; ///< iTimeDelta (seconds)
    std::int32_t frame = 0; ///< iFrame
    float legSeed = 0.0f; ///< iLegSeed
    float windowOpacity = 1.0f; ///< iWindowOpacity
    float oldWindowOpacity = 1.0f; ///< iOldWindowOpacity
    float surfaceOpacity = 1.0f; ///< BaseUniforms surfaceOpacity / SurfaceUniforms qt_Opacity
    float surfaceScale = 1.0f; ///< BaseUniforms / SurfaceUniforms uSurfaceScale
    float surfaceFocusedAmount = -1.0f; ///< Continuous focus factor 0..1 when >= 0 (overrides surfaceFocused)
    bool surfaceFocused = false; ///< BaseUniforms surfaceFocused

    std::array<float, 2> resolution{0.0f, 0.0f}; ///< Logical (or device for surface/desktop/strip) resolution
    std::array<float, 2> surfaceFrameTopLeft{0.0f, 0.0f}; ///< SurfaceUniforms uSurfaceFrameTopLeft (device px)
    std::array<float, 2> surfaceFrameSize{0.0f, 0.0f}; ///< SurfaceUniforms uSurfaceFrameSize (device px)
    std::array<float, 4> mouse{-1.0f, -1.0f, -1.0f, -1.0f}; ///< iMouse (.xy local px, .zw normalized [0,1])
    std::array<float, 4> surfaceScreenPos{0.0f, 0.0f, 0.0f,
                                          0.0f}; ///< iSurfaceScreenPos (global x, y, screenW, screenH)
    std::array<float, 2> anchorSize{0.0f, 0.0f}; ///< iAnchorSize (logical card size)
    std::array<float, 2> anchorPosInFbo{0.0f, 0.0f}; ///< iAnchorPosInFbo (logical card top-left in FBO)
    std::array<float, 4> anchorRectInTexture{0.0f, 0.0f, 1.0f, 1.0f}; ///< iAnchorRectInTexture UV rect
    std::array<float, 4> layerRectInTexture{0.0f, 0.0f, 1.0f, 1.0f}; ///< iLayerRectInTexture UV rect
    /// iOldAnchorRectInTexture: the card's UV rect within the old-content snapshot (uOldWindow). A zero width makes
    /// oldColor() use iAnchorRectInTexture.
    std::array<float, 4> oldAnchorRectInTexture{0.0f, 0.0f, 0.0f, 0.0f};
    std::array<float, 4> backdropRect{0.0f, 0.0f, 0.0f, 0.0f}; ///< uBackdropRect
    std::array<float, 4> iconRect{0.0f, 0.0f, 0.0f, 0.0f}; ///< iIconRect
    std::array<float, 4> fromRect{0.0f, 0.0f, 0.0f, 0.0f}; ///< iFromRect
    std::array<float, 4> toRect{0.0f, 0.0f, 0.0f, 0.0f}; ///< iToRect
    std::array<float, 4> switchDelta{0.0f, 0.0f, 0.0f, 0.0f}; ///< iSwitchDelta (.xy cell delta, .zw unit dir)
    std::array<std::array<float, 2>, 16> moveTrail{}; ///< iMoveTrail[16] (15 ms spaced history)
    std::array<std::array<float, 2>, 16> moveMesh{}; ///< iMoveMesh[16] (4x4 lattice deflections, logical px)
    std::array<float, 4> stripMotion{0.0f, 0.0f, 0.0f, 0.0f}; ///< iStripMotion (off, vel, off/ext, vel/ext)
    std::array<float, 4> stripRect{0.0f, 0.0f, 0.0f, 0.0f}; ///< iStripRect (output-local device px)
    std::array<float, 2> stripAxis{1.0f, 0.0f}; ///< iStripAxis ((1,0) horiz, (0,1) vert)
    /// Affine clip-space transform (sx, sy, tx, ty) encoded into qt_Matrix.
    /// Uses identity (1, 1, 0, 0) for standard draws. Maps window local [-1, 1] into output clip space for
    /// geometryGrid.
    std::array<float, 4> windowClipTransform{1.0f, 1.0f, 0.0f, 0.0f};
    std::array<std::array<float, 4>, 8> customParams{};
    std::array<std::array<float, 4>, 16> customColors{};

    /// External Renderer texture ID for slot 0 (binding 11, uTexture0) when surface is invalid.
    std::uint64_t sourceTextureId = 0;
    /// Optional FramePlan offscreen target ID for slot 0 (binding 11, uTexture0).
    std::uint32_t sourceOffscreenTargetId = 0;
    /// External Renderer texture IDs or UserTextureCache handles for slots 0..3 (bindings 11..14).
    std::array<std::uint64_t, 4> userTextureHandles{0, 0, 0, 0};
    /// Optional FramePlan offscreen target IDs for slots 0..3 (bindings 11..14). Overrides userTextureHandles when
    /// non-zero.
    std::array<std::uint32_t, 4> userTextureOffscreenTargets{0, 0, 0, 0};
    /// True when userTextureHandles[i] refers to UserTextureCache rather than Renderer external texture IDs.
    std::array<bool, 4> userTextureIsCached{false, false, false, false};
    /// External Renderer texture ID for binding 15 (uBackdrop / uWallpaper).
    std::uint64_t backdropTextureId = 0;
    /// Optional FramePlan offscreen target ID for binding 15 (uBackdrop).
    std::uint32_t backdropOffscreenTargetId = 0;
    /// Optional index into OutputFramePlan::pointerTrailDraws when uniformProfile == Pointer.
    std::int32_t pointerTrailIndex = -1;

    /// Sets oldAnchorRectInTexture to the rect of a card of @p cardW x @p cardH inside a snapshot whose canvas reaches
    /// past the card by @p left, @p top, @p right and @p bottom (negative where the canvas ends inside the card).
    void setOldAnchorFromCanvas(double cardW, double cardH, double left, double top, double right,
                                double bottom) noexcept
    {
        const double canvasW = cardW + left + right;
        const double canvasH = cardH + top + bottom;
        if (cardW <= 0.0 || cardH <= 0.0 || canvasW <= 0.0 || canvasH <= 0.0) {
            oldAnchorRectInTexture = {0.0f, 0.0f, 0.0f, 0.0f};
            return;
        }
        oldAnchorRectInTexture = {
            static_cast<float>(left / canvasW),
            static_cast<float>(top / canvasH),
            static_cast<float>(cardW / canvasW),
            static_cast<float>(cardH / canvasH),
        };
    }

    /// The geometry of a pack that draws only its card, for a picture with a decoration around the window. Such a pack
    /// cuts at the edge of the card, so the card is the whole picture. Returns the same as populateExtentGeometry().
    [[nodiscard]] RectI populateWholeCanvas(const ExactRect& canvasLogical, const RectI& outputLogical,
                                            std::int32_t outputPixelW, std::int32_t outputPixelH, double scale) noexcept
    {
        const RectI dst = populateExtentGeometry(canvasLogical.roundedOut(), outputLogical, outputPixelW, outputPixelH,
                                                 scale, canvasLogical);
        anchorRectInTexture = {0.0f, 0.0f, 1.0f, 1.0f};
        layerRectInTexture = anchorRectInTexture;
        anchorPosInFbo = {0.0f, 0.0f};
        return dst;
    }

    /// Populate surface-extent or anchor-extent geometry uniforms for @p anchorLogical
    /// on an output with logical bounds @p outputLogical and pixel size (@p outputPixelW, @p outputPixelH). Only the
    /// origin of the bounds counts.
    /// Returns the quad destination rectangle in output framebuffer pixels.
    [[nodiscard]] RectI populateExtentGeometry(const RectI& anchorLogical, const RectI& outputLogical,
                                               std::int32_t outputPixelW, std::int32_t outputPixelH, double scale,
                                               const RectI& captureCanvasLogical = RectI{}) noexcept
    {
        return populateExtentGeometry(anchorLogical, outputLogical, outputPixelW, outputPixelH, scale,
                                      ExactRect::from(captureCanvasLogical));
    }

    /// The same for a canvas between two logical pixels.
    [[nodiscard]] RectI populateExtentGeometry(const RectI& anchorLogical, const RectI& outputLogical,
                                               std::int32_t outputPixelW, std::int32_t outputPixelH, double scale,
                                               const ExactRect& captureCanvasLogical) noexcept
    {
        const ExactRect anchorExact = ExactRect::from(anchorLogical);
        ExactRect canvasLogical = captureCanvasLogical.isEmpty() ? anchorExact : captureCanvasLogical;
        const double effScale = (std::isfinite(scale) && scale > 0.01) ? scale : 1.0;
        const auto isPixelEdge = [effScale](double logical, std::int32_t origin) {
            const double px = (logical - origin) * effScale;
            return std::abs(px - std::round(px)) < ExactRect::kNoise;
        };
        if (fboExtent == CustomShaderFboExtent::Anchor
            && !(isPixelEdge(canvasLogical.x, outputLogical.x) && isPixelEdge(canvasLogical.y, outputLogical.y)
                 && isPixelEdge(canvasLogical.x + canvasLogical.width, outputLogical.x)
                 && isPixelEdge(canvasLogical.y + canvasLogical.height, outputLogical.y))) {
            // The quad is the canvas, so both are on the same pixels.
            canvasLogical = ExactRect::from(canvasLogical.roundedOut());
        }
        // The logical size of an output is rounded, so it would move the window at a fractional scale.
        const float outW = static_cast<float>(std::max(1.0, outputPixelW / effScale));
        const float outH = static_cast<float>(std::max(1.0, outputPixelH / effScale));
        const float cardW = static_cast<float>(std::max<std::int32_t>(1, anchorLogical.width));
        const float cardH = static_cast<float>(std::max<std::int32_t>(1, anchorLogical.height));
        const float canvasW = static_cast<float>(std::max(1.0, canvasLogical.width));
        const float canvasH = static_cast<float>(std::max(1.0, canvasLogical.height));
        const float relX = static_cast<float>(anchorLogical.x - outputLogical.x);
        const float relY = static_cast<float>(anchorLogical.y - outputLogical.y);

        // Compute normalized anchor sub-rect inside the captured canvas texture.
        if (!canvasLogical.isEmpty() && canvasLogical != anchorExact) {
            const float invCw = 1.0f / canvasW;
            const float invCh = 1.0f / canvasH;
            anchorRectInTexture = {
                static_cast<float>(anchorLogical.x - canvasLogical.x) * invCw,
                static_cast<float>(anchorLogical.y - canvasLogical.y) * invCh,
                cardW * invCw,
                cardH * invCh,
            };
        } else {
            anchorRectInTexture = {0.0f, 0.0f, 1.0f, 1.0f};
        }
        layerRectInTexture = anchorRectInTexture;
        anchorSize = {cardW, cardH};
        // Global logical window origin + output logical size (window-morph, genie, flow contract).
        surfaceScreenPos = {static_cast<float>(anchorLogical.x), static_cast<float>(anchorLogical.y), outW, outH};

        if (fboExtent == CustomShaderFboExtent::Surface) {
            if (gridSubdivisions > 1) {
                // Keep the tessellated grid over canvasLogical and map it into output clip space.
                // Displaced vertices then travel across the full output without clipping.
                const float canvasRelX = static_cast<float>(canvasLogical.x - outputLogical.x);
                const float canvasRelY = static_cast<float>(canvasLogical.y - outputLogical.y);
                resolution = {canvasW, canvasH};
                anchorPosInFbo = {static_cast<float>(anchorLogical.x - canvasLogical.x),
                                  static_cast<float>(anchorLogical.y - canvasLogical.y)};
                windowClipTransform = {
                    canvasW / outW,
                    canvasH / outH,
                    (2.0f * canvasRelX + canvasW) / outW - 1.0f,
                    (2.0f * canvasRelY + canvasH) / outH - 1.0f,
                };
                return RectI{0, 0, outputPixelW, outputPixelH};
            }
            resolution = {outW, outH};
            anchorPosInFbo = {relX, relY};
            windowClipTransform = {1.0f, 1.0f, 0.0f, 0.0f};
            return RectI{0, 0, outputPixelW, outputPixelH};
        }

        resolution = {canvasW, canvasH};
        anchorPosInFbo = {static_cast<float>(anchorLogical.x - canvasLogical.x),
                          static_cast<float>(anchorLogical.y - canvasLogical.y)};
        windowClipTransform = {1.0f, 1.0f, 0.0f, 0.0f};
        return ExactRect{(canvasLogical.x - outputLogical.x) * effScale, (canvasLogical.y - outputLogical.y) * effScale,
                         canvasLogical.width * effScale, canvasLogical.height * effScale}
            .roundedOut();
    }
};
static_assert(std::is_trivially_copyable_v<CustomShaderDrawData>);

/// Pure-POD per-draw 3D perspective transform payload for DrawOpKind::Quad3D, stored in FrameArena.
struct Quad3DData
{
    /// Column-major 4x4 model matrix in output framebuffer pixel space around pivot.
    std::array<float, 16> modelMatrix{
        1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f,
    };
    /// Perspective camera center in output framebuffer pixels.
    std::array<float, 2> cameraCenterPx{0.0f, 0.0f};
    /// Perspective camera distance in output framebuffer pixels (<= 0 for orthographic).
    float cameraDistancePx = 1200.0f;
    /// Directional face shading multiplier (1.0 for normal views, < 1.0 for angled 3D faces).
    float shadingFactor = 1.0f;
    /// Enable GPU back-face culling when true.
    bool backfaceCull = true;

    /// Convert a logical-space Transform3DState around @p pivotLogical into output framebuffer pixel space.
    [[nodiscard]] static Quad3DData fromTransform3D(const Transform3DState& tr, const RectI& pivotLogical,
                                                    const RectI& outputLogical, double scale,
                                                    float shading = 1.0f) noexcept
    {
        const double effScale = (std::isfinite(scale) && scale > 0.01) ? scale : 1.0;
        const std::array<float, 16> mLogical = tr.computeModelMatrix(pivotLogical);
        const double ox = static_cast<double>(outputLogical.x);
        const double oy = static_cast<double>(outputLogical.y);

        Quad3DData out;
        out.modelMatrix = mLogical;
        out.modelMatrix[12] =
            static_cast<float>((static_cast<double>(mLogical[0]) * ox + static_cast<double>(mLogical[4]) * oy
                                + static_cast<double>(mLogical[12]) - ox)
                               * effScale);
        out.modelMatrix[13] =
            static_cast<float>((static_cast<double>(mLogical[1]) * ox + static_cast<double>(mLogical[5]) * oy
                                + static_cast<double>(mLogical[13]) - oy)
                               * effScale);
        out.modelMatrix[14] =
            static_cast<float>((static_cast<double>(mLogical[2]) * ox + static_cast<double>(mLogical[6]) * oy
                                + static_cast<double>(mLogical[14]))
                               * effScale);
        out.modelMatrix[15] = 1.0f;

        const double cxLogical = static_cast<double>(pivotLogical.x) + static_cast<double>(pivotLogical.width) * 0.5;
        const double cyLogical = static_cast<double>(pivotLogical.y) + static_cast<double>(pivotLogical.height) * 0.5;
        out.cameraCenterPx = {
            static_cast<float>((cxLogical - ox) * effScale),
            static_cast<float>((cyLogical - oy) * effScale),
        };
        out.cameraDistancePx = (std::isfinite(tr.cameraDistancePx) && tr.cameraDistancePx > 1e-3f)
            ? static_cast<float>(static_cast<double>(tr.cameraDistancePx) * effScale)
            : 0.0f;
        out.shadingFactor = std::clamp(shading, 0.0f, 1.0f);
        out.backfaceCull = tr.backfaceCull;
        return out;
    }
};
static_assert(std::is_trivially_copyable_v<Quad3DData>);

/// 4x4 bicubic Bezier control points in output framebuffer pixels (stored in FrameArena).
struct WobblyMeshPixels
{
    std::array<float, 16> posX{};
    std::array<float, 16> posY{};
    RectI surfaceRect; ///< Where the main surface of the window is without the mesh. Empty for a mesh of one draw.
    RectI oldPictureCrop; ///< The part without the mesh that shows the old picture of a morph (empty = no limit)

    void translate(std::int32_t dx, std::int32_t dy) noexcept
    {
        for (std::size_t i = 0; i < posX.size(); ++i) {
            posX[i] += static_cast<float>(dx);
            posY[i] += static_cast<float>(dy);
        }
        surfaceRect = surfaceRect.isEmpty() ? surfaceRect : surfaceRect.translated(dx, dy);
        oldPictureCrop = oldPictureCrop.isEmpty() ? oldPictureCrop : oldPictureCrop.translated(dx, dy);
    }

    /// The part of the mesh that holds @p rect, a rect without the mesh.
    [[nodiscard]] WobblyMeshPixels partOf(const RectI& rect) const noexcept;
    /// The pixels that a picture on the mesh can change. The control points hold a Bezier surface.
    [[nodiscard]] RectI bounds() const noexcept;
};

/// Which picture of a crossfade a draw belongs to. See QuadDrawItem::crossfadeView.
enum class CrossfadePart : std::uint8_t {
    None = 0,
    Old = 1, ///< The snapshot. The opacity of the draw has its share (1 - progress) in it.
    New = 2, ///< The live content. The opacity of the draw does not have its share (progress) in it.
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
    std::uint32_t cursorShape =
        0; ///< Non-zero wp_cursor_shape_device_v1 shape (1..34) for CursorSprite/PointerTrailPass

    /// Destination rectangle in output framebuffer pixels (top-left origin).
    RectI dstPixels;
    /// Optional inner rounded-rect cutout in output framebuffer pixels (empty = none).
    RectI cutoutPixels;
    /// The draw changes only the pixels in here (empty = no limit). See Scene::setCrop().
    RectI cropPixels;
    /// Normalized source UV rectangle (u0, v0, u1, v1).
    std::array<float, 4> srcUv{0.0f, 0.0f, 1.0f, 1.0f};
    /// Premultiplied RGBA color (for SolidRect / cursor / debug tint).
    std::array<float, 4> colorRgba{1.0f, 1.0f, 1.0f, 1.0f};
    /// Per-corner radii in framebuffer pixels (clockwise TL, TR, BR, BL).
    std::array<std::uint16_t, 4> cornerRadiiPx{0, 0, 0, 0};
    std::int32_t cornerReachPx = 0; ///< See Scene::setCornerRadii()
    /// Per-corner radii for the inner cutout in framebuffer pixels (clockwise TL, TR, BR, BL).
    std::array<std::uint16_t, 4> cutoutCornerRadiiPx{0, 0, 0, 0};

    float opacity = 1.0f;
    float shadowSoftnessPx = 0.0f;
    std::array<float, 2> shadowOffsetPx{0.0f, 0.0f};
    BlurParams blur{};
    std::uint32_t blurClipRectOffset = 0; ///< Start index into OutputFramePlan::blurClipRectsPx
    std::uint32_t blurClipRectCount = 0; ///< Number of pixel clip rects (0 = use full dstPixels)
    /// Index into the wobblyMeshes of the pass. A WobblySurface has its own texture on the mesh. Another draw of a
    /// crossfade is flat, and the renderer warps the mix of the crossfade.
    std::int32_t wobblyMeshIndex = -1;
    std::int32_t customShaderIndex = -1; ///< Index into OutputFramePlan::customShaderDraws for custom shader ops
    std::int32_t quad3DIndex = -1; ///< Index into OutputFramePlan::quad3Ds when op == Quad3D
    std::int32_t bufferTransform = 0; ///< wl_output_transform 0..7
    QuadFormatFlags formatFlags = QuadFormatFlags::None;
    std::uint32_t drmFormat = 0;
    bool hasColorDescription = false;
    ColorImageDescription colorDescription = makeDefaultSdrImageDescription(80.0f, 1);
    RenderIntent renderIntent = RenderIntent::Perceptual;
    ColorRepresentationState colorRepresentation{};
    bool opaque = false; ///< True -> disable GPU alpha blending (BLEND_MODE_NONE)
    bool hidesFarther = false; ///< The solid pixels of this tilted draw hide what is behind them, in any order.
    bool analyticShadow = true; ///< True -> render shadow with single-pass analytical erf shader
    bool isSoftwareCursor = false; ///< True for the compositor software cursor draw item
    /// The renderer mixes the old and the new picture of this view, and draws the result one time. One picture over the
    /// other would show what is behind the window. The draws of the two pictures follow each other. The surfaces of a
    /// wobbling window are a crossfade without an old picture.
    ViewId crossfadeView;
    CrossfadePart crossfadePart = CrossfadePart::None;
    float crossfadeProgress = 1.0f; ///< The share of the new picture, from 0 to 1
};

/// True for the colors that an sRGB picture cannot hold.
[[nodiscard]] inline bool hasWideColors(const QuadDrawItem& item) noexcept
{
    return item.hasColorDescription && !item.colorDescription.isDefaultSrgb();
}

/// The parts of a texture that keep their size while the rest stretches, in logical pixels from each edge.
struct StretchMargins
{
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t right = 0;
    std::int32_t bottom = 0;

    [[nodiscard]] bool isEmpty() const noexcept
    {
        return left <= 0 && top <= 0 && right <= 0 && bottom <= 0;
    }
};

/// Appends @p item, which draws a texture of @p sourceWidth x @p sourceHeight logical pixels into @p dstLogical. The
/// margins keep their size, so it takes up to nine draws of the texture. A margin that has no room is cut on its inner
/// side, first on the left and at the top. @p toPixels maps a logical rect to output pixels.
template<typename ToPixels>
void appendStretchedDraw(std::pmr::vector<QuadDrawItem>& draws, const QuadDrawItem& item, const RectI& dstLogical,
                         std::int32_t sourceWidth, std::int32_t sourceHeight, const StretchMargins& margins,
                         ToPixels&& toPixels)
{
    if (margins.isEmpty() || sourceWidth <= 0 || sourceHeight <= 0
        || (dstLogical.width == sourceWidth && dstLogical.height == sourceHeight)) {
        draws.push_back(item);
        return;
    }
    struct Span
    {
        double srcBegin = 0.0;
        double srcEnd = 0.0;
        std::int32_t dstBegin = 0;
        std::int32_t dstEnd = 0;
    };
    const auto spansOf = [](std::int32_t source, std::int32_t dst, std::int32_t near, std::int32_t far) {
        far = std::clamp(far, 0, source);
        // The middle has at least one pixel to stretch.
        near = std::clamp(near, 0, std::max(0, source - far - 1));
        const std::int32_t farShown = std::min(far, dst);
        const std::int32_t nearShown = std::min(near, dst - farShown);
        return std::array<Span, 3>{
            Span{0.0, static_cast<double>(nearShown), 0, nearShown},
            Span{static_cast<double>(near), static_cast<double>(source - far), nearShown, dst - farShown},
            Span{static_cast<double>(source - farShown), static_cast<double>(source), dst - farShown, dst}};
    };
    const auto columns = spansOf(sourceWidth, dstLogical.width, margins.left, margins.right);
    const auto rows = spansOf(sourceHeight, dstLogical.height, margins.top, margins.bottom);
    const float uSize = item.srcUv[2] - item.srcUv[0];
    const float vSize = item.srcUv[3] - item.srcUv[1];
    for (const Span& row : rows) {
        for (const Span& column : columns) {
            QuadDrawItem part = item;
            part.dstPixels = toPixels(RectI{dstLogical.x + column.dstBegin, dstLogical.y + row.dstBegin,
                                            column.dstEnd - column.dstBegin, row.dstEnd - row.dstBegin});
            if (column.dstEnd <= column.dstBegin || row.dstEnd <= row.dstBegin || part.dstPixels.isEmpty()) {
                continue;
            }
            part.srcUv = {item.srcUv[0] + uSize * static_cast<float>(column.srcBegin / sourceWidth),
                          item.srcUv[1] + vSize * static_cast<float>(row.srcBegin / sourceHeight),
                          item.srcUv[0] + uSize * static_cast<float>(column.srcEnd / sourceWidth),
                          item.srcUv[1] + vSize * static_cast<float>(row.srcEnd / sourceHeight)};
            // Only the parts at a corner of the whole draw keep the radius of that corner.
            const bool atLeft = column.dstBegin == 0;
            const bool atRight = column.dstEnd == dstLogical.width;
            const bool atTop = row.dstBegin == 0;
            const bool atBottom = row.dstEnd == dstLogical.height;
            if (!(atTop && atLeft)) {
                part.cornerRadiiPx[0] = 0;
            }
            if (!(atTop && atRight)) {
                part.cornerRadiiPx[1] = 0;
            }
            if (!(atBottom && atRight)) {
                part.cornerRadiiPx[2] = 0;
            }
            if (!(atBottom && atLeft)) {
                part.cornerRadiiPx[3] = 0;
            }
            draws.push_back(part);
        }
    }
}

/// Deterministic render-graph pass stage category (workspace#116).
enum class PassStageKind : std::uint8_t {
    Capture = 0,
    SurfaceDecoration = 1,
    Animation = 2,
    BackdropBlur = 3,
    Workspace3D = 4,
    WorkspaceStream = Workspace3D,
    Pointer = 5,
    Custom = 6,
};

/// What the pixels of an offscreen pass hold. The two wide kinds need an HDR output, and a pass for another output
/// is sRGB.
enum class PassColors : std::uint8_t {
    Srgb = 0,
    /// sRGB values with highlights above 1, and below 0 for the colors outside sRGB. A pack can read these pixels.
    ExtendedSrgb = 1,
    Scene = 2, ///< The linear light of the scene of the output
};

/// A window that the picture of a strip shows away from its own place, and the distance in logical pixels.
struct StripShift
{
    ViewId view;
    std::int32_t x = 0;
    std::int32_t y = 0;
};

/// Offscreen pass entry in the frame graph (runs before output passes).
struct OffscreenPassPlan
{
    static constexpr std::size_t kMaxExplicitDependencies = 8;

    OutputId output;
    PassColors colors = PassColors::Srgb;
    OutputId colorOutput; ///< The HDR output that the colors are for, when it is not @ref output
    /// The colors include what is below the windows, so they are opaque, and alpha is only the coverage of the windows.
    bool hasCoverageAlpha = false;
    /// Optional scene node for per-(node, output) mixed-DPI render target cache keying.
    NodeId cacheNode;
    std::uint8_t cacheVariant = 0; ///< Tells apart the passes that have the same cacheNode
    static constexpr std::uint8_t kLastStageVariant = 253;
    static constexpr std::uint8_t kCrossfadeVariant = 254; ///< The layer of a crossfade in the pass
    static constexpr std::uint8_t kBackdropVariant = 255;
    std::uint32_t targetId = 0;
    PassStageKind stageKind = PassStageKind::Custom;
    std::int32_t pixelWidth = 0;
    std::int32_t pixelHeight = 0;
    double scale = 1.0;
    std::array<float, 4> clearColor{0.0f, 0.0f, 0.0f, 0.0f};
    /// Optional external Renderer texture ID to receive a GPU copy of this pass's color output.
    std::uint64_t copyToExternalTextureId = 0;
    /// The pass is the picture of a desktop, and the pass stages SurfaceDecoration and Animation work on its windows.
    /// The desktop is moved by this many logical pixels. Of the offscreen passes, only such a picture shows a blur.
    bool isDesktopPicture = false;
    std::int32_t windowShiftX = 0;
    std::int32_t windowShiftY = 0;
    std::pmr::vector<StripShift> stripShifts; ///< The columns that are out of view, in addition to the shift above
    /// Explicit producer target IDs that must finish before this pass executes.
    std::array<std::uint32_t, kMaxExplicitDependencies> dependsOnTargets{};
    std::uint8_t dependsOnCount = 0;
    std::pmr::vector<CustomShaderDrawData> customShaderDraws;
    std::pmr::vector<QuadDrawItem> draws;
    std::pmr::vector<WobblyMeshPixels> wobblyMeshes; ///< See QuadDrawItem::wobblyMeshIndex
    std::pmr::vector<Quad3DData> quad3Ds; ///< See QuadDrawItem::quad3DIndex
    std::pmr::vector<RectI> blurClipRectsPx; ///< See OutputFramePlan::blurClipRectsPx

    explicit OffscreenPassPlan(std::pmr::memory_resource* mr)
        : stripShifts(mr)
        , customShaderDraws(mr)
        , draws(mr)
        , wobblyMeshes(mr)
        , quad3Ds(mr)
        , blurClipRectsPx(mr)
    {
    }

    /// Record an explicit dependency on producer target @p producerTargetId.
    /// Deduplicates automatically. Returns false only when the inline dependency array is full.
    bool addDependency(std::uint32_t producerTargetId) noexcept
    {
        if (producerTargetId == 0) {
            return true;
        }
        for (std::uint8_t i = 0; i < dependsOnCount; ++i) {
            if (dependsOnTargets[i] == producerTargetId) {
                return true;
            }
        }
        if (dependsOnCount >= kMaxExplicitDependencies) {
            return false;
        }
        dependsOnTargets[dependsOnCount++] = producerTargetId;
        return true;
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

/// The picture of a window with its decoration, which an animation pack draws in place of the bare surface.
struct ViewLayer
{
    ViewId view;
    std::uint32_t offscreenTargetId = 0; ///< The pass that draws the picture, or 0
    std::uint64_t externalTextureId = 0; ///< The saved picture when offscreenTargetId is 0
    ExactRect canvasLogical; ///< What the picture covers while the window is at rest
    /// The window at rest with its title bar and its border. The picture reaches equally far past opposite sides of it.
    RectI frameLogical;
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

    /// @p area, the part of the scene that the plan shows, in the coordinates of @p view at its own place.
    [[nodiscard]] RectI areaFor(ViewId view, const RectI& area) const noexcept
    {
        const auto shift = std::ranges::find(stripShifts, view, &StripShift::view);
        return shift == stripShifts.end() ? area : area.translated(-shift->x, -shift->y);
    }

    /// True when renderDamagePx covers the whole output, in one rect or in several.
    [[nodiscard]] bool hasFullDamage() const noexcept
    {
        return pixelWidth > 0 && pixelHeight > 0 && renderDamagePx.coversRect(RectI{0, 0, pixelWidth, pixelHeight});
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
    bool isOffscreenCapture = false;
    /// The plan draws only this view, with its running animation and without its popups. What other windows cover or
    /// what is outside the output is in the plan too. No crop of a strip counts.
    ViewId onlyView;
    /// The draws before this one are behind onlyView, for the glass of a floating window. Past the end when onlyView
    /// has no draws.
    std::size_t firstDrawOfOnlyView = 0;
    bool isOnlyViewShown = false; ///< The output shows a part of onlyView now.
    bool hasBackdropOfOnlyView = false; ///< The glass of onlyView shows the draws behind it.
    bool isPrivateBehindOnlyView = false; ///< One of the draws behind onlyView is hidden from a screencast.
    /// The draws are those of an offscreen pass with a picture of a desktop. See OffscreenPassPlan::isDesktopPicture.
    bool isDesktopPicture = false;
    std::int32_t windowShiftX = 0;
    std::int32_t windowShiftY = 0;
    std::pmr::vector<StripShift> stripShifts; ///< See OffscreenPassPlan::stripShifts
    /// The plan shows the floating windows over the picture of a strip that scrolls.
    bool hasFloatingWindows = false;
    bool needsDepthBuffer = false;
    std::uint16_t maxStaticBlurRadiusPx = 0;
    std::uint64_t staticBlurCacheRevision = 0;
    DirectScanoutPlan directScanout;
    OverlayPlanePlan overlayPlane;
    /// Explicit offscreen target IDs for fullscreen transition passes (desktop switch, peek, strip scroll).
    std::uint32_t transitionFromTargetId = 0;
    std::uint32_t transitionToTargetId = 0;

    /// BACKGROUND + BOTTOM draws emitted when rebuildStaticBlurCache is true.
    std::pmr::vector<QuadDrawItem> staticBackdropDraws;
    /// Per-frame wobbly Bezier meshes referenced by QuadDrawItem::wobblyMeshIndex.
    std::pmr::vector<WobblyMeshPixels> wobblyMeshes;
    /// Per-frame custom shader draw payloads referenced by QuadDrawItem::customShaderIndex.
    std::pmr::vector<CustomShaderDrawData> customShaderDraws;
    /// Per-frame pointer-tail payloads referenced by CustomShaderDrawData::pointerTrailIndex.
    std::pmr::vector<PointerTrailDrawData> pointerTrailDraws;
    /// Per-frame 3D quad transform payloads referenced by QuadDrawItem::quad3DIndex.
    std::pmr::vector<Quad3DData> quad3Ds;
    /// Pairwise-disjoint multi-rect blur clip rectangles referenced by QuadDrawItem::blurClipRectOffset/Count.
    std::pmr::vector<RectI> blurClipRectsPx;
    /// The decorated windows that an animation pack draws in this frame.
    std::pmr::vector<ViewLayer> viewLayers;
    /// Back-to-front scene draws (including software cursor if visible).
    std::pmr::vector<QuadDrawItem> draws;
    /// Debug overlays drawn on top (damage=highlight / highlight-transparent).
    std::pmr::vector<QuadDrawItem> debugOverlays;

    explicit OutputFramePlan(std::pmr::memory_resource* mr)
        : stripShifts(mr)
        , staticBackdropDraws(mr)
        , wobblyMeshes(mr)
        , customShaderDraws(mr)
        , pointerTrailDraws(mr)
        , quad3Ds(mr)
        , blurClipRectsPx(mr)
        , viewLayers(mr)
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

    /// An ID for a pass that a stage adds to the plan of the compositor.
    [[nodiscard]] std::uint32_t nextStageTargetId() const noexcept
    {
        std::uint32_t last = 999;
        for (const OffscreenPassPlan& pass : offscreenPasses) {
            last = std::max(last, pass.targetId);
        }
        return last + 1;
    }
};

/// Convert a logical rectangle relative to an output's origin into framebuffer
/// pixels, rounding outward and expanding by 1 pixel when scale is fractional
/// (workspace#32 section 2 "Scale and transforms").
[[nodiscard]] RectI logicalToOutputPixels(const RectI& logicalRect, const RectI& outputLogicalBounds,
                                          std::int32_t outputPixelW, std::int32_t outputPixelH, double scale,
                                          bool expandForFractionalFilter = false) noexcept;

/// The parts of a blur node that blur, in global logical coordinates, pairwise disjoint.
using BlurRectList = FixedRectList<64, RectListOverflow::CollapseToBounds>;

/// The nearest pixels of @p logical, also outside the output, so that a texture on them keeps its proportions.
[[nodiscard]] RectI logicalToOutputPixelsUnclamped(const RectI& logical, const RectI& outputLogicalBounds,
                                                   double scale) noexcept;

/// Writes the parts of the blur node @p entry inside @p clipBounds to @p outRects: the blur region of its client, or
/// the bounds of the node when it has no region.
void collectBlurLogicalRects(const Compositor& compositor, const DrawListEntry& entry, const RectI& clipBounds,
                             BlurRectList& outRects) noexcept;

/// Gives the blur draw @p item the alpha of its client surface as a mask. A blur node with no surface has no mask.
void linkBlurMask(const Compositor& compositor, const DrawListEntry& entry, QuadDrawItem& item) noexcept;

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

/// The parts of the texture of @p node in @p vh that keep their size while the window stretches: the title and the
/// buttons of a title bar, and for another node what reaches past @p window. @p geometry is the place of the node
/// before the stretch.
[[nodiscard]] StretchMargins windowStretchMargins(const Compositor& compositor, ViewId viewId, const ViewHot* vh,
                                                  NodeId node, const RectI& geometry, const RectI& window,
                                                  const std::array<std::uint16_t, 4>& cornerRadii) noexcept;

/// The lists of a pass that the draws of the scene go into.
struct DrawLists
{
    std::pmr::vector<QuadDrawItem>& draws;
    std::pmr::vector<WobblyMeshPixels>& wobblyMeshes;
    std::pmr::vector<Quad3DData>& quad3Ds;
    std::pmr::vector<RectI>& blurClipRectsPx;
};

template<typename Pass>
[[nodiscard]] DrawLists drawListsOf(Pass& pass) noexcept
{
    return DrawLists{pass.draws, pass.wobblyMeshes, pass.quad3Ds, pass.blurClipRectsPx};
}

/// The part of the scene that a pass shows, and how.
struct SceneView
{
    RectI area; ///< In global logical coordinates. Its origin is the top left corner of the pass.
    double scale = 1.0;
    double staticBlurScale = 1.0; ///< The static backdrop has the size of the output, also for a smaller pass.
    std::uint32_t outputBit = 64; ///< See OutputHot::bitIndex
    bool isAtRest = false; ///< Shows the windows without their animations.
};

/// Turns the entries of a draw list into the draws of a pass, with the animations of their windows. The frame of an
/// output and the picture of a moving desktop use it, so that a window looks the same in both.
class EntryDrawer
{
public:
    /// Leaves out what does not touch @p damagePx. The damage and the lists must live as long as the drawer.
    EntryDrawer(const Compositor& compositor, const SceneView& view, const OutputDamageRing::DamageList& damagePx,
                const DrawLists& lists) noexcept
        : m_compositor(compositor)
        , m_view(view)
        , m_damagePx(damagePx)
        , m_lists(lists)
    {
    }

    /// Adds the draws of @p e. With @p isOpaque no pixel of it shows what is below, and with @p isUncropped its crop
    /// does not count. Returns the pixels of a draw that can show what is below it, and an empty rect for another one.
    RectI append(const DrawListEntry& e, bool isOpaque, bool isUncropped = false);

private:
    const Compositor& m_compositor;
    SceneView m_view;
    const OutputDamageRing::DamageList& m_damagePx;
    DrawLists m_lists;
    ViewPlacement m_placement; ///< Of the last window. The entries of a window follow each other.
    ViewId m_warpedView; ///< The view of the last mesh
    std::int32_t m_warpedMeshIndex = -1;
    std::pair<ViewId, bool> m_solidity; ///< isWindowSolid() of the last tilted window
};

/// Puts the old picture of the morph of @p view right on the new one. Decorations or popups can be between the two in
/// the scene.
void joinCrossfadeParts(std::span<QuadDrawItem> draws, ViewId view) noexcept;

/// Build one OutputFramePlan into @p arena from the compositor's current
/// flattened draw list, visibility, buffer-keyed damage, cursor, and debug mode.
/// Optional @p scratchArena holds temporary per-call drawList/visInfo arrays
/// (defaults to @p arena when null).
void buildOutputFramePlan(const Compositor& compositor, OutputId outputId,
                          const OutputDamageRing::DamageList& bufferDamageLogical, const SoftwareCursorState& cursor,
                          DebugRenderMode debugMode, const std::array<float, 4>& backgroundColor, FrameArena& arena,
                          OutputFramePlan& outPlan, FrameArena* scratchArena = nullptr) noexcept;

/// Compute a deterministic topological execution order for @p plan.offscreenPasses
/// from explicit dependsOnTargets and implicit OffscreenTexture or CustomShaderDrawData target
/// references. Writes pass indices into @p outOrder using @p arena with zero heap allocations.
/// Returns false and clears @p outOrder when a dependency cycle or duplicate target ID exists.
[[nodiscard]] bool resolveFramePlanPassOrder(const FramePlan& plan, FrameArena& arena,
                                             std::pmr::vector<std::size_t>& outOrder) noexcept;

/// Reorder @p plan.offscreenPasses in-place into deterministic topological dependency order.
/// Returns false and leaves @p plan.offscreenPasses unchanged when a cycle or duplicate target ID exists.
[[nodiscard]] bool resolveFramePlanPasses(FramePlan& plan, FrameArena& arena) noexcept;

} // namespace Phosphor
