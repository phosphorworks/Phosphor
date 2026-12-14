// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <core/CommitQueue.h>
#include <core/DamageRing.h>
#include <core/FrameArena.h>
#include <core/FramePlan.h>
#include <core/FrameScheduler.h>
#include <core/Handle.h>
#include <core/Input.h>
#include <core/LayoutTransaction.h>
#include <core/OutputConfigStore.h>
#include <core/RectRegion.h>
#include <core/Scene.h>
#include <core/SlotMap.h>
#include <core/SurfaceState.h>
#include <core/Visibility.h>
#include <wayland/Display.h>
#include <wayland/ExtBackgroundEffect.h>
#include <wayland/ExtIdle.h>
#include <wayland/ExtSessionLock.h>
#include <wayland/ExtWorkspace.h>
#include <wayland/ForeignToplevel.h>
#include <wayland/WlAlphaModifier.h>
#include <wayland/WlCommitTiming.h>
#include <wayland/WlCompositor.h>
#include <wayland/WlContentType.h>
#include <wayland/WlDataDevice.h>
#include <wayland/WlDmabuf.h>
#include <wayland/WlFifo.h>
#include <wayland/WlFractionalScale.h>
#include <wayland/WlOutput.h>
#include <wayland/WlPresentation.h>
#include <wayland/WlSeat.h>
#include <wayland/WlSecurityContext.h>
#include <wayland/WlShm.h>
#include <wayland/WlSinglePixelBuffer.h>
#include <wayland/WlSubcompositor.h>
#include <wayland/WlSyncObj.h>
#include <wayland/WlViewporter.h>
#include <wayland/WlrGammaControl.h>
#include <wayland/WlrLayerShell.h>
#include <wayland/WlrOutputManagement.h>
#include <wayland/WlrOutputPower.h>
#include <wayland/XdgActivation.h>
#include <wayland/XdgDecoration.h>
#include <wayland/XdgDialog.h>
#include <wayland/XdgForeign.h>
#include <wayland/XdgShell.h>
#include <wayland/XdgToplevelIcon.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct wl_resource;

namespace Phosphor {

enum class SurfaceRole : std::uint8_t {
    None = 0,
    Subsurface = 1,
    XdgToplevel = 2,
    XdgPopup = 3,
    Cursor = 4,
    LayerSurface = 5,
    SessionLock = 6,
    DragIcon = 7,
};

/// Hot per-surface data (POD + handles only; region vectors live in SurfaceCold).
struct SurfaceHot
{
    /// Container node holding contentNode and child subsurface containerNodes.
    NodeId containerNode;
    /// Renderable NodeKind::Surface child inside containerNode.
    NodeId contentNode;
    SubsurfaceId subsurface;
    XdgSurfaceId xdgSurface;
    LayerSurfaceId layerSurface;
    SessionLockSurfaceId lockSurface;
    CommittedSurfaceHot committed;
    SurfaceRole role = SurfaceRole::None;
};

struct SyncChildLock
{
    SurfaceId childSurface;
    CommitId commit;
};

struct SurfaceCold
{
    wl_resource* resource = nullptr;
    SurfaceStateSnapshot pending;
    CommittedSurfaceRegions committedRegions;
    /// Locked commits on direct child subsurfaces held until this parent surface commits.
    std::vector<SyncChildLock> syncChildLockedCommits;
    /// Presentation feedback handles latched on the currently committed content.
    std::vector<PresentationFeedbackId> latchedPresentationFeedbacks;
};

struct SubsurfaceHot
{
    SurfaceId surface;
    SurfaceId parentSurface;
    std::int32_t x = 0;
    std::int32_t y = 0;
    bool synchronized = true;
};

struct SubsurfaceCold
{
    wl_resource* resource = nullptr;
};

struct BufferHot
{
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t stride = 0;
    std::uint32_t shmFormat = 0;
    bool isShm = false;
    std::uint32_t busyCount = 0;
    std::uint32_t drmFormat = 0;
    std::uint64_t dmabufModifier = kDrmFormatModInvalid;
    std::uint32_t dmabufFlags = 0;
    bool isDmabuf = false;
    bool isSinglePixel = false;
    std::array<float, 4> singlePixelRgba{0.0f, 0.0f, 0.0f, 0.0f};
    bool dmabufImported = false;
    bool clientDestroyed = false;
    std::uint32_t pendingAsyncReleases = 0;
};

struct BufferCold
{
    wl_resource* resource = nullptr;
    ClientDmabufDesc dmabuf;

    BufferCold() = default;
    explicit BufferCold(wl_resource* res) noexcept
        : resource(res)
    {
    }
    ~BufferCold()
    {
        dmabuf.closeFds();
    }
    BufferCold(const BufferCold&) = delete;
    BufferCold& operator=(const BufferCold&) = delete;
    BufferCold(BufferCold&& other) noexcept
        : resource(other.resource)
        , dmabuf(other.dmabuf)
    {
        other.resource = nullptr;
        for (std::uint32_t i = 0; i < 4; ++i) {
            other.dmabuf.planes[i].fd = -1;
        }
        other.dmabuf.planeCount = 0;
    }
    BufferCold& operator=(BufferCold&& other) noexcept
    {
        if (this != &other) {
            dmabuf.closeFds();
            resource = other.resource;
            dmabuf = other.dmabuf;
            other.resource = nullptr;
            for (std::uint32_t i = 0; i < 4; ++i) {
                other.dmabuf.planes[i].fd = -1;
            }
            other.dmabuf.planeCount = 0;
        }
        return *this;
    }
};

struct SyncTimelineHot
{
    std::uint32_t drmHandle = 0;
    std::uint32_t refCount = 1;
};

struct SyncTimelineCold
{
    wl_resource* resource = nullptr;
};

struct PresentationFeedbackHot
{
    SurfaceId surface;
};

struct PresentationFeedbackCold
{
    wl_resource* resource = nullptr;
};

struct FrameCallbackHot
{
    SurfaceId surface;
};

struct FrameCallbackCold
{
    wl_resource* resource = nullptr;
};

struct RegionHot
{
    std::uint32_t revision = 0;
};

struct RegionCold
{
    wl_resource* resource = nullptr;
    RectRegion region;
};

struct XdgPositionerHot
{
    std::int32_t width = 0;
    std::int32_t height = 0;
    RectI anchorRect;
    bool hasAnchorRect = false;
    std::uint32_t anchor = 0;
    std::uint32_t gravity = 0;
    std::uint32_t constraintAdjustment = 0;
    std::int32_t offsetX = 0;
    std::int32_t offsetY = 0;
    bool reactive = false;
    bool hasParentSize = false;
    std::int32_t parentWidth = 0;
    std::int32_t parentHeight = 0;
    std::uint32_t parentConfigure = 0;
};

struct XdgPositionerCold
{
    wl_resource* resource = nullptr;
};

struct XdgSurfaceHot
{
    SurfaceId surface;
    XdgToplevelId toplevel;
    XdgPopupId popup;
    bool configured = false;
    bool initialConfigureSent = false;
    std::uint32_t lastSentSerial = 0;
    std::uint32_t lastAckedSerial = 0;
    std::optional<RectI> windowGeometry;
};

struct XdgSurfaceCold
{
    wl_resource* resource = nullptr;
    std::vector<std::uint32_t> pendingConfigureSerials;
};

struct XdgToplevelHot
{
    XdgSurfaceId xdgSurface;
    SurfaceId surface;
    ViewId view;
    XdgToplevelId parent;
    XdgToplevelId foreignParent;
    std::int32_t minWidth = 0;
    std::int32_t minHeight = 0;
    std::int32_t maxWidth = 0;
    std::int32_t maxHeight = 0;
    bool maximized = false;
    bool fullscreen = false;
    bool activated = false;
    bool resizing = false;
    bool isDialog = false;
    bool isModal = false;
};

struct XdgToplevelCold
{
    wl_resource* resource = nullptr;
    std::string title;
    std::string appId;
    ToplevelIconData icon;
};

struct XdgPopupHot
{
    XdgSurfaceId xdgSurface;
    SurfaceId surface;
    XdgSurfaceId parentXdgSurface;
    LayerSurfaceId parentLayerSurface;
    RectI geometry;
    RectI pendingGeometry;
    std::uint32_t pendingGeometrySerial = 0;
    bool hasPendingGeometry = false;
    bool grabbed = false;
};

struct XdgPopupCold
{
    wl_resource* resource = nullptr;
};

/// Hot per-layer-surface state (zwlr_layer_surface_v1).
struct LayerSurfaceHot
{
    SurfaceId surface;
    OutputId output;
    std::uint32_t layer = 2;
    std::uint32_t anchor = 0;
    std::int32_t exclusiveZone = 0;
    std::int32_t marginTop = 0;
    std::int32_t marginRight = 0;
    std::int32_t marginBottom = 0;
    std::int32_t marginLeft = 0;
    std::uint32_t desiredWidth = 0;
    std::uint32_t desiredHeight = 0;
    std::uint32_t keyboardInteractivity = 0;
    RectI geometry;
    std::uint32_t lastSentSerial = 0;
    std::uint32_t lastAckedSerial = 0;
    std::uint32_t lastSentWidth = 0;
    std::uint32_t lastSentHeight = 0;
    bool initialCommitted = false;
    bool initialConfigureSent = false;
    bool configured = false;
    bool closed = false;
};

struct LayerSurfaceCold
{
    wl_resource* resource = nullptr;
    std::string namespaceName;
    std::vector<std::uint32_t> pendingConfigureSerials;
};

/// Pending configure tuple for ext_session_lock_surface_v1 so dimensions match the acked serial.
struct SessionLockConfigure
{
    std::uint32_t serial = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
};

/// Hot per-session-lock-surface state (ext_session_lock_surface_v1).
struct SessionLockSurfaceHot
{
    SurfaceId surface;
    OutputId output;
    std::uint32_t lastSentSerial = 0;
    std::uint32_t lastAckedSerial = 0;
    std::int32_t configuredWidth = 0;
    std::int32_t configuredHeight = 0;
    bool configured = false;
    bool active = true;
};

struct SessionLockSurfaceCold
{
    wl_resource* resource = nullptr;
    std::vector<SessionLockConfigure> pendingConfigures;
};

/// Hot per-workspace state in the compositor's flat workspace table.
struct WorkspaceHot
{
    std::uint32_t number = 0;
    bool active = false;
};

struct WorkspaceCold
{
    std::string name;
    std::string uuid;
};

/// Active pointer move/resize grab state (zero heap allocations).
enum class InteractiveGrabKind : std::uint8_t {
    None = 0,
    Move = 1,
    Resize = 2,
};

struct InteractiveGrabState
{
    InteractiveGrabKind kind = InteractiveGrabKind::None;
    ViewId view;
    std::uint32_t edges = 0;
    std::uint32_t triggerButton = 0;
    double startPointerX = 0.0;
    double startPointerY = 0.0;
    RectI startGeometry;
    bool handledByPlacement = false;
};

/// Stacking-order window entry in the compositor's flat view table.
struct ViewHot
{
    SurfaceId surface;
    XdgToplevelId toplevel;
    NodeId viewRootNode;
    OutputId output;
    WorkspaceId workspace;
    RectI geometry;
    RectI pendingGeometry;
    RectI preMaximizedGeometry;
    RectI preFullscreenGeometry;
    bool mapped = false;
    bool floating = false;
    bool minimized = false;
    bool sticky = false;
    bool keepAbove = false;
    bool keepBelow = false;
    bool noBorder = false;
    bool urgent = false;
    bool interactiveMoving = false;
    bool interactiveResizing = false;
    bool croppedLateClient = false;
    std::uint32_t cropExpectedSerial = 0;
    std::uint32_t resizeEdges = 0;
};

struct ViewCold
{
    std::string stableId;
    std::string title;
    std::string appId;
};

/// Plain function-pointer observer for Qt/GPU boundaries (no QObject in core).
struct CompositorObserver
{
    void* userData = nullptr;
    void (*onOutputAdded)(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold) = nullptr;
    void (*onOutputUpdated)(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold) = nullptr;
    void (*onOutputRemoved)(void* userData, OutputId id) = nullptr;
    void (*onSurfaceDestroyed)(void* userData, SurfaceId id) = nullptr;
};

/// Plain function-pointer observer for placement, workspace, and IPC boundaries (no QObject in core).
struct PlacementObserver
{
    void* userData = nullptr;
    void (*onOutputAdded)(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold) = nullptr;
    void (*onOutputUpdated)(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold) = nullptr;
    void (*onOutputRemoved)(void* userData, OutputId id) = nullptr;
    void (*onOutputWorkAreaChanged)(void* userData, OutputId id, const OutputHot& hot,
                                    const OutputCold& cold) = nullptr;
    void (*onViewMapped)(void* userData, ViewId id) = nullptr;
    void (*onViewUnmapped)(void* userData, ViewId id) = nullptr;
    void (*onViewDestroyed)(void* userData, ViewId id) = nullptr;
    void (*onViewGeometryChanged)(void* userData, ViewId id, const RectI& geometry) = nullptr;
    void (*onViewFocusChanged)(void* userData, ViewId id) = nullptr;
    void (*onViewMetadataChanged)(void* userData, ViewId id) = nullptr;
    void (*onViewStateChanged)(void* userData, ViewId id) = nullptr;
    /// Returns true if the placement controller takes ownership of the resize session.
    bool (*onViewMoveResizeStarted)(void* userData, ViewId id, bool isResize, std::uint32_t edges,
                                    const RectI& startGeometry) = nullptr;
    void (*onViewMoveResizeUpdated)(void* userData, ViewId id, bool isResize, std::uint32_t edges, double pointerX,
                                    double pointerY, std::int32_t dxTotal, std::int32_t dyTotal) = nullptr;
    void (*onViewMoveResizeFinished)(void* userData, ViewId id, bool isResize, bool cancelled) = nullptr;
    void (*onWorkspaceChanged)(void* userData, WorkspaceId activeWorkspace) = nullptr;
    void (*onWorkspacesUpdated)(void* userData) = nullptr;
    void (*onActivationRequested)(void* userData, ViewId id, std::string_view appId) = nullptr;
};

/// Plain function-pointer hooks for in-process overlay pointer and keyboard routing (no QObject in core).
struct OverlayInputHooks
{
    void* userData = nullptr;
    /// Returns true if an interactive in-process overlay handled pointer motion at (globalX, globalY).
    bool (*onPointerMotion)(void* userData, std::uint32_t timeMs, double globalX, double globalY) = nullptr;
    /// Called when the pointer leaves in-process overlays (e.g. session lock or grab start).
    void (*onPointerLeave)(void* userData) = nullptr;
    /// Returns true if an interactive in-process overlay consumed the pointer button event.
    bool (*onPointerButton)(void* userData, std::uint32_t timeMs, std::uint32_t button, bool pressed, double globalX,
                            double globalY) = nullptr;
    /// Returns true if an interactive in-process overlay consumed the pointer axis event.
    bool (*onPointerAxis)(void* userData, std::uint32_t timeMs, std::uint32_t axis, double value, double globalX,
                          double globalY) = nullptr;
    /// Returns true if an in-process overlay currently holds exclusive keyboard interactivity.
    bool (*hasExclusiveKeyboard)(void* userData) = nullptr;
    /// Returns true if an in-process overlay consumed the key event.
    bool (*onKey)(void* userData, std::uint32_t timeMs, std::uint32_t evdevKeycode, std::uint32_t keysym,
                  std::uint32_t mods, std::string_view utf8Text, bool pressed) = nullptr;
};

/**
 * @brief Data-oriented compositor core owning all entity slot maps, scene tree,
 *        commit queues, frame arena, Wayland display, protocols, and backend.
 *
 * Non-QObject core (workspace#32 rule 8). Runs systems in fixed order:
 *   applyCommits -> visibilityAndDamage -> buildOutputPlan -> execute(QRhi)
 *   -> commitOutputFrame -> finishFrame (frame callbacks + client flush + arena reset)
 */
class Compositor
{
public:
    Compositor();
    ~Compositor();

    Compositor(const Compositor&) = delete;
    Compositor& operator=(const Compositor&) = delete;

    void setObserver(const CompositorObserver& observer) noexcept
    {
        m_observer = observer;
    }

    void setPlacementObserver(const PlacementObserver& observer) noexcept
    {
        m_placementObserver = observer;
    }

    void setOverlayInputHooks(const OverlayInputHooks& hooks) noexcept
    {
        m_overlayInputHooks = hooks;
        if (!hooks.onPointerMotion) {
            m_pointerOverOverlay = false;
        }
    }

    [[nodiscard]] bool init(std::unique_ptr<IBackend> backend, std::string_view preferredSocket = {});
    void shutdown();

    /// Run one deterministic frame pass without GPU rendering (Phase 1 / headless core tests).
    void tickFrame(std::uint32_t timestampMs);

    // ── Deterministic per-frame system stages (workspace#32 rule 5) ──────
    void applyCommits();
    void applyCommitsForSurface(SurfaceId surfaceId);
    void runVisibilityAndDamage();
    void buildOutputPlan(OutputId outputId, std::uint64_t bufferKey, OutputFramePlan& outPlan);
    void commitOutputFrame(OutputId outputId, std::uint64_t bufferKey, std::uint64_t presentTimeNs);
    /// Deliver hardware page-flip completion timing for backends with
    /// deliversAsyncPresentation() == true (for example KMS page_flip_handler2).
    void onBackendPageFlipped(OutputId outputId, std::uint64_t presentTimeNs, std::uint64_t sequence,
                              std::uint32_t flags);
    /// Discard queued presentation feedback when a pending page flip is aborted
    /// (for example on VT switch away or output removal).
    void onBackendPageFlipDiscarded(OutputId outputId);
    /// Mark live held SHM surfaces for re-upload, invalidate all output buffers,
    /// and send configure events to mapped views, layer surfaces, and lock surfaces.
    void requestAllViewsReconfigure();
    /// Push the current cursor image and position to the backend hardware cursor plane
    /// where supported (falling back to software cursor per output on rejection).
    void syncBackendHardwareCursor();
    /// Release all currently pressed keyboard keys and pointer buttons and cancel
    /// any active interactive grab (for example on VT switch away).
    void releaseAllPressedInput(std::uint32_t timeMs);
    void markSurfaceShmUploaded(SurfaceId surfaceId);
    void finishFrame(std::uint32_t timestampMs);

    /// Current CLOCK_MONOTONIC time in nanoseconds (or test override when set).
    [[nodiscard]] std::uint64_t currentMonotonicNs() const noexcept;
    void setClockOverrideNs(std::optional<std::uint64_t> overrideNs) noexcept
    {
        m_clockOverrideNs = overrideNs;
    }

    // ── Damage, cursor, debug mode, and background ───────────────────────
    void damageGlobalRect(const RectI& globalLogicalRect) noexcept;
    void damageAllOutputs() noexcept;
    void invalidateOutputBuffers(OutputId outputId) noexcept;

    [[nodiscard]] OutputDamageRing* outputDamageRing(OutputId outputId) noexcept;
    [[nodiscard]] const OutputDamageRing* outputDamageRing(OutputId outputId) const noexcept;
    [[nodiscard]] OutputFrameScheduler* outputScheduler(OutputId outputId) noexcept;
    [[nodiscard]] const OutputFrameScheduler* outputScheduler(OutputId outputId) const noexcept;

    void setSoftwareCursor(const SoftwareCursorState& cursor) noexcept;
    [[nodiscard]] const SoftwareCursorState& softwareCursor() const noexcept
    {
        return m_cursor;
    }

    void setDebugRenderMode(DebugRenderMode mode) noexcept;
    [[nodiscard]] DebugRenderMode debugRenderMode() const noexcept
    {
        return m_debugMode;
    }

    void setBackgroundColor(const std::array<float, 4>& rgba) noexcept;
    [[nodiscard]] const std::array<float, 4>& backgroundColor() const noexcept
    {
        return m_backgroundColor;
    }

    // ── Outputs ──────────────────────────────────────────────────────────
    [[nodiscard]] OutputId addOutput(const OutputSpec& spec);
    bool resizeOutput(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight, double fractionalScale);
    bool setOutputMode(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight, std::int32_t refreshMilliHz);
    bool setOutputModes(OutputId id, std::vector<OutputModeInfo> modes);
    bool setOutputScale(OutputId id, double fractionalScale);
    bool setOutputTransform(OutputId id, std::int32_t transform);
    bool setOutputPosition(OutputId id, std::int32_t x, std::int32_t y);
    bool setOutputEnabled(OutputId id, bool enabled);
    bool setOutputPowerMode(OutputId id, bool powerOn);
    bool setOutputAdaptiveSync(OutputId id, bool enabled);
    bool setOutputGammaLut(OutputId id, std::vector<std::uint16_t> red, std::vector<std::uint16_t> green,
                           std::vector<std::uint16_t> blue);
    bool clearOutputGammaLut(OutputId id);
    void setOutputConfigPath(std::filesystem::path path);
    void saveCurrentOutputConfigProfile();
    bool applyStoredOutputConfigForCurrentSet();
    [[nodiscard]] OutputConfigStore& outputConfigStore() noexcept
    {
        return m_outputConfigStore;
    }
    [[nodiscard]] OutputId outputByName(std::string_view name) const noexcept;
    bool removeOutput(OutputId id);
    void onWlOutputResourceBound(OutputId outputId, wl_resource* outputRes);
    void onWlOutputResourceDestroyed(wl_resource* outputRes);

    [[nodiscard]] IBackend* backend() noexcept
    {
        return m_backend.get();
    }

    [[nodiscard]] const IBackend* backend() const noexcept
    {
        return m_backend.get();
    }

    // ── Surfaces & Subsurfaces ───────────────────────────────────────────
    [[nodiscard]] SurfaceId createSurface(wl_resource* resource);
    void destroySurface(SurfaceId id);
    bool commitSurface(SurfaceId id);
    [[nodiscard]] SurfaceId surfaceIdFromResource(wl_resource* resource) const noexcept;

    [[nodiscard]] SubsurfaceId createSubsurface(SurfaceId surface, SurfaceId parent, wl_resource* resource);
    void destroySubsurface(SubsurfaceId id);
    void setSubsurfaceSync(SubsurfaceId id, bool synchronized);
    [[nodiscard]] bool isEffectivelySynchronized(SurfaceId surface) const noexcept;
    [[nodiscard]] bool isSubsurfaceAncestor(SurfaceId candidateAncestor, SurfaceId surface) const noexcept;

    // ── Frame Callbacks ──────────────────────────────────────────────────
    [[nodiscard]] FrameCallbackId createFrameCallback(SurfaceId surface, wl_resource* resource);
    void unregisterFrameCallback(FrameCallbackId id);

    // ── Buffers, DMA-BUF, Sync & Presentation (Phase 5) ──────────────────
    [[nodiscard]] BufferId registerBuffer(wl_resource* resource, const BufferHot& hot);
    [[nodiscard]] BufferId createDmabufBuffer(ClientDmabufDesc&& desc, wl_resource* resource);
    void destroyBuffer(BufferId id);
    void unregisterBufferByResource(wl_resource* resource);
    [[nodiscard]] BufferId findBufferByResource(wl_resource* resource) const noexcept;
    [[nodiscard]] BufferId resolveBufferResource(wl_resource* resource);

    void setDmabufConfig(dev_t mainDeviceId, std::string_view drmRenderNodePath, std::vector<DrmFormatModifier> formats,
                         const DmabufBackendHooks& hooks);
    void clearDmabufHooks() noexcept
    {
        m_dmabufHooks = DmabufBackendHooks{};
    }

    /// Invoked by Renderer once a GPU release barrier has been submitted for a sampled dma-buf.
    /// Takes ownership of @p renderDoneSyncFd (if >= 0).
    void completeDmabufRelease(BufferId bufferId, int renderDoneSyncFd, SyncTimelineId releaseTimeline,
                               std::uint64_t releasePoint);
    /// Invoked by WlSyncObjGlobal once the release sync_file becomes readable.
    void finishDmabufAsyncRelease(BufferId bufferId);

    [[nodiscard]] SyncTimelineId createSyncTimeline(std::uint32_t drmHandle, wl_resource* resource);
    void refSyncTimeline(SyncTimelineId id) noexcept;
    void unrefSyncTimeline(SyncTimelineId id);
    void detachSyncTimelineResource(SyncTimelineId id);
    void clearSyncPointRefs(SyncPointSnapshot& points);
    void destroySyncTimeline(SyncTimelineId id);

    [[nodiscard]] PresentationFeedbackId createPresentationFeedback(SurfaceId surface, wl_resource* resource);
    void destroyPresentationFeedback(PresentationFeedbackId id);

    [[nodiscard]] WlDmabufGlobal& dmabuf() noexcept
    {
        return m_wlDmabuf;
    }

    [[nodiscard]] WlSyncObjGlobal& syncObj() noexcept
    {
        return m_wlSyncObj;
    }

    [[nodiscard]] WlFifoGlobal& fifo() noexcept
    {
        return m_wlFifo;
    }

    [[nodiscard]] WlCommitTimingGlobal& commitTiming() noexcept
    {
        return m_wlCommitTiming;
    }

    [[nodiscard]] WlPresentationGlobal& presentation() noexcept
    {
        return m_wlPresentation;
    }

    [[nodiscard]] SlotMap<SyncTimelineId, SyncTimelineHot, SyncTimelineCold>& syncTimelines() noexcept
    {
        return m_syncTimelines;
    }

    [[nodiscard]] const SlotMap<SyncTimelineId, SyncTimelineHot, SyncTimelineCold>& syncTimelines() const noexcept
    {
        return m_syncTimelines;
    }

    [[nodiscard]] SlotMap<PresentationFeedbackId, PresentationFeedbackHot, PresentationFeedbackCold>&
    presentationFeedbacks() noexcept
    {
        return m_presentationFeedbacks;
    }

    [[nodiscard]] RegionId createRegion(wl_resource* resource);
    void destroyRegion(RegionId id);
    [[nodiscard]] const RegionCold* regionColdFromResource(wl_resource* resource) const noexcept;

    // ── Input, Seat, Focus & Privileges (Phase 4) ────────────────────────
    void setTestMode(bool enabled) noexcept
    {
        m_testMode = enabled;
    }

    [[nodiscard]] bool isTestMode() const noexcept
    {
        return m_testMode;
    }

    [[nodiscard]] bool isClientPrivileged(wl_client* client) const noexcept;
    void setClientSandboxed(wl_client* client, bool sandboxed) noexcept;

    [[nodiscard]] InputManager& input() noexcept
    {
        return m_input;
    }

    [[nodiscard]] const InputManager& input() const noexcept
    {
        return m_input;
    }

    [[nodiscard]] WlSeatGlobal& seat() noexcept
    {
        return m_wlSeat;
    }

    [[nodiscard]] const WlSeatGlobal& seat() const noexcept
    {
        return m_wlSeat;
    }

    [[nodiscard]] bool setKeyboardConfig(const KeyboardConfig& config);
    void setKeyboardRepeat(std::int32_t rate, std::int32_t delayMs);
    void setFocusPolicy(FocusPolicy policy) noexcept;
    void setRaiseOnClick(bool enabled) noexcept;
    void setRaiseOnFocus(bool enabled) noexcept;

    /// Top-down hit test in global logical coordinates (zero heap allocations).
    [[nodiscard]] SurfaceId surfaceAt(double globalX, double globalY, double& outLocalX, double& outLocalY,
                                      ViewId* outView = nullptr, ViewId excludeView = {}) const noexcept;

    /// Set the active view (updates XDG_TOPLEVEL_STATE_ACTIVATED and keyboard focus).
    void focusView(ViewId viewId);

    /// Input injection entry points (called by WaylandBackend, virtual input, and tests).
    void injectPointerMotionAbsolute(std::uint32_t timeMs, double globalX, double globalY, double dxUnaccel = 0.0,
                                     double dyUnaccel = 0.0);
    void injectPointerMotionRelative(std::uint32_t timeMs, double dx, double dy, double dxUnaccel = 0.0,
                                     double dyUnaccel = 0.0);
    void injectPointerButton(std::uint32_t timeMs, std::uint32_t button, bool pressed);
    void injectPointerAxis(std::uint32_t timeMs, std::uint32_t axis, double value);
    void injectPointerAxisSource(std::uint32_t source);
    void injectPointerAxisStop(std::uint32_t timeMs, std::uint32_t axis);
    void injectPointerAxisDiscrete(std::uint32_t axis, std::int32_t discrete);
    void injectPointerAxisValue120(std::uint32_t axis, std::int32_t value120);
    void injectPointerScrollGroup(std::uint32_t timeMs, std::uint32_t source, bool hasVert, double vertVal,
                                  bool hasVertV120, std::int32_t vertV120, bool vertStop, bool hasHoriz,
                                  double horizVal, bool hasHorizV120, std::int32_t horizV120, bool horizStop);
    void injectPointerFrame();
    void injectKey(std::uint32_t timeMs, std::uint32_t evdevKeycode, bool pressed);
    void injectModifiers(std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked, std::uint32_t group);
    void syncSoftwareCursorPosition() noexcept;

    // ── XDG Shell Entities ───────────────────────────────────────────────
    [[nodiscard]] XdgPositionerId createXdgPositioner(wl_resource* resource);
    void destroyXdgPositioner(XdgPositionerId id);

    [[nodiscard]] XdgSurfaceId createXdgSurface(SurfaceId surface, wl_resource* resource);
    void destroyXdgSurface(XdgSurfaceId id);

    [[nodiscard]] XdgToplevelId createXdgToplevel(XdgSurfaceId xdgSurface, wl_resource* resource);
    void destroyXdgToplevel(XdgToplevelId id);
    [[nodiscard]] bool isToplevelAncestor(XdgToplevelId candidateAncestor, XdgToplevelId toplevel) const noexcept;

    [[nodiscard]] XdgPopupId createXdgPopup(XdgSurfaceId xdgSurface, XdgSurfaceId parentXdgSurface,
                                            const RectI& geometry, wl_resource* resource);
    void destroyXdgPopup(XdgPopupId id);

    // ── Placement, Workspaces, Transactions & Phase 6 Protocols ──────────
    [[nodiscard]] WorkspaceId createWorkspace(std::string_view name = {});
    bool removeWorkspace(WorkspaceId id);
    bool activateWorkspace(WorkspaceId id);
    bool activateWorkspaceByNumber(std::uint32_t number);
    [[nodiscard]] WorkspaceId activeWorkspace() const noexcept
    {
        return m_activeWorkspace;
    }
    [[nodiscard]] WorkspaceId workspaceByNumber(std::uint32_t number) const noexcept;
    [[nodiscard]] WorkspaceId workspaceByUuid(std::string_view uuid) const noexcept;
    [[nodiscard]] const std::vector<WorkspaceId>& orderedWorkspaces() const noexcept
    {
        return m_workspaceOrder;
    }
    /// 1-based position of @p id in creation/display order, or 0 if not found.
    [[nodiscard]] std::uint32_t workspacePosition(WorkspaceId id) const noexcept;
    /// Workspace at 1-based @p position in display order, or invalid if out of range.
    [[nodiscard]] WorkspaceId workspaceAtPosition(std::uint32_t position) const noexcept;
    bool moveViewToWorkspace(ViewId viewId, WorkspaceId workspaceId);
    [[nodiscard]] bool isViewVisibleOnActiveWorkspace(ViewId viewId) const noexcept;

    [[nodiscard]] ViewId activeView() const noexcept
    {
        return m_input.activeView();
    }
    [[nodiscard]] ViewId viewIdFromStableId(std::string_view stableId) const noexcept;
    [[nodiscard]] ViewId viewIdFromSurface(SurfaceId surface) const noexcept;

    bool setViewGeometry(ViewId viewId, const RectI& geometry, bool interactive = false, bool forceConfigure = false);
    bool setViewFloating(ViewId viewId, bool floating);
    bool setViewMaximized(ViewId viewId, bool maximized, bool forceConfigure = false);
    bool setViewFullscreen(ViewId viewId, bool fullscreen, bool forceConfigure = false, OutputId targetOutput = {});
    bool setViewMinimized(ViewId viewId, bool minimized);
    bool setViewSticky(ViewId viewId, bool sticky);
    bool setViewKeepAbove(ViewId viewId, bool keepAbove);
    bool setViewKeepBelow(ViewId viewId, bool keepBelow);
    bool setViewNoBorder(ViewId viewId, bool noBorder);
    bool moveViewToOutput(ViewId viewId, OutputId outputId);
    void closeView(ViewId viewId);
    void notifyViewMetadataChanged(ViewId viewId);

    /// Start an atomic multi-window layout transaction. Returns 0 if no live views were targeted.
    std::uint64_t beginLayoutTransaction(std::span<const LayoutTransactionTarget> targets,
                                         std::uint64_t timeoutNs = LayoutTransactionManager::kDefaultTimeoutNs);
    void applyTransactionViewGeometry(ViewId viewId, const RectI& targetRect, bool cropLateClient,
                                      std::uint32_t expectedSerial = 0);
    void drainUnlockedCommits();

    [[nodiscard]] LayoutTransactionManager& layoutTransactions() noexcept
    {
        return m_layoutTransactions;
    }
    [[nodiscard]] const LayoutTransactionManager& layoutTransactions() const noexcept
    {
        return m_layoutTransactions;
    }

    // Client/compositor interactive move and resize grabs.
    void requestInteractiveMove(XdgToplevelId toplevelId, wl_client* client, std::uint32_t serial);
    void requestInteractiveResize(XdgToplevelId toplevelId, wl_client* client, std::uint32_t serial,
                                  std::uint32_t edges);
    bool beginInteractiveMove(ViewId viewId, std::uint32_t triggerButton = 0);
    bool beginInteractiveResize(ViewId viewId, std::uint32_t edges, std::uint32_t triggerButton = 0);
    void endInteractiveGrab(bool cancelled);
    [[nodiscard]] const InteractiveGrabState& interactiveGrab() const noexcept
    {
        return m_interactiveGrab;
    }

    // Phase 6 Wayland protocol callbacks into core.
    void handleSurfaceActivationRequest(SurfaceId targetSurface, SurfaceId sourceSurface, std::string_view appId);
    void setToplevelDialog(XdgToplevelId toplevelId, bool isDialog);
    void setToplevelModal(XdgToplevelId toplevelId, bool isModal);
    void setToplevelIcon(XdgToplevelId toplevelId, ToplevelIconData icon);
    void setForeignParent(XdgToplevelId childToplevel, XdgToplevelId parentToplevel);
    void clearForeignParent(XdgToplevelId childToplevel, XdgToplevelId expectedParent);

    [[nodiscard]] XdgActivationGlobal& xdgActivation() noexcept
    {
        return m_xdgActivation;
    }
    [[nodiscard]] XdgDialogGlobal& xdgDialog() noexcept
    {
        return m_xdgDialog;
    }
    [[nodiscard]] XdgToplevelIconGlobal& xdgToplevelIcon() noexcept
    {
        return m_xdgToplevelIcon;
    }
    [[nodiscard]] XdgForeignGlobal& xdgForeign() noexcept
    {
        return m_xdgForeign;
    }

    [[nodiscard]] SlotMap<WorkspaceId, WorkspaceHot, WorkspaceCold>& workspaces() noexcept
    {
        return m_workspaces;
    }
    [[nodiscard]] const SlotMap<WorkspaceId, WorkspaceHot, WorkspaceCold>& workspaces() const noexcept
    {
        return m_workspaces;
    }

    // ── Phase 7a: Layer Shell, Session Lock, Idle & Surface Extensions ───
    [[nodiscard]] LayerSurfaceId createLayerSurface(SurfaceId surface, OutputId output, std::uint32_t layer,
                                                    std::string_view namespaceName, wl_resource* resource);
    void destroyLayerSurface(LayerSurfaceId id);
    void recomputeOutputLayers(OutputId outputId, bool notifyWorkArea = true);
    bool attachPopupToLayerSurface(XdgPopupId popupId, LayerSurfaceId layerId);

    [[nodiscard]] SessionLockSurfaceId createSessionLockSurface(SurfaceId surface, OutputId output,
                                                                wl_resource* resource);
    void destroySessionLockSurface(SessionLockSurfaceId id);
    void setSessionLocked(bool locked);
    [[nodiscard]] bool isSessionLocked() const noexcept
    {
        return m_sessionLocked;
    }

    void notifyUserActivity();
    void advanceIdleTimers(std::uint64_t nowNs);

    [[nodiscard]] WlViewporterGlobal& viewporter() noexcept
    {
        return m_wlViewporter;
    }
    [[nodiscard]] WlFractionalScaleGlobal& fractionalScale() noexcept
    {
        return m_wlFractionalScale;
    }
    [[nodiscard]] WlSinglePixelBufferGlobal& singlePixelBuffer() noexcept
    {
        return m_wlSinglePixelBuffer;
    }
    [[nodiscard]] XdgDecorationGlobal& xdgDecoration() noexcept
    {
        return m_xdgDecoration;
    }
    [[nodiscard]] WlContentTypeGlobal& contentType() noexcept
    {
        return m_wlContentType;
    }
    [[nodiscard]] ExtBackgroundEffectGlobal& backgroundEffect() noexcept
    {
        return m_extBackgroundEffect;
    }
    [[nodiscard]] WlSecurityContextGlobal& securityContext() noexcept
    {
        return m_wlSecurityContext;
    }
    [[nodiscard]] ExtIdleGlobal& idle() noexcept
    {
        return m_extIdle;
    }
    [[nodiscard]] WlrLayerShellGlobal& layerShell() noexcept
    {
        return m_wlrLayerShell;
    }
    [[nodiscard]] ExtSessionLockGlobal& sessionLock() noexcept
    {
        return m_extSessionLock;
    }

    [[nodiscard]] WlDataDeviceGlobal& dataDevice() noexcept
    {
        return m_wlDataDevice;
    }

    [[nodiscard]] ForeignToplevelGlobal& foreignToplevel() noexcept
    {
        return m_foreignToplevel;
    }

    [[nodiscard]] ExtWorkspaceGlobal& extWorkspace() noexcept
    {
        return m_extWorkspace;
    }

    [[nodiscard]] WlrOutputManagementGlobal& outputManagement() noexcept
    {
        return m_wlrOutputManagement;
    }

    [[nodiscard]] WlrOutputPowerGlobal& outputPower() noexcept
    {
        return m_wlrOutputPower;
    }

    [[nodiscard]] WlrGammaControlGlobal& gammaControl() noexcept
    {
        return m_wlrGammaControl;
    }

    void attachDragIconNode(NodeId nodeId);

    /// Scene root node for a layer-shell layer (0=Background, 1=Bottom, 2=Top, 3=Overlay).
    [[nodiscard]] NodeId layerRoot(std::uint32_t layer) const noexcept
    {
        return layerRootNode(layer);
    }

    /// Re-evaluate keyboard focus across session lock, in-process overlays, layer surfaces, and active view.
    void refreshKeyboardFocus()
    {
        updateLayerKeyboardFocus();
    }

    /// True when an in-process overlay currently holds exclusive keyboard interactivity (and session is unlocked).
    [[nodiscard]] bool hasExclusiveOverlayKeyboard() const noexcept;

    /// Clear pointer hover/grab on in-process overlays (called when a grab, DnD, or session lock starts).
    void clearOverlayPointerFocus();

    [[nodiscard]] SlotMap<LayerSurfaceId, LayerSurfaceHot, LayerSurfaceCold>& layerSurfaces() noexcept
    {
        return m_layerSurfaces;
    }
    [[nodiscard]] const SlotMap<LayerSurfaceId, LayerSurfaceHot, LayerSurfaceCold>& layerSurfaces() const noexcept
    {
        return m_layerSurfaces;
    }

    [[nodiscard]] SlotMap<SessionLockSurfaceId, SessionLockSurfaceHot, SessionLockSurfaceCold>&
    sessionLockSurfaces() noexcept
    {
        return m_sessionLockSurfaces;
    }
    [[nodiscard]] const SlotMap<SessionLockSurfaceId, SessionLockSurfaceHot, SessionLockSurfaceCold>&
    sessionLockSurfaces() const noexcept
    {
        return m_sessionLockSurfaces;
    }

    // ── Stacking List & Accessors ────────────────────────────────────────
    [[nodiscard]] const std::vector<ViewId>& stackingOrder() const noexcept
    {
        return m_stackingOrder;
    }

    void raiseView(ViewId id);
    void lowerView(ViewId id);

    [[nodiscard]] Display& display() noexcept
    {
        return m_display;
    }

    [[nodiscard]] const Display& display() const noexcept
    {
        return m_display;
    }

    [[nodiscard]] Scene& scene() noexcept
    {
        return m_scene;
    }

    [[nodiscard]] const Scene& scene() const noexcept
    {
        return m_scene;
    }

    [[nodiscard]] FrameArena& frameArena() noexcept
    {
        return m_frameArena;
    }

    [[nodiscard]] CommitQueueManager& commitQueues() noexcept
    {
        return m_commitQueues;
    }

    [[nodiscard]] WlShmManager& shmManager() noexcept
    {
        return m_shmManager;
    }

    [[nodiscard]] WlOutputManager& outputManager() noexcept
    {
        return m_outputManager;
    }

    [[nodiscard]] XdgShellGlobal& xdgShell() noexcept
    {
        return m_xdgShell;
    }

    [[nodiscard]] SlotMap<OutputId, OutputHot, OutputCold>& outputs() noexcept
    {
        return m_outputs;
    }

    [[nodiscard]] const SlotMap<OutputId, OutputHot, OutputCold>& outputs() const noexcept
    {
        return m_outputs;
    }

    [[nodiscard]] SlotMap<SurfaceId, SurfaceHot, SurfaceCold>& surfaces() noexcept
    {
        return m_surfaces;
    }

    [[nodiscard]] const SlotMap<SurfaceId, SurfaceHot, SurfaceCold>& surfaces() const noexcept
    {
        return m_surfaces;
    }

    [[nodiscard]] SlotMap<SubsurfaceId, SubsurfaceHot, SubsurfaceCold>& subsurfaces() noexcept
    {
        return m_subsurfaces;
    }

    [[nodiscard]] SlotMap<BufferId, BufferHot, BufferCold>& buffers() noexcept
    {
        return m_buffers;
    }

    [[nodiscard]] const SlotMap<BufferId, BufferHot, BufferCold>& buffers() const noexcept
    {
        return m_buffers;
    }

    [[nodiscard]] SlotMap<FrameCallbackId, FrameCallbackHot, FrameCallbackCold>& frameCallbacks() noexcept
    {
        return m_frameCallbacks;
    }

    [[nodiscard]] SlotMap<RegionId, RegionHot, RegionCold>& regions() noexcept
    {
        return m_regions;
    }

    [[nodiscard]] SlotMap<XdgPositionerId, XdgPositionerHot, XdgPositionerCold>& xdgPositioners() noexcept
    {
        return m_xdgPositioners;
    }

    [[nodiscard]] SlotMap<XdgSurfaceId, XdgSurfaceHot, XdgSurfaceCold>& xdgSurfaces() noexcept
    {
        return m_xdgSurfaces;
    }

    [[nodiscard]] SlotMap<XdgToplevelId, XdgToplevelHot, XdgToplevelCold>& xdgToplevels() noexcept
    {
        return m_xdgToplevels;
    }

    [[nodiscard]] const SlotMap<XdgToplevelId, XdgToplevelHot, XdgToplevelCold>& xdgToplevels() const noexcept
    {
        return m_xdgToplevels;
    }

    [[nodiscard]] SlotMap<XdgPopupId, XdgPopupHot, XdgPopupCold>& xdgPopups() noexcept
    {
        return m_xdgPopups;
    }

    [[nodiscard]] SlotMap<ViewId, ViewHot, ViewCold>& views() noexcept
    {
        return m_views;
    }

    [[nodiscard]] const SlotMap<ViewId, ViewHot, ViewCold>& views() const noexcept
    {
        return m_views;
    }

    [[nodiscard]] std::size_t lastFlattenedDrawCount() const noexcept
    {
        return m_lastFlattenedDrawCount;
    }

    [[nodiscard]] std::size_t pendingFrameCallbackCount() const noexcept
    {
        return m_pendingFrameCallbacks.size();
    }

private:
    struct BufferDestroyNode
    {
        wl_listener listener{};
        Compositor* compositor = nullptr;
        wl_resource* resource = nullptr;
        BufferId id;
    };

    static void handleBufferDestroyed(wl_listener* listener, void* data);
    static bool filterGlobal(const wl_client* client, const wl_global* global, void* data);

    [[nodiscard]] SurfaceId hitTestNodeReverse(NodeId nodeId, std::int64_t originX, std::int64_t originY,
                                               double globalX, double globalY, ViewId currentView, std::uint32_t depth,
                                               double& outLocalX, double& outLocalY, ViewId* outView,
                                               ViewId excludeView = {}) const noexcept;
    void updatePointerFocusAt(double globalX, double globalY, std::uint32_t timeMs, bool sendMotion);
    void updatePointerAfterGrabOrUnlock(std::uint32_t timeMs);
    void clampPointerToOutputs(double& globalX, double& globalY) const noexcept;
    void focusTopmostMappedView();
    void sendToplevelActivation(XdgToplevelId toplevelId, bool activated);

    void applyCommittedSnapshot(SurfaceId surfaceId, SurfaceStateSnapshot&& snapshot);
    void unlockSynchronizedChildren(SurfaceId parentSurface);
    void unlockSyncCommitsForChild(SurfaceId parentSurface, SurfaceId childSurface);
    void unlockDesyncedSubtree(SurfaceId surfaceId, SurfaceId parentSurface);
    void unlockDesyncedDescendants(SurfaceId parentSurface);
    void sendPreferredOutputHints(SurfaceId surfaceId, OutputId outputId);
    void updateSurfacePrimaryOutput(SurfaceId surfaceId);
    void clearSurfaceOutputs(SurfaceId surfaceId);
    void releaseSurfaceBuffer(BufferId bufferId, bool hasExplicitRelease = false, SyncTimelineId releaseTimeline = {},
                              std::uint64_t releasePoint = 0);
    void finalizeDestroyedBuffer(BufferId id);
    void destroyFrameCallbackList(std::vector<FrameCallbackId>& callbacks);
    void flushFrameCallbacks(std::uint32_t timestampMs, OutputId onlyOutput = {});
    void drainCommits();
    void syncViewVisibility(ViewId viewId);
    void initSceneLayers();
    void syncLockBackdrops();
    [[nodiscard]] NodeId layerRootNode(std::uint32_t layer) const noexcept;
    [[nodiscard]] SurfaceId exclusiveLayerKeyboardTarget() const noexcept;
    void updateLayerKeyboardFocus();
    void focusLockSurface();
    void updateInteractiveGrabMotion(double globalX, double globalY);
    [[nodiscard]] RectI computeInteractiveResizeRect(const ViewHot& vh, const RectI& startGeom, std::uint32_t edges,
                                                     std::int32_t dxTotal, std::int32_t dyTotal) const noexcept;

    Display m_display;
    Scene m_scene;
    FrameArena m_frameArena;
    CommitQueueManager m_commitQueues;
    LayoutTransactionManager m_layoutTransactions;

    WlCompositorGlobal m_wlCompositor;
    WlSubcompositorGlobal m_wlSubcompositor;
    WlShmManager m_shmManager;
    WlOutputManager m_outputManager;
    XdgShellGlobal m_xdgShell;
    XdgActivationGlobal m_xdgActivation;
    XdgDecorationGlobal m_xdgDecoration;
    XdgDialogGlobal m_xdgDialog;
    XdgToplevelIconGlobal m_xdgToplevelIcon;
    XdgForeignGlobal m_xdgForeign;
    WlSeatGlobal m_wlSeat;
    WlDmabufGlobal m_wlDmabuf;
    WlSyncObjGlobal m_wlSyncObj;
    WlFifoGlobal m_wlFifo;
    WlCommitTimingGlobal m_wlCommitTiming;
    WlPresentationGlobal m_wlPresentation;
    WlAlphaModifierGlobal m_wlAlphaModifier;
    WlViewporterGlobal m_wlViewporter;
    WlFractionalScaleGlobal m_wlFractionalScale;
    WlSinglePixelBufferGlobal m_wlSinglePixelBuffer;
    WlContentTypeGlobal m_wlContentType;
    ExtBackgroundEffectGlobal m_extBackgroundEffect;
    WlSecurityContextGlobal m_wlSecurityContext;
    ExtIdleGlobal m_extIdle;
    WlrLayerShellGlobal m_wlrLayerShell;
    ExtSessionLockGlobal m_extSessionLock;
    WlDataDeviceGlobal m_wlDataDevice;
    ForeignToplevelGlobal m_foreignToplevel;
    ExtWorkspaceGlobal m_extWorkspace;
    WlrOutputManagementGlobal m_wlrOutputManagement;
    WlrOutputPowerGlobal m_wlrOutputPower;
    WlrGammaControlGlobal m_wlrGammaControl;
    OutputConfigStore m_outputConfigStore;
    InputManager m_input;

    std::unique_ptr<IBackend> m_backend;

    SlotMap<OutputId, OutputHot, OutputCold> m_outputs;
    SlotMap<WorkspaceId, WorkspaceHot, WorkspaceCold> m_workspaces;
    SlotMap<SurfaceId, SurfaceHot, SurfaceCold> m_surfaces;
    SlotMap<SubsurfaceId, SubsurfaceHot, SubsurfaceCold> m_subsurfaces;
    SlotMap<BufferId, BufferHot, BufferCold> m_buffers;
    SlotMap<FrameCallbackId, FrameCallbackHot, FrameCallbackCold> m_frameCallbacks;
    SlotMap<SyncTimelineId, SyncTimelineHot, SyncTimelineCold> m_syncTimelines;
    SlotMap<PresentationFeedbackId, PresentationFeedbackHot, PresentationFeedbackCold> m_presentationFeedbacks;
    SlotMap<RegionId, RegionHot, RegionCold> m_regions;
    SlotMap<XdgPositionerId, XdgPositionerHot, XdgPositionerCold> m_xdgPositioners;
    SlotMap<XdgSurfaceId, XdgSurfaceHot, XdgSurfaceCold> m_xdgSurfaces;
    SlotMap<XdgToplevelId, XdgToplevelHot, XdgToplevelCold> m_xdgToplevels;
    SlotMap<XdgPopupId, XdgPopupHot, XdgPopupCold> m_xdgPopups;
    SlotMap<LayerSurfaceId, LayerSurfaceHot, LayerSurfaceCold> m_layerSurfaces;
    SlotMap<SessionLockSurfaceId, SessionLockSurfaceHot, SessionLockSurfaceCold> m_sessionLockSurfaces;
    SlotMap<ViewId, ViewHot, ViewCold> m_views;

    NodeId m_layerBackground;
    NodeId m_layerBottom;
    NodeId m_layerWindows;
    NodeId m_layerTop;
    NodeId m_layerOverlay;
    NodeId m_layerLock;
    NodeId m_lockBackdropContainer;
    bool m_sessionLocked = false;
    bool m_shuttingDown = false;

    std::unordered_map<wl_resource*, BufferId> m_bufferResourceMap;
    std::unordered_map<BufferId, std::unique_ptr<BufferDestroyNode>> m_bufferDestroyNodes;
    std::vector<ViewId> m_stackingOrder;
    std::vector<WorkspaceId> m_workspaceOrder;
    std::vector<FrameCallbackId> m_pendingFrameCallbacks;
    std::vector<FrameCallbackId> m_flushCallbacksScratch;
    std::vector<PresentationFeedbackId> m_presentedFeedbacksScratch;
    std::array<std::vector<PresentationFeedbackId>, 64> m_pendingFlipFeedbacks{};
    std::array<OutputDamageRing, 64> m_outputDamageRings{};
    std::array<OutputFrameScheduler, 64> m_outputSchedulers{};
    CompositorObserver m_observer{};
    PlacementObserver m_placementObserver{};
    OverlayInputHooks m_overlayInputHooks{};
    bool m_pointerOverOverlay = false;
    InteractiveGrabState m_interactiveGrab{};
    WorkspaceId m_activeWorkspace;
    std::uint32_t m_nextWorkspaceNumber = 1;
    std::uint64_t m_nextStableViewId = 1;
    DmabufBackendHooks m_dmabufHooks{};
    SoftwareCursorState m_cursor{};
    std::vector<std::uint8_t> m_hwCursorPixels;
    std::int32_t m_hwCursorWidth = 0;
    std::int32_t m_hwCursorHeight = 0;
    std::int32_t m_hwCursorStride = 0;
    SurfaceId m_hwCursorCachedSurface;
    std::uint64_t m_hwCursorCachedSurfaceSerial = 0;
    std::uint64_t m_hwCursorContentSerial = 0;
    bool m_hwCursorCachedFallback = false;
    bool m_hwCursorValid = false;
    DebugRenderMode m_debugMode = DebugRenderMode::None;
    std::array<float, 4> m_backgroundColor{0.05f, 0.06f, 0.09f, 1.0f};
    std::optional<std::uint64_t> m_clockOverrideNs;
    std::uint64_t m_usedOutputBits = 0;
    std::size_t m_lastFlattenedDrawCount = 0;
    bool m_testMode = false;
    bool m_initialized = false;
};

} // namespace Phosphor
