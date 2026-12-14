// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>

#include "presentation-time-server-protocol.h"
#include "xdg-shell-server-protocol.h"
#include <wayland-server-protocol.h>
#include <xf86drm.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <utility>

namespace Phosphor {

namespace {

[[nodiscard]] std::int32_t logicalSizeFromPixels(std::int32_t pixels, double scale) noexcept
{
    if (scale <= 0.0) {
        return pixels;
    }
    return std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(static_cast<double>(pixels) / scale)));
}

[[nodiscard]] std::int32_t wlScaleFromFractional(double scale) noexcept
{
    return std::max<std::int32_t>(1, static_cast<std::int32_t>(std::ceil(scale)));
}

[[nodiscard]] bool isRotated90Or270(std::int32_t transform) noexcept
{
    return transform == WL_OUTPUT_TRANSFORM_90 || transform == WL_OUTPUT_TRANSFORM_270
        || transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 || transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
}

[[nodiscard]] RectI bufferRectToSurfaceRect(const RectI& r, std::int32_t bufW, std::int32_t bufH, std::int32_t scale,
                                            std::int32_t transform) noexcept
{
    if (r.isEmpty() || bufW <= 0 || bufH <= 0 || scale <= 0) {
        return {};
    }
    const std::int64_t x0 = std::clamp<std::int64_t>(r.x, 0, bufW);
    const std::int64_t y0 = std::clamp<std::int64_t>(r.y, 0, bufH);
    const std::int64_t x1 = std::clamp<std::int64_t>(r.right64(), 0, bufW);
    const std::int64_t y1 = std::clamp<std::int64_t>(r.bottom64(), 0, bufH);
    if (x1 <= x0 || y1 <= y0) {
        return {};
    }

    std::int64_t tx0 = x0;
    std::int64_t ty0 = y0;
    std::int64_t tx1 = x1;
    std::int64_t ty1 = y1;
    switch (transform) {
    case WL_OUTPUT_TRANSFORM_90:
        tx0 = bufH - y1;
        ty0 = x0;
        tx1 = bufH - y0;
        ty1 = x1;
        break;
    case WL_OUTPUT_TRANSFORM_180:
        tx0 = bufW - x1;
        ty0 = bufH - y1;
        tx1 = bufW - x0;
        ty1 = bufH - y0;
        break;
    case WL_OUTPUT_TRANSFORM_270:
        tx0 = y0;
        ty0 = bufW - x1;
        tx1 = y1;
        ty1 = bufW - x0;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED:
        tx0 = bufW - x1;
        tx1 = bufW - x0;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        tx0 = y0;
        ty0 = x0;
        tx1 = y1;
        ty1 = x1;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        ty0 = bufH - y1;
        ty1 = bufH - y0;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        tx0 = bufH - y1;
        ty0 = bufW - x1;
        tx1 = bufH - y0;
        ty1 = bufW - x0;
        break;
    case WL_OUTPUT_TRANSFORM_NORMAL:
    default:
        break;
    }

    const std::int64_t sx0 = tx0 / scale;
    const std::int64_t sy0 = ty0 / scale;
    const std::int64_t sx1 = (tx1 + scale - 1) / scale;
    const std::int64_t sy1 = (ty1 + scale - 1) / scale;
    return RectI{
        static_cast<std::int32_t>(sx0),
        static_cast<std::int32_t>(sy0),
        static_cast<std::int32_t>(std::max<std::int64_t>(0, sx1 - sx0)),
        static_cast<std::int32_t>(std::max<std::int64_t>(0, sy1 - sy0)),
    };
}

} // namespace

Compositor::Compositor()
{
    m_outputs.reserve(8);
    m_workspaces.reserve(8);
    m_surfaces.reserve(128);
    m_subsurfaces.reserve(64);
    m_buffers.reserve(128);
    m_frameCallbacks.reserve(128);
    m_regions.reserve(64);
    m_views.reserve(64);
}

Compositor::~Compositor()
{
    shutdown();
}

bool Compositor::init(std::unique_ptr<IBackend> backend, std::string_view preferredSocket)
{
    if (m_initialized) {
        return true;
    }
    if (!backend) {
        return false;
    }
    if (!m_display.create()) {
        return false;
    }
    wl_display* const dpy = m_display.wlDisplay();

    if (!m_input.init()) {
        shutdown();
        return false;
    }

    if (!m_shmManager.init(dpy) || !m_wlCompositor.init(*this, dpy) || !m_wlSubcompositor.init(*this, dpy)
        || !m_outputManager.init(*this, dpy) || !m_xdgShell.init(*this, dpy) || !m_xdgActivation.init(*this, dpy)
        || !m_xdgDialog.init(*this, dpy) || !m_xdgToplevelIcon.init(*this, dpy) || !m_xdgForeign.init(*this, dpy)
        || !m_wlSeat.init(*this, dpy) || !m_wlDmabuf.init(this, dpy) || !m_wlSyncObj.init(this, dpy)
        || !m_wlFifo.init(this, dpy) || !m_wlCommitTiming.init(this, dpy) || !m_wlPresentation.init(this, dpy)
        || !m_wlAlphaModifier.init(this, dpy)) {
        shutdown();
        return false;
    }
    wl_display_set_global_filter(dpy, &Compositor::filterGlobal, this);

    // Ensure at least one workspace exists before backend outputs and views attach.
    if (m_workspaces.empty()) {
        const WorkspaceId ws = createWorkspace("Workspace 1");
        m_activeWorkspace = ws;
        if (WorkspaceHot* const wh = m_workspaces.hot(ws)) {
            wh->active = true;
        }
    }

    m_backend = std::move(backend);
    if (!m_backend->start(*this)) {
        shutdown();
        return false;
    }

    if (!m_display.openSocket(preferredSocket)) {
        shutdown();
        return false;
    }

    m_initialized = true;
    return true;
}

void Compositor::shutdown()
{
    if (m_backend) {
        m_backend->stop(*this);
        m_backend.reset();
    }

    m_layoutTransactions.cancel(*this);
    m_interactiveGrab = InteractiveGrabState{};

    if (m_observer.onOutputRemoved || m_placementObserver.onOutputRemoved) {
        const std::vector<OutputId> remainingOutputs = m_outputs.ids();
        for (const OutputId oid : remainingOutputs) {
            if (m_placementObserver.onOutputRemoved) {
                m_placementObserver.onOutputRemoved(m_placementObserver.userData, oid);
            }
            if (m_observer.onOutputRemoved) {
                m_observer.onOutputRemoved(m_observer.userData, oid);
            }
        }
    }

    m_wlAlphaModifier.shutdown();
    m_wlPresentation.shutdown();
    m_wlCommitTiming.shutdown();
    m_wlFifo.shutdown();
    m_wlSyncObj.destroyGlobal();
    m_wlDmabuf.shutdown();
    m_wlSeat.destroy();
    m_xdgForeign.destroy();
    m_xdgToplevelIcon.destroy();
    m_xdgDialog.destroy();
    m_xdgActivation.destroy();
    m_xdgShell.destroy();
    m_outputManager.destroy();
    m_wlSubcompositor.destroy();
    m_wlCompositor.destroy();

    // Destroying the display invokes client resource destructors while slot maps,
    // protocol binding maps, and m_wlSyncObj's DRM fd are still alive.
    m_display.destroy();

    // Release any remaining syncobj handles before m_wlSyncObj.shutdown() closes the DRM fd.
    m_syncTimelines.forEach([this](SyncTimelineId, const SyncTimelineHot& th, const SyncTimelineCold&) {
        if (th.drmHandle != 0) {
            m_wlSyncObj.destroyDrmHandle(th.drmHandle);
        }
    });
    m_wlSyncObj.shutdown();

    m_wlSeat.clearBindings();
    m_xdgForeign.clearBindings();
    m_xdgToplevelIcon.clearBindings();
    m_xdgDialog.clearBindings();
    m_xdgActivation.clearBindings();
    m_xdgShell.clearBindings();
    m_wlSubcompositor.clearBindings();
    m_wlCompositor.clearBindings();
    m_input.shutdown();

    for (auto& [id, node] : m_bufferDestroyNodes) {
        if (node) {
            wl_list_remove(&node->listener.link);
        }
    }
    m_bufferDestroyNodes.clear();

    if (m_dmabufHooks.destroyDmabuf) {
        for (const BufferId bid : m_buffers.ids()) {
            if (const BufferHot* const bh = m_buffers.hot(bid); bh && bh->isDmabuf) {
                m_dmabufHooks.destroyDmabuf(m_dmabufHooks.userData, bid);
            }
        }
    }

    m_commitQueues.clear();
    m_pendingFrameCallbacks.clear();
    m_flushCallbacksScratch.clear();
    m_presentedFeedbacksScratch.clear();
    m_stackingOrder.clear();
    m_bufferResourceMap.clear();
    m_views.clear();
    m_xdgPopups.clear();
    m_xdgToplevels.clear();
    m_xdgSurfaces.clear();
    m_xdgPositioners.clear();
    m_regions.clear();
    m_presentationFeedbacks.clear();
    m_syncTimelines.clear();
    m_frameCallbacks.clear();
    m_buffers.clear();
    m_subsurfaces.clear();
    m_surfaces.clear();
    m_workspaces.clear();
    m_workspaceOrder.clear();
    m_activeWorkspace = {};
    m_nextWorkspaceNumber = 1;
    m_nextStableViewId = 1;
    m_outputs.clear();
    m_outputDamageRings = {};
    m_outputSchedulers = {};
    m_cursor = SoftwareCursorState{};
    m_scene.clear();
    m_frameArena.reset();
    m_usedOutputBits = 0;
    m_lastFlattenedDrawCount = 0;
    m_initialized = false;
}

OutputId Compositor::addOutput(const OutputSpec& spec)
{
    std::uint32_t bitIndex = 64;
    for (std::uint32_t i = 0; i < 64; ++i) {
        if ((m_usedOutputBits & (std::uint64_t{1} << i)) == 0) {
            bitIndex = i;
            break;
        }
    }
    if (bitIndex >= 64) {
        return {};
    }
    m_usedOutputBits |= (std::uint64_t{1} << bitIndex);

    OutputHot hot;
    hot.pixelWidth = spec.width;
    hot.pixelHeight = spec.height;
    hot.refreshMilliHz = spec.refreshMilliHz;
    hot.fractionalScale = spec.scale;
    hot.wlScale = wlScaleFromFractional(spec.scale);
    hot.logicalGeometry = RectI{
        spec.x,
        spec.y,
        logicalSizeFromPixels(spec.width, spec.scale),
        logicalSizeFromPixels(spec.height, spec.scale),
    };
    hot.bitIndex = bitIndex;
    hot.enabled = true;

    const std::string backendName = m_backend ? std::string(m_backend->name()) : std::string("headless");
    OutputCold cold;
    cold.name = spec.name;
    cold.description = "Phosphor " + backendName + " output " + spec.name;
    cold.make = "Phosphor";
    cold.model = backendName;
    cold.serial = spec.name;

    const OutputId id = m_outputs.emplace(hot, std::move(cold));
    const NodeId outNode = m_scene.createNode(NodeKind::Output, m_scene.root(), spec.name);
    m_scene.setGeometry(outNode, hot.logicalGeometry);
    m_scene.setOutput(outNode, id);
    if (OutputHot* h = m_outputs.hot(id)) {
        h->sceneNode = outNode;
    }

    m_outputDamageRings[bitIndex] = OutputDamageRing{};
    m_outputDamageRings[bitIndex].setBounds(hot.logicalGeometry);
    m_outputSchedulers[bitIndex] = OutputFrameScheduler{};
    m_outputSchedulers[bitIndex].configure(id, hot.refreshMilliHz);
    m_outputSchedulers[bitIndex].markDamage();

    if (!m_outputManager.publishOutput(id)) {
        removeOutput(id);
        return {};
    }
    if (m_observer.onOutputAdded || m_placementObserver.onOutputAdded) {
        if (const OutputHot* const oh = m_outputs.hot(id)) {
            if (const OutputCold* const oc = m_outputs.cold(id)) {
                if (m_observer.onOutputAdded) {
                    m_observer.onOutputAdded(m_observer.userData, id, *oh, *oc);
                }
                if (m_placementObserver.onOutputAdded) {
                    m_placementObserver.onOutputAdded(m_placementObserver.userData, id, *oh, *oc);
                }
            }
        }
    }
    return id;
}

bool Compositor::resizeOutput(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight, double fractionalScale)
{
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc || pixelWidth <= 0 || pixelHeight <= 0 || !std::isfinite(fractionalScale)
        || fractionalScale <= 0.0) {
        return false;
    }

    const std::int32_t logicalW = logicalSizeFromPixels(pixelWidth, fractionalScale);
    const std::int32_t logicalH = logicalSizeFromPixels(pixelHeight, fractionalScale);
    const std::int32_t wlScale = wlScaleFromFractional(fractionalScale);
    const RectI newLogical{oh->logicalGeometry.x, oh->logicalGeometry.y, logicalW, logicalH};

    if (oh->pixelWidth == pixelWidth && oh->pixelHeight == pixelHeight
        && std::abs(oh->fractionalScale - fractionalScale) < 1e-4 && oh->logicalGeometry == newLogical) {
        return true;
    }

    oh->pixelWidth = pixelWidth;
    oh->pixelHeight = pixelHeight;
    oh->fractionalScale = fractionalScale;
    oh->wlScale = wlScale;
    oh->logicalGeometry = newLogical;

    if (oh->sceneNode.isValid()) {
        m_scene.setGeometry(oh->sceneNode, newLogical);
    }
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].setBounds(newLogical);
        m_outputDamageRings[oh->bitIndex].invalidateAll();
        m_outputSchedulers[oh->bitIndex].markDamage();
    }

    m_outputManager.notifyOutputUpdated(id);
    for (const SurfaceId sid : m_surfaces.ids()) {
        const SurfaceHot* const sh = m_surfaces.hot(sid);
        if (sh && sh->committed.mapped) {
            updateSurfacePrimaryOutput(sid);
        }
    }
    if (m_observer.onOutputUpdated) {
        m_observer.onOutputUpdated(m_observer.userData, id, *oh, *oc);
    }
    if (m_placementObserver.onOutputUpdated) {
        m_placementObserver.onOutputUpdated(m_placementObserver.userData, id, *oh, *oc);
    }
    return true;
}

bool Compositor::removeOutput(OutputId id)
{
    const OutputHot* const h = m_outputs.hot(id);
    if (!h) {
        return false;
    }
    if (m_observer.onOutputRemoved) {
        m_observer.onOutputRemoved(m_observer.userData, id);
    }
    const std::uint32_t bitIndex = h->bitIndex;
    const NodeId sceneNode = h->sceneNode;
    const std::uint64_t bit = bitIndex < 64 ? (std::uint64_t{1} << bitIndex) : 0;

    // Emit wl_surface.leave to every surface currently tracking this output before
    // unpublishing the wl_output global.
    for (const SurfaceId sid : m_surfaces.ids()) {
        SurfaceHot* const sh = m_surfaces.hot(sid);
        const SurfaceCold* const sc = m_surfaces.cold(sid);
        if (!sh) {
            continue;
        }
        if (bit != 0 && (sh->committed.activeOutputsMask & bit) != 0) {
            sh->committed.activeOutputsMask &= ~bit;
            if (sc && sc->resource) {
                wl_client* const client = wl_resource_get_client(sc->resource);
                for (wl_resource* outRes : m_outputManager.outputResourcesForClient(id, client)) {
                    wl_surface_send_leave(sc->resource, outRes);
                }
            }
        }
        if (sh->committed.primaryOutput == id) {
            sh->committed.primaryOutput = {};
        }
    }

    m_outputManager.unpublishOutput(id);
    if (sceneNode.isValid()) {
        m_scene.destroyNode(sceneNode);
    }
    m_outputs.erase(id);
    if (bitIndex < 64) {
        m_outputDamageRings[bitIndex] = OutputDamageRing{};
        m_outputSchedulers[bitIndex] = OutputFrameScheduler{};
        m_usedOutputBits &= ~bit;
    }

    for (const SurfaceId sid : m_surfaces.ids()) {
        const SurfaceHot* const sh = m_surfaces.hot(sid);
        if (sh && sh->committed.mapped && !sh->committed.primaryOutput.isValid()) {
            updateSurfacePrimaryOutput(sid);
        }
    }
    const OutputId fallbackOutput = m_outputs.empty() ? OutputId{} : m_outputs.ids().front();
    for (const ViewId vid : m_views.ids()) {
        if (ViewHot* const vh = m_views.hot(vid); vh && vh->output == id) {
            vh->output = fallbackOutput;
        }
    }
    if (m_placementObserver.onOutputRemoved) {
        m_placementObserver.onOutputRemoved(m_placementObserver.userData, id);
    }
    return true;
}

SurfaceId Compositor::surfaceIdFromResource(wl_resource* resource) const noexcept
{
    return m_wlCompositor.surfaceIdFromResource(resource);
}

SurfaceId Compositor::createSurface(wl_resource* resource)
{
    SurfaceHot hot;
    hot.containerNode = m_scene.createNode(NodeKind::Layer, m_scene.root(), "surface-container");
    hot.contentNode = m_scene.createNode(NodeKind::Surface, hot.containerNode, "surface");
    m_scene.setEnabled(hot.containerNode, false);
    m_scene.setEnabled(hot.contentNode, false);

    SurfaceCold cold;
    cold.resource = resource;

    const SurfaceId id = m_surfaces.emplace(hot, std::move(cold));
    if (SurfaceHot* const h = m_surfaces.hot(id)) {
        m_scene.setSurface(h->contentNode, id);
    }
    return id;
}

void Compositor::destroySurface(SurfaceId id)
{
    SurfaceHot* const h = m_surfaces.hot(id);
    SurfaceCold* const sc = m_surfaces.cold(id);
    if (!h || !sc) {
        return;
    }

    const NodeId containerNode = h->containerNode;
    const SubsurfaceId ownSubsurface = h->subsurface;
    const XdgSurfaceId ownXdgSurface = h->xdgSurface;
    const BufferId committedBuffer = h->committed.buffer;
    if (h->committed.mapped) {
        damageGlobalRect(m_scene.globalGeometry(h->contentNode));
    }
    if (m_observer.onSurfaceDestroyed) {
        m_observer.onSurfaceDestroyed(m_observer.userData, id);
    }
    m_wlSeat.onSurfaceDestroyed(id);

    // Detach and unmap child subsurfaces before destroying this surface's containerNode.
    std::vector<SurfaceId> orphanedSubsurfaces;
    for (const SubsurfaceId subId : m_subsurfaces.ids()) {
        SubsurfaceHot* const sub = m_subsurfaces.hot(subId);
        if (!sub || sub->parentSurface != id) {
            continue;
        }
        sub->parentSurface = {};
        if (SurfaceHot* const childSurf = m_surfaces.hot(sub->surface)) {
            m_wlSeat.onSurfaceUnmapped(sub->surface);
            childSurf->committed.mapped = false;
            m_scene.setEnabled(childSurf->containerNode, false);
            m_scene.setEnabled(childSurf->contentNode, false);
            m_scene.reparent(childSurf->containerNode, m_scene.root());
            clearSurfaceOutputs(sub->surface);
            orphanedSubsurfaces.push_back(sub->surface);
        }
    }

    // Dismiss child popups attached to this xdg_surface before tearing down the container.
    if (ownXdgSurface.isValid()) {
        std::vector<XdgPopupId> childPopups;
        for (const XdgPopupId popId : m_xdgPopups.ids()) {
            const XdgPopupHot* const pop = m_xdgPopups.hot(popId);
            if (pop && pop->parentXdgSurface == ownXdgSurface) {
                childPopups.push_back(popId);
            }
        }
        for (const XdgPopupId popId : childPopups) {
            m_xdgShell.sendPopupDone(popId);
            if (XdgPopupHot* const pop = m_xdgPopups.hot(popId)) {
                pop->parentXdgSurface = {};
                if (SurfaceHot* const popSurf = m_surfaces.hot(pop->surface)) {
                    m_wlSeat.onSurfaceUnmapped(pop->surface);
                    popSurf->committed.mapped = false;
                    m_scene.setEnabled(popSurf->containerNode, false);
                    m_scene.setEnabled(popSurf->contentNode, false);
                    m_scene.reparent(popSurf->containerNode, m_scene.root());
                    clearSurfaceOutputs(pop->surface);
                }
            }
        }

        ViewId unmappedView;
        if (const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(ownXdgSurface)) {
            if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
                if (ViewHot* const vh = m_views.hot(tl->view)) {
                    if (vh->mapped) {
                        unmappedView = tl->view;
                    }
                    vh->mapped = false;
                    vh->croppedLateClient = false;
                    vh->cropExpectedSerial = 0;
                    m_scene.setClipChildren(vh->viewRootNode, false);
                    m_scene.setEnabled(vh->viewRootNode, false);
                    if (m_interactiveGrab.view == tl->view) {
                        endInteractiveGrab(/*cancelled=*/true);
                    }
                    m_layoutTransactions.onViewDestroyed(tl->view, m_commitQueues);
                }
            }
        }
        if (unmappedView.isValid()) {
            if (m_input.activeView() == unmappedView) {
                focusTopmostMappedView();
            }
            if (m_placementObserver.onViewUnmapped) {
                m_placementObserver.onViewUnmapped(m_placementObserver.userData, unmappedView);
            }
        }
    }

    if (ownSubsurface.isValid()) {
        if (SubsurfaceHot* const sub = m_subsurfaces.hot(ownSubsurface)) {
            sub->surface = {};
            sub->parentSurface = {};
        }
    }

    // Destroy uncommitted and queued frame callbacks, presentation feedbacks, and sync refs for this surface.
    m_xdgActivation.onSurfaceDestroyed(id);
    m_xdgForeign.onSurfaceDestroyed(id);
    m_wlDmabuf.onSurfaceDestroyed(id);
    m_wlSyncObj.onSurfaceDestroyed(id);
    m_wlFifo.onSurfaceDestroyed(id);
    m_wlCommitTiming.onSurfaceDestroyed(id);
    m_wlAlphaModifier.onSurfaceDestroyed(id);
    clearSyncPointRefs(sc->pending.syncPoints);
    destroyFrameCallbackList(sc->pending.frameCallbacks);
    m_wlPresentation.sendDiscarded(sc->pending.presentationFeedbacks);
    sc->pending.presentationFeedbacks.clear();
    m_wlPresentation.sendDiscarded(sc->latchedPresentationFeedbacks);
    sc->latchedPresentationFeedbacks.clear();
    auto dropped = m_commitQueues.purgeSurface(id);
    for (SurfaceStateSnapshot& snap : dropped) {
        if (snap.syncPoints.hasRelease && snap.syncPoints.releaseTimeline.isValid()) {
            m_wlSyncObj.signalReleasePointCpu(snap.syncPoints.releaseTimeline, snap.syncPoints.releasePoint);
        }
        clearSyncPointRefs(snap.syncPoints);
        destroyFrameCallbackList(snap.frameCallbacks);
        m_wlPresentation.sendDiscarded(snap.presentationFeedbacks);
        snap.presentationFeedbacks.clear();
    }

    std::vector<SyncChildLock> lockedChildren;
    lockedChildren.swap(sc->syncChildLockedCommits);

    if (committedBuffer.isValid()) {
        const bool wasHeld = h->committed.bufferHeld;
        const bool hadRel = h->committed.hasExplicitRelease;
        const SyncTimelineId relTl = h->committed.releaseTimeline;
        const std::uint64_t relPt = h->committed.releasePoint;
        h->committed.buffer = {};
        h->committed.bufferHeld = false;
        h->committed.hasExplicitRelease = false;
        h->committed.releaseTimeline = {};
        h->committed.releasePoint = 0;
        if (wasHeld) {
            releaseSurfaceBuffer(committedBuffer, hadRel, relTl, relPt);
        }
    }
    if (containerNode.isValid()) {
        m_scene.destroyNode(containerNode);
    }

    m_surfaces.erase(id);

    for (const SyncChildLock& entry : lockedChildren) {
        m_commitQueues.unlock(entry.commit);
    }
    for (const SurfaceId childSurfId : orphanedSubsurfaces) {
        unlockDesyncedDescendants(childSurfId);
    }
    if (!lockedChildren.empty() || !orphanedSubsurfaces.empty()) {
        drainCommits();
    }
}

bool Compositor::isEffectivelySynchronized(SurfaceId surface) const noexcept
{
    SurfaceId cur = surface;
    std::uint32_t depth = 0;
    while (cur.isValid() && depth < 64) {
        const SurfaceHot* const sh = m_surfaces.hot(cur);
        if (!sh || !sh->subsurface.isValid()) {
            return false;
        }
        const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface);
        if (!sub || !m_surfaces.alive(sub->parentSurface)) {
            return false;
        }
        if (sub->synchronized) {
            return true;
        }
        cur = sub->parentSurface;
        ++depth;
    }
    return false;
}

bool Compositor::isSubsurfaceAncestor(SurfaceId candidateAncestor, SurfaceId surface) const noexcept
{
    if (!candidateAncestor.isValid() || !surface.isValid()) {
        return false;
    }
    SurfaceId cur = surface;
    std::uint32_t depth = 0;
    while (cur.isValid() && depth < 64) {
        if (cur == candidateAncestor) {
            return true;
        }
        const SurfaceHot* const sh = m_surfaces.hot(cur);
        if (!sh || !sh->subsurface.isValid()) {
            return false;
        }
        const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface);
        if (!sub) {
            return false;
        }
        cur = sub->parentSurface;
        ++depth;
    }
    return false;
}

bool Compositor::isToplevelAncestor(XdgToplevelId candidateAncestor, XdgToplevelId toplevel) const noexcept
{
    if (!candidateAncestor.isValid() || !toplevel.isValid()) {
        return false;
    }
    std::array<XdgToplevelId, 64> stack{};
    std::array<XdgToplevelId, 64> visited{};
    std::size_t sp = 0;
    std::size_t visitedCount = 0;
    auto pushUnique = [&](XdgToplevelId id) -> bool {
        for (std::size_t i = 0; i < visitedCount; ++i) {
            if (visited[i] == id) {
                return true;
            }
        }
        if (visitedCount >= visited.size() || sp >= stack.size()) {
            // Fail closed on cycle/depth limit so parent assignment cannot create cycles.
            return false;
        }
        visited[visitedCount++] = id;
        stack[sp++] = id;
        return true;
    };
    (void)pushUnique(toplevel);
    std::uint32_t steps = 0;
    while (sp > 0) {
        if (steps >= 64) {
            return true;
        }
        const XdgToplevelId cur = stack[--sp];
        ++steps;
        if (cur == candidateAncestor) {
            return true;
        }
        const XdgToplevelHot* const tl = m_xdgToplevels.hot(cur);
        if (!tl) {
            continue;
        }
        if (tl->parent.isValid() && !pushUnique(tl->parent)) {
            return true;
        }
        if (tl->foreignParent.isValid() && tl->foreignParent != tl->parent && !pushUnique(tl->foreignParent)) {
            return true;
        }
    }
    return false;
}

void Compositor::setSubsurfaceSync(SubsurfaceId id, bool synchronized)
{
    SubsurfaceHot* const sub = m_subsurfaces.hot(id);
    if (!sub) {
        return;
    }
    const SurfaceId surfId = sub->surface;
    const SurfaceId parentId = sub->parentSurface;
    const bool wasEffective = isEffectivelySynchronized(surfId);
    sub->synchronized = synchronized;
    const bool isEffective = isEffectivelySynchronized(surfId);

    if (wasEffective && !isEffective) {
        unlockDesyncedSubtree(surfId, parentId);
        drainCommits();
    }
}

void Compositor::unlockSyncCommitsForChild(SurfaceId parentSurface, SurfaceId childSurface)
{
    SurfaceCold* const parentCold = m_surfaces.cold(parentSurface);
    if (!parentCold || parentCold->syncChildLockedCommits.empty()) {
        return;
    }
    std::vector<CommitId> toUnlock;
    auto& locks = parentCold->syncChildLockedCommits;
    locks.erase(std::remove_if(locks.begin(), locks.end(),
                               [&](const SyncChildLock& entry) {
                                   if (entry.childSurface == childSurface) {
                                       toUnlock.push_back(entry.commit);
                                       return true;
                                   }
                                   return false;
                               }),
                locks.end());
    for (const CommitId cid : toUnlock) {
        m_commitQueues.unlock(cid);
    }
}

void Compositor::unlockDesyncedDescendants(SurfaceId parentSurface)
{
    std::vector<SurfaceId> stack;
    stack.push_back(parentSurface);
    std::uint32_t visited = 0;
    while (!stack.empty() && visited < 256) {
        const SurfaceId cur = stack.back();
        stack.pop_back();
        ++visited;

        for (const SubsurfaceId childSubId : m_subsurfaces.ids()) {
            const SubsurfaceHot* const childSub = m_subsurfaces.hot(childSubId);
            if (!childSub || childSub->parentSurface != cur) {
                continue;
            }
            if (!childSub->synchronized && !isEffectivelySynchronized(childSub->surface)) {
                unlockSyncCommitsForChild(cur, childSub->surface);
                stack.push_back(childSub->surface);
            }
        }
    }
}

void Compositor::unlockDesyncedSubtree(SurfaceId surfaceId, SurfaceId parentSurface)
{
    unlockSyncCommitsForChild(parentSurface, surfaceId);
    unlockDesyncedDescendants(surfaceId);
}

bool Compositor::commitSurface(SurfaceId id)
{
    SurfaceHot* const sh = m_surfaces.hot(id);
    SurfaceCold* const sc = m_surfaces.cold(id);
    if (!sh || !sc) {
        return false;
    }

    SurfaceStateSnapshot snap = std::move(sc->pending);
    sc->pending = SurfaceStateSnapshot{};

    const bool hasNonNullBuffer = snap.bufferAttached && snap.buffer.isValid();
    bool isDmabufBuffer = false;
    if (hasNonNullBuffer) {
        if (const BufferHot* const bh = m_buffers.hot(snap.buffer)) {
            isDmabufBuffer = bh->isDmabuf;
        }
    }
    if (!m_wlSyncObj.validateCommit(id, hasNonNullBuffer, isDmabufBuffer, snap.syncPoints)) {
        clearSyncPointRefs(snap.syncPoints);
        destroyFrameCallbackList(snap.frameCallbacks);
        m_wlPresentation.sendDiscarded(snap.presentationFeedbacks);
        return false;
    }

    const BufferId attachedBuf = hasNonNullBuffer ? snap.buffer : BufferId{};
    const SyncPointSnapshot syncPoints = snap.syncPoints;
    const bool hasFifoSet = snap.fifoSetBarrier;
    const bool wantFifoWait = snap.fifoWaitBarrier;
    const bool hasCommitTs = snap.hasCommitTimestamp;
    const std::uint64_t targetTimeNs = snap.commitTargetTimeNs;
    const bool hasAckedConfigure = snap.xdgState.hasAckedSerial;
    const std::uint32_t ackedConfigureSerial = snap.xdgState.ackedSerial;

    const bool syncLocked = isEffectivelySynchronized(id);
    const std::uint32_t initialLocks = syncLocked ? 1u : 0u;
    const CommitId commitId = m_commitQueues.enqueue(id, std::move(snap), initialLocks);
    if (!commitId.isValid()) {
        clearSyncPointRefs(snap.syncPoints);
        destroyFrameCallbackList(snap.frameCallbacks);
        m_wlPresentation.sendDiscarded(snap.presentationFeedbacks);
        if (sc->resource) {
            wl_client_post_no_memory(wl_resource_get_client(sc->resource));
        }
        return false;
    }

    if (syncLocked) {
        if (const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface)) {
            if (SurfaceCold* const parentCold = m_surfaces.cold(sub->parentSurface)) {
                parentCold->syncChildLockedCommits.push_back(SyncChildLock{id, commitId});
            }
        }
    }

    if (attachedBuf.isValid()) {
        m_wlSyncObj.armAcquireWaiter(id, commitId, attachedBuf, syncPoints);
    }
    if (hasFifoSet || wantFifoWait) {
        m_wlFifo.onCommitEnqueued(id, commitId, hasFifoSet, wantFifoWait);
    }
    if (hasCommitTs) {
        m_wlCommitTiming.gateCommit(id, commitId, targetTimeNs, currentMonotonicNs());
    }
    if (hasAckedConfigure) {
        (void)m_layoutTransactions.onSurfaceCommitQueued(id, ackedConfigureSerial, commitId, m_commitQueues);
        (void)m_layoutTransactions.tryComplete(*this, currentMonotonicNs());
    }

    drainCommits();
    return true;
}

void Compositor::applyCommitsForSurface(SurfaceId surfaceId)
{
    m_commitQueues.drainReadyForSurface(surfaceId, [this](SurfaceId sid, SurfaceStateSnapshot&& ready) {
        applyCommittedSnapshot(sid, std::move(ready));
    });
}

void Compositor::drainCommits()
{
    m_commitQueues.drainReady([this](SurfaceId sid, SurfaceStateSnapshot&& ready) {
        applyCommittedSnapshot(sid, std::move(ready));
    });
}

void Compositor::unlockSynchronizedChildren(SurfaceId parentSurface)
{
    SurfaceCold* const parentCold = m_surfaces.cold(parentSurface);
    if (!parentCold || parentCold->syncChildLockedCommits.empty()) {
        return;
    }
    std::vector<SyncChildLock> locked;
    locked.swap(parentCold->syncChildLockedCommits);
    for (const SyncChildLock& entry : locked) {
        m_commitQueues.unlock(entry.commit);
    }
}

void Compositor::applyCommittedSnapshot(SurfaceId surfaceId, SurfaceStateSnapshot&& snapshot)
{
    m_wlFifo.onCommitApplied(surfaceId, snapshot.fifoSetBarrier);

    // Acquire point has already signaled by the time this commit is applied.
    if (snapshot.syncPoints.hasAcquire && snapshot.syncPoints.acquireTimeline.isValid()) {
        unrefSyncTimeline(snapshot.syncPoints.acquireTimeline);
        snapshot.syncPoints.acquireTimeline = {};
        snapshot.syncPoints.hasAcquire = false;
    }

    auto discardUnsignaledRelease = [&]() {
        if (snapshot.syncPoints.hasRelease && snapshot.syncPoints.releaseTimeline.isValid()) {
            m_wlSyncObj.signalReleasePointCpu(snapshot.syncPoints.releaseTimeline, snapshot.syncPoints.releasePoint);
        }
        clearSyncPointRefs(snapshot.syncPoints);
    };

    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    if (!sh || !sc) {
        discardUnsignaledRelease();
        destroyFrameCallbackList(snapshot.frameCallbacks);
        m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
        return;
    }

    if (snapshot.scaleChanged) {
        sh->committed.bufferScale = std::max<std::int32_t>(1, snapshot.bufferScale);
    }
    if (snapshot.transformChanged) {
        sh->committed.bufferTransform = snapshot.bufferTransform;
    }
    if (snapshot.alphaMultiplierChanged) {
        sh->committed.alphaMultiplier = std::clamp(snapshot.alphaMultiplier, 0.0f, 1.0f);
        m_scene.setOpacity(sh->contentNode, sh->committed.alphaMultiplier);
    }

    // Process xdg_surface ack_configure before validating buffer attachment so
    // ack_configure + attach + commit in the same commit is valid.
    XdgSurfaceHot* const xdg = sh->xdgSurface.isValid() ? m_xdgSurfaces.hot(sh->xdgSurface) : nullptr;
    XdgSurfaceCold* const xdgc = sh->xdgSurface.isValid() ? m_xdgSurfaces.cold(sh->xdgSurface) : nullptr;
    if (xdg && snapshot.xdgState.hasAckedSerial) {
        xdg->lastAckedSerial = snapshot.xdgState.ackedSerial;
        sh->committed.lastAckedConfigureSerial = snapshot.xdgState.ackedSerial;
        xdg->configured = true;
        if (xdg->popup.isValid()) {
            if (XdgPopupHot* const pop = m_xdgPopups.hot(xdg->popup)) {
                if (pop->hasPendingGeometry
                    && static_cast<std::int32_t>(snapshot.xdgState.ackedSerial - pop->pendingGeometrySerial) >= 0) {
                    pop->geometry = pop->pendingGeometry;
                    pop->hasPendingGeometry = false;
                    m_scene.setPosition(sh->containerNode, pop->geometry.x, pop->geometry.y);
                }
            }
        }
    }

    if (xdg && snapshot.bufferAttached && snapshot.buffer.isValid() && !xdg->configured) {
        discardUnsignaledRelease();
        destroyFrameCallbackList(snapshot.frameCallbacks);
        m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
        if (xdgc && xdgc->resource) {
            wl_resource_post_error(xdgc->resource, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                                   "buffer attached before xdg_surface configure was acknowledged");
        }
        return;
    }

    const bool wasMapped = sh->committed.mapped;
    const RectI oldGlobalRect = wasMapped ? m_scene.globalGeometry(sh->contentNode) : RectI{};
    const std::int32_t oldBufW = sh->committed.bufferWidth;
    const std::int32_t oldBufH = sh->committed.bufferHeight;

    const bool isNullBufferUnmap = snapshot.bufferAttached && !snapshot.buffer.isValid();
    if (snapshot.bufferAttached) {
        const BufferId oldBuffer = sh->committed.buffer;
        const bool hadHold = sh->committed.bufferHeld;
        const bool oldHasRel = sh->committed.hasExplicitRelease;
        const SyncTimelineId oldRelTl = sh->committed.releaseTimeline;
        const std::uint64_t oldRelPt = sh->committed.releasePoint;

        sh->committed.buffer = {};
        sh->committed.bufferHeld = false;
        sh->committed.hasExplicitRelease = false;
        sh->committed.releaseTimeline = {};
        sh->committed.releasePoint = 0;

        // Acquire new buffer hold BEFORE releasing oldBuffer so committing the
        // same buffer twice before upload transitions busyCount 1 -> 2 -> 1
        // without emitting a premature wl_buffer.release.
        if (snapshot.buffer.isValid()) {
            if (BufferHot* const newBh = m_buffers.hot(snapshot.buffer)) {
                ++newBh->busyCount;
                sh->committed.buffer = snapshot.buffer;
                sh->committed.bufferHeld = true;
                sh->committed.isShm = newBh->isShm;
                sh->committed.shmFormat = newBh->shmFormat;
                sh->committed.isDmabuf = newBh->isDmabuf;
                sh->committed.drmFormat = newBh->drmFormat;
                sh->committed.dmabufFlags = newBh->dmabufFlags;
                if (snapshot.syncPoints.hasRelease) {
                    sh->committed.hasExplicitRelease = true;
                    sh->committed.releaseTimeline = snapshot.syncPoints.releaseTimeline;
                    sh->committed.releasePoint = snapshot.syncPoints.releasePoint;
                    snapshot.syncPoints.hasRelease = false;
                    snapshot.syncPoints.releaseTimeline = {};
                    snapshot.syncPoints.releasePoint = 0;
                }
            } else {
                // Buffer was already destroyed before this queued commit applied.
                discardUnsignaledRelease();
            }
        } else {
            discardUnsignaledRelease();
        }
        if (hadHold && oldBuffer.isValid()) {
            releaseSurfaceBuffer(oldBuffer, oldHasRel, oldRelTl, oldRelPt);
        } else if (oldHasRel && oldRelTl.isValid()) {
            m_wlSyncObj.signalReleasePointCpu(oldRelTl, oldRelPt);
            unrefSyncTimeline(oldRelTl);
        }
        if (isNullBufferUnmap) {
            sh->committed.bufferWidth = 0;
            sh->committed.bufferHeight = 0;
            sh->committed.surfaceWidth = 0;
            sh->committed.surfaceHeight = 0;
            sh->committed.isShm = false;
            sh->committed.shmFormat = 0;
            sh->committed.isDmabuf = false;
            sh->committed.drmFormat = 0;
            sh->committed.dmabufFlags = 0;
            sh->committed.fifoBarrierActive = false;
            sh->committed.mapped = false;
            sh->committed.shmUploadNeeded = false;
            sc->committedRegions.pendingUploadDamage.clear();
            m_scene.setSize(sh->contentNode, 0, 0);
            m_scene.setEnabled(sh->containerNode, false);
            m_scene.setEnabled(sh->contentNode, false);
            clearSurfaceOutputs(surfaceId);

            // Attaching a null buffer resets an xdg_surface so the next empty commit
            // starts a fresh initial configure sequence.
            if (xdg) {
                xdg->configured = false;
                xdg->initialConfigureSent = false;
                if (xdgc) {
                    xdgc->pendingConfigureSerials.clear();
                }
            }
        }
    } else if (snapshot.syncPoints.hasRelease) {
        discardUnsignaledRelease();
    }

    if (!isNullBufferUnmap && (snapshot.bufferAttached || snapshot.scaleChanged || snapshot.transformChanged)) {
        std::int32_t bufW = 0;
        std::int32_t bufH = 0;
        bool hasBufferDims = false;
        const BufferHot* bh = sh->committed.buffer.isValid() ? m_buffers.hot(sh->committed.buffer) : nullptr;
        if (bh) {
            bufW = bh->width;
            bufH = bh->height;
            hasBufferDims = true;
        } else if (!snapshot.bufferAttached && sh->committed.mapped && sh->committed.bufferWidth > 0
                   && sh->committed.bufferHeight > 0) {
            // Released SHM buffer may already have been destroyed while the surface stays mapped.
            bufW = sh->committed.bufferWidth;
            bufH = sh->committed.bufferHeight;
            hasBufferDims = true;
        }

        if (hasBufferDims) {
            const std::int32_t scale = std::max<std::int32_t>(1, sh->committed.bufferScale);
            if ((bufW % scale) != 0 || (bufH % scale) != 0) {
                destroyFrameCallbackList(snapshot.frameCallbacks);
                m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
                if (sc->resource) {
                    wl_resource_post_error(sc->resource, WL_SURFACE_ERROR_INVALID_SIZE,
                                           "buffer dimensions must be a multiple of buffer scale");
                }
                return;
            }
            std::int32_t surfW = std::max<std::int32_t>(1, bufW / scale);
            std::int32_t surfH = std::max<std::int32_t>(1, bufH / scale);
            if (isRotated90Or270(sh->committed.bufferTransform)) {
                std::swap(surfW, surfH);
            }
            sh->committed.bufferWidth = bufW;
            sh->committed.bufferHeight = bufH;
            sh->committed.surfaceWidth = surfW;
            sh->committed.surfaceHeight = surfH;
            sh->committed.mapped = true;
            m_scene.setSize(sh->contentNode, surfW, surfH);

            if (bh && bh->isDmabuf && snapshot.bufferAttached) {
                ++sh->committed.contentSerial;
                sh->committed.shmUploadNeeded = false;
                sc->committedRegions.pendingUploadDamage.clear();
            } else if (bh && bh->isShm && snapshot.bufferAttached) {
                sh->committed.shmUploadNeeded = true;
                ++sh->committed.contentSerial;
                const RectI fullBuf{0, 0, bufW, bufH};
                if (!wasMapped || oldBufW != bufW || oldBufH != bufH) {
                    sc->committedRegions.pendingUploadDamage.clear();
                    sc->committedRegions.pendingUploadDamage.add(fullBuf);
                } else {
                    bool anyDamage = false;
                    if (!snapshot.bufferDamage.isEmpty()) {
                        anyDamage = true;
                        for (const RectI& r : snapshot.bufferDamage.rects()) {
                            const RectI clipped = r.intersected(fullBuf);
                            if (!clipped.isEmpty()) {
                                sc->committedRegions.pendingUploadDamage.add(clipped);
                            }
                        }
                    }
                    if (!snapshot.surfaceDamage.isEmpty()) {
                        anyDamage = true;
                        if (sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_NORMAL) {
                            const std::int64_t scale64 = scale;
                            for (const RectI& r : snapshot.surfaceDamage.rects()) {
                                const RectI scaled = RectI::fromEdges(static_cast<std::int64_t>(r.x) * scale64,
                                                                      static_cast<std::int64_t>(r.y) * scale64,
                                                                      r.right64() * scale64, r.bottom64() * scale64);
                                const RectI clipped = scaled.intersected(fullBuf);
                                if (!clipped.isEmpty()) {
                                    sc->committedRegions.pendingUploadDamage.add(clipped);
                                }
                            }
                        } else {
                            sc->committedRegions.pendingUploadDamage.add(fullBuf);
                        }
                    }
                    if (!anyDamage && sh->committed.contentSerial == 1) {
                        sc->committedRegions.pendingUploadDamage.add(fullBuf);
                    }
                }
            }
        }
    }

    if (snapshot.opaqueRegionChanged) {
        sc->committedRegions.opaqueRegion = std::move(snapshot.opaqueRegion);
    }
    if (snapshot.inputRegionChanged) {
        sh->committed.hasInputRegion = snapshot.hasInputRegion;
        sc->committedRegions.inputRegion = std::move(snapshot.inputRegion);
    }
    if (!snapshot.surfaceDamage.isEmpty()) {
        sc->committedRegions.accumulatedDamage.unite(snapshot.surfaceDamage);
    }
    if (!snapshot.bufferDamage.isEmpty() && sh->committed.bufferWidth > 0 && sh->committed.bufferHeight > 0) {
        for (const RectI& r : snapshot.bufferDamage.rects()) {
            const RectI transformed = bufferRectToSurfaceRect(r, sh->committed.bufferWidth, sh->committed.bufferHeight,
                                                              sh->committed.bufferScale, sh->committed.bufferTransform);
            if (!transformed.isEmpty()) {
                sc->committedRegions.accumulatedDamage.add(transformed);
            }
        }
    }

    for (const FrameCallbackId cbId : snapshot.frameCallbacks) {
        if (cbId.isValid()) {
            m_pendingFrameCallbacks.push_back(cbId);
        }
    }

    // Any previous commit's presentation feedbacks that were never presented are
    // superseded by this newly applied content update.
    if (!sc->latchedPresentationFeedbacks.empty()) {
        m_wlPresentation.sendDiscarded(sc->latchedPresentationFeedbacks);
        sc->latchedPresentationFeedbacks.clear();
    }
    sc->latchedPresentationFeedbacks = std::move(snapshot.presentationFeedbacks);

    if (snapshot.fifoSetBarrier && !isNullBufferUnmap) {
        sh->committed.fifoBarrierActive = true;
    }

    // Apply synced subsurface z-order ops queued on this parent surface.
    for (const SubsurfaceOrderOp& op : snapshot.subsurfaceOrderOps) {
        const SubsurfaceHot* const sub = m_subsurfaces.hot(op.subsurface);
        if (!sub || sub->parentSurface != surfaceId) {
            continue;
        }
        const SurfaceHot* const subSurf = m_surfaces.hot(sub->surface);
        const SurfaceHot* const sibSurf = m_surfaces.hot(op.sibling);
        if (!subSurf || !sibSurf) {
            continue;
        }
        NodeId targetNode;
        if (op.sibling == surfaceId) {
            targetNode = sh->contentNode;
        } else {
            const SubsurfaceHot* const sibSub = m_subsurfaces.hot(sibSurf->subsurface);
            if (!sibSub || sibSub->parentSurface != surfaceId) {
                continue;
            }
            targetNode = sibSurf->containerNode;
        }
        if (op.kind == SubsurfaceOrderOp::Kind::PlaceAbove) {
            m_scene.placeAfter(subSurf->containerNode, targetNode);
        } else {
            m_scene.placeBefore(subSurf->containerNode, targetNode);
        }
    }

    // Apply synced subsurface position updates captured at this parent commit.
    for (const SubsurfacePositionOp& op : snapshot.subsurfacePositionOps) {
        SubsurfaceHot* const sub = m_subsurfaces.hot(op.subsurface);
        if (!sub || sub->parentSurface != surfaceId) {
            continue;
        }
        sub->x = op.x;
        sub->y = op.y;
        if (const SurfaceHot* const childSurf = m_surfaces.hot(sub->surface)) {
            m_scene.setPosition(childSurf->containerNode, op.x, op.y);
        }
    }

    // Apply synced xdg_surface / xdg_toplevel / xdg_popup extension state.
    if (xdg) {
        if (snapshot.xdgState.hasWindowGeometry) {
            xdg->windowGeometry = snapshot.xdgState.windowGeometry;
            sh->committed.windowGeometry = snapshot.xdgState.windowGeometry;
        }
        if (xdg->toplevel.isValid()) {
            if (XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
                if (snapshot.xdgState.hasMinSize) {
                    tl->minWidth = snapshot.xdgState.minWidth;
                    tl->minHeight = snapshot.xdgState.minHeight;
                }
                if (snapshot.xdgState.hasMaxSize) {
                    tl->maxWidth = snapshot.xdgState.maxWidth;
                    tl->maxHeight = snapshot.xdgState.maxHeight;
                }
                if ((tl->maxWidth > 0 && tl->minWidth > tl->maxWidth)
                    || (tl->maxHeight > 0 && tl->minHeight > tl->maxHeight)) {
                    if (const XdgToplevelCold* const tlc = m_xdgToplevels.cold(xdg->toplevel)) {
                        if (tlc->resource) {
                            wl_resource_post_error(tlc->resource, XDG_TOPLEVEL_ERROR_INVALID_SIZE,
                                                   "min size cannot exceed max size");
                            return;
                        }
                    }
                }
                if (snapshot.xdgState.hasIcon) {
                    setToplevelIcon(xdg->toplevel, std::move(snapshot.xdgState.icon));
                }
            }
        }

        // Send initial preferred output hints and initial configure on the first empty commit after role creation.
        if (!xdg->initialConfigureSent && !sh->committed.mapped && !isNullBufferUnmap) {
            if (!m_outputs.empty()) {
                sendPreferredOutputHints(surfaceId, m_outputs.ids().front());
            }
            if (xdg->toplevel.isValid()) {
                m_xdgShell.sendToplevelConfigure(xdg->toplevel, 0, 0);
                xdg->initialConfigureSent = true;
            } else if (xdg->popup.isValid()) {
                if (const XdgPopupHot* const pop = m_xdgPopups.hot(xdg->popup)) {
                    m_xdgShell.sendPopupConfigure(xdg->popup, pop->geometry.x, pop->geometry.y, pop->geometry.width,
                                                  pop->geometry.height);
                    xdg->initialConfigureSent = true;
                }
            }
        }
    }

    bool hasLiveMappableRole = (sh->role != SurfaceRole::None);
    if (sh->role == SurfaceRole::Subsurface) {
        const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface);
        hasLiveMappableRole = (sub != nullptr && sub->parentSurface.isValid() && m_surfaces.alive(sub->parentSurface));
    }
    const bool isCursorRole = (sh->role == SurfaceRole::Cursor);
    const bool contentVisible = sh->committed.mapped && hasLiveMappableRole && (!xdg || xdg->configured);
    const bool sceneVisible = contentVisible && !isCursorRole;
    m_scene.setEnabled(sh->containerNode, sceneVisible);
    m_scene.setEnabled(sh->contentNode, sceneVisible);

    if (xdg && xdg->toplevel.isValid()) {
        if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
            if (ViewHot* const vh = m_views.hot(tl->view)) {
                const bool viewWasMapped = vh->mapped;
                const RectI prevGeom = vh->geometry;
                vh->mapped = contentVisible;
                if (contentVisible) {
                    if (vh->croppedLateClient) {
                        const bool ackReached = snapshot.xdgState.hasAckedSerial
                            && static_cast<std::int32_t>(snapshot.xdgState.ackedSerial - vh->cropExpectedSerial) >= 0;
                        const bool syntheticFits = vh->cropExpectedSerial == 0
                            && sh->committed.surfaceWidth <= vh->geometry.width
                            && sh->committed.surfaceHeight <= vh->geometry.height;
                        if (ackReached || syntheticFits) {
                            vh->croppedLateClient = false;
                            vh->cropExpectedSerial = 0;
                            m_scene.setClipChildren(vh->viewRootNode, false);
                            vh->geometry.width = sh->committed.surfaceWidth;
                            vh->geometry.height = sh->committed.surfaceHeight;
                            m_scene.setSize(vh->viewRootNode, vh->geometry.width, vh->geometry.height);
                        }
                    } else {
                        vh->geometry.width = sh->committed.surfaceWidth;
                        vh->geometry.height = sh->committed.surfaceHeight;
                        m_scene.setSize(vh->viewRootNode, vh->geometry.width, vh->geometry.height);
                    }
                } else {
                    vh->croppedLateClient = false;
                    vh->cropExpectedSerial = 0;
                    m_scene.setClipChildren(vh->viewRootNode, false);
                    if (m_interactiveGrab.view == tl->view) {
                        endInteractiveGrab(/*cancelled=*/true);
                    }
                    m_layoutTransactions.onViewDestroyed(tl->view, m_commitQueues);
                }
                syncViewVisibility(tl->view);
                if (contentVisible && !viewWasMapped) {
                    if (!m_input.activeView().isValid()) {
                        focusView(tl->view);
                    }
                    if (m_placementObserver.onViewMapped) {
                        m_placementObserver.onViewMapped(m_placementObserver.userData, tl->view);
                    }
                } else if (!contentVisible && viewWasMapped) {
                    if (m_input.activeView() == tl->view) {
                        focusTopmostMappedView();
                    }
                    if (m_placementObserver.onViewUnmapped) {
                        m_placementObserver.onViewUnmapped(m_placementObserver.userData, tl->view);
                    }
                } else if (contentVisible && vh->geometry != prevGeom) {
                    if (m_placementObserver.onViewGeometryChanged) {
                        m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, tl->view, vh->geometry);
                    }
                }
            }
        }
    }

    if (contentVisible) {
        if (isCursorRole) {
            sc->committedRegions.accumulatedDamage.clear();
            syncSoftwareCursorPosition();
            if (m_cursor.visible && m_cursor.surface == surfaceId && m_cursor.width > 0 && m_cursor.height > 0) {
                damageGlobalRect(RectI{m_cursor.logicalX - m_cursor.hotspotX, m_cursor.logicalY - m_cursor.hotspotY,
                                       m_cursor.width, m_cursor.height});
            }
        } else {
            const RectI newGlobalRect = m_scene.globalGeometry(sh->contentNode);
            if (!wasMapped || oldGlobalRect != newGlobalRect || snapshot.scaleChanged || snapshot.transformChanged
                || snapshot.opaqueRegionChanged || snapshot.alphaMultiplierChanged) {
                if (!oldGlobalRect.isEmpty()) {
                    damageGlobalRect(oldGlobalRect);
                }
                if (!newGlobalRect.isEmpty()) {
                    damageGlobalRect(newGlobalRect);
                }
                sc->committedRegions.accumulatedDamage.clear();
            } else if (!sc->committedRegions.accumulatedDamage.isEmpty()) {
                for (const RectI& r : sc->committedRegions.accumulatedDamage.rects()) {
                    const RectI globalDmg = r.translated(newGlobalRect.x, newGlobalRect.y).intersected(newGlobalRect);
                    if (!globalDmg.isEmpty()) {
                        damageGlobalRect(globalDmg);
                    }
                }
                sc->committedRegions.accumulatedDamage.clear();
            }
            if (!wasMapped) {
                updateSurfacePrimaryOutput(surfaceId);
            }
        }
    } else {
        if (wasMapped) {
            m_wlSeat.onSurfaceUnmapped(surfaceId);
        }
        if (!sc->latchedPresentationFeedbacks.empty()) {
            m_wlPresentation.sendDiscarded(sc->latchedPresentationFeedbacks);
            sc->latchedPresentationFeedbacks.clear();
        }
        if (isCursorRole) {
            if (m_cursor.visible && m_cursor.surface == surfaceId && m_cursor.width > 0 && m_cursor.height > 0) {
                damageGlobalRect(RectI{m_cursor.logicalX - m_cursor.hotspotX, m_cursor.logicalY - m_cursor.hotspotY,
                                       m_cursor.width, m_cursor.height});
            }
        } else if (!oldGlobalRect.isEmpty()) {
            damageGlobalRect(oldGlobalRect);
        }
        if (isNullBufferUnmap) {
            sc->committedRegions.accumulatedDamage.clear();
        }
        clearSurfaceOutputs(surfaceId);
    }

    // Apply double-buffered pointer constraint region/hint committed with this surface.
    m_wlSeat.onSurfaceCommitted(surfaceId);

    // Unlock any synchronized child subsurface commits gated on this parent commit.
    unlockSynchronizedChildren(surfaceId);

    // If no FIFO barrier is active (normal commit without set_barrier, or null-buffer unmap),
    // unlock the next queued wait_barrier commit without re-entering drainReady().
    m_wlFifo.unlockNextBlockedIfBarrierClear(surfaceId);
}

void Compositor::sendPreferredOutputHints(SurfaceId surfaceId, OutputId outputId)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    const SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!sh || !sc || !sc->resource || !oh) {
        return;
    }
    const int surfaceVersion = wl_resource_get_version(sc->resource);
    if (surfaceVersion >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
        && sh->committed.lastSentPreferredScale != oh->wlScale) {
        sh->committed.lastSentPreferredScale = oh->wlScale;
        wl_surface_send_preferred_buffer_scale(sc->resource, oh->wlScale);
    }
    if (surfaceVersion >= WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION
        && sh->committed.lastSentPreferredTransform != oh->transform) {
        sh->committed.lastSentPreferredTransform = oh->transform;
        wl_surface_send_preferred_buffer_transform(sc->resource, static_cast<std::uint32_t>(oh->transform));
    }
}

void Compositor::clearSurfaceOutputs(SurfaceId surfaceId)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    const SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    if (!sh) {
        return;
    }
    const std::uint64_t oldMask = sh->committed.activeOutputsMask;
    sh->committed.activeOutputsMask = 0;
    sh->committed.primaryOutput = {};
    if (oldMask == 0 || !sc || !sc->resource) {
        return;
    }

    wl_client* const client = wl_resource_get_client(sc->resource);
    for (const OutputId outId : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(outId);
        if (!oh || oh->bitIndex >= 64) {
            continue;
        }
        if ((oldMask & (std::uint64_t{1} << oh->bitIndex)) != 0) {
            for (wl_resource* outRes : m_outputManager.outputResourcesForClient(outId, client)) {
                wl_surface_send_leave(sc->resource, outRes);
            }
        }
    }
}

void Compositor::updateSurfacePrimaryOutput(SurfaceId surfaceId)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    const SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    if (!sh || !sc || !sc->resource) {
        return;
    }
    if (!sh->committed.mapped) {
        clearSurfaceOutputs(surfaceId);
        return;
    }

    const RectI surfRect = m_scene.globalGeometry(sh->contentNode);
    const auto& outIds = m_outputs.ids();

    std::int64_t totalOverlap = 0;
    for (const OutputId outId : outIds) {
        const OutputHot* const oh = m_outputs.hot(outId);
        if (!oh || !oh->enabled || oh->bitIndex >= 64) {
            continue;
        }
        const RectI overlap = surfRect.intersected(oh->logicalGeometry);
        totalOverlap += static_cast<std::int64_t>(overlap.width) * static_cast<std::int64_t>(overlap.height);
    }

    std::uint64_t newMask = 0;
    OutputId bestOutput;
    std::int64_t bestArea = 0;

    if (totalOverlap > 0) {
        for (const OutputId outId : outIds) {
            const OutputHot* const oh = m_outputs.hot(outId);
            if (!oh || !oh->enabled || oh->bitIndex >= 64) {
                continue;
            }
            const RectI overlap = surfRect.intersected(oh->logicalGeometry);
            const std::int64_t area =
                static_cast<std::int64_t>(overlap.width) * static_cast<std::int64_t>(overlap.height);
            if (area > 0 && area * 10 > totalOverlap) {
                newMask |= (std::uint64_t{1} << oh->bitIndex);
                if (area > bestArea) {
                    bestArea = area;
                    bestOutput = outId;
                }
            }
        }
        if (!bestOutput.isValid()) {
            for (const OutputId outId : outIds) {
                const OutputHot* const oh = m_outputs.hot(outId);
                if (!oh || !oh->enabled || oh->bitIndex >= 64) {
                    continue;
                }
                const RectI overlap = surfRect.intersected(oh->logicalGeometry);
                const std::int64_t area =
                    static_cast<std::int64_t>(overlap.width) * static_cast<std::int64_t>(overlap.height);
                if (area > bestArea) {
                    bestArea = area;
                    bestOutput = outId;
                    newMask = (std::uint64_t{1} << oh->bitIndex);
                }
            }
        }
    }

    const std::uint64_t oldMask = sh->committed.activeOutputsMask;
    sh->committed.activeOutputsMask = newMask;
    sh->committed.primaryOutput = bestOutput;

    if (bestOutput.isValid()) {
        sendPreferredOutputHints(surfaceId, bestOutput);
    }

    if (oldMask != newMask) {
        wl_client* const client = wl_resource_get_client(sc->resource);
        for (const OutputId outId : outIds) {
            const OutputHot* const oh = m_outputs.hot(outId);
            if (!oh || oh->bitIndex >= 64) {
                continue;
            }
            const std::uint64_t bit = std::uint64_t{1} << oh->bitIndex;
            const bool had = (oldMask & bit) != 0;
            const bool has = (newMask & bit) != 0;
            if (had == has) {
                continue;
            }
            for (wl_resource* outRes : m_outputManager.outputResourcesForClient(outId, client)) {
                if (has) {
                    wl_surface_send_enter(sc->resource, outRes);
                } else {
                    wl_surface_send_leave(sc->resource, outRes);
                }
            }
        }
    }
}

void Compositor::releaseSurfaceBuffer(BufferId bufferId, bool hasExplicitRelease, SyncTimelineId releaseTimeline,
                                      std::uint64_t releasePoint)
{
    const SyncTimelineId relTl = hasExplicitRelease ? releaseTimeline : SyncTimelineId{};
    const std::uint64_t relPt = hasExplicitRelease ? releasePoint : 0;

    BufferHot* const bh = m_buffers.hot(bufferId);
    if (!bh || bh->busyCount == 0) {
        if (relTl.isValid()) {
            m_wlSyncObj.signalReleasePointCpu(relTl, relPt);
            unrefSyncTimeline(relTl);
        }
        return;
    }
    --bh->busyCount;
    const bool stillHeld = (bh->busyCount > 0);

    if (bh->isDmabuf) {
        if (!stillHeld || relTl.isValid()) {
            if (m_dmabufHooks.queueDmabufRelease
                && m_dmabufHooks.queueDmabufRelease(m_dmabufHooks.userData, bufferId, relTl, relPt,
                                                    /*releaseOwnership=*/!stillHeld)) {
                ++bh->pendingAsyncReleases;
                return;
            }
            // Buffer was never sampled by the GPU: signal explicit release on CPU immediately.
            if (relTl.isValid()) {
                m_wlSyncObj.signalReleasePointCpu(relTl, relPt);
                unrefSyncTimeline(relTl);
            }
        }
        if (stillHeld) {
            return;
        }
    } else {
        if (relTl.isValid()) {
            m_wlSyncObj.signalReleasePointCpu(relTl, relPt);
            unrefSyncTimeline(relTl);
        }
        if (stillHeld) {
            return;
        }
    }

    if (bh->pendingAsyncReleases == 0) {
        if (bh->clientDestroyed) {
            finalizeDestroyedBuffer(bufferId);
        } else if (const BufferCold* const bc = m_buffers.cold(bufferId); bc && bc->resource) {
            wl_buffer_send_release(bc->resource);
        }
    }
}

void Compositor::completeDmabufRelease(BufferId bufferId, int renderDoneSyncFd, SyncTimelineId releaseTimeline,
                                       std::uint64_t releasePoint)
{
    if (releaseTimeline.isValid()) {
        m_wlSyncObj.signalReleasePointFromSyncFd(releaseTimeline, releasePoint, renderDoneSyncFd);
        unrefSyncTimeline(releaseTimeline);
    } else if (renderDoneSyncFd >= 0) {
        if (const BufferCold* const bc = m_buffers.cold(bufferId)) {
            for (std::uint32_t i = 0; i < bc->dmabuf.planeCount && i < 4; ++i) {
                const int planeFd = bc->dmabuf.planes[i].fd;
                if (planeFd < 0) {
                    continue;
                }
                bool duplicate = false;
                for (std::uint32_t j = 0; j < i; ++j) {
                    if (bc->dmabuf.planes[j].fd == planeFd) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    (void)importDmabufSyncFile(planeFd, renderDoneSyncFd, /*writeFence=*/false);
                }
            }
        }
    }

    // Watch the render-done fence before sending wl_buffer.release (workspace#32:
    // never send wl_buffer.release until the release barrier frame's fence signals).
    m_wlSyncObj.watchReleaseFence(bufferId, renderDoneSyncFd);
}

void Compositor::finishDmabufAsyncRelease(BufferId bufferId)
{
    BufferHot* const bh = m_buffers.hot(bufferId);
    if (!bh) {
        return;
    }
    if (bh->pendingAsyncReleases > 0) {
        --bh->pendingAsyncReleases;
    }
    if (bh->busyCount == 0 && bh->pendingAsyncReleases == 0) {
        if (bh->clientDestroyed) {
            finalizeDestroyedBuffer(bufferId);
        } else if (const BufferCold* const bc = m_buffers.cold(bufferId); bc && bc->resource) {
            wl_buffer_send_release(bc->resource);
        }
    }
}

void Compositor::markSurfaceShmUploaded(SurfaceId surfaceId)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    if (!sh || !sc) {
        return;
    }
    sh->committed.shmUploadNeeded = false;
    sc->committedRegions.pendingUploadDamage.clear();
    if (sh->committed.bufferHeld && sh->committed.buffer.isValid()) {
        if (const BufferHot* const bh = m_buffers.hot(sh->committed.buffer); bh && bh->isShm) {
            sh->committed.bufferHeld = false;
            releaseSurfaceBuffer(sh->committed.buffer);
        }
    }
}

void Compositor::damageGlobalRect(const RectI& globalLogicalRect) noexcept
{
    if (globalLogicalRect.isEmpty()) {
        return;
    }
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (!oh || !oh->enabled || oh->bitIndex >= 64) {
            continue;
        }
        const RectI hit = globalLogicalRect.intersected(oh->logicalGeometry);
        if (!hit.isEmpty()) {
            m_outputDamageRings[oh->bitIndex].addDamage(hit);
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
}

void Compositor::damageAllOutputs() noexcept
{
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (!oh || !oh->enabled || oh->bitIndex >= 64) {
            continue;
        }
        m_outputDamageRings[oh->bitIndex].addWhole();
        m_outputSchedulers[oh->bitIndex].markDamage();
    }
}

void Compositor::invalidateOutputBuffers(OutputId outputId) noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return;
    }
    m_outputDamageRings[oh->bitIndex].invalidateAll();
    m_outputSchedulers[oh->bitIndex].markDamage();
}

OutputDamageRing* Compositor::outputDamageRing(OutputId outputId) noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return nullptr;
    }
    return &m_outputDamageRings[oh->bitIndex];
}

const OutputDamageRing* Compositor::outputDamageRing(OutputId outputId) const noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return nullptr;
    }
    return &m_outputDamageRings[oh->bitIndex];
}

OutputFrameScheduler* Compositor::outputScheduler(OutputId outputId) noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return nullptr;
    }
    return &m_outputSchedulers[oh->bitIndex];
}

const OutputFrameScheduler* Compositor::outputScheduler(OutputId outputId) const noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return nullptr;
    }
    return &m_outputSchedulers[oh->bitIndex];
}

void Compositor::setSoftwareCursor(const SoftwareCursorState& cursor) noexcept
{
    const bool bothHidden = !m_cursor.visible && !cursor.visible;
    const bool identical = (m_cursor.visible == cursor.visible && m_cursor.surface == cursor.surface
                            && m_cursor.logicalX == cursor.logicalX && m_cursor.logicalY == cursor.logicalY
                            && m_cursor.hotspotX == cursor.hotspotX && m_cursor.hotspotY == cursor.hotspotY
                            && m_cursor.width == cursor.width && m_cursor.height == cursor.height);
    if (bothHidden || identical) {
        m_cursor = cursor;
        return;
    }
    if (m_cursor.visible && m_cursor.width > 0 && m_cursor.height > 0) {
        damageGlobalRect(RectI{m_cursor.logicalX - m_cursor.hotspotX, m_cursor.logicalY - m_cursor.hotspotY,
                               m_cursor.width, m_cursor.height});
    }
    m_cursor = cursor;
    if (m_cursor.visible && m_cursor.width > 0 && m_cursor.height > 0) {
        damageGlobalRect(RectI{m_cursor.logicalX - m_cursor.hotspotX, m_cursor.logicalY - m_cursor.hotspotY,
                               m_cursor.width, m_cursor.height});
    }
}

void Compositor::setDebugRenderMode(DebugRenderMode mode) noexcept
{
    if (m_debugMode == mode) {
        return;
    }
    m_debugMode = mode;
    damageAllOutputs();
}

void Compositor::setBackgroundColor(const std::array<float, 4>& rgba) noexcept
{
    if (m_backgroundColor == rgba) {
        return;
    }
    m_backgroundColor = rgba;
    damageAllOutputs();
}

SubsurfaceId Compositor::createSubsurface(SurfaceId surface, SurfaceId parent, wl_resource* resource)
{
    SurfaceHot* const sh = m_surfaces.hot(surface);
    const SurfaceHot* const ph = m_surfaces.hot(parent);
    if (!sh || !ph || sh->role != SurfaceRole::None || sh->xdgSurface.isValid()) {
        return {};
    }
    if (surface == parent || isSubsurfaceAncestor(surface, parent)) {
        return {};
    }

    if (!m_scene.reparent(sh->containerNode, ph->containerNode)) {
        return {};
    }

    SubsurfaceHot hot;
    hot.surface = surface;
    hot.parentSurface = parent;
    hot.synchronized = true;

    SubsurfaceCold cold;
    cold.resource = resource;

    const SubsurfaceId id = m_subsurfaces.emplace(hot, cold);
    sh->role = SurfaceRole::Subsurface;
    sh->subsurface = id;
    return id;
}

void Compositor::destroySubsurface(SubsurfaceId id)
{
    const SubsurfaceHot* const sub = m_subsurfaces.hot(id);
    if (!sub) {
        return;
    }
    const SurfaceId surfId = sub->surface;
    const SurfaceId parentId = sub->parentSurface;
    if (SurfaceHot* const sh = m_surfaces.hot(surfId)) {
        m_wlSeat.onSurfaceUnmapped(surfId);
        sh->subsurface = {};
        if (sh->role == SurfaceRole::Subsurface) {
            sh->role = SurfaceRole::None;
        }
        sh->committed.mapped = false;
        m_scene.setEnabled(sh->containerNode, false);
        m_scene.setEnabled(sh->contentNode, false);
        m_scene.reparent(sh->containerNode, m_scene.root());
        clearSurfaceOutputs(surfId);
    }
    m_subsurfaces.erase(id);

    if (surfId.isValid()) {
        unlockDesyncedSubtree(surfId, parentId);
        drainCommits();
    }
}

FrameCallbackId Compositor::createFrameCallback(SurfaceId surface, wl_resource* resource)
{
    FrameCallbackHot hot;
    hot.surface = surface;
    FrameCallbackCold cold;
    cold.resource = resource;
    return m_frameCallbacks.emplace(hot, cold);
}

void Compositor::unregisterFrameCallback(FrameCallbackId id)
{
    m_frameCallbacks.erase(id);
}

void Compositor::destroyFrameCallbackList(std::vector<FrameCallbackId>& callbacks)
{
    for (const FrameCallbackId cbId : callbacks) {
        if (const FrameCallbackCold* const c = m_frameCallbacks.cold(cbId)) {
            wl_resource* const res = c->resource;
            m_frameCallbacks.erase(cbId);
            if (res) {
                wl_resource_destroy(res);
            }
        }
    }
    callbacks.clear();
}

void Compositor::handleBufferDestroyed(wl_listener* listener, void* /*data*/)
{
    BufferDestroyNode* node = nullptr;
    node = wl_container_of(listener, node, listener);
    wl_list_remove(&node->listener.link);

    Compositor* const comp = node->compositor;
    const BufferId id = node->id;
    wl_resource* const res = node->resource;
    if (!comp) {
        return;
    }

    comp->m_bufferResourceMap.erase(res);
    comp->m_xdgToplevelIcon.onBufferDestroyed(id);
    for (const SurfaceId sid : comp->m_surfaces.ids()) {
        if (SurfaceHot* const sh = comp->m_surfaces.hot(sid)) {
            if (sh->committed.buffer == id) {
                sh->committed.buffer = {};
                sh->committed.bufferHeld = false;
            }
        }
        if (SurfaceCold* const sc = comp->m_surfaces.cold(sid)) {
            if (sc->pending.buffer == id) {
                sc->pending.buffer = {};
            }
        }
    }
    comp->m_buffers.erase(id);
    comp->m_bufferDestroyNodes.erase(id);
}

BufferId Compositor::registerBuffer(wl_resource* resource, const BufferHot& hot)
{
    if (!resource) {
        return {};
    }
    if (const BufferId existing = findBufferByResource(resource); existing.isValid()) {
        if (BufferHot* const h = m_buffers.hot(existing)) {
            const std::uint32_t preservedBusy = h->busyCount;
            const std::uint32_t preservedAsync = h->pendingAsyncReleases;
            *h = hot;
            h->busyCount = preservedBusy;
            h->pendingAsyncReleases = preservedAsync;
        }
        return existing;
    }
    BufferCold cold;
    cold.resource = resource;
    const BufferId id = m_buffers.emplace(hot, std::move(cold));
    m_bufferResourceMap.emplace(resource, id);

    auto node = std::make_unique<BufferDestroyNode>();
    node->listener.notify = &Compositor::handleBufferDestroyed;
    node->compositor = this;
    node->resource = resource;
    node->id = id;
    wl_resource_add_destroy_listener(resource, &node->listener);
    m_bufferDestroyNodes.emplace(id, std::move(node));
    return id;
}

BufferId Compositor::createDmabufBuffer(ClientDmabufDesc&& desc, wl_resource* resource)
{
    if (!resource || desc.width <= 0 || desc.height <= 0 || desc.planeCount == 0 || desc.planeCount > 4) {
        desc.closeFds();
        return {};
    }

    BufferHot hot;
    hot.width = desc.width;
    hot.height = desc.height;
    hot.stride = static_cast<std::int32_t>(desc.planes[0].stride);
    hot.drmFormat = desc.drmFormat;
    hot.dmabufModifier = desc.modifier;
    hot.dmabufFlags = desc.flags;
    hot.isDmabuf = true;

    BufferCold cold;
    cold.resource = resource;
    cold.dmabuf = desc;
    for (std::uint32_t i = 0; i < 4; ++i) {
        desc.planes[i].fd = -1;
    }
    desc.planeCount = 0;

    const BufferId id = m_buffers.emplace(hot, std::move(cold));

    // Validate and import into Vulkan + QRhiTexture immediately at params.create
    // so an unsupported or invalid dma-buf fails before the first commit (workspace#32).
    if (m_dmabufHooks.importDmabuf) {
        const BufferCold* const storedCold = m_buffers.cold(id);
        if (!storedCold || !m_dmabufHooks.importDmabuf(m_dmabufHooks.userData, id, storedCold->dmabuf)) {
            m_buffers.erase(id);
            return {};
        }
        if (BufferHot* const storedHot = m_buffers.hot(id)) {
            storedHot->dmabufImported = true;
        }
    }

    m_bufferResourceMap.emplace(resource, id);
    return id;
}

void Compositor::destroyBuffer(BufferId id)
{
    if (!id.isValid()) {
        return;
    }
    BufferHot* const bh = m_buffers.hot(id);
    BufferCold* const bc = m_buffers.cold(id);
    if (!bh || !bc) {
        return;
    }
    m_xdgToplevelIcon.onBufferDestroyed(id);
    if (bc->resource) {
        m_bufferResourceMap.erase(bc->resource);
        bc->resource = nullptr;
    }
    if (const auto nodeIt = m_bufferDestroyNodes.find(id); nodeIt != m_bufferDestroyNodes.end()) {
        if (nodeIt->second) {
            wl_list_remove(&nodeIt->second->listener.link);
        }
        m_bufferDestroyNodes.erase(nodeIt);
    }
    bh->clientDestroyed = true;

    // For a dma-buf still latched on a surface or awaiting a GPU release barrier,
    // keep the internal BufferId and Vulkan texture alive until busyCount and
    // pendingAsyncReleases reach 0 so GPU reads and release timeline signals finish safely.
    if (bh->isDmabuf && (bh->busyCount > 0 || bh->pendingAsyncReleases > 0)) {
        return;
    }
    finalizeDestroyedBuffer(id);
}

void Compositor::finalizeDestroyedBuffer(BufferId id)
{
    const BufferHot* const bh = m_buffers.hot(id);
    if (!bh) {
        return;
    }
    const bool isDmabuf = bh->isDmabuf;

    m_wlSyncObj.onBufferDestroyed(id);
    if (isDmabuf && m_dmabufHooks.destroyDmabuf) {
        m_dmabufHooks.destroyDmabuf(m_dmabufHooks.userData, id);
    }

    for (const SurfaceId sid : m_surfaces.ids()) {
        if (SurfaceHot* const sh = m_surfaces.hot(sid)) {
            if (sh->committed.buffer == id) {
                sh->committed.buffer = {};
                sh->committed.bufferHeld = false;
                if (sh->committed.hasExplicitRelease && sh->committed.releaseTimeline.isValid()) {
                    m_wlSyncObj.signalReleasePointCpu(sh->committed.releaseTimeline, sh->committed.releasePoint);
                    unrefSyncTimeline(sh->committed.releaseTimeline);
                }
                sh->committed.hasExplicitRelease = false;
                sh->committed.releaseTimeline = {};
                sh->committed.releasePoint = 0;
            }
        }
        if (SurfaceCold* const sc = m_surfaces.cold(sid)) {
            if (sc->pending.buffer == id) {
                sc->pending.buffer = {};
            }
        }
    }
    m_buffers.erase(id);
}

void Compositor::unregisterBufferByResource(wl_resource* resource)
{
    const auto it = m_bufferResourceMap.find(resource);
    if (it == m_bufferResourceMap.end()) {
        return;
    }
    destroyBuffer(it->second);
}

BufferId Compositor::findBufferByResource(wl_resource* resource) const noexcept
{
    const auto it = m_bufferResourceMap.find(resource);
    return it == m_bufferResourceMap.end() ? BufferId{} : it->second;
}

BufferId Compositor::resolveBufferResource(wl_resource* resource)
{
    if (!resource) {
        return {};
    }
    if (const BufferId existing = findBufferByResource(resource); existing.isValid()) {
        return existing;
    }
    return m_shmManager.trackBufferResource(*this, resource);
}

void Compositor::setDmabufConfig(dev_t mainDeviceId, std::string_view drmRenderNodePath,
                                 std::vector<DrmFormatModifier> formats, const DmabufBackendHooks& hooks)
{
    m_dmabufHooks = hooks;
    m_wlDmabuf.setFeedbackConfig(mainDeviceId, std::move(formats));
    if (!drmRenderNodePath.empty()) {
        m_wlSyncObj.setDrmRenderNodePath(drmRenderNodePath);
    }
}

SyncTimelineId Compositor::createSyncTimeline(std::uint32_t drmHandle, wl_resource* resource)
{
    SyncTimelineHot hot;
    hot.drmHandle = drmHandle;
    hot.refCount = 1;
    SyncTimelineCold cold;
    cold.resource = resource;
    return m_syncTimelines.emplace(hot, cold);
}

void Compositor::refSyncTimeline(SyncTimelineId id) noexcept
{
    if (SyncTimelineHot* const th = m_syncTimelines.hot(id)) {
        ++th->refCount;
    }
}

void Compositor::unrefSyncTimeline(SyncTimelineId id)
{
    SyncTimelineHot* const th = m_syncTimelines.hot(id);
    if (!th) {
        return;
    }
    if (th->refCount > 1) {
        --th->refCount;
        return;
    }
    destroySyncTimeline(id);
}

void Compositor::detachSyncTimelineResource(SyncTimelineId id)
{
    if (SyncTimelineCold* const tc = m_syncTimelines.cold(id)) {
        tc->resource = nullptr;
    }
    unrefSyncTimeline(id);
}

void Compositor::clearSyncPointRefs(SyncPointSnapshot& points)
{
    if (points.hasAcquire && points.acquireTimeline.isValid()) {
        unrefSyncTimeline(points.acquireTimeline);
    }
    if (points.hasRelease && points.releaseTimeline.isValid()) {
        unrefSyncTimeline(points.releaseTimeline);
    }
    points = SyncPointSnapshot{};
}

void Compositor::destroySyncTimeline(SyncTimelineId id)
{
    const SyncTimelineHot* const th = m_syncTimelines.hot(id);
    if (!th) {
        return;
    }
    const std::uint32_t handle = th->drmHandle;
    m_syncTimelines.erase(id);
    if (handle != 0) {
        m_wlSyncObj.destroyDrmHandle(handle);
    }
}

PresentationFeedbackId Compositor::createPresentationFeedback(SurfaceId surface, wl_resource* resource)
{
    PresentationFeedbackHot hot;
    hot.surface = surface;
    PresentationFeedbackCold cold;
    cold.resource = resource;
    return m_presentationFeedbacks.emplace(hot, cold);
}

void Compositor::destroyPresentationFeedback(PresentationFeedbackId id)
{
    m_presentationFeedbacks.erase(id);
}

std::uint64_t Compositor::currentMonotonicNs() const noexcept
{
    if (m_clockOverrideNs.has_value()) {
        return *m_clockOverrideNs;
    }
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
}

RegionId Compositor::createRegion(wl_resource* resource)
{
    RegionHot hot;
    RegionCold cold;
    cold.resource = resource;
    return m_regions.emplace(hot, std::move(cold));
}

void Compositor::destroyRegion(RegionId id)
{
    m_regions.erase(id);
}

XdgPositionerId Compositor::createXdgPositioner(wl_resource* resource)
{
    XdgPositionerHot hot;
    XdgPositionerCold cold;
    cold.resource = resource;
    return m_xdgPositioners.emplace(hot, cold);
}

void Compositor::destroyXdgPositioner(XdgPositionerId id)
{
    m_xdgPositioners.erase(id);
}

XdgSurfaceId Compositor::createXdgSurface(SurfaceId surface, wl_resource* resource)
{
    SurfaceHot* const sh = m_surfaces.hot(surface);
    const SurfaceCold* const sc = m_surfaces.cold(surface);
    if (!sh || !sc || sh->xdgSurface.isValid() || sh->role != SurfaceRole::None) {
        return {};
    }
    if (sh->committed.buffer.isValid() || (sc->pending.bufferAttached && sc->pending.buffer.isValid())) {
        return {};
    }
    XdgSurfaceHot hot;
    hot.surface = surface;
    XdgSurfaceCold cold;
    cold.resource = resource;
    const XdgSurfaceId id = m_xdgSurfaces.emplace(hot, std::move(cold));
    sh->xdgSurface = id;
    return id;
}

void Compositor::destroyXdgSurface(XdgSurfaceId id)
{
    const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(id);
    if (!xdg) {
        return;
    }
    if (SurfaceHot* const sh = m_surfaces.hot(xdg->surface)) {
        sh->xdgSurface = {};
    }
    m_xdgSurfaces.erase(id);
}

XdgToplevelId Compositor::createXdgToplevel(XdgSurfaceId xdgSurface, wl_resource* resource)
{
    XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(xdgSurface);
    if (!xdg || xdg->toplevel.isValid() || xdg->popup.isValid()) {
        return {};
    }
    SurfaceHot* const sh = m_surfaces.hot(xdg->surface);
    if (!sh || sh->role != SurfaceRole::None) {
        return {};
    }

    const NodeId viewRoot = m_scene.createNode(NodeKind::ViewRoot, m_scene.root(), "view");
    m_scene.setEnabled(viewRoot, false);
    m_scene.reparent(sh->containerNode, viewRoot);

    ViewHot viewHot;
    viewHot.surface = xdg->surface;
    viewHot.viewRootNode = viewRoot;
    viewHot.workspace = m_activeWorkspace;
    if (!m_outputs.empty()) {
        viewHot.output = m_outputs.ids().front();
    }
    ViewCold viewCold;
    viewCold.stableId = "phosphor-view-" + std::to_string(m_nextStableViewId++);
    const ViewId viewId = m_views.emplace(viewHot, std::move(viewCold));
    m_scene.setView(viewRoot, viewId);
    m_scene.setView(sh->contentNode, viewId);
    m_stackingOrder.push_back(viewId);

    XdgToplevelHot hot;
    hot.xdgSurface = xdgSurface;
    hot.surface = xdg->surface;
    hot.view = viewId;
    XdgToplevelCold cold;
    cold.resource = resource;
    const XdgToplevelId id = m_xdgToplevels.emplace(hot, std::move(cold));

    if (ViewHot* const vh = m_views.hot(viewId)) {
        vh->toplevel = id;
    }
    xdg->toplevel = id;
    sh->role = SurfaceRole::XdgToplevel;
    return id;
}

void Compositor::destroyXdgToplevel(XdgToplevelId id)
{
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(id);
    if (!tl) {
        return;
    }
    const ViewId viewId = tl->view;
    const bool wasActive = (m_input.activeView() == viewId);
    const SurfaceId surfId = tl->surface;
    if (m_interactiveGrab.view == viewId) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    m_layoutTransactions.onViewDestroyed(viewId, m_commitQueues);
    m_xdgDialog.onToplevelDestroyed(id);
    m_xdgForeign.onToplevelDestroyed(id);
    for (const XdgToplevelId otherId : m_xdgToplevels.ids()) {
        if (otherId == id) {
            continue;
        }
        if (XdgToplevelHot* const other = m_xdgToplevels.hot(otherId)) {
            if (other->parent == id) {
                other->parent = {};
            }
            if (other->foreignParent == id) {
                other->foreignParent = {};
            }
        }
    }
    if (m_placementObserver.onViewDestroyed) {
        m_placementObserver.onViewDestroyed(m_placementObserver.userData, viewId);
    }
    if (surfId.isValid()) {
        m_wlSeat.onSurfaceUnmapped(surfId);
    }
    if (XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(tl->xdgSurface)) {
        xdg->toplevel = {};
    }
    if (SurfaceHot* const sh = m_surfaces.hot(tl->surface)) {
        if (sh->role == SurfaceRole::XdgToplevel) {
            sh->role = SurfaceRole::None;
        }
        sh->committed.mapped = false;
        m_scene.setEnabled(sh->containerNode, false);
        m_scene.setEnabled(sh->contentNode, false);
        m_scene.reparent(sh->containerNode, m_scene.root());
        m_scene.setView(sh->contentNode, {});
        clearSurfaceOutputs(tl->surface);
    }
    if (const ViewHot* const vh = m_views.hot(viewId)) {
        if (vh->viewRootNode.isValid()) {
            m_scene.destroyNode(vh->viewRootNode);
        }
    }
    m_stackingOrder.erase(std::remove(m_stackingOrder.begin(), m_stackingOrder.end(), viewId), m_stackingOrder.end());
    m_views.erase(viewId);
    m_xdgToplevels.erase(id);
    if (wasActive) {
        focusTopmostMappedView();
    }
}

XdgPopupId Compositor::createXdgPopup(XdgSurfaceId xdgSurface, XdgSurfaceId parentXdgSurface, const RectI& geometry,
                                      wl_resource* resource)
{
    XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(xdgSurface);
    if (!xdg || xdg->toplevel.isValid() || xdg->popup.isValid()) {
        return {};
    }
    SurfaceHot* const sh = m_surfaces.hot(xdg->surface);
    if (!sh || sh->role != SurfaceRole::None) {
        return {};
    }

    if (parentXdgSurface.isValid()) {
        const XdgSurfaceHot* const parentXdg = m_xdgSurfaces.hot(parentXdgSurface);
        const SurfaceHot* const parentSurf = parentXdg ? m_surfaces.hot(parentXdg->surface) : nullptr;
        if (!parentSurf || !m_scene.reparent(sh->containerNode, parentSurf->containerNode)) {
            return {};
        }
    }

    XdgPopupHot hot;
    hot.xdgSurface = xdgSurface;
    hot.surface = xdg->surface;
    hot.parentXdgSurface = parentXdgSurface;
    hot.geometry = geometry;
    XdgPopupCold cold;
    cold.resource = resource;
    const XdgPopupId id = m_xdgPopups.emplace(hot, cold);

    xdg->popup = id;
    sh->role = SurfaceRole::XdgPopup;
    m_scene.setPosition(sh->containerNode, geometry.x, geometry.y);
    return id;
}

void Compositor::destroyXdgPopup(XdgPopupId id)
{
    const XdgPopupHot* const pop = m_xdgPopups.hot(id);
    if (!pop) {
        return;
    }
    if (XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(pop->xdgSurface)) {
        xdg->popup = {};
    }
    if (SurfaceHot* const sh = m_surfaces.hot(pop->surface)) {
        m_wlSeat.onSurfaceUnmapped(pop->surface);
        if (sh->role == SurfaceRole::XdgPopup) {
            sh->role = SurfaceRole::None;
        }
        sh->committed.mapped = false;
        m_scene.setEnabled(sh->containerNode, false);
        m_scene.setEnabled(sh->contentNode, false);
        m_scene.reparent(sh->containerNode, m_scene.root());
        clearSurfaceOutputs(pop->surface);
    }
    m_xdgPopups.erase(id);
}

void Compositor::raiseView(ViewId id)
{
    const ViewHot* const vh = m_views.hot(id);
    if (!vh) {
        return;
    }
    const auto it = std::find(m_stackingOrder.begin(), m_stackingOrder.end(), id);
    if (it != m_stackingOrder.end()) {
        m_stackingOrder.erase(it);
        m_stackingOrder.push_back(id);
    }
    m_scene.raiseToTop(vh->viewRootNode);
}

void Compositor::lowerView(ViewId id)
{
    const ViewHot* const vh = m_views.hot(id);
    if (!vh) {
        return;
    }
    const auto it = std::find(m_stackingOrder.begin(), m_stackingOrder.end(), id);
    if (it != m_stackingOrder.end()) {
        m_stackingOrder.erase(it);
        m_stackingOrder.insert(m_stackingOrder.begin(), id);
    }
    m_scene.lowerToBottom(vh->viewRootNode);
}

void Compositor::flushFrameCallbacks(std::uint32_t timestampMs)
{
    if (m_pendingFrameCallbacks.empty()) {
        return;
    }
    const bool haveOutputs = !m_outputs.empty();
    m_flushCallbacksScratch.clear();
    m_flushCallbacksScratch.swap(m_pendingFrameCallbacks);
    for (const FrameCallbackId cbId : m_flushCallbacksScratch) {
        const FrameCallbackHot* const fh = m_frameCallbacks.hot(cbId);
        const FrameCallbackCold* const fc = m_frameCallbacks.cold(cbId);
        if (!fh || !fc) {
            continue;
        }
        // Throttle callbacks for mapped surfaces that are completely occluded
        // or offscreen (workspace#32 section 1: visibility).
        bool deliver = true;
        if (haveOutputs && fh->surface.isValid()) {
            if (const SurfaceHot* const sh = m_surfaces.hot(fh->surface); sh && sh->committed.mapped) {
                deliver = sh->committed.visible;
            }
        }
        if (!deliver) {
            m_pendingFrameCallbacks.push_back(cbId);
            continue;
        }
        wl_resource* const res = fc->resource;
        m_frameCallbacks.erase(cbId);
        if (res) {
            wl_callback_send_done(res, timestampMs);
            wl_resource_destroy(res);
        }
    }
    m_flushCallbacksScratch.clear();
}

void Compositor::applyCommits()
{
    const std::uint64_t nowNs = currentMonotonicNs();
    (void)m_wlCommitTiming.advanceTime(nowNs);
    (void)m_layoutTransactions.tryComplete(*this, nowNs);
    drainCommits();
    if (m_scene.isDirty()) {
        damageAllOutputs();
    }
}

void Compositor::runVisibilityAndDamage()
{
    updateGlobalSurfaceVisibility(*this);

    // Arm frame-callback demand on outputs hosting visible surfaces with
    // pending wl_surface.frame callbacks (workspace#32 section 2).
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->bitIndex < 64) {
            m_outputSchedulers[oh->bitIndex].setFrameCallbackPending(false);
        }
    }
    for (const FrameCallbackId cbId : m_pendingFrameCallbacks) {
        const FrameCallbackHot* const fh = m_frameCallbacks.hot(cbId);
        if (!fh || !fh->surface.isValid()) {
            continue;
        }
        const SurfaceHot* const sh = m_surfaces.hot(fh->surface);
        if (!sh || !sh->committed.visible || !sh->committed.primaryOutput.isValid()) {
            continue;
        }
        if (const OutputHot* const oh = m_outputs.hot(sh->committed.primaryOutput); oh && oh->bitIndex < 64) {
            m_outputSchedulers[oh->bitIndex].setFrameCallbackPending(true);
        }
    }

    // Also update lastFlattenedDrawCount via the per-frame arena.
    auto drawList = m_frameArena.makeVector<DrawListEntry>(m_scene.nodeCount());
    m_scene.flattenAll(drawList);
    m_lastFlattenedDrawCount = drawList.size();
    m_scene.clearDirty();
}

void Compositor::buildOutputPlan(OutputId outputId, std::uint64_t bufferKey, OutputFramePlan& outPlan)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || oh->bitIndex >= 64) {
        outPlan.draws.clear();
        outPlan.debugOverlays.clear();
        outPlan.renderDamagePx.clear();
        outPlan.clearDamagePx.clear();
        outPlan.needsBackgroundClear = false;
        return;
    }
    OutputDamageRing::DamageList bufferDamage;
    const bool forceFull = hasDebugMode(m_debugMode, DebugRenderMode::DamageRerender);
    m_outputDamageRings[oh->bitIndex].acquireBufferDamage(bufferKey, bufferDamage, forceFull);
    buildOutputFramePlan(*this, outputId, bufferDamage, m_cursor, m_debugMode, m_backgroundColor, m_frameArena,
                         outPlan);
}

void Compositor::commitOutputFrame(OutputId outputId, std::uint64_t bufferKey, std::uint64_t presentTimeNs)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return;
    }
    m_outputDamageRings[oh->bitIndex].commitFrame(bufferKey);
    m_outputSchedulers[oh->bitIndex].onFramePresented(presentTimeNs);

    const std::uint64_t effectiveTimeNs = presentTimeNs != 0 ? presentTimeNs : currentMonotonicNs();
    const std::uint32_t refreshNs =
        oh->refreshMilliHz > 0 ? static_cast<std::uint32_t>(1'000'000'000'000ULL / oh->refreshMilliHz) : 16'666'667u;
    const std::uint64_t seq = m_outputSchedulers[oh->bitIndex].frameCount;
    const std::uint64_t outBit = std::uint64_t{1} << oh->bitIndex;

    m_presentedFeedbacksScratch.clear();
    for (const SurfaceId sid : m_surfaces.ids()) {
        const SurfaceHot* const sh = m_surfaces.hot(sid);
        SurfaceCold* const sc = m_surfaces.cold(sid);
        if (!sh || !sc || sc->latchedPresentationFeedbacks.empty()) {
            continue;
        }
        const bool onOutput = sh->committed.primaryOutput == outputId
            || (!sh->committed.primaryOutput.isValid() && (sh->committed.activeOutputsMask & outBit) != 0);
        if (onOutput) {
            m_presentedFeedbacksScratch.insert(m_presentedFeedbacksScratch.end(),
                                               sc->latchedPresentationFeedbacks.begin(),
                                               sc->latchedPresentationFeedbacks.end());
            sc->latchedPresentationFeedbacks.clear();
        }
    }
    if (!m_presentedFeedbacksScratch.empty()) {
        m_wlPresentation.sendPresented(m_presentedFeedbacksScratch, outputId, effectiveTimeNs, refreshNs, seq,
                                       WP_PRESENTATION_FEEDBACK_KIND_VSYNC);
        m_presentedFeedbacksScratch.clear();
    }

    m_wlFifo.onOutputPresented(outputId);
}

void Compositor::finishFrame(std::uint32_t timestampMs)
{
    m_wlFifo.releaseOccludedBarriers();
    flushFrameCallbacks(timestampMs);
    m_display.flushClients();
    m_frameArena.reset();
}

void Compositor::tickFrame(std::uint32_t timestampMs)
{
    // Fixed system order (workspace#32 rule 5):
    // applyCommits -> visibilityAndDamage -> finishFrame (callbacks + flush + arena reset)
    applyCommits();
    runVisibilityAndDamage();
    finishFrame(timestampMs);
}

const RegionCold* Compositor::regionColdFromResource(wl_resource* resource) const noexcept
{
    const RegionId id = m_wlCompositor.regionIdFromResource(resource);
    return id.isValid() ? m_regions.cold(id) : nullptr;
}

bool Compositor::filterGlobal(const wl_client* client, const wl_global* global, void* data)
{
    const auto* self = static_cast<const Compositor*>(data);
    if (!self || !global) {
        return false;
    }
    if (self->m_wlSeat.isPrivilegedGlobal(global)) {
        return self->isClientPrivileged(const_cast<wl_client*>(client));
    }
    return true;
}

bool Compositor::isClientPrivileged(wl_client* client) const noexcept
{
    if (m_testMode) {
        return true;
    }
    if (!client) {
        return false;
    }
    const ClientId cid = m_display.findClient(client);
    if (!cid.isValid()) {
        return false;
    }
    return !m_display.isClientSandboxed(client);
}

void Compositor::setClientSandboxed(wl_client* client, bool sandboxed) noexcept
{
    m_display.setClientSandboxed(client, sandboxed);
}

bool Compositor::setKeyboardConfig(const KeyboardConfig& config)
{
    if (!m_input.setKeyboardConfig(config)) {
        return false;
    }
    for (const std::uint32_t keycode : m_input.pressedKeys()) {
        (void)m_input.keymap().updateKey(keycode, true);
    }
    m_wlSeat.broadcastKeymap();
    m_wlSeat.broadcastRepeatInfo();
    m_wlSeat.sendModifiers(m_input.keymap().wireState());
    return true;
}

void Compositor::setKeyboardRepeat(std::int32_t rate, std::int32_t delayMs)
{
    m_input.setKeyboardRepeat(rate, delayMs);
    m_wlSeat.broadcastRepeatInfo();
}

void Compositor::setFocusPolicy(FocusPolicy policy) noexcept
{
    m_input.setFocusPolicy(policy);
}

void Compositor::setRaiseOnClick(bool enabled) noexcept
{
    m_input.setRaiseOnClick(enabled);
}

void Compositor::setRaiseOnFocus(bool enabled) noexcept
{
    m_input.setRaiseOnFocus(enabled);
}

SurfaceId Compositor::hitTestNodeReverse(NodeId nodeId, std::int64_t originX, std::int64_t originY, double globalX,
                                         double globalY, ViewId currentView, std::uint32_t depth, double& outLocalX,
                                         double& outLocalY, ViewId* outView) const noexcept
{
    constexpr std::uint32_t MaxSceneDepth = 128;
    if (depth >= MaxSceneDepth) {
        return {};
    }
    const NodeHot* const nh = m_scene.hot(nodeId);
    if (!nh || !hasNodeFlag(nh->flags, NodeFlags::Enabled)) {
        return {};
    }
    const std::int64_t gx = originX + static_cast<std::int64_t>(nh->localGeometry.x);
    const std::int64_t gy = originY + static_cast<std::int64_t>(nh->localGeometry.y);
    if (hasNodeFlag(nh->flags, NodeFlags::ClipChildren)) {
        if (globalX < static_cast<double>(gx) || globalY < static_cast<double>(gy)
            || globalX >= static_cast<double>(gx + nh->localGeometry.width)
            || globalY >= static_cast<double>(gy + nh->localGeometry.height)) {
            return {};
        }
    }
    const ViewId effectiveView = nh->view.isValid() ? nh->view : currentView;

    // Walk children top-to-bottom (lastChild -> prevSibling).
    for (NodeId child = nh->lastChild; child.isValid();) {
        const NodeHot* const ch = m_scene.hot(child);
        if (!ch) {
            break;
        }
        const NodeId prev = ch->prevSibling;
        const SurfaceId hit = hitTestNodeReverse(child, gx, gy, globalX, globalY, effectiveView, depth + 1, outLocalX,
                                                 outLocalY, outView);
        if (hit.isValid()) {
            return hit;
        }
        child = prev;
    }

    if (nh->kind == NodeKind::Surface && nh->surface.isValid()) {
        const SurfaceHot* const sh = m_surfaces.hot(nh->surface);
        const SurfaceCold* const sc = m_surfaces.cold(nh->surface);
        if (sh && sc && sh->committed.mapped && sh->role != SurfaceRole::Cursor) {
            const double lx = globalX - static_cast<double>(gx);
            const double ly = globalY - static_cast<double>(gy);
            if (lx >= 0.0 && ly >= 0.0 && lx < static_cast<double>(nh->localGeometry.width)
                && ly < static_cast<double>(nh->localGeometry.height)) {
                bool inInput = true;
                if (sh->committed.hasInputRegion) {
                    const std::int32_t ix = static_cast<std::int32_t>(std::floor(lx));
                    const std::int32_t iy = static_cast<std::int32_t>(std::floor(ly));
                    inInput = false;
                    for (const RectI& r : sc->committedRegions.inputRegion.rects()) {
                        if (r.contains(ix, iy)) {
                            inInput = true;
                            break;
                        }
                    }
                }
                if (inInput) {
                    outLocalX = lx;
                    outLocalY = ly;
                    if (outView) {
                        *outView = effectiveView;
                    }
                    return nh->surface;
                }
            }
        }
    }
    return {};
}

SurfaceId Compositor::surfaceAt(double globalX, double globalY, double& outLocalX, double& outLocalY,
                                ViewId* outView) const noexcept
{
    outLocalX = 0.0;
    outLocalY = 0.0;
    if (outView) {
        *outView = ViewId{};
    }
    return hitTestNodeReverse(m_scene.root(), 0, 0, globalX, globalY, ViewId{}, 0, outLocalX, outLocalY, outView);
}

void Compositor::focusTopmostMappedView()
{
    for (auto it = m_stackingOrder.rbegin(); it != m_stackingOrder.rend(); ++it) {
        if (isViewVisibleOnActiveWorkspace(*it)) {
            focusView(*it);
            return;
        }
    }
    focusView(ViewId{});
}

void Compositor::sendToplevelActivation(XdgToplevelId toplevelId, bool activated)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl || tl->activated == activated) {
        return;
    }
    tl->activated = activated;
    const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(tl->xdgSurface);
    const ViewHot* const vh = m_views.hot(tl->view);
    if (!xdg || !xdg->configured || !vh || !vh->mapped) {
        return;
    }
    (void)m_xdgShell.sendToplevelConfigure(toplevelId, vh->geometry.width, vh->geometry.height);
}

void Compositor::focusView(ViewId viewId)
{
    const ViewId prevView = m_input.activeView();
    if (prevView == viewId) {
        if (viewId.isValid()) {
            if (const ViewHot* vh = m_views.hot(viewId); vh && vh->mapped) {
                m_wlSeat.setKeyboardFocus(vh->surface);
            } else {
                m_input.setActiveView(ViewId{});
                m_wlSeat.setKeyboardFocus(SurfaceId{});
            }
        } else {
            m_wlSeat.setKeyboardFocus(SurfaceId{});
        }
        return;
    }

    if (const ViewHot* prevVh = m_views.hot(prevView)) {
        if (prevVh->toplevel.isValid()) {
            sendToplevelActivation(prevVh->toplevel, false);
        }
    }

    if (!viewId.isValid()) {
        m_input.setActiveView(ViewId{});
        m_wlSeat.setKeyboardFocus(SurfaceId{});
        if (m_placementObserver.onViewFocusChanged) {
            m_placementObserver.onViewFocusChanged(m_placementObserver.userData, ViewId{});
        }
        return;
    }

    ViewHot* const nextVh = m_views.hot(viewId);
    if (!nextVh || !isViewVisibleOnActiveWorkspace(viewId)) {
        m_input.setActiveView(ViewId{});
        m_wlSeat.setKeyboardFocus(SurfaceId{});
        if (m_placementObserver.onViewFocusChanged) {
            m_placementObserver.onViewFocusChanged(m_placementObserver.userData, ViewId{});
        }
        return;
    }

    nextVh->urgent = false;
    m_input.setActiveView(viewId);
    if (nextVh->toplevel.isValid()) {
        sendToplevelActivation(nextVh->toplevel, true);
    }
    m_wlSeat.setKeyboardFocus(nextVh->surface);
    if (m_placementObserver.onViewFocusChanged) {
        m_placementObserver.onViewFocusChanged(m_placementObserver.userData, viewId);
    }
}

void Compositor::clampPointerToOutputs(double& globalX, double& globalY) const noexcept
{
    bool insideAny = false;
    bool haveBest = false;
    double bestDistSq = std::numeric_limits<double>::infinity();
    double bestX = globalX;
    double bestY = globalY;
    m_outputs.forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (insideAny || !oh.enabled || oh.logicalGeometry.isEmpty()) {
            return;
        }
        const double ox0 = static_cast<double>(oh.logicalGeometry.x);
        const double oy0 = static_cast<double>(oh.logicalGeometry.y);
        const double ox1 = static_cast<double>(oh.logicalGeometry.right() - 1);
        const double oy1 = static_cast<double>(oh.logicalGeometry.bottom() - 1);
        const double cx = std::clamp(globalX, ox0, std::max(ox0, ox1));
        const double cy = std::clamp(globalY, oy0, std::max(oy0, oy1));
        const double dx = globalX - cx;
        const double dy = globalY - cy;
        const double distSq = dx * dx + dy * dy;
        if (distSq == 0.0) {
            insideAny = true;
            return;
        }
        if (!haveBest || distSq < bestDistSq) {
            haveBest = true;
            bestDistSq = distSq;
            bestX = cx;
            bestY = cy;
        }
    });
    if (!insideAny && haveBest) {
        globalX = bestX;
        globalY = bestY;
    }
}

void Compositor::syncSoftwareCursorPosition() noexcept
{
    SoftwareCursorState sw = m_cursor;
    sw.logicalX = static_cast<std::int32_t>(std::lround(m_input.pointerX()));
    sw.logicalY = static_cast<std::int32_t>(std::lround(m_input.pointerY()));
    const PointerCursorState& cs = m_input.cursorState();
    sw.hotspotX = cs.hotspotX;
    sw.hotspotY = cs.hotspotY;
    if (cs.hasSurface && cs.surface.isValid()) {
        sw.surface = cs.surface;
        if (const SurfaceHot* sh = m_surfaces.hot(cs.surface); sh && sh->committed.mapped) {
            sw.width = std::max<std::int32_t>(1, sh->committed.surfaceWidth);
            sw.height = std::max<std::int32_t>(1, sh->committed.surfaceHeight);
        }
    } else {
        sw.surface = SurfaceId{};
        sw.width = 16;
        sw.height = 16;
    }
    setSoftwareCursor(sw);
}

void Compositor::updatePointerFocusAt(double globalX, double globalY, std::uint32_t timeMs, bool sendMotion)
{
    double localX = 0.0;
    double localY = 0.0;
    ViewId hitView;
    const SurfaceId hitSurf = surfaceAt(globalX, globalY, localX, localY, &hitView);
    const SurfaceId prevFocus = m_input.pointerFocus();

    if (hitSurf != prevFocus) {
        m_wlSeat.setPointerFocus(hitSurf, localX, localY);
    } else if (sendMotion && hitSurf.isValid()) {
        m_wlSeat.sendPointerMotion(timeMs, localX, localY);
        m_wlSeat.onPointerMoved(globalX, globalY);
    }

    const FocusPolicy policy = m_input.focusPolicy();
    if (policy == FocusPolicy::FollowMouse) {
        if (hitView.isValid()) {
            if (m_input.activeView() != hitView) {
                focusView(hitView);
                if (m_input.raiseOnFocus()) {
                    raiseView(hitView);
                }
            }
        } else if (m_input.activeView().isValid()) {
            focusView(ViewId{});
        }
    } else if (policy == FocusPolicy::Sloppy) {
        if (hitView.isValid() && m_input.activeView() != hitView) {
            focusView(hitView);
            if (m_input.raiseOnFocus()) {
                raiseView(hitView);
            }
        }
    }
}

void Compositor::injectPointerMotionAbsolute(std::uint32_t timeMs, double globalX, double globalY, double dxUnaccel,
                                             double dyUnaccel)
{
    if (!std::isfinite(globalX) || !std::isfinite(globalY)) {
        return;
    }
    if (!std::isfinite(dxUnaccel)) {
        dxUnaccel = 0.0;
    }
    if (!std::isfinite(dyUnaccel)) {
        dyUnaccel = 0.0;
    }

    const double dx = globalX - m_input.pointerX();
    const double dy = globalY - m_input.pointerY();
    const std::uint64_t timeUsec = static_cast<std::uint64_t>(timeMs) * 1000ULL;
    const double unaccelX = (dxUnaccel != 0.0 || dyUnaccel != 0.0) ? dxUnaccel : dx;
    const double unaccelY = (dxUnaccel != 0.0 || dyUnaccel != 0.0) ? dyUnaccel : dy;

    if (dx != 0.0 || dy != 0.0 || unaccelX != 0.0 || unaccelY != 0.0) {
        m_wlSeat.sendRelativeMotion(timeUsec, dx, dy, unaccelX, unaccelY);
    }
    if (m_wlSeat.isPointerLocked()) {
        return;
    }

    if (!m_wlSeat.clampConfinedPointer(globalX, globalY)) {
        clampPointerToOutputs(globalX, globalY);
    }
    m_input.setPointerPosition(globalX, globalY);
    syncSoftwareCursorPosition();
    if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
        updateInteractiveGrabMotion(globalX, globalY);
        return;
    }
    updatePointerFocusAt(globalX, globalY, timeMs, /*sendMotion=*/true);
}

void Compositor::injectPointerMotionRelative(std::uint32_t timeMs, double dx, double dy, double dxUnaccel,
                                             double dyUnaccel)
{
    if (!std::isfinite(dx) || !std::isfinite(dy)) {
        return;
    }
    if (!std::isfinite(dxUnaccel)) {
        dxUnaccel = 0.0;
    }
    if (!std::isfinite(dyUnaccel)) {
        dyUnaccel = 0.0;
    }

    const std::uint64_t timeUsec = static_cast<std::uint64_t>(timeMs) * 1000ULL;
    const double unaccelX = (dxUnaccel != 0.0 || dyUnaccel != 0.0) ? dxUnaccel : dx;
    const double unaccelY = (dxUnaccel != 0.0 || dyUnaccel != 0.0) ? dyUnaccel : dy;
    m_wlSeat.sendRelativeMotion(timeUsec, dx, dy, unaccelX, unaccelY);

    if (m_wlSeat.isPointerLocked()) {
        return;
    }

    double nextX = m_input.pointerX() + dx;
    double nextY = m_input.pointerY() + dy;
    if (!m_wlSeat.clampConfinedPointer(nextX, nextY)) {
        clampPointerToOutputs(nextX, nextY);
    }
    m_input.setPointerPosition(nextX, nextY);
    syncSoftwareCursorPosition();
    if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
        updateInteractiveGrabMotion(nextX, nextY);
        return;
    }
    updatePointerFocusAt(nextX, nextY, timeMs, /*sendMotion=*/true);
}

void Compositor::injectPointerButton(std::uint32_t timeMs, std::uint32_t button, bool pressed)
{
    if (!m_input.trackButtonState(button, pressed)) {
        return;
    }
    if (!pressed && m_interactiveGrab.kind != InteractiveGrabKind::None) {
        if (m_interactiveGrab.triggerButton == 0 || m_interactiveGrab.triggerButton == button
            || m_input.pressedButtons().empty()) {
            endInteractiveGrab(/*cancelled=*/false);
            updatePointerFocusAt(m_input.pointerX(), m_input.pointerY(), timeMs, /*sendMotion=*/false);
            return;
        }
    }
    if (pressed) {
        if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
            return;
        }
        double lx = 0.0;
        double ly = 0.0;
        ViewId hitView;
        const SurfaceId hitSurf = surfaceAt(m_input.pointerX(), m_input.pointerY(), lx, ly, &hitView);
        if (hitSurf != m_input.pointerFocus()) {
            m_wlSeat.setPointerFocus(hitSurf, lx, ly);
        }
        if (hitView.isValid()) {
            if (m_input.raiseOnClick()) {
                raiseView(hitView);
            }
            focusView(hitView);
        }
    }
    m_wlSeat.sendPointerButton(timeMs, button, pressed);
}

void Compositor::injectPointerAxis(std::uint32_t timeMs, std::uint32_t axis, double value)
{
    m_wlSeat.sendPointerAxis(timeMs, axis, value);
}

void Compositor::injectPointerAxisSource(std::uint32_t source)
{
    m_wlSeat.sendPointerAxisSource(source);
}

void Compositor::injectPointerAxisStop(std::uint32_t timeMs, std::uint32_t axis)
{
    m_wlSeat.sendPointerAxisStop(timeMs, axis);
}

void Compositor::injectPointerAxisDiscrete(std::uint32_t axis, std::int32_t discrete)
{
    m_wlSeat.sendPointerAxisDiscrete(axis, discrete);
}

void Compositor::injectPointerAxisValue120(std::uint32_t axis, std::int32_t value120)
{
    m_wlSeat.sendPointerAxisValue120(axis, value120);
}

void Compositor::injectPointerFrame()
{
    m_wlSeat.sendPointerFrame();
}

void Compositor::injectKey(std::uint32_t timeMs, std::uint32_t evdevKeycode, bool pressed)
{
    if (!m_input.trackKeyState(evdevKeycode, pressed)) {
        return;
    }

    // Pressing Escape (evdev KEY_ESC = 1) cancels an active interactive move/resize grab.
    constexpr std::uint32_t kEvdevKeyEsc = 1;
    if (pressed && evdevKeycode == kEvdevKeyEsc && m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
        return;
    }

    const bool inhibited = m_wlSeat.isShortcutsInhibited(m_input.keyboardFocus());
    const bool consumed = m_input.interceptKey(evdevKeycode, pressed, inhibited);
    const bool modsChanged = m_input.keymap().updateKey(evdevKeycode, pressed);

    if (!consumed) {
        m_wlSeat.sendKey(timeMs, evdevKeycode, pressed);
    }
    if (modsChanged) {
        m_wlSeat.sendModifiers(m_input.keymap().wireState());
    }
}

void Compositor::injectModifiers(std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked,
                                 std::uint32_t group)
{
    if (m_input.keymap().updateMask(depressed, latched, locked, group)) {
        m_wlSeat.sendModifiers(m_input.keymap().wireState());
    }
}

// ── Phase 6: Workspaces, View Commands, Transactions & Protocol Hooks ────────

WorkspaceId Compositor::createWorkspace(std::string_view name)
{
    const std::uint32_t num = m_nextWorkspaceNumber++;
    WorkspaceHot hot;
    hot.number = num;
    hot.active = m_workspaces.empty();

    WorkspaceCold cold;
    cold.name = name.empty() ? ("Workspace " + std::to_string(num)) : std::string(name);
    char uuidBuf[40];
    std::snprintf(uuidBuf, sizeof(uuidBuf), "00000000-0000-4000-8000-%012u", num);
    cold.uuid = uuidBuf;

    const WorkspaceId id = m_workspaces.emplace(hot, std::move(cold));
    m_workspaceOrder.push_back(id);
    if (!m_activeWorkspace.isValid()) {
        m_activeWorkspace = id;
    }
    if (m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
    return id;
}

bool Compositor::removeWorkspace(WorkspaceId id)
{
    if (!m_workspaces.alive(id) || m_workspaces.size() <= 1) {
        return false;
    }
    WorkspaceId fallback;
    for (const WorkspaceId wid : m_workspaceOrder) {
        if (wid != id && m_workspaces.alive(wid)) {
            fallback = wid;
            break;
        }
    }
    if (!fallback.isValid()) {
        return false;
    }

    std::vector<ViewId> relocatedViews;
    bool anyMappedRelocated = false;
    for (const ViewId vid : m_views.ids()) {
        if (ViewHot* const vh = m_views.hot(vid); vh && vh->workspace == id) {
            vh->workspace = fallback;
            relocatedViews.push_back(vid);
            if (vh->mapped) {
                anyMappedRelocated = true;
            }
        }
    }

    const bool wasActive = (m_activeWorkspace == id);
    m_workspaces.erase(id);
    m_workspaceOrder.erase(std::remove(m_workspaceOrder.begin(), m_workspaceOrder.end(), id), m_workspaceOrder.end());
    if (wasActive) {
        (void)activateWorkspace(fallback);
    } else {
        for (const ViewId vid : m_views.ids()) {
            syncViewVisibility(vid);
        }
        if (anyMappedRelocated) {
            damageAllOutputs();
        }
    }
    if (m_placementObserver.onViewStateChanged) {
        for (const ViewId vid : relocatedViews) {
            if (m_views.alive(vid)) {
                m_placementObserver.onViewStateChanged(m_placementObserver.userData, vid);
            }
        }
    }
    if (m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
    return true;
}

bool Compositor::activateWorkspace(WorkspaceId id)
{
    WorkspaceHot* const target = m_workspaces.hot(id);
    if (!target) {
        return false;
    }
    if (m_activeWorkspace == id && target->active) {
        return true;
    }
    if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    if (WorkspaceHot* const prev = m_workspaces.hot(m_activeWorkspace)) {
        prev->active = false;
    }
    target->active = true;
    m_activeWorkspace = id;

    for (const ViewId vid : m_views.ids()) {
        syncViewVisibility(vid);
    }
    damageAllOutputs();

    if (!isViewVisibleOnActiveWorkspace(m_input.activeView())) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onWorkspaceChanged) {
        m_placementObserver.onWorkspaceChanged(m_placementObserver.userData, m_activeWorkspace);
    }
    return true;
}

bool Compositor::activateWorkspaceByNumber(std::uint32_t number)
{
    const WorkspaceId id = workspaceByNumber(number);
    return id.isValid() && activateWorkspace(id);
}

WorkspaceId Compositor::workspaceByNumber(std::uint32_t number) const noexcept
{
    for (const WorkspaceId wid : m_workspaces.ids()) {
        if (const WorkspaceHot* const wh = m_workspaces.hot(wid); wh && wh->number == number) {
            return wid;
        }
    }
    return {};
}

WorkspaceId Compositor::workspaceByUuid(std::string_view uuid) const noexcept
{
    if (uuid.empty()) {
        return {};
    }
    for (const WorkspaceId wid : m_workspaceOrder) {
        if (const WorkspaceCold* const wc = m_workspaces.cold(wid); wc && wc->uuid == uuid) {
            return wid;
        }
    }
    return {};
}

std::uint32_t Compositor::workspacePosition(WorkspaceId id) const noexcept
{
    for (std::size_t i = 0; i < m_workspaceOrder.size(); ++i) {
        if (m_workspaceOrder[i] == id) {
            return static_cast<std::uint32_t>(i + 1);
        }
    }
    return 0;
}

WorkspaceId Compositor::workspaceAtPosition(std::uint32_t position) const noexcept
{
    if (position == 0 || position > m_workspaceOrder.size()) {
        return {};
    }
    return m_workspaceOrder[position - 1];
}

bool Compositor::isViewVisibleOnActiveWorkspace(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped || vh->minimized) {
        return false;
    }
    return vh->sticky || !m_activeWorkspace.isValid() || vh->workspace == m_activeWorkspace;
}

void Compositor::syncViewVisibility(ViewId viewId)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    const bool visible = isViewVisibleOnActiveWorkspace(viewId);
    m_scene.setEnabled(vh->viewRootNode, visible);
}

bool Compositor::moveViewToWorkspace(ViewId viewId, WorkspaceId workspaceId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !m_workspaces.alive(workspaceId)) {
        return false;
    }
    if (vh->workspace == workspaceId) {
        return true;
    }
    vh->workspace = workspaceId;
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (m_input.activeView() == viewId && !isViewVisibleOnActiveWorkspace(viewId)) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

ViewId Compositor::viewIdFromStableId(std::string_view stableId) const noexcept
{
    if (stableId.empty()) {
        return {};
    }
    for (const ViewId vid : m_views.ids()) {
        if (const ViewCold* const vc = m_views.cold(vid); vc && vc->stableId == stableId) {
            return vid;
        }
    }
    return {};
}

ViewId Compositor::viewIdFromSurface(SurfaceId surface) const noexcept
{
    const SurfaceHot* const sh = m_surfaces.hot(surface);
    if (!sh || !sh->xdgSurface.isValid()) {
        return {};
    }
    const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(sh->xdgSurface);
    if (!xdg || !xdg->toplevel.isValid()) {
        return {};
    }
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel);
    return tl ? tl->view : ViewId{};
}

bool Compositor::setViewGeometry(ViewId viewId, const RectI& geometry, bool interactive, bool forceConfigure)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || geometry.width <= 0 || geometry.height <= 0) {
        return false;
    }
    const RectI oldGeom = vh->geometry;
    const bool sizeChanged = (vh->geometry.width != geometry.width || vh->geometry.height != geometry.height);

    vh->geometry = geometry;
    vh->pendingGeometry = geometry;
    m_scene.setGeometry(vh->viewRootNode, geometry);
    if (!oldGeom.isEmpty()) {
        damageGlobalRect(oldGeom);
    }
    damageGlobalRect(geometry);

    if (vh->toplevel.isValid()) {
        if (XdgToplevelHot* const tl = m_xdgToplevels.hot(vh->toplevel)) {
            const bool resizingChanged = (interactive != tl->resizing);
            if (resizingChanged) {
                tl->resizing = interactive;
            }
            const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(tl->xdgSurface);
            if ((sizeChanged || resizingChanged || forceConfigure) && xdg && xdg->initialConfigureSent) {
                (void)m_xdgShell.sendToplevelConfigure(vh->toplevel, geometry.width, geometry.height);
            }
        }
    }

    if (vh->surface.isValid()) {
        updateSurfacePrimaryOutput(vh->surface);
        if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface); sh && sh->committed.primaryOutput.isValid()) {
            vh->output = sh->committed.primaryOutput;
        }
    }

    if (oldGeom != geometry && m_placementObserver.onViewGeometryChanged) {
        m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, viewId, geometry);
    }
    return true;
}

bool Compositor::setViewFloating(ViewId viewId, bool floating)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->floating == floating) {
        return true;
    }
    vh->floating = floating;
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewMaximized(ViewId viewId, bool maximized, bool forceConfigure)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr;
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    const bool prevMax = tl ? tl->maximized : false;
    if (prevMax == maximized) {
        if (forceConfigure && tl && vh->toplevel.isValid() && xdg && xdg->initialConfigureSent) {
            (void)m_xdgShell.sendToplevelConfigure(vh->toplevel, vh->geometry.width, vh->geometry.height);
        }
        return true;
    }
    if (tl) {
        tl->maximized = maximized;
    }

    RectI target = vh->geometry;
    if (maximized) {
        vh->preMaximizedGeometry = vh->geometry;
        if (const OutputHot* const oh = m_outputs.hot(vh->output)) {
            target = oh->logicalGeometry;
        }
    } else if (!vh->preMaximizedGeometry.isEmpty()) {
        target = vh->preMaximizedGeometry;
    }

    if (!target.isEmpty() && target != vh->geometry) {
        (void)setViewGeometry(viewId, target, /*interactive=*/false, /*forceConfigure=*/true);
    } else if (tl && vh->toplevel.isValid() && xdg && xdg->initialConfigureSent) {
        (void)m_xdgShell.sendToplevelConfigure(vh->toplevel, vh->geometry.width, vh->geometry.height);
    }

    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewFullscreen(ViewId viewId, bool fullscreen, bool forceConfigure)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr;
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    const bool prevFs = tl ? tl->fullscreen : false;
    if (prevFs == fullscreen) {
        if (forceConfigure && tl && vh->toplevel.isValid() && xdg && xdg->initialConfigureSent) {
            (void)m_xdgShell.sendToplevelConfigure(vh->toplevel, vh->geometry.width, vh->geometry.height);
        }
        return true;
    }
    if (tl) {
        tl->fullscreen = fullscreen;
    }

    RectI target = vh->geometry;
    if (fullscreen) {
        vh->preFullscreenGeometry = vh->geometry;
        if (const OutputHot* const oh = m_outputs.hot(vh->output)) {
            target = oh->logicalGeometry;
        }
    } else if (!vh->preFullscreenGeometry.isEmpty()) {
        target = vh->preFullscreenGeometry;
    }

    if (!target.isEmpty() && target != vh->geometry) {
        (void)setViewGeometry(viewId, target, /*interactive=*/false, /*forceConfigure=*/true);
    } else if (tl && vh->toplevel.isValid() && xdg && xdg->initialConfigureSent) {
        (void)m_xdgShell.sendToplevelConfigure(vh->toplevel, vh->geometry.width, vh->geometry.height);
    }

    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewMinimized(ViewId viewId, bool minimized)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->minimized == minimized) {
        return true;
    }
    vh->minimized = minimized;
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (minimized && m_input.activeView() == viewId) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewSticky(ViewId viewId, bool sticky)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->sticky == sticky) {
        return true;
    }
    vh->sticky = sticky;
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewKeepAbove(ViewId viewId, bool keepAbove)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->keepAbove == keepAbove) {
        return true;
    }
    vh->keepAbove = keepAbove;
    if (keepAbove) {
        vh->keepBelow = false;
        raiseView(viewId);
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewKeepBelow(ViewId viewId, bool keepBelow)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->keepBelow == keepBelow) {
        return true;
    }
    vh->keepBelow = keepBelow;
    if (keepBelow) {
        vh->keepAbove = false;
        lowerView(viewId);
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewNoBorder(ViewId viewId, bool noBorder)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->noBorder == noBorder) {
        return true;
    }
    vh->noBorder = noBorder;
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::moveViewToOutput(ViewId viewId, OutputId outputId)
{
    ViewHot* const vh = m_views.hot(viewId);
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!vh || !oh) {
        return false;
    }
    vh->output = outputId;
    const RectI outRect = oh->logicalGeometry;
    const std::int32_t w = std::min(vh->geometry.width > 0 ? vh->geometry.width : outRect.width / 2, outRect.width);
    const std::int32_t h = std::min(vh->geometry.height > 0 ? vh->geometry.height : outRect.height / 2, outRect.height);
    const std::int32_t nx = outRect.x + std::max<std::int32_t>(0, (outRect.width - w) / 2);
    const std::int32_t ny = outRect.y + std::max<std::int32_t>(0, (outRect.height - h) / 2);
    return setViewGeometry(viewId, RectI{nx, ny, w, h}, /*interactive=*/false);
}

void Compositor::closeView(ViewId viewId)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (vh && vh->toplevel.isValid()) {
        m_xdgShell.sendToplevelClose(vh->toplevel);
    }
}

void Compositor::notifyViewMetadataChanged(ViewId viewId)
{
    if (m_views.alive(viewId) && m_placementObserver.onViewMetadataChanged) {
        m_placementObserver.onViewMetadataChanged(m_placementObserver.userData, viewId);
    }
}

std::uint64_t Compositor::beginLayoutTransaction(std::span<const LayoutTransactionTarget> targets,
                                                 std::uint64_t timeoutNs)
{
    const std::uint64_t nowNs = currentMonotonicNs();
    const std::uint64_t txId = m_layoutTransactions.beginTransaction(*this, targets, nowNs, timeoutNs);
    if (txId != 0) {
        (void)m_layoutTransactions.tryComplete(*this, nowNs);
    }
    return txId;
}

void Compositor::applyTransactionViewGeometry(ViewId viewId, const RectI& targetRect, bool cropLateClient,
                                              std::uint32_t expectedSerial)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    const RectI oldGeom = vh->geometry;
    vh->geometry = targetRect;
    vh->pendingGeometry = targetRect;
    vh->croppedLateClient = cropLateClient;
    vh->cropExpectedSerial = cropLateClient ? expectedSerial : 0;

    m_scene.setGeometry(vh->viewRootNode, targetRect);
    m_scene.setClipChildren(vh->viewRootNode, cropLateClient);
    if (!oldGeom.isEmpty()) {
        damageGlobalRect(oldGeom);
    }
    damageGlobalRect(targetRect);

    if (vh->surface.isValid()) {
        updateSurfacePrimaryOutput(vh->surface);
        if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface); sh && sh->committed.primaryOutput.isValid()) {
            vh->output = sh->committed.primaryOutput;
        }
    }
    if (oldGeom != targetRect && m_placementObserver.onViewGeometryChanged) {
        m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, viewId, targetRect);
    }
}

void Compositor::drainUnlockedCommits()
{
    drainCommits();
}

void Compositor::requestInteractiveMove(XdgToplevelId toplevelId, wl_client* client, std::uint32_t serial)
{
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl || !tl->view.isValid()) {
        return;
    }
    std::uint32_t triggerButton = 0;
    if (!m_wlSeat.matchesLastButtonPress(client, serial, &triggerButton)) {
        return;
    }
    const auto& pressed = m_input.pressedButtons();
    if (std::find(pressed.begin(), pressed.end(), triggerButton) == pressed.end()) {
        return;
    }
    (void)beginInteractiveMove(tl->view, triggerButton);
}

void Compositor::requestInteractiveResize(XdgToplevelId toplevelId, wl_client* client, std::uint32_t serial,
                                          std::uint32_t edges)
{
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    constexpr std::uint32_t kAllEdges = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM
        | XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    constexpr std::uint32_t kVerticalBoth = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    constexpr std::uint32_t kHorizontalBoth = XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    if (!tl || !tl->view.isValid() || edges == 0 || (edges & ~kAllEdges) != 0
        || (edges & kVerticalBoth) == kVerticalBoth || (edges & kHorizontalBoth) == kHorizontalBoth) {
        return;
    }
    std::uint32_t triggerButton = 0;
    if (!m_wlSeat.matchesLastButtonPress(client, serial, &triggerButton)) {
        return;
    }
    const auto& pressed = m_input.pressedButtons();
    if (std::find(pressed.begin(), pressed.end(), triggerButton) == pressed.end()) {
        return;
    }
    (void)beginInteractiveResize(tl->view, edges, triggerButton);
}

bool Compositor::beginInteractiveMove(ViewId viewId, std::uint32_t triggerButton)
{
    if (!isViewVisibleOnActiveWorkspace(viewId)) {
        return false;
    }
    if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    ViewHot* vh = m_views.hot(viewId);
    if (!vh || !isViewVisibleOnActiveWorkspace(viewId)) {
        return false;
    }

    vh->interactiveMoving = true;
    vh->interactiveResizing = false;
    vh->resizeEdges = 0;

    m_interactiveGrab = InteractiveGrabState{};
    m_interactiveGrab.kind = InteractiveGrabKind::Move;
    m_interactiveGrab.view = viewId;
    m_interactiveGrab.triggerButton = triggerButton;
    m_interactiveGrab.startPointerX = m_input.pointerX();
    m_interactiveGrab.startPointerY = m_input.pointerY();
    m_interactiveGrab.startGeometry = vh->geometry;

    // Revoke client pointer focus while the compositor owns the interactive grab.
    m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
    raiseView(viewId);
    focusView(viewId);

    vh = m_views.hot(viewId);
    if (!vh || m_interactiveGrab.kind != InteractiveGrabKind::Move || m_interactiveGrab.view != viewId) {
        return false;
    }
    if (m_placementObserver.onViewMoveResizeStarted) {
        m_interactiveGrab.handledByPlacement = m_placementObserver.onViewMoveResizeStarted(
            m_placementObserver.userData, viewId, /*isResize=*/false, 0, vh->geometry);
    }
    return true;
}

bool Compositor::beginInteractiveResize(ViewId viewId, std::uint32_t edges, std::uint32_t triggerButton)
{
    constexpr std::uint32_t kAllEdges = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM
        | XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    constexpr std::uint32_t kVerticalBoth = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    constexpr std::uint32_t kHorizontalBoth = XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    if (edges == 0 || (edges & ~kAllEdges) != 0 || (edges & kVerticalBoth) == kVerticalBoth
        || (edges & kHorizontalBoth) == kHorizontalBoth || !isViewVisibleOnActiveWorkspace(viewId)) {
        return false;
    }
    if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    ViewHot* vh = m_views.hot(viewId);
    if (!vh || !isViewVisibleOnActiveWorkspace(viewId)) {
        return false;
    }

    vh->interactiveMoving = false;
    vh->interactiveResizing = true;
    vh->resizeEdges = edges;
    if (XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr) {
        tl->resizing = true;
    }

    m_interactiveGrab = InteractiveGrabState{};
    m_interactiveGrab.kind = InteractiveGrabKind::Resize;
    m_interactiveGrab.view = viewId;
    m_interactiveGrab.edges = edges;
    m_interactiveGrab.triggerButton = triggerButton;
    m_interactiveGrab.startPointerX = m_input.pointerX();
    m_interactiveGrab.startPointerY = m_input.pointerY();
    m_interactiveGrab.startGeometry = vh->geometry;

    // Revoke client pointer focus while the compositor owns the interactive grab.
    m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
    raiseView(viewId);
    focusView(viewId);

    vh = m_views.hot(viewId);
    if (!vh || m_interactiveGrab.kind != InteractiveGrabKind::Resize || m_interactiveGrab.view != viewId) {
        return false;
    }
    if (m_placementObserver.onViewMoveResizeStarted) {
        m_interactiveGrab.handledByPlacement = m_placementObserver.onViewMoveResizeStarted(
            m_placementObserver.userData, viewId, /*isResize=*/true, edges, vh->geometry);
    }
    return true;
}

RectI Compositor::computeInteractiveResizeRect(const ViewHot& vh, const RectI& startGeom, std::uint32_t edges,
                                               std::int32_t dxTotal, std::int32_t dyTotal) const noexcept
{
    std::int64_t left = startGeom.x;
    std::int64_t top = startGeom.y;
    std::int64_t right = startGeom.right64();
    std::int64_t bottom = startGeom.bottom64();

    std::int64_t minW = 32;
    std::int64_t minH = 32;
    std::int64_t maxW = 0;
    std::int64_t maxH = 0;
    if (const XdgToplevelHot* const tl = vh.toplevel.isValid() ? m_xdgToplevels.hot(vh.toplevel) : nullptr) {
        if (tl->minWidth > minW) {
            minW = tl->minWidth;
        }
        if (tl->minHeight > minH) {
            minH = tl->minHeight;
        }
        maxW = tl->maxWidth;
        maxH = tl->maxHeight;
    }
    if (maxW > 0) {
        minW = std::max<std::int64_t>(1, std::min(minW, maxW));
    }
    if (maxH > 0) {
        minH = std::max<std::int64_t>(1, std::min(minH, maxH));
    }

    if ((edges & XDG_TOPLEVEL_RESIZE_EDGE_LEFT) != 0) {
        left += dxTotal;
        if (right - left < minW) {
            left = right - minW;
        }
        if (maxW > 0 && right - left > maxW) {
            left = right - maxW;
        }
    } else if ((edges & XDG_TOPLEVEL_RESIZE_EDGE_RIGHT) != 0) {
        right += dxTotal;
        if (right - left < minW) {
            right = left + minW;
        }
        if (maxW > 0 && right - left > maxW) {
            right = left + maxW;
        }
    }

    if ((edges & XDG_TOPLEVEL_RESIZE_EDGE_TOP) != 0) {
        top += dyTotal;
        if (bottom - top < minH) {
            top = bottom - minH;
        }
        if (maxH > 0 && bottom - top > maxH) {
            top = bottom - maxH;
        }
    } else if ((edges & XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM) != 0) {
        bottom += dyTotal;
        if (bottom - top < minH) {
            bottom = top + minH;
        }
        if (maxH > 0 && bottom - top > maxH) {
            bottom = top + maxH;
        }
    }

    const std::int64_t clampedW = std::max<std::int64_t>(minW, right - left);
    const std::int64_t clampedH = std::max<std::int64_t>(minH, bottom - top);
    return RectI::fromEdges(left, top, left + clampedW, top + clampedH);
}

void Compositor::updateInteractiveGrabMotion(double globalX, double globalY)
{
    if (m_interactiveGrab.kind == InteractiveGrabKind::None) {
        return;
    }
    ViewHot* const vh = m_views.hot(m_interactiveGrab.view);
    if (!vh || !vh->mapped) {
        endInteractiveGrab(/*cancelled=*/true);
        return;
    }

    const std::int32_t dxTotal = static_cast<std::int32_t>(std::lround(globalX - m_interactiveGrab.startPointerX));
    const std::int32_t dyTotal = static_cast<std::int32_t>(std::lround(globalY - m_interactiveGrab.startPointerY));

    if (m_interactiveGrab.kind == InteractiveGrabKind::Move) {
        const RectI moved{m_interactiveGrab.startGeometry.x + dxTotal, m_interactiveGrab.startGeometry.y + dyTotal,
                          vh->geometry.width, vh->geometry.height};
        if (moved != vh->geometry) {
            const RectI oldGeom = vh->geometry;
            vh->geometry = moved;
            vh->pendingGeometry = moved;
            m_scene.setPosition(vh->viewRootNode, moved.x, moved.y);
            if (!oldGeom.isEmpty()) {
                damageGlobalRect(oldGeom);
            }
            damageGlobalRect(moved);
            if (vh->surface.isValid()) {
                updateSurfacePrimaryOutput(vh->surface);
                if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface);
                    sh && sh->committed.primaryOutput.isValid()) {
                    vh->output = sh->committed.primaryOutput;
                }
            }
            if (m_placementObserver.onViewGeometryChanged) {
                m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, m_interactiveGrab.view, moved);
            }
        }
        if (m_placementObserver.onViewMoveResizeUpdated) {
            m_placementObserver.onViewMoveResizeUpdated(m_placementObserver.userData, m_interactiveGrab.view,
                                                        /*isResize=*/false, 0, globalX, globalY, dxTotal, dyTotal);
        }
        return;
    }

    if (m_interactiveGrab.kind == InteractiveGrabKind::Resize) {
        if (m_interactiveGrab.handledByPlacement) {
            if (m_placementObserver.onViewMoveResizeUpdated) {
                m_placementObserver.onViewMoveResizeUpdated(m_placementObserver.userData, m_interactiveGrab.view,
                                                            /*isResize=*/true, m_interactiveGrab.edges, globalX,
                                                            globalY, dxTotal, dyTotal);
            }
        } else {
            const RectI nextRect = computeInteractiveResizeRect(*vh, m_interactiveGrab.startGeometry,
                                                                m_interactiveGrab.edges, dxTotal, dyTotal);
            const LayoutTransactionTarget target{m_interactiveGrab.view, nextRect, /*resizing=*/true};
            (void)beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
            if (m_placementObserver.onViewMoveResizeUpdated) {
                m_placementObserver.onViewMoveResizeUpdated(m_placementObserver.userData, m_interactiveGrab.view,
                                                            /*isResize=*/true, m_interactiveGrab.edges, globalX,
                                                            globalY, dxTotal, dyTotal);
            }
        }
    }
}

void Compositor::endInteractiveGrab(bool cancelled)
{
    if (m_interactiveGrab.kind == InteractiveGrabKind::None) {
        return;
    }
    const InteractiveGrabState grab = m_interactiveGrab;
    m_interactiveGrab = InteractiveGrabState{};

    const bool isResize = (grab.kind == InteractiveGrabKind::Resize);
    if (ViewHot* const vh = m_views.hot(grab.view)) {
        vh->interactiveMoving = false;
        vh->interactiveResizing = false;
        vh->resizeEdges = 0;
        if (isResize) {
            if (!grab.handledByPlacement) {
                m_layoutTransactions.cancel(*this);
                const RectI finalRect = cancelled ? grab.startGeometry : vh->geometry;
                (void)setViewGeometry(grab.view, finalRect, /*interactive=*/false, /*forceConfigure=*/true);
            } else if (XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr) {
                tl->resizing = false;
            }
        } else if (cancelled && !grab.handledByPlacement) {
            (void)setViewGeometry(grab.view, grab.startGeometry, /*interactive=*/false);
        }
    }

    if (m_placementObserver.onViewMoveResizeFinished) {
        m_placementObserver.onViewMoveResizeFinished(m_placementObserver.userData, grab.view, isResize, cancelled);
    }
}

void Compositor::handleSurfaceActivationRequest(SurfaceId targetSurface, SurfaceId /*sourceSurface*/,
                                                std::string_view appId)
{
    const ViewId viewId = viewIdFromSurface(targetSurface);
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped) {
        return;
    }
    if (isViewVisibleOnActiveWorkspace(viewId)) {
        raiseView(viewId);
        focusView(viewId);
    } else if (!vh->urgent) {
        vh->urgent = true;
        if (m_placementObserver.onViewStateChanged) {
            m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
        }
    }
    if (m_placementObserver.onActivationRequested) {
        m_placementObserver.onActivationRequested(m_placementObserver.userData, viewId, appId);
    }
}

void Compositor::setToplevelDialog(XdgToplevelId toplevelId, bool isDialog)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl) {
        return;
    }
    bool changed = (tl->isDialog != isDialog);
    tl->isDialog = isDialog;
    if (isDialog) {
        if (ViewHot* const vh = m_views.hot(tl->view); vh && !vh->floating) {
            vh->floating = true;
            changed = true;
        }
    }
    if (changed && m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, tl->view);
    }
}

void Compositor::setToplevelModal(XdgToplevelId toplevelId, bool isModal)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl || tl->isModal == isModal) {
        return;
    }
    tl->isModal = isModal;
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, tl->view);
    }
}

void Compositor::setToplevelIcon(XdgToplevelId toplevelId, ToplevelIconData icon)
{
    XdgToplevelCold* const tlc = m_xdgToplevels.cold(toplevelId);
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl || !tlc) {
        return;
    }
    tlc->icon = std::move(icon);
    notifyViewMetadataChanged(tl->view);
}

void Compositor::setForeignParent(XdgToplevelId childToplevel, XdgToplevelId parentToplevel)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(childToplevel);
    if (!tl) {
        return;
    }
    if (tl->foreignParent == parentToplevel && !tl->parent.isValid()) {
        return;
    }
    tl->parent = {};
    tl->foreignParent = parentToplevel;
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, tl->view);
    }
}

void Compositor::clearForeignParent(XdgToplevelId childToplevel, XdgToplevelId expectedParent)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(childToplevel);
    if (!tl || !tl->foreignParent.isValid() || (expectedParent.isValid() && tl->foreignParent != expectedParent)) {
        return;
    }
    tl->foreignParent = {};
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, tl->view);
    }
}

} // namespace Phosphor
