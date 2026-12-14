// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <core/CommitQueue.h>
#include <core/FrameArena.h>
#include <core/Handle.h>
#include <core/RectRegion.h>
#include <core/Scene.h>
#include <core/SlotMap.h>
#include <core/SurfaceState.h>
#include <wayland/Display.h>
#include <wayland/WlCompositor.h>
#include <wayland/WlOutput.h>
#include <wayland/WlShm.h>
#include <wayland/WlSubcompositor.h>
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
};

struct BufferCold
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

/**
 * @brief Data-oriented compositor core owning all entity slot maps, scene tree,
 *        commit queues, frame arena, Wayland display, protocols, and backend.
 *
 * Non-QObject core (workspace#32 rule 8). Runs systems in fixed order inside
 * tickFrame():
 *   applyCommits -> layoutTransactions -> flatten -> frameCallbacksAndReleases -> resetArena
 */
class Compositor
{
public:
    Compositor();
    ~Compositor();

    Compositor(const Compositor&) = delete;
    Compositor& operator=(const Compositor&) = delete;

    [[nodiscard]] bool init(std::unique_ptr<IBackend> backend, std::string_view preferredSocket = {});
    void shutdown();

    /// Run one deterministic frame pass in fixed system order (workspace#32 rule 5).
    void tickFrame(std::uint32_t timestampMs);

    // ── Outputs ──────────────────────────────────────────────────────────
    [[nodiscard]] OutputId addOutput(const OutputSpec& spec);
    bool removeOutput(OutputId id);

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

    // ── Buffers & Regions ────────────────────────────────────────────────
    [[nodiscard]] BufferId registerBuffer(wl_resource* resource, const BufferHot& hot);
    void unregisterBufferByResource(wl_resource* resource);
    [[nodiscard]] BufferId findBufferByResource(wl_resource* resource) const noexcept;

    [[nodiscard]] RegionId createRegion(wl_resource* resource);
    void destroyRegion(RegionId id);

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

    void applyCommittedSnapshot(SurfaceId surfaceId, SurfaceStateSnapshot&& snapshot);
    void unlockSynchronizedChildren(SurfaceId parentSurface);
    void unlockSyncCommitsForChild(SurfaceId parentSurface, SurfaceId childSurface);
    void unlockDesyncedSubtree(SurfaceId surfaceId, SurfaceId parentSurface);
    void unlockDesyncedDescendants(SurfaceId parentSurface);
    void sendPreferredOutputHints(SurfaceId surfaceId, OutputId outputId);
    void updateSurfacePrimaryOutput(SurfaceId surfaceId);
    void clearSurfaceOutputs(SurfaceId surfaceId);
    void releaseSurfaceBuffer(BufferId bufferId);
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

    std::unique_ptr<IBackend> m_backend;

    SlotMap<OutputId, OutputHot, OutputCold> m_outputs;
    SlotMap<SurfaceId, SurfaceHot, SurfaceCold> m_surfaces;
    SlotMap<SubsurfaceId, SubsurfaceHot, SubsurfaceCold> m_subsurfaces;
    SlotMap<BufferId, BufferHot, BufferCold> m_buffers;
    SlotMap<FrameCallbackId, FrameCallbackHot, FrameCallbackCold> m_frameCallbacks;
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
    std::uint64_t m_usedOutputBits = 0;
    std::size_t m_lastFlattenedDrawCount = 0;
    bool m_initialized = false;
};

} // namespace Phosphor
