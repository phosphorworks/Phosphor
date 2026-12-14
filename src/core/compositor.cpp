// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>

#include "xdg-shell-server-protocol.h"
#include <wayland-server-protocol.h>

#include <algorithm>
#include <cmath>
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

    if (!m_shmManager.init(dpy) || !m_wlCompositor.init(*this, dpy) || !m_wlSubcompositor.init(*this, dpy)
        || !m_outputManager.init(*this, dpy) || !m_xdgShell.init(*this, dpy)) {
        shutdown();
        return false;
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

    m_xdgShell.destroy();
    m_outputManager.destroy();
    m_wlSubcompositor.destroy();
    m_wlCompositor.destroy();

    // Destroying the display invokes client resource destructors while slot maps
    // and protocol binding maps are still alive.
    m_display.destroy();

    m_xdgShell.clearBindings();
    m_wlSubcompositor.clearBindings();
    m_wlCompositor.clearBindings();

    for (auto& [id, node] : m_bufferDestroyNodes) {
        if (node) {
            wl_list_remove(&node->listener.link);
        }
    }
    m_bufferDestroyNodes.clear();

    m_commitQueues.clear();
    m_pendingFrameCallbacks.clear();
    m_flushCallbacksScratch.clear();
    m_stackingOrder.clear();
    m_bufferResourceMap.clear();
    m_views.clear();
    m_xdgPopups.clear();
    m_xdgToplevels.clear();
    m_xdgSurfaces.clear();
    m_xdgPositioners.clear();
    m_regions.clear();
    m_frameCallbacks.clear();
    m_buffers.clear();
    m_subsurfaces.clear();
    m_surfaces.clear();
    m_outputs.clear();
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

    OutputCold cold;
    cold.name = spec.name;
    cold.description = "Phosphor headless output " + spec.name;
    cold.make = "Phosphor";
    cold.model = "Headless";
    cold.serial = spec.name;

    const OutputId id = m_outputs.emplace(hot, std::move(cold));
    const NodeId outNode = m_scene.createNode(NodeKind::Output, m_scene.root(), spec.name);
    m_scene.setGeometry(outNode, hot.logicalGeometry);
    m_scene.setOutput(outNode, id);
    if (OutputHot* h = m_outputs.hot(id)) {
        h->sceneNode = outNode;
    }

    if (!m_outputManager.publishOutput(id)) {
        removeOutput(id);
        return {};
    }
    return id;
}

bool Compositor::removeOutput(OutputId id)
{
    const OutputHot* const h = m_outputs.hot(id);
    if (!h) {
        return false;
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
        m_usedOutputBits &= ~bit;
    }

    for (const SurfaceId sid : m_surfaces.ids()) {
        const SurfaceHot* const sh = m_surfaces.hot(sid);
        if (sh && sh->committed.mapped && !sh->committed.primaryOutput.isValid()) {
            updateSurfacePrimaryOutput(sid);
        }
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

    // Detach and unmap child subsurfaces before destroying this surface's containerNode.
    std::vector<SurfaceId> orphanedSubsurfaces;
    for (const SubsurfaceId subId : m_subsurfaces.ids()) {
        SubsurfaceHot* const sub = m_subsurfaces.hot(subId);
        if (!sub || sub->parentSurface != id) {
            continue;
        }
        sub->parentSurface = {};
        if (SurfaceHot* const childSurf = m_surfaces.hot(sub->surface)) {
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
                    popSurf->committed.mapped = false;
                    m_scene.setEnabled(popSurf->containerNode, false);
                    m_scene.setEnabled(popSurf->contentNode, false);
                    m_scene.reparent(popSurf->containerNode, m_scene.root());
                    clearSurfaceOutputs(pop->surface);
                }
            }
        }

        if (const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(ownXdgSurface)) {
            if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
                if (ViewHot* const vh = m_views.hot(tl->view)) {
                    vh->mapped = false;
                    m_scene.setEnabled(vh->viewRootNode, false);
                }
            }
        }
    }

    if (ownSubsurface.isValid()) {
        if (SubsurfaceHot* const sub = m_subsurfaces.hot(ownSubsurface)) {
            sub->surface = {};
            sub->parentSurface = {};
        }
    }

    // Destroy uncommitted and queued frame callbacks for this surface.
    destroyFrameCallbackList(sc->pending.frameCallbacks);
    auto dropped = m_commitQueues.purgeSurface(id);
    for (SurfaceStateSnapshot& snap : dropped) {
        destroyFrameCallbackList(snap.frameCallbacks);
    }

    std::vector<SyncChildLock> lockedChildren;
    lockedChildren.swap(sc->syncChildLockedCommits);

    if (committedBuffer.isValid()) {
        h->committed.buffer = {};
        releaseSurfaceBuffer(committedBuffer);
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
    XdgToplevelId cur = toplevel;
    std::uint32_t depth = 0;
    while (cur.isValid() && depth < 64) {
        if (cur == candidateAncestor) {
            return true;
        }
        const XdgToplevelHot* const tl = m_xdgToplevels.hot(cur);
        if (!tl) {
            return false;
        }
        cur = tl->parent;
        ++depth;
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

    const bool syncLocked = isEffectivelySynchronized(id);
    const std::uint32_t initialLocks = syncLocked ? 1u : 0u;
    const CommitId commitId = m_commitQueues.enqueue(id, std::move(snap), initialLocks);
    if (!commitId.isValid()) {
        destroyFrameCallbackList(snap.frameCallbacks);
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

    drainCommits();
    return true;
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
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    if (!sh || !sc) {
        destroyFrameCallbackList(snapshot.frameCallbacks);
        return;
    }

    if (snapshot.scaleChanged) {
        sh->committed.bufferScale = std::max<std::int32_t>(1, snapshot.bufferScale);
    }
    if (snapshot.transformChanged) {
        sh->committed.bufferTransform = snapshot.bufferTransform;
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
        destroyFrameCallbackList(snapshot.frameCallbacks);
        if (xdgc && xdgc->resource) {
            wl_resource_post_error(xdgc->resource, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                                   "buffer attached before xdg_surface configure was acknowledged");
        }
        return;
    }

    const bool isNullBufferUnmap = snapshot.bufferAttached && !snapshot.buffer.isValid();
    if (snapshot.bufferAttached) {
        const BufferId oldBuffer = sh->committed.buffer;
        sh->committed.buffer = snapshot.buffer;
        if (oldBuffer.isValid() && oldBuffer != snapshot.buffer) {
            releaseSurfaceBuffer(oldBuffer);
        }
        if (isNullBufferUnmap) {
            sh->committed.bufferWidth = 0;
            sh->committed.bufferHeight = 0;
            sh->committed.surfaceWidth = 0;
            sh->committed.surfaceHeight = 0;
            sh->committed.mapped = false;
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
    }

    if (sh->committed.buffer.isValid()
        && (snapshot.bufferAttached || snapshot.scaleChanged || snapshot.transformChanged)) {
        if (const BufferHot* const bh = m_buffers.hot(sh->committed.buffer)) {
            const std::int32_t scale = std::max<std::int32_t>(1, sh->committed.bufferScale);
            if ((bh->width % scale) != 0 || (bh->height % scale) != 0) {
                destroyFrameCallbackList(snapshot.frameCallbacks);
                if (sc->resource) {
                    wl_resource_post_error(sc->resource, WL_SURFACE_ERROR_INVALID_SIZE,
                                           "buffer dimensions must be a multiple of buffer scale");
                }
                return;
            }
            std::int32_t surfW = std::max<std::int32_t>(1, bh->width / scale);
            std::int32_t surfH = std::max<std::int32_t>(1, bh->height / scale);
            if (isRotated90Or270(sh->committed.bufferTransform)) {
                std::swap(surfW, surfH);
            }
            sh->committed.bufferWidth = bh->width;
            sh->committed.bufferHeight = bh->height;
            sh->committed.surfaceWidth = surfW;
            sh->committed.surfaceHeight = surfH;
            sh->committed.mapped = true;
            m_scene.setSize(sh->contentNode, surfW, surfH);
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
    const bool contentVisible = sh->committed.mapped && hasLiveMappableRole && (!xdg || xdg->configured);
    m_scene.setEnabled(sh->containerNode, contentVisible);
    m_scene.setEnabled(sh->contentNode, contentVisible);

    if (xdg && xdg->toplevel.isValid()) {
        if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
            if (ViewHot* const vh = m_views.hot(tl->view)) {
                vh->mapped = contentVisible;
                vh->geometry.width = sh->committed.surfaceWidth;
                vh->geometry.height = sh->committed.surfaceHeight;
                m_scene.setEnabled(vh->viewRootNode, vh->mapped);
            }
        }
    }

    if (contentVisible) {
        updateSurfacePrimaryOutput(surfaceId);
    } else {
        clearSurfaceOutputs(surfaceId);
    }

    // Unlock any synchronized child subsurface commits gated on this parent commit.
    unlockSynchronizedChildren(surfaceId);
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
    const std::int64_t surfArea = static_cast<std::int64_t>(std::max(1, surfRect.width))
        * static_cast<std::int64_t>(std::max(1, surfRect.height));

    std::uint64_t newMask = 0;
    OutputId bestOutput;
    std::int64_t bestArea = 0;

    const auto& outIds = m_outputs.ids();
    for (const OutputId outId : outIds) {
        const OutputHot* const oh = m_outputs.hot(outId);
        if (!oh || !oh->enabled) {
            continue;
        }
        const RectI overlap = surfRect.intersected(oh->logicalGeometry);
        const std::int64_t area = static_cast<std::int64_t>(overlap.width) * static_cast<std::int64_t>(overlap.height);
        if (area * 10 > surfArea) {
            newMask |= (std::uint64_t{1} << oh->bitIndex);
            if (area > bestArea) {
                bestArea = area;
                bestOutput = outId;
            }
        }
    }
    if (!bestOutput.isValid() && !outIds.empty()) {
        bestOutput = outIds.front();
        if (const OutputHot* const oh = m_outputs.hot(bestOutput)) {
            newMask |= (std::uint64_t{1} << oh->bitIndex);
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
            if (!oh) {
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

void Compositor::releaseSurfaceBuffer(BufferId bufferId)
{
    if (const BufferCold* const bc = m_buffers.cold(bufferId)) {
        if (bc->resource) {
            wl_buffer_send_release(bc->resource);
        }
    }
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
    for (const SurfaceId sid : comp->m_surfaces.ids()) {
        if (SurfaceHot* const sh = comp->m_surfaces.hot(sid)) {
            if (sh->committed.buffer == id) {
                sh->committed.buffer = {};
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
            *h = hot;
        }
        return existing;
    }
    BufferCold cold;
    cold.resource = resource;
    const BufferId id = m_buffers.emplace(hot, cold);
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

void Compositor::unregisterBufferByResource(wl_resource* resource)
{
    const auto it = m_bufferResourceMap.find(resource);
    if (it == m_bufferResourceMap.end()) {
        return;
    }
    const BufferId id = it->second;
    m_bufferResourceMap.erase(it);

    if (const auto nodeIt = m_bufferDestroyNodes.find(id); nodeIt != m_bufferDestroyNodes.end()) {
        if (nodeIt->second) {
            wl_list_remove(&nodeIt->second->listener.link);
        }
        m_bufferDestroyNodes.erase(nodeIt);
    }
    for (const SurfaceId sid : m_surfaces.ids()) {
        if (SurfaceHot* const sh = m_surfaces.hot(sid)) {
            if (sh->committed.buffer == id) {
                sh->committed.buffer = {};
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

BufferId Compositor::findBufferByResource(wl_resource* resource) const noexcept
{
    const auto it = m_bufferResourceMap.find(resource);
    return it == m_bufferResourceMap.end() ? BufferId{} : it->second;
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
    if (!m_outputs.empty()) {
        viewHot.output = m_outputs.ids().front();
    }
    const ViewId viewId = m_views.emplace(viewHot, ViewCold{});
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

void Compositor::flushFrameCallbacks(std::uint32_t timestampMs)
{
    if (m_pendingFrameCallbacks.empty()) {
        return;
    }
    m_flushCallbacksScratch.clear();
    m_flushCallbacksScratch.swap(m_pendingFrameCallbacks);
    for (const FrameCallbackId cbId : m_flushCallbacksScratch) {
        if (const FrameCallbackCold* const c = m_frameCallbacks.cold(cbId)) {
            wl_resource* const res = c->resource;
            m_frameCallbacks.erase(cbId);
            if (res) {
                wl_callback_send_done(res, timestampMs);
                wl_resource_destroy(res);
            }
        }
    }
    m_flushCallbacksScratch.clear();
}

void Compositor::tickFrame(std::uint32_t timestampMs)
{
    // 1. Apply ready commits in FIFO order.
    drainCommits();

    // 2. Flatten scene into the per-frame arena (drawList exits scope before arena reset).
    {
        auto drawList = m_frameArena.makeVector<DrawListEntry>(m_scene.nodeCount());
        m_scene.flattenAll(drawList);
        m_lastFlattenedDrawCount = drawList.size();
    }
    m_scene.clearDirty();

    // 3. Deliver frame callbacks and flush clients.
    flushFrameCallbacks(timestampMs);
    m_display.flushClients();

    // 4. Reset per-frame arena after every frame pass (workspace#32 rule 6).
    m_frameArena.reset();
}

} // namespace Phosphor
