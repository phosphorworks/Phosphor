// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/ColorState.h>
#include <core/Handle.h>
#include <core/RectRegion.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Phosphor {

/// Double-buffered tearing hint from wp_tearing_control_v1.
enum class TearingHint : std::uint8_t {
    Vsync = 0,
    Async = 1,
};

struct ToplevelIconBufferEntry
{
    BufferId buffer;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t stride = 0;
    std::uint32_t shmFormat = 0;
    std::int32_t scale = 1;
    std::vector<std::uint8_t> pixels;
};

struct ToplevelIconData
{
    std::string name;
    std::vector<ToplevelIconBufferEntry> buffers;
};

/// Double-buffered extension state for an xdg_surface synchronized with wl_surface.commit.
struct XdgSurfaceSyncState
{
    bool hasWindowGeometry = false;
    RectI windowGeometry;
    bool hasAckedSerial = false;
    std::uint32_t ackedSerial = 0;
    bool hasMinSize = false;
    std::int32_t minWidth = 0;
    std::int32_t minHeight = 0;
    bool hasMaxSize = false;
    std::int32_t maxWidth = 0;
    std::int32_t maxHeight = 0;
    bool hasPendingPopupGeometry = false;
    RectI pendingPopupGeometry;
    bool hasIcon = false;
    ToplevelIconData icon;
};

/// Double-buffered extension state for a zwlr_layer_surface_v1 synchronized with wl_surface.commit.
struct LayerSurfaceSyncState
{
    bool sizeChanged = false;
    std::uint32_t desiredWidth = 0;
    std::uint32_t desiredHeight = 0;
    bool anchorChanged = false;
    std::uint32_t anchor = 0;
    bool exclusiveZoneChanged = false;
    std::int32_t exclusiveZone = 0;
    bool exclusiveEdgeChanged = false;
    std::uint32_t exclusiveEdge = 0;
    bool marginChanged = false;
    std::int32_t marginTop = 0;
    std::int32_t marginRight = 0;
    std::int32_t marginBottom = 0;
    std::int32_t marginLeft = 0;
    bool keyboardInteractivityChanged = false;
    std::uint32_t keyboardInteractivity = 0;
    bool layerChanged = false;
    std::uint32_t layer = 2;
    bool hasAckedSerial = false;
    std::uint32_t ackedSerial = 0;
};

/// Double-buffered extension state for an ext_session_lock_surface_v1 synchronized with wl_surface.commit.
struct SessionLockSurfaceSyncState
{
    bool hasAckedSerial = false;
    std::uint32_t ackedSerial = 0;
    std::int32_t ackedWidth = 0;
    std::int32_t ackedHeight = 0;
};

/// Synced subsurface child z-order op applied when the parent surface commits.
struct SubsurfaceOrderOp
{
    enum class Kind : std::uint8_t {
        PlaceAbove = 0,
        PlaceBelow = 1,
    };

    SubsurfaceId subsurface;
    SurfaceId sibling;
    Kind kind = Kind::PlaceAbove;
};

/// Synced subsurface child position op applied when the parent surface commits.
struct SubsurfacePositionOp
{
    SubsurfaceId subsurface;
    std::int32_t x = 0;
    std::int32_t y = 0;
};

/// Explicit sync timeline acquire and release points captured at wl_surface.commit.
struct SyncPointSnapshot
{
    bool hasAcquire = false;
    SyncTimelineId acquireTimeline;
    std::uint64_t acquirePoint = 0;
    bool hasRelease = false;
    SyncTimelineId releaseTimeline;
    std::uint64_t releasePoint = 0;
};

/// Double-buffered surface state snapshot captured at wl_surface.commit.
/// Keeps synced extension state inside each queued commit so later pending
/// requests never leak into earlier queued commits (workspace#32 section 2).
struct SurfaceStateSnapshot
{
    bool bufferAttached = false;
    BufferId buffer;
    std::int32_t offsetX = 0;
    std::int32_t offsetY = 0;
    /// The drag that had this surface as its picture at the commit, 0 for none.
    std::uint64_t iconDrag = 0;
    std::int32_t bufferScale = 1;
    std::int32_t bufferTransform = 0;
    bool scaleChanged = false;
    bool transformChanged = false;

    RectRegion surfaceDamage;
    RectRegion bufferDamage;

    bool opaqueRegionChanged = false;
    RectRegion opaqueRegion;
    bool inputRegionChanged = false;
    bool hasInputRegion = false;
    RectRegion inputRegion;

    /// Generational handles for frame callbacks registered prior to this commit.
    std::vector<FrameCallbackId> frameCallbacks;

    /// Generational handles for wl_surface.get_release callbacks registered prior to this commit.
    std::vector<FrameCallbackId> releaseCallbacks;

    /// Generational handles for wp_presentation_feedback objects queued prior to this commit.
    std::vector<PresentationFeedbackId> presentationFeedbacks;

    /// Explicit sync points attached to this commit (wp_linux_drm_syncobj_v1).
    SyncPointSnapshot syncPoints;

    /// FIFO barrier flags captured at commit (wp_fifo_v1).
    bool fifoSetBarrier = false;
    bool fifoWaitBarrier = false;

    /// Monotonic commit target timestamp (wp_commit_timing_v1).
    bool hasCommitTimestamp = false;
    std::uint64_t commitTargetTimeNs = 0;

    /// Double-buffered alpha multiplier (wp_alpha_modifier_v1).
    bool alphaMultiplierChanged = false;
    float alphaMultiplier = 1.0f;

    /// Double-buffered wp_viewport crop/scale state.
    bool viewportSourceChanged = false;
    bool hasViewportSource = false;
    double viewportSrcX = 0.0;
    double viewportSrcY = 0.0;
    double viewportSrcW = 0.0;
    double viewportSrcH = 0.0;
    bool viewportDestChanged = false;
    bool hasViewportDest = false;
    std::int32_t viewportDestW = 0;
    std::int32_t viewportDestH = 0;

    /// Double-buffered content type hint (wp_content_type_v1).
    bool contentTypeChanged = false;
    std::uint32_t contentType = 0;

    /// Double-buffered tearing hint (wp_tearing_control_v1).
    bool tearingHintChanged = false;
    TearingHint tearingHint = TearingHint::Vsync;

    /// Double-buffered color image description (wp_color_manager_v1).
    bool colorDescriptionChanged = false;
    bool hasColorDescription = false;
    ColorImageDescription colorDescription{};
    RenderIntent renderIntent = RenderIntent::Perceptual;

    /// Double-buffered color representation (wp_color_representation_v1).
    bool colorRepresentationChanged = false;
    ColorRepresentationState colorRepresentation{};

    /// Double-buffered blur region (ext_background_effect_v1).
    bool blurRegionChanged = false;
    bool hasBlurRegion = false;
    RectRegion blurRegion;

    /// Synced xdg_surface / xdg_toplevel / xdg_popup extension state snapshot.
    XdgSurfaceSyncState xdgState;

    /// Synced zwlr_layer_surface_v1 extension state snapshot.
    LayerSurfaceSyncState layerState;

    /// Synced ext_session_lock_surface_v1 extension state snapshot.
    SessionLockSurfaceSyncState lockState;

    /// Double-buffered xwayland_surface_v1 serial (xwayland_shell_v1).
    bool hasXwaylandSerial = false;
    std::uint64_t xwaylandSerial = 0;

    /// Synced subsurface child z-order ops queued on this parent surface.
    std::vector<SubsurfaceOrderOp> subsurfaceOrderOps;

    /// Synced subsurface child position updates queued on this parent surface.
    std::vector<SubsurfacePositionOp> subsurfacePositionOps;
};

/// Single queued commit record with unified ref-counted cached-state locks.
struct QueuedCommit
{
    CommitId id;
    SurfaceId surface;
    std::uint32_t cachedStateLocks = 0;
    SurfaceStateSnapshot state;
};

/// Hot committed POD state stored in SurfaceHot (zero heap-owning vectors).
struct CommittedSurfaceHot
{
    BufferId buffer;
    OutputId primaryOutput;
    SyncTimelineId releaseTimeline;
    std::uint64_t releasePoint = 0;
    std::uint64_t activeOutputsMask = 0;
    std::int32_t bufferWidth = 0;
    std::int32_t bufferHeight = 0;
    std::int32_t surfaceWidth = 0;
    std::int32_t surfaceHeight = 0;
    std::int32_t bufferScale = 1;
    std::int32_t bufferTransform = 0;
    std::int32_t lastSentPreferredScale = 0;
    std::int32_t lastSentPreferredTransform = -1;
    std::uint32_t lastSentFractionalScale = 0;
    std::uint32_t lastAckedConfigureSerial = 0;
    std::optional<RectI> windowGeometry;
    std::uint64_t contentSerial = 0;
    std::uint32_t shmFormat = 0;
    std::uint32_t drmFormat = 0;
    std::uint32_t dmabufFlags = 0;
    std::uint32_t contentType = 0;
    TearingHint tearingHint = TearingHint::Vsync;
    bool hasColorDescription = false;
    ColorImageDescription colorDescription{};
    RenderIntent renderIntent = RenderIntent::Perceptual;
    ColorRepresentationState colorRepresentation{};
    float alphaMultiplier = 1.0f;
    std::array<float, 4> singlePixelRgba{0.0f, 0.0f, 0.0f, 0.0f};
    double viewportSrcX = 0.0;
    double viewportSrcY = 0.0;
    double viewportSrcW = 0.0;
    double viewportSrcH = 0.0;
    double xwaylandScale = 1.0;
    std::uint64_t xwaylandSerial = 0;
    std::int32_t viewportDestW = 0;
    std::int32_t viewportDestH = 0;
    bool isShm = false;
    bool isDmabuf = false;
    bool isSinglePixel = false;
    bool hasViewportSource = false;
    bool hasViewportDest = false;
    bool hasBlurRegion = false;
    bool hasExplicitRelease = false;
    bool fifoBarrierActive = false;
    bool bufferHeld = false;
    bool hasInputRegion = false;
    bool mapped = false;
    bool visible = false;
    bool shmUploadNeeded = false;
};

/// Cold committed region vectors stored in SurfaceCold.
struct CommittedSurfaceRegions
{
    RectRegion opaqueRegion;
    RectRegion inputRegion;
    RectRegion blurRegion;
    RectRegion accumulatedDamage;
    RectRegion pendingUploadDamage;
};

} // namespace Phosphor
