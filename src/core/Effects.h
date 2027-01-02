// SPDX-FileCopyrightText: 2008 Cédric Borgese <cedric.borgese@gmail.com>
// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/RectRegion.h>

#include <algorithm>
#include <array>
#include <optional>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Phosphor {

/// Pixel format hints for the textured quad shader.
enum class QuadFormatFlags : std::uint8_t {
    None = 0,
    IgnoreAlpha = 1u << 0, ///< Force alpha = 1.0 (XRGB8888 / XBGR8888 / XRGB2101010)
    SwizzleRB = 1u << 1, ///< Swap R and B channels (ARGB2101010 / XRGB2101010)
    YInvert = 1u << 2, ///< Flip buffer V coordinate (ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT)
    ZeroAlpha = 1u << 3, ///< Force alpha = 0.0 (strip backdrop base before column composite)
    CoverageAlpha = 1u << 4, ///< The colors are opaque, and alpha is a mask that stays as it is (see OffscreenPassPlan)
};

[[nodiscard]] constexpr QuadFormatFlags operator|(QuadFormatFlags a, QuadFormatFlags b) noexcept
{
    return static_cast<QuadFormatFlags>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}

[[nodiscard]] constexpr bool hasQuadFormatFlag(QuadFormatFlags flags, QuadFormatFlags bit) noexcept
{
    return (static_cast<std::uint8_t>(flags) & static_cast<std::uint8_t>(bit)) != 0;
}

/// Standard transformer z-orders (workspace#32 Section 3 & workspace#116).
inline constexpr std::int32_t kTransformerZOrder2D = 1;
inline constexpr std::int32_t kTransformerZOrder3D = 2;
inline constexpr std::int32_t kTransformerZOrderCustomShader = 200;
inline constexpr std::int32_t kTransformerZOrderWobbly = 500;
inline constexpr std::int32_t kTransformerZOrderBlur = 1000;

/// Discriminator tag for DOD view transformers (no virtual subclasses).
enum class TransformerKind : std::uint8_t {
    Transform2D = 1,
    Wobbly = 2,
    Blur = 3,
    Transform3D = 4,
    CustomShader = 5,
};

/// Flat ordered per-view transformer stack entry stored in Compositor's DOD core.
struct ViewTransformerEntry
{
    ViewId view;
    std::uint64_t id = 0; ///< Monotonic ID (non-zero for custom entries, 0 for built-in singletons)
    std::int32_t zOrder = 0; ///< Ascending order: Transform2D (1), Transform3D (2), Wobbly (500), Blur (1000)
    TransformerKind kind = TransformerKind::Transform2D;
    std::uint64_t customTag = 0; ///< Optional shader pack/pass ID for TransformerKind::CustomShader
    bool requiresOffscreen = false; ///< True when this stage cannot run via zero-copy direct sampling

    [[nodiscard]] bool operator==(const ViewTransformerEntry&) const noexcept = default;
};

/// Global Phase 12 effects configuration (pure Qt-free POD).
struct EffectsConfig
{
    bool animationsEnabled = false; ///< The placement settings turn it on when the placement starts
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
    std::uint32_t windowAnimMs = 160;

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

/// How far from a pixel the blur @p params samples on an output of @p scale, in logical pixels.
[[nodiscard]] inline std::int32_t blurReachLogical(const BlurParams& params, double scale) noexcept
{
    return std::max(
        1,
        static_cast<std::int32_t>(std::ceil(static_cast<double>(params.sampleExtentPx(scale)) / std::max(0.1, scale))));
}

/// The blur that the settings ask for, for a live backdrop with no mask.
[[nodiscard]] constexpr BlurParams blurParams(const EffectsConfig& config) noexcept
{
    BlurParams params;
    params.strength = config.blurStrength;
    params.radiusPx = config.blurRadiusPx;
    params.noise = config.blurNoise;
    params.brightness = config.blurBrightness;
    params.contrast = config.blurContrast;
    params.saturation = config.blurSaturation;
    return params;
}

/// Lifecycle category for 2D appearance animations.
enum class TransformAnimationKind : std::uint8_t {
    Open = 0,
    Close = 1,
    Minimize = 2,
    Unminimize = 3,
    Focus = 4,
};

/// Category for geometry morph transitions.
enum class LayoutCrossfadeKind : std::uint8_t {
    LayoutSwitch = 0,
    PlaceIn = 1,
    PlaceOut = 2,
};

/// Event category forwarded to MotionHooks for curve and spring resolution.
enum class MotionEventKind : std::uint8_t {
    WindowOpen = 0,
    WindowClose = 1,
    WindowMinimize = 2,
    WindowUnminimize = 3,
    WindowLayoutSwitch = 4,
    WorkspaceSwitch = 5,
    WorkspaceOverview = 6,
    WindowFocus = 7,
    WindowPlaceIn = 8,
    WindowPlaceOut = 9,
    DesktopPeek = 10,
    ScrollingView = 11,
    ScrollingTabSwitch = 12,
    WorkspaceCube = 13,
};

/// Plain function-pointer motion runtime hooks (no QObject in core).
/// Connects Compositor effect legs to PhosphorAnimation::Core curves, springs,
/// ProfileTree inheritance, and per-output page-flip OutputClocks.
struct MotionHooks
{
    void* userData = nullptr;
    /// Advance an output clock to @p nowNs with nominal @p refreshHz.
    void (*onTickOutputClock)(void* userData, OutputId outputId, std::uint64_t nowNs, double refreshHz) = nullptr;
    /// Start a motion track from 0.0 to 1.0 on @p outputId for @p eventKind and optional @p viewId
    /// with fallback @p durationMs. Returns a non-zero track ID on success, or 0 to fall back to core cubic timing.
    std::uint64_t (*onStartTrack)(void* userData, OutputId outputId, MotionEventKind eventKind,
                                  std::uint32_t durationMs, ViewId viewId) = nullptr;
    /// Start a motion track from @p fromValue to @p toValue on @p outputId for @p eventKind
    /// with fallback @p durationMs. Returns a non-zero track ID on success, or 0 for core fallback.
    std::uint64_t (*onStartValueTrack)(void* userData, OutputId outputId, MotionEventKind eventKind,
                                       std::uint32_t durationMs, double fromValue, double toValue,
                                       ViewId viewId) = nullptr;
    /// Retarget an in-flight track to @p newTarget using velocity preservation when stateful.
    bool (*onRetargetTrack)(void* userData, std::uint64_t trackId, double newTarget) = nullptr;
    /// Evaluate @p trackId at its output clock's current timestamp. Writes @p outProgress and @p outActive.
    /// Returns true if the track exists and was evaluated.
    bool (*onStepTrack)(void* userData, std::uint64_t trackId, float* outProgress, bool* outActive) = nullptr;
    /// Release a finished or canceled track.
    void (*onDestroyTrack)(void* userData, std::uint64_t trackId) = nullptr;
    /// Notify the motion runtime that @p outputId was removed so bound tracks rebind safely.
    void (*onOutputRemoved)(void* userData, OutputId outputId) = nullptr;
    /// Advance per-output scrolling strip animations (interactive pan and spring settle) for @p nowNs.
    void (*onAdvanceStripAnimations)(void* userData, std::uint64_t nowNs) = nullptr;
    /// Cancel active non-interactive strip spring/fade legs (e.g. when animations are disabled).
    void (*onCancelStripAnimations)(void* userData) = nullptr;
};

/// 2D view transformer (z = 1) for open, close, minimize, and unminimize animations.
struct Transform2DState
{
    ViewId view;
    RectI iconRect; ///< Logical taskbar icon target for minimize/unminimize (empty if unset)
    std::uint64_t motionTrackId = 0; ///< Optional PhosphorAnimation track ID when MotionHooks is installed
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
    float progress = 0.0f; ///< Eased leg progress in [0, 1]
    float legSeed = 0.0f; ///< Per-leg random seed in [0, 1)
    std::int32_t frameCounter = 0; ///< Per-leg painted frame counter
    std::int32_t zOrder = kTransformerZOrder2D;
    TransformAnimationKind kind = TransformAnimationKind::Open;
    bool isReversed = false;
    bool active = false;

    /// Advance animation to @p nowNs. Returns true while still running.
    bool step(std::uint64_t nowNs) noexcept;

    /// Apply externally evaluated curve/spring progress from MotionHooks.
    bool applyProgress(float evaluatedProgress, bool stillActive) noexcept;

    /// Shader-contract iTime (1->0 on reversed close/minimize legs, 0->1 on forward legs).
    [[nodiscard]] constexpr float shaderTime() const noexcept
    {
        return isReversed ? (1.0f - progress) : progress;
    }

    /// True if the scale or the offset of now differs from the identity.
    [[nodiscard]] bool movesOrScales() const noexcept;

    /// @p rect with the scale of now around the center of @p pivot, and the offset of now.
    [[nodiscard]] RectI apply(const RectI& rect, const RectI& pivot) const noexcept;
};

/// 3D perspective view transformer (z = 2) with analytic ray-to-plane unprojection.
/// Operates around @p viewRect center with camera at (cx, cy, +cameraDistancePx).
struct Transform3DState
{
    ViewId view;
    float translateX = 0.0f; ///< Logical px offset in X
    float translateY = 0.0f; ///< Logical px offset in Y
    float translateZ = 0.0f; ///< Logical px depth offset (+Z toward camera)
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float rotateXDeg = 0.0f; ///< Pitch in degrees around X axis
    float rotateYDeg = 0.0f; ///< Yaw in degrees around Y axis
    float rotateZDeg = 0.0f; ///< Roll in degrees around Z axis
    float cameraDistancePx =
        1200.0f; ///< Perspective camera distance in logical pixels (> 0). Values <= 0 use orthographic projection.
    float opacity = 1.0f;
    std::int32_t zOrder = kTransformerZOrder3D;
    bool backfaceCull = true;
    bool active = false;

    [[nodiscard]] bool isIdentity() const noexcept;
    /// Compute column-major 4x4 model matrix around @p viewRect center.
    [[nodiscard]] std::array<float, 16> computeModelMatrix(const RectI& viewRect) const noexcept;
    /// Project a view-local global coordinate onto the screen plane (z = 0).
    [[nodiscard]] bool projectPoint(const RectI& viewRect, double localGlobalX, double localGlobalY, double& outGlobalX,
                                    double& outGlobalY) const noexcept;
    /// Unproject a screen-plane pointer coordinate onto the 3D view plane via ray-to-plane intersection.
    [[nodiscard]] bool unprojectPoint(const RectI& viewRect, double globalX, double globalY, double& outLocalGlobalX,
                                      double& outLocalGlobalY) const noexcept;
    /// Conservative projected 2D bounding box of @p targetRect pivoted around @p pivotRect center.
    [[nodiscard]] RectI projectedBounds(const RectI& pivotRect, const RectI& targetRect) const noexcept;
    /// Conservative projected 2D bounding box of @p viewRect for visibility and damage.
    [[nodiscard]] RectI projectedBounds(const RectI& viewRect) const noexcept;
};

/// Kind of detached snapshot ghost in Compositor's SlotMap<GhostId>.
enum class GhostKind : std::uint8_t {
    Close = 0,
    Minimize = 1,
};

/// A logical rect that can lie between two pixels.
struct ExactRect
{
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;

    /// A rect that ends at a pixel must not reach the next one because of a rounding error.
    static constexpr double kNoise = 1.0e-4;

    bool operator==(const ExactRect&) const = default;
    [[nodiscard]] bool isEmpty() const noexcept
    {
        return !(width > 0.0 && height > 0.0);
    }
    [[nodiscard]] static ExactRect from(const RectI& rect) noexcept
    {
        return {static_cast<double>(rect.x), static_cast<double>(rect.y), static_cast<double>(rect.width),
                static_cast<double>(rect.height)};
    }
    /// The smallest rect of whole pixels around this one.
    [[nodiscard]] RectI roundedOut() const noexcept
    {
        return isEmpty() ? RectI{}
                         : RectI::fromEdges(std::llround(std::floor(x + kNoise)), std::llround(std::floor(y + kNoise)),
                                            std::llround(std::ceil(x + width - kNoise)),
                                            std::llround(std::ceil(y + height - kNoise)));
    }
};

/// Hot per-ghost snapshot state decoupled from ViewId and wl_surface lifetime.
struct GhostHot
{
    NodeId sceneNode; ///< Non-interactive NodeKind::Snapshot in m_layerWindows
    OutputId output;
    WorkspaceId workspace;
    ViewId sourceView; ///< Originating ViewId for minimize cancellation. Never dereference after destroy.
    RectI frameRect; ///< Logical window frame bounds at capture time
    RectI canvasRect; ///< Logical padded composite canvas bounds (includes SSD/shadow/decorations)
    ExactRect canvasExact; ///< See SnapshotCaptureResult::canvasExact
    RectI iconRect; ///< Logical target icon rect for minimize legs (iIconRect)
    std::uint64_t snapshotTextureId = 0; ///< External GPU texture ID owned by Renderer
    std::uint64_t motionTrackId = 0; ///< Optional PhosphorAnimation track ID when MotionHooks is installed
    std::int32_t bufferTransform = 0; ///< Client wl_output_transform (0 when isCompositeTexture is true)
    QuadFormatFlags formatFlags = QuadFormatFlags::None;

    float fromScaleX = 1.0f;
    float fromScaleY = 1.0f;
    float toScaleX = 1.0f;
    float toScaleY = 1.0f;
    float fromOffsetX = 0.0f;
    float fromOffsetY = 0.0f;
    float toOffsetX = 0.0f;
    float toOffsetY = 0.0f;
    float fromOpacity = 1.0f;
    float toOpacity = 0.0f;
    std::uint64_t startTimeNs = 0;
    std::uint64_t durationNs = 0;

    float curScaleX = 1.0f;
    float curScaleY = 1.0f;
    float curOffsetX = 0.0f;
    float curOffsetY = 0.0f;
    float curOpacity = 1.0f;
    float progress = 0.0f; ///< Eased leg progress in [0, 1]
    float legSeed = 0.0f; ///< Per-leg random seed in [0, 1)
    std::int32_t frameCounter = 0; ///< Per-leg painted frame counter
    GhostKind kind = GhostKind::Close;
    bool isReversed = true;
    bool isCompositeTexture = false; ///< True when snapshotTextureId is an upright pre-composited RGBA texture
    bool sticky = false;
    bool blockedFromScreencast = false; ///< True when originating view was private/blocked from screen capture
    bool active = false;
    /// A bit for each output that a morph left when the ghost took its place. The crop of the node does not count
    /// there.
    std::uint64_t uncroppedOutputs = 0;

    [[nodiscard]] constexpr bool isUncroppedOn(std::uint32_t outputBit) const noexcept
    {
        return outputBit < 64 && (uncroppedOutputs & (std::uint64_t{1} << outputBit)) != 0;
    }

    /// Advance ghost animation to @p nowNs. Returns true while still running.
    bool step(std::uint64_t nowNs) noexcept;

    /// Apply externally evaluated curve/spring progress from MotionHooks.
    bool applyProgress(float evaluatedProgress, bool stillActive) noexcept;

    /// Shader-contract iTime (1->0 on reversed close/minimize legs).
    [[nodiscard]] constexpr float shaderTime() const noexcept
    {
        return isReversed ? (1.0f - progress) : progress;
    }

    /// Where @p rect of the picture is now. The picture scales around the center of frameRect.
    [[nodiscard]] ExactRect transformed(const ExactRect& rect) const noexcept;
    /// Where the whole picture is now.
    [[nodiscard]] RectI transformedBounds() const noexcept;
};

struct GhostCold
{
    std::string debugLabel;
};

/// Capture options for SnapshotHooks::onCaptureViewComposite.
enum class SnapshotCaptureFlags : std::uint8_t {
    None = 0,
    /// Execute the GPU copy or offscreen render synchronously before returning (required on close/unmap/destroy).
    Immediate = 1u << 0,
    /// Composite SSD titlebar, borders, shadow, and child subsurfaces alongside the client surface.
    IncludeDecorations = 1u << 1,
    /// Always draw an upright RGBA picture, never a raw copy of the buffer of the client.
    Upright = 1u << 2,
    /// Take the content at the size that the running morph shows it at. Only for a picture with decorations. Without
    /// one, the capture fails.
    InMorph = 1u << 3,
    /// No margin for a pack that smooths the edge of the window. A tab pack draws the whole picture as its card.
    WithoutMargin = 1u << 4,
    /// Take the window where its running animation shows it now, with its opacity. The capture fails when an output
    /// cannot draw it.
    AsShown = 1u << 5,
};

[[nodiscard]] constexpr SnapshotCaptureFlags operator|(SnapshotCaptureFlags a, SnapshotCaptureFlags b) noexcept
{
    return static_cast<SnapshotCaptureFlags>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}

[[nodiscard]] constexpr bool hasSnapshotCaptureFlag(SnapshotCaptureFlags flags, SnapshotCaptureFlags bit) noexcept
{
    return (static_cast<std::uint8_t>(flags) & static_cast<std::uint8_t>(bit)) != 0;
}

/// Metadata returned by SnapshotHooks::onCaptureViewComposite (pure Qt-free POD).
struct SnapshotCaptureResult
{
    std::uint64_t textureId = 0; ///< External GPU texture ID owned by Renderer (0 on failure)
    RectI canvasRect; ///< Logical global bounds of the captured texture
    ExactRect canvasExact; ///< The same at the edges of its pixels. Empty when canvasRect is exact.
    RectI frameRect; ///< Logical global window frame bounds inside canvasRect
    /// The frame without the title bar and the border, when frameRect has them. Empty when both are the same.
    RectI contentRect;
    /// How much the content in the picture is stretched. See SnapshotCaptureFlags::InMorph.
    double contentScaleX = 1.0;
    double contentScaleY = 1.0;
    std::int32_t bufferTransform = 0; ///< Client wl_output_transform (0 when isComposite is true)
    QuadFormatFlags formatFlags = QuadFormatFlags::None;
    bool isComposite = false; ///< True when rendered into an upright pre-composited RGBA texture
    /// The opacity of the view is in the picture. A glow or a glass shows through a translucent window, so the packs of
    /// a decoration need it.
    bool hasOpacity = false;
    bool isPrivate = false; ///< The glass of the window shows a window that is hidden from a screencast.
};

/// Where the parts of a live window are shown while a morph stretches it. A rect on the left (From) is where the scene
/// has the part, and a rect on the right (To) is where it is shown now.
struct MorphMap
{
    RectI frameFrom; ///< The frame of the view. The server decorations are around it.
    RectI frameTo;
    RectI contentFrom; ///< The content that the client drew. A late client has another size than the frame.
    RectI contentTo;

    /// What is inside the frame or the content stretches with it. What is outside (shadows, borders, the title bar)
    /// keeps its size and its distance from the edge.
    [[nodiscard]] RectI stretched(const RectI& rect, bool isContent) const noexcept;

    /// How far a part that keeps its size moves (a button, a popup). @p part is the whole part. A part above or below
    /// the window keeps its distance from the nearest side, and another one stays at its point of the content.
    [[nodiscard]] std::array<std::int32_t, 2> movementOf(const RectI& part, bool isContent) const noexcept;
};

/// The time of one motion of a morph: a track of the motion runtime, or a start and a duration without one.
struct MorphClock
{
    std::uint64_t trackId = 0;
    std::uint64_t startTimeNs = 0;
    std::uint64_t durationNs = 0;

    /// The eased progress at @p nowNs without a track, or nothing when the duration is over.
    [[nodiscard]] std::optional<float> progressAt(std::uint64_t nowNs) const noexcept;
};

/// Animated layout change transition: geometry morph from oldRect -> newRect.
/// Never active during an interactive edge-drag resize (workspace#6 item 12).
struct LayoutCrossfadeState
{
    ViewId view;
    RectI fromRect;
    RectI toRect; ///< The target. While the target glides, the path ends at pathEnd() and not here.
    /// How far the captured snapshot canvas reaches past the content on each edge (client shadows, server decorations).
    /// These parts keep their size while the content stretches. An edge is negative where the snapshot ends inside the
    /// content: a snapshot of the main surface, with subsurfaces that make the frame larger.
    std::int32_t canvasLeft = 0;
    std::int32_t canvasTop = 0;
    std::int32_t canvasRight = 0;
    std::int32_t canvasBottom = 0;
    /// How far canvasLeft, canvasTop, canvasRight and canvasBottom are from the edges of the pixels of the snapshot.
    std::array<double, 4> canvasRest{};
    /// The border in the snapshot, which is as wide on each side and at the bottom, and the title bar with the border
    /// at the top. Only a snapshot for an animation pack has them.
    std::int32_t decorationSide = 0;
    std::int32_t decorationTop = 0;
    /// The frame size that the client had committed at the capture.
    std::int32_t capturedWidth = 0;
    std::int32_t capturedHeight = 0;
    /// The size of the content in the snapshot, without the stretch of it.
    std::int32_t contentWidth = 0;
    std::int32_t contentHeight = 0;
    bool hasOpacity = false; ///< See SnapshotCaptureResult::hasOpacity
    double contentScaleX = 1.0; ///< See SnapshotCaptureResult::contentScaleX
    double contentScaleY = 1.0;
    /// The share of the shown frame that the content of the snapshot fills now, and the share that the live content
    /// fills. They differ after the client drew a new size: the live content has its share at once, and the snapshot
    /// goes there. See advanceShare().
    double shownShareX = 1.0;
    double shownShareY = 1.0;
    double liveShareX = 1.0;
    double liveShareY = 1.0;
    /// The frame size that the client had committed in the last frame.
    std::int32_t committedWidth = 0;
    std::int32_t committedHeight = 0;
    /// The frame size that the view was asked to have last. A commit of a client that still owes it changes the
    /// geometry of the view, and not this size.
    std::int32_t askedWidth = 0;
    std::int32_t askedHeight = 0;
    bool waitsForClient = true; ///< The client did not draw the size of the target yet.
    /// The share that the snapshot had at the progress where its share got another target.
    double bendShareX = 1.0;
    double bendShareY = 1.0;
    double bendLiveX = 1.0; ///< The same for the live content
    double bendLiveY = 1.0;
    float shareProgress = 0.0f;
    bool shareGlides = false; ///< The share follows glideProgress, and not progress.
    /// How far the layout keeps the target from the place that the strip of the view has for it. Zero in view.
    std::array<std::int32_t, 2> parkedBy{};
    /// How far the end of the path was from a new target when the target changed: x, y, width and height. This part
    /// goes away with glideProgress. The progress of the path stays, so no pack sees a jump, whatever its curve is.
    std::array<double, 4> glideOffset{};
    float glideProgress = 1.0f;
    MorphClock glideClock;
    bool gliding = false;
    /// The client was late for a crop in this morph. The snapshot then stays in the shown frame until the end.
    bool cropsSnapshot = false;
    bool pathDone = false; ///< The path is at its end. The morph then lives until the target stops to glide.
    /// The window is next to one that the user resizes. Its target follows each step at once.
    bool followsResize = false;
    OutputId output; ///< The output that the view had in the last frame
    /// A bit (OutputHot::bitIndex) for each output that the window is shown on and that it leaves. The crop of the new
    /// output does not apply there.
    std::uint64_t leftOutputs = 0;
    std::uint64_t snapshotTextureId = 0; ///< Optional offscreen snapshot captured by Renderer
    std::int32_t snapshotBufferTransform = 0; ///< See SnapshotCaptureResult::bufferTransform
    QuadFormatFlags snapshotFormatFlags = QuadFormatFlags::None;
    std::uint64_t motionTrackId = 0; ///< Optional PhosphorAnimation track ID when MotionHooks is installed
    std::uint64_t startTimeNs = 0;
    std::uint64_t durationNs = 0;
    float progress = 0.0f;
    float oldWindowOpacity = 1.0f;
    float legSeed = 0.0f;
    std::int32_t frameCounter = 0;
    LayoutCrossfadeKind kind = LayoutCrossfadeKind::LayoutSwitch;
    bool active = false;
    /// An animation pack draws the morph. It can draw anywhere between the two rects, so each output that one of them
    /// reaches keeps the draw of the view until the end.
    bool drawnByPack = false;

    /// Advance transition to @p nowNs. Returns true while still running.
    bool step(std::uint64_t nowNs) noexcept;

    /// Apply externally evaluated curve/spring progress from MotionHooks.
    bool applyProgress(float evaluatedProgress, bool stillActive) noexcept;

    /// From this progress on, the content of a client that is still late goes to its own size.
    static constexpr float kLateProgress = 0.75f;

    /// Starts the way of the shares to those of the target again, from the shares that are shown now.
    void bendShares(float startProgress) noexcept;

    /// Moves the target to @p target. The path ends where it ended before, until the glide moves its end.
    void glideTo(const RectI& target) noexcept;

    /// Moves the path, and not what is left of a glide.
    void moveBy(std::int32_t x, std::int32_t y) noexcept;

    /// The target is now @p parked from its place in the strip of the view. The path keeps its place in the strip, when
    /// the layout puts a column out of view or brings it back.
    void parkBy(const std::array<std::int32_t, 2>& parked) noexcept;

    /// Applies the evaluated progress of the glide.
    void applyGlide(float evaluatedProgress, bool stillActive) noexcept;

    /// The end of the path now.
    [[nodiscard]] RectI pathEnd() const noexcept;

    /// Updates the shares of the snapshot and of the live content for the progress of now. @p committed has the frame
    /// size that the client committed.
    void advanceShare(const RectI& committed) noexcept;

    /// The share of the shown frame that the live content fills.
    [[nodiscard]] std::array<double, 2> liveShare(const RectI& committed) const noexcept;

    /// The frame that is shown now. The position follows a curve that overshoots. The size stays between the two sizes.
    [[nodiscard]] RectI interpolatedRect() const noexcept;

    /// Where the snapshot texture is when the frame is at @p frame.
    [[nodiscard]] RectI canvasRectFor(const RectI& frame) const noexcept;

    /// The canvas around the interpolated frame: where the snapshot texture is drawn.
    [[nodiscard]] RectI interpolatedCanvasRect() const noexcept;

    /// How the live window is shown now. @p frame is the geometry of the view, and @p committed has the frame size that
    /// the client committed.
    [[nodiscard]] MorphMap liveMap(const RectI& frame, const RectI& committed) const noexcept;
};

/// Changes the 4x4 control points @p points of a bicubic Bezier surface to those of its part from (@p u0, @p v0) to
/// (@p u1, @p v1). The surface continues smoothly outside 0 to 1.
void cutBicubic(std::array<float, 16>& points, float u0, float v0, float u1, float v1) noexcept;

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
    /// The bits of the outputs where a pack or a decoration shader draws the main surface. The others are flat there.
    std::uint64_t shaderOutputs = 0;
    std::uint64_t mainOutputs = 0; ///< The bits of the outputs that showed the main surface in their last plan
    RectI shownBounds; ///< Where the last step showed the whole window, with its subsurfaces
    RectI staleBounds; ///< What the next step has to repaint too, because outputs were already planned

    void init(ViewId viewId, const RectI& geom, float stiff, float damp) noexcept;
    void beginGrab(const RectI& geom, double pointerX, double pointerY, std::uint64_t nowNs) noexcept;
    void updateTarget(const RectI& newGeom) noexcept;
    /// Moves the rest rect to @p newGeom and takes each point along, so only the wobble that was there goes on.
    void rebase(const RectI& newGeom) noexcept;
    void endGrab() noexcept;

    /// Advance spring physics to @p nowNs. Returns true while mesh is still moving.
    bool step(std::uint64_t nowNs) noexcept;

    /// True if a shader draws the main surface on the output with @p bitIndex. An output that does not show the main
    /// surface follows the outputs that do.
    [[nodiscard]] bool isDrawnByShaderOn(std::uint32_t bitIndex) const noexcept
    {
        const std::uint64_t bit = bitIndex < 64 ? std::uint64_t{1} << bitIndex : 0;
        return (shaderOutputs & ((mainOutputs & bit) != 0 ? bit : ~std::uint64_t{0})) != 0;
    }

    [[nodiscard]] bool isAtRest() const noexcept;
    [[nodiscard]] RectI boundingBox() const noexcept;
    /// The mesh of @p rect alone. Without the mesh, the main surface is at @p surfaceRect.
    [[nodiscard]] WobblyMesh partOf(const RectI& rect, const RectI& surfaceRect) const noexcept;
    /// The bounds of @p rect on the mesh. Without the mesh, the main surface is at @p surfaceRect.
    [[nodiscard]] RectI boundsOf(const RectI& rect, const RectI& surfaceRect) const noexcept;

    /// Evaluate the bicubic Bezier surface at normalized (u, v) in [0, 1]^2.
    void evaluateBicubic(float u, float v, float& outX, float& outY) const noexcept;

    /// Invert the bicubic Bezier surface for hit-testing. Maps a deformed global coordinate
    /// back into the untransformed targetGeometry global space using 2D Newton-Raphson.
    /// A point that is not on the surface gives false. With @p mayBeOutside, it continues from the nearest edge.
    [[nodiscard]] bool inverseEvaluate(double globalX, double globalY, double& outLocalGlobalX, double& outLocalGlobalY,
                                       bool mayBeOutside = false) const noexcept;
};

/// Held interactive drag state for window.movement.move packs (wobble, phosphor-vortex).
/// Plays grab ramp 0->1, pins at 1 while held, ramps 1->0 after release, and supports smooth mid-release regrab.
struct HeldMoveState
{
    static constexpr std::uint64_t kTrailSampleIntervalNs = 15'000'000ULL;
    static constexpr std::uint64_t kDefaultRampDurationNs = 180'000'000ULL;

    ViewId view;
    RectI originGeometry;
    RectI currentGeometry;
    std::uint64_t lastStepNs = 0;
    std::uint64_t lastMoveNs = 0;
    std::uint64_t lastTrailSampleNs = 0;
    std::uint64_t rampDurationNs = kDefaultRampDurationNs;
    float pointerLocalX = -1.0f;
    float pointerLocalY = -1.0f;
    float pointerNormX = 0.5f;
    float pointerNormY = 0.5f;
    float moveVelocityX = 0.0f;
    float moveVelocityY = 0.0f;
    float moveVelocity2X = 0.0f;
    float moveVelocity2Y = 0.0f;
    float moveOffsetX = 0.0f;
    float moveOffsetY = 0.0f;
    std::array<std::array<float, 2>, 16> moveTrail{};
    std::array<std::array<float, 2>, 16> moveMesh{};
    float progress = 0.0f; ///< 0->1 at grab, pinned 1 while held, 1->0 after release
    float legSeed = 0.0f;
    std::int32_t frameCounter = 0;
    bool held = false;
    bool active = false;

    void beginGrab(ViewId viewId, const RectI& geom, double pointerX, double pointerY, std::uint64_t nowNs,
                   float seed) noexcept;
    void updateMove(const RectI& newGeom, double pointerX, double pointerY, std::uint64_t nowNs) noexcept;
    void endGrab(std::uint64_t nowNs) noexcept;
    void syncMeshDeflections(const WobblyMesh& mesh) noexcept;
    bool step(std::uint64_t nowNs, bool meshStillActive) noexcept;
};

/// Show-desktop peek state (desktop.peek): FROM = windows scene, TO = bare desktop.
/// Hiding runs iTime 0->1. Showing runs iTime 1->0 over the same unswapped endpoints.
struct DesktopPeekState
{
    std::uint64_t motionTrackId = 0;
    std::uint64_t startTimeNs = 0;
    std::uint64_t durationNs = 0;
    float startProgress = 0.0f; ///< Progress value at the start of the active leg
    float progress = 0.0f; ///< 0 = windows visible, 1 = bare desktop visible
    float legSeed = 0.0f;
    std::int32_t frameCounter = 0;
    bool hiding = false;
    bool showingBareDesktop = false;
    bool active = false;

    bool step(std::uint64_t nowNs) noexcept;
    bool applyProgress(float evaluatedProgress, bool stillActive) noexcept;
};

/// Tab-switch transition state (scrolling.tabSwitch): outgoing tab snapshot + live arriving tab.
struct TabSwitchState
{
    ViewId incomingView;
    ViewId outgoingView;
    OutputId output;
    ExactRect oldCanvas; ///< Where the old picture was on the screen
    /// The geometry of the incoming view when it came into its place. The old picture moves with it.
    RectI incomingPlace;
    std::uint64_t oldSnapshotTextureId = 0;
    std::uint64_t motionTrackId = 0;
    std::uint64_t startTimeNs = 0;
    std::uint64_t durationNs = 0;
    float oldWindowOpacity = 1.0f;
    float progress = 0.0f;
    float legSeed = 0.0f;
    std::int32_t frameCounter = 0;
    bool reversed = false;
    bool active = false;
    bool blockedFromScreencast = false; ///< The old picture shows a private window.

    bool step(std::uint64_t nowNs) noexcept;
    bool applyProgress(float evaluatedProgress, bool stillActive) noexcept;
    /// Where the old picture is while the incoming view has @p geometry.
    [[nodiscard]] ExactRect oldCanvasFor(const RectI& geometry) const noexcept;
};

/// Pure motion sampler for scrolling.view strip shader passes.
/// Smooths view velocity, compensates batch jumps, refuses gap spikes, and runs exponential settle fades.
struct StripMotionSampler
{
    static constexpr double kVelocitySmoothingTauMs = 30.0;
    static constexpr std::int64_t kMaxVelocityDtMs = 100;
    static constexpr double kSettleFadeTauMs = 45.0;
    static constexpr std::int64_t kSettleFadeMaxMs = 200;
    static constexpr std::int64_t kSettleStartWindowMs = 250;
    static constexpr double kSettleVelocityEps = 1.0;

    std::int64_t timeAccumMs = 0;
    std::int64_t lastPaintTimeMs = -1;
    double lastOffsetPx = 0.0;
    double smoothedVelocity = 0.0;
    std::int64_t settleFadeStartMs = -1;
    double settleVelocity = 0.0;

    void reset() noexcept
    {
        *this = StripMotionSampler{};
    }

    void compensateBatchJump(double deltaPx) noexcept
    {
        if (lastPaintTimeMs >= 0) {
            lastOffsetPx += deltaPx;
        }
    }

    double sampleLive(double offsetPx, std::int64_t nowMs) noexcept;
    [[nodiscard]] bool holdsAfterSettle(std::int64_t nowMs) const noexcept;
    double sampleSettleFade(std::int64_t nowMs) noexcept;
};

/// One strip. An output that the user split has a strip for each of its parts.
struct StripId
{
    OutputId output;
    std::uint32_t part = 0; ///< 0 = the whole output, or the number of the part, from 1

    [[nodiscard]] bool operator==(const StripId&) const noexcept = default;
};

/// The scrolled strip that has a view. A layout has the whole scroll of its strip at once, and a view gets its geometry
/// only when the clients answered. The picture of the strip shows the view further by the scroll that is left.
struct StripPlace
{
    StripId id; ///< The strip whose layout gave the geometry. It has no output when something else gave it.
    std::array<std::int32_t, 2> scrolled{}; ///< How far the strips of the view scrolled while they had it
    std::array<std::int32_t, 2> taken{}; ///< The part of it that the geometry of the view has
    /// How far the geometry is from the place in the strip, because the layout keeps the view out of view. Zero in
    /// view.
    std::array<std::int32_t, 2> parked{};

    [[nodiscard]] std::array<std::int32_t, 2> left() const noexcept
    {
        return {scrolled[0] - taken[0], scrolled[1] - taken[1]};
    }

    /// The place after something gave the view a geometry in @p strip that has the scroll up to @p upTo.
    [[nodiscard]] StripPlace after(const StripId& strip, const std::array<std::int32_t, 2>& upTo) const noexcept
    {
        // Another strip did not scroll since then.
        return {.id = strip, .scrolled = scrolled, .taken = strip == id ? upTo : scrolled, .parked = {}};
    }

    [[nodiscard]] bool operator==(const StripPlace&) const noexcept = default;
};

/// The scrolling visual state of one strip, consumed by Renderer and AnimationPackController.
struct StripScrollState
{
    OutputId output;
    std::uint32_t part = 0; ///< See StripId::part
    RectI partLogical{}; ///< The part of the output that has the strip, in global logical pixels (empty = full output)
    RectI workAreaLogical; ///< Strip work area in global logical pixels (empty = full output)
    double offsetLogicalPx = 0.0;
    double velocityLogicalPxPerSec = 0.0;
    float timeSeconds = 0.0f;
    float legSeed = 0.0f;
    std::int32_t frameCounter = 0;
    bool verticalAxis = false; ///< false = horizontal (1,0), true = vertical (0,1)
    bool active = false;

    /// How far the strip is from its place at rest, in whole logical pixels.
    [[nodiscard]] std::array<std::int32_t, 2> shift() const noexcept
    {
        const auto offset = static_cast<std::int32_t>(std::lround(offsetLogicalPx));
        return verticalAxis ? std::array{0, offset} : std::array{offset, 0};
    }
};

/// Per-namespace rule controlling wlr-layer-shell surface presentation in workspace overview (workspace#151).
struct LayerRule
{
    std::string namespacePattern; ///< Exact namespace match or '*'/'?' wildcard glob (empty matches all namespaces)
    bool overviewBackdrop = false; ///< Render matching layer surface behind zoomed overview workspace tiles
    bool hideInOverview = false; ///< Hide matching layer surface while workspace overview is active

    [[nodiscard]] bool operator==(const LayerRule&) const noexcept = default;
};

/// Return true when @p namespaceName matches @p pattern using '*' and '?' wildcards. Empty pattern matches all.
[[nodiscard]] bool layerNamespaceMatchesPattern(std::string_view namespaceName, std::string_view pattern) noexcept;

/// Active workspace stream mode (workspace#6 item 12, #32 Section 3 & #116).
enum class WorkspaceStreamMode : std::uint8_t {
    None = 0,
    SwitchSlide = 1,
    Overview = 2,
    Cube = 3,
    Overview3D = 4,
};

/// One rendered workspace tile in a workspace stream (a switch slide, or the large workspace of the overview).
struct WorkspaceStreamTile
{
    WorkspaceId workspace;
    RectI dstRect; ///< Destination logical rect on the output
    /// The distance of the picture of the output from the top left corner of dstRect, in logical pixels
    float insetX = 0.0f;
    float insetY = 0.0f;
    float zoomScale = 1.0f; ///< Render scale derived from the tile zoom
    std::uint32_t offscreenTargetId = 0;
    bool active = false;
};

/// One 3D workspace face in a Cube or Overview3D stream (pure Qt-free POD).
struct WorkspaceCubeFace
{
    WorkspaceId workspace;
    RectI logicalBounds;
    Transform3DState transform;
    float faceAngleDeg = 0.0f;
    float shadingFactor = 1.0f;
    bool active = false;
};

/// Compositor workspace stream state for overview, 3D cube, 3D overview, and switch slides.
struct WorkspaceStreamState
{
    WorkspaceStreamMode mode = WorkspaceStreamMode::None;
    OutputId slideOutput; ///< Output running SwitchSlide in PerOutput mode (invalid = all outputs)
    WorkspaceId fromWorkspace;
    WorkspaceId toWorkspace;
    std::int32_t slideDirection = 1; ///< +1 sliding left-to-right, -1 right-to-left
    /// iSwitchDelta: x is the number of places in the row, z the direction. The workspaces have one row, so y and w
    /// are 0.
    std::array<float, 4> switchDelta{1.0f, 0.0f, 1.0f, 0.0f};
    std::uint64_t motionTrackId = 0; ///< Optional PhosphorAnimation track ID when MotionHooks is installed
    std::uint64_t startTimeNs = 0;
    std::uint64_t durationNs = 0;
    float progress = 0.0f;
    float legSeed = 0.0f;
    std::int32_t frameCounter = 0;
    bool overviewActive = false;

    // Smooth zoom animation and interactive focus/hover state for native Overview (workspace#151).
    WorkspaceId overviewOriginalWorkspace; ///< Active workspace when overview opened (for Escape restore)
    WorkspaceId overviewSelectedWorkspace; ///< Keyboard-focused workspace tile inside overview
    WorkspaceId overviewHoveredWorkspace; ///< Pointer-hovered workspace tile inside overview
    WorkspaceId overviewRenamedWorkspace; ///< The workspace that the user gives a name inside overview
    OutputId overviewRenamedOutput; ///< The output that shows the name field
    ViewId overviewMenuView; ///< The window that has its menu open in the overview, or invalid
    OutputId overviewMenuOutput; ///< The output that shows the menu
    std::int32_t overviewMenuX = 0; ///< The global place of the menu
    std::int32_t overviewMenuY = 0;
    ViewId overviewHoveredView; ///< Pointer-hovered window card inside an overview tile
    OutputId overviewHoveredOutput; ///< Of the arrow and the zone
    int overviewHoveredArrow = 0; ///< -1 or 1 for an arrow of the row of cards
    int overviewHoveredZone = -1; ///< A zone with no window at the pointer
    ViewId overviewSelectedView; ///< The window that the user selected with a key, or invalid for the last focused one
    bool overviewShowsCursor = false; ///< The last input was a key, so the selected window shows the keyboard cursor
    /// The last input was a key. The user looks at the selected window, so no other window gets the mark of the
    /// pointer.
    bool overviewKeyIsLast = false;
    OutputId overviewControlsOutput; ///< The output where Tab gave the keyboard to the controls, or invalid
    bool overviewControlsFromEnd = false; ///< Shift+Tab came to the controls, so the last one gets the focus
    float overviewProgress = 0.0f; ///< Smooth zoom progress: 0.0 = desktop, 1.0 = overview
    float overviewStartProgress = 0.0f; ///< Starting progress of the active overview animation leg
    float overviewTargetProgress = 0.0f; ///< Target progress (1.0 when opening, 0.0 when closing)
    std::uint64_t overviewStartTimeNs = 0; ///< Fallback leg start timestamp
    std::uint64_t overviewDurationNs = 0; ///< Fallback leg duration
    bool overviewAnimating = false; ///< True while overview zoom enter/exit animation is in flight
    bool overviewInteractive = false; ///< True while a touchpad gesture interactively scrubs overviewProgress

    float cubeYawDeg = 0.0f;
    float cubePitchDeg = 0.0f;
    float cubeZoom = 0.78f;
    float cubeCameraDistancePx = 0.0f; ///< Values <= 0 auto-compute perspective distance from output size
    float cubeTargetYawDeg = 0.0f;
    float cubeTargetPitchDeg = 0.0f;
    float cubeStartYawDeg = 0.0f;
    float cubeStartPitchDeg = 0.0f;
    std::uint64_t cubeYawTrackId = 0;
    std::uint64_t cubePitchTrackId = 0;
    std::uint64_t cubeYawStartNs = 0;
    std::uint64_t cubeYawDurationNs = 0;
    std::uint64_t cubePitchStartNs = 0;
    std::uint64_t cubePitchDurationNs = 0;
    bool cubeYawAnimating = false;
    bool cubePitchAnimating = false;
    bool cubeDragging = false;
    double cubeDragLastX = 0.0;
    double cubeDragLastY = 0.0;

    /// Advance switch slide progress to @p nowNs. Returns true while sliding.
    bool step(std::uint64_t nowNs) noexcept;

    /// Apply externally evaluated curve/spring progress from MotionHooks.
    bool applyProgress(float evaluatedProgress, bool stillActive) noexcept;

    /// Advance overview zoom animation to @p nowNs (fallback when MotionHooks is absent). Returns true while animating.
    bool stepOverview(std::uint64_t nowNs) noexcept;

    /// Apply externally evaluated overview progress value in [0, 1] from MotionHooks. Returns true while animating.
    bool applyOverviewProgress(float evaluatedValue, bool stillActive) noexcept;

    /// Compute the slide tiles for an active SwitchSlide stream.
    void computeSwitchSlideLayout(const RectI& outputBounds, std::vector<WorkspaceStreamTile>& outTiles) const;

    /// Compute regular N-sided prism or cube face transforms for @p workspaces inside @p outputBounds.
    void computeCubeFaces(std::span<const WorkspaceId> workspaces, WorkspaceId activeWorkspace,
                          const RectI& outputBounds, std::vector<WorkspaceCubeFace>& outFaces) const;

    /// Compute curved 3D gallery wall face transforms for @p workspaces inside @p outputBounds.
    void computeOverview3DFaces(std::span<const WorkspaceId> workspaces, WorkspaceId activeWorkspace,
                                const RectI& outputBounds, std::vector<WorkspaceCubeFace>& outFaces) const;

    /// Ray-to-plane unprojection across front-facing @p faces. Picks the nearest hit to the camera.
    [[nodiscard]] static bool hitTestFaces(std::span<const WorkspaceCubeFace> faces, double globalX, double globalY,
                                           WorkspaceId& outWorkspace, double& outLocalX, double& outLocalY) noexcept;
};

} // namespace Phosphor
