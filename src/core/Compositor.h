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
#include <core/RectRegion.h>
#include <core/Scene.h>
#include <core/SlotMap.h>
#include <core/SurfaceState.h>
#include <core/Visibility.h>
#include <wayland/Display.h>
#include <wayland/WlAlphaModifier.h>
#include <wayland/WlCommitTiming.h>
#include <wayland/WlCompositor.h>
#include <wayland/WlDmabuf.h>
#include <wayland/WlFifo.h>
#include <wayland/WlOutput.h>
#include <wayland/WlPresentation.h>
#include <wayland/WlSeat.h>
#include <wayland/WlShm.h>
#include <wayland/WlSubcompositor.h>
#include <wayland/WlSyncObj.h>
#include <wayland/XdgShell.h>

#include <cstdint>
#include <memory>
#include <optional>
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
    std::int32_t minWidth = 0;
    std::int32_t minHeight = 0;
    std::int32_t maxWidth = 0;
    std::int32_t maxHeight = 0;
    bool maximized = false;
    bool fullscreen = false;
    bool activated = false;
    bool resizing = false;
};

struct XdgToplevelCold
{
    wl_resource* resource = nullptr;
    std::string title;
    std::string appId;
};

struct XdgPopupHot
{
    XdgSurfaceId xdgSurface;
    SurfaceId surface;
    XdgSurfaceId parentXdgSurface;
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

/// Stacking-order window entry in the compositor's flat view table.
struct ViewHot
{
    SurfaceId surface;
    XdgToplevelId toplevel;
    NodeId viewRootNode;
    OutputId output;
    RectI geometry;
    bool mapped = false;
};

struct ViewCold
{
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
    bool removeOutput(OutputId id);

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
                                      ViewId* outView = nullptr) const noexcept;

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

    // ── Stacking List & Accessors ────────────────────────────────────────
    [[nodiscard]] const std::vector<ViewId>& stackingOrder() const noexcept
    {
        return m_stackingOrder;
    }

    void raiseView(ViewId id);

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
                                               double& outLocalX, double& outLocalY, ViewId* outView) const noexcept;
    void updatePointerFocusAt(double globalX, double globalY, std::uint32_t timeMs, bool sendMotion);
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
    void flushFrameCallbacks(std::uint32_t timestampMs);
    void drainCommits();

    Display m_display;
    Scene m_scene;
    FrameArena m_frameArena;
    CommitQueueManager m_commitQueues;

    WlCompositorGlobal m_wlCompositor;
    WlSubcompositorGlobal m_wlSubcompositor;
    WlShmManager m_shmManager;
    WlOutputManager m_outputManager;
    XdgShellGlobal m_xdgShell;
    WlSeatGlobal m_wlSeat;
    WlDmabufGlobal m_wlDmabuf;
    WlSyncObjGlobal m_wlSyncObj;
    WlFifoGlobal m_wlFifo;
    WlCommitTimingGlobal m_wlCommitTiming;
    WlPresentationGlobal m_wlPresentation;
    WlAlphaModifierGlobal m_wlAlphaModifier;
    InputManager m_input;

    std::unique_ptr<IBackend> m_backend;

    SlotMap<OutputId, OutputHot, OutputCold> m_outputs;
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
    SlotMap<ViewId, ViewHot, ViewCold> m_views;

    std::unordered_map<wl_resource*, BufferId> m_bufferResourceMap;
    std::unordered_map<BufferId, std::unique_ptr<BufferDestroyNode>> m_bufferDestroyNodes;
    std::vector<ViewId> m_stackingOrder;
    std::vector<FrameCallbackId> m_pendingFrameCallbacks;
    std::vector<FrameCallbackId> m_flushCallbacksScratch;
    std::vector<PresentationFeedbackId> m_presentedFeedbacksScratch;
    std::array<OutputDamageRing, 64> m_outputDamageRings{};
    std::array<OutputFrameScheduler, 64> m_outputSchedulers{};
    CompositorObserver m_observer{};
    DmabufBackendHooks m_dmabufHooks{};
    SoftwareCursorState m_cursor{};
    DebugRenderMode m_debugMode = DebugRenderMode::None;
    std::array<float, 4> m_backgroundColor{0.05f, 0.06f, 0.09f, 1.0f};
    std::optional<std::uint64_t> m_clockOverrideNs;
    std::uint64_t m_usedOutputBits = 0;
    std::size_t m_lastFlattenedDrawCount = 0;
    bool m_testMode = false;
    bool m_initialized = false;
};

} // namespace Phosphor
