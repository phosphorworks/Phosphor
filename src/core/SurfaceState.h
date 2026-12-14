// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/RectRegion.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Phosphor {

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

    /// Synced xdg_surface / xdg_toplevel / xdg_popup extension state snapshot.
    XdgSurfaceSyncState xdgState;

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
    std::uint32_t lastAckedConfigureSerial = 0;
    std::optional<RectI> windowGeometry;
    std::uint64_t contentSerial = 0;
    std::uint32_t shmFormat = 0;
    std::uint32_t drmFormat = 0;
    std::uint32_t dmabufFlags = 0;
    float alphaMultiplier = 1.0f;
    bool isShm = false;
    bool isDmabuf = false;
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
    RectRegion accumulatedDamage;
    RectRegion pendingUploadDamage;
};

} // namespace Phosphor
