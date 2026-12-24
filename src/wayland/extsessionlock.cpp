// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/ExtSessionLock.h>

#include <core/Compositor.h>

#include "ext-session-lock-v1-server-protocol.h"
#include <wayland-server-core.h>

#include <algorithm>

namespace Phosphor {

ExtSessionLockGlobal::~ExtSessionLockGlobal()
{
    destroy();
    clearBindings();
}

bool ExtSessionLockGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_global = wl_global_create(display, &ext_session_lock_manager_v1_interface, Version, this, &bindManager);
    return m_global != nullptr;
}

void ExtSessionLockGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void ExtSessionLockGlobal::clearBindings()
{
    for (auto& [res, _] : m_surfaceBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_surfaceBindings.clear();
    for (auto& [res, _] : m_lockBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_lockBindings.clear();
    m_activeLockResource = nullptr;
    m_pendingLockedOutputsMask = 0;
    m_locked = false;
    m_compositor = nullptr;
}

std::uint32_t ExtSessionLockGlobal::sendSurfaceConfigure(SessionLockSurfaceId lockSurfId, std::uint32_t width,
                                                         std::uint32_t height)
{
    if (!m_compositor) {
        return 0;
    }
    SessionLockSurfaceHot* const lh = m_compositor->sessionLockSurfaces().hot(lockSurfId);
    SessionLockSurfaceCold* const lc = m_compositor->sessionLockSurfaces().cold(lockSurfId);
    if (!lh || !lh->active || !lc || !lc->resource) {
        return 0;
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    lh->lastSentSerial = serial;
    lc->pendingConfigures.push_back(SessionLockConfigure{
        .serial = serial,
        .width = static_cast<std::int32_t>(width),
        .height = static_cast<std::int32_t>(height),
    });
    if (lc->pendingConfigures.size() > 128) {
        lc->pendingConfigures.erase(lc->pendingConfigures.begin());
    }
    ext_session_lock_surface_v1_send_configure(lc->resource, serial, width, height);
    return serial;
}

void ExtSessionLockGlobal::onOutputResized(OutputId outputId)
{
    if (!m_compositor) {
        return;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(outputId);
    if (!oh || !oh->enabled) {
        return;
    }
    for (const SessionLockSurfaceId lsid : m_compositor->sessionLockSurfaces().ids()) {
        const SessionLockSurfaceHot* const lh = m_compositor->sessionLockSurfaces().hot(lsid);
        if (lh && lh->active && lh->output == outputId) {
            (void)sendSurfaceConfigure(
                lsid, static_cast<std::uint32_t>(std::max<std::int32_t>(1, oh->logicalGeometry.width)),
                static_cast<std::uint32_t>(std::max<std::int32_t>(1, oh->logicalGeometry.height)));
        }
    }
}

void ExtSessionLockGlobal::onOutputPresented(OutputId outputId)
{
    if (!m_compositor || m_pendingLockedOutputsMask == 0) {
        return;
    }
    if (const OutputHot* const oh = m_compositor->outputs().hot(outputId); oh && oh->bitIndex < 64) {
        m_pendingLockedOutputsMask &= ~(std::uint64_t{1} << oh->bitIndex);
    }
    maybeEmitPendingLocked();
}

void ExtSessionLockGlobal::onOutputAvailabilityChanged()
{
    if (!m_compositor || m_pendingLockedOutputsMask == 0) {
        return;
    }
    std::uint64_t liveEnabledMask = 0;
    for (const OutputId oid : m_compositor->outputs().ids()) {
        if (const OutputHot* const oh = m_compositor->outputs().hot(oid);
            oh && oh->enabled && !m_compositor->isOutputHardwarePoweredOff(oid, *oh) && oh->bitIndex < 64) {
            liveEnabledMask |= (std::uint64_t{1} << oh->bitIndex);
        }
    }
    m_pendingLockedOutputsMask &= liveEnabledMask;
    maybeEmitPendingLocked();
}

void ExtSessionLockGlobal::maybeEmitPendingLocked()
{
    if (m_pendingLockedOutputsMask != 0 || !m_locked) {
        return;
    }
    // Without a lock client, the outputs show the black backdrop, and the session is locked all the same.
    if (const auto it = m_lockBindings.find(m_activeLockResource);
        it != m_lockBindings.end() && it->second && !it->second->lockedSent && !it->second->finishedSent) {
        it->second->lockedSent = true;
        ext_session_lock_v1_send_locked(m_activeLockResource);
    }
    if (m_compositor) {
        m_compositor->notifySessionLockLatched();
    }
}

void ExtSessionLockGlobal::orphanLock(LockBinding& binding)
{
    // The outputs that have not shown a locked frame yet stay in the mask.
    binding.active = false;
    m_activeLockResource = nullptr;
    if (m_compositor) {
        m_compositor->onSessionLockClientLost();
    }
}

void ExtSessionLockGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<ExtSessionLockGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &ext_session_lock_manager_v1_interface,
                                          static_cast<int>(std::min(version, Version)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct ext_session_lock_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .lock = &mgrLock,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void ExtSessionLockGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtSessionLockGlobal::mgrLock(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<ExtSessionLockGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }

    wl_resource* lockRes =
        wl_resource_create(client, &ext_session_lock_v1_interface, wl_resource_get_version(resource), id);
    if (!lockRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<LockBinding>();
    binding->owner = self;
    binding->resource = lockRes;
    LockBinding* raw = binding.get();
    self->m_lockBindings[lockRes] = std::move(binding);

    static constexpr struct ext_session_lock_v1_interface kLockIface = {
        .destroy = &lockDestroy,
        .get_lock_surface = &lockGetLockSurface,
        .unlock_and_destroy = &lockUnlockAndDestroy,
    };
    wl_resource_set_implementation(lockRes, &kLockIface, raw, [](wl_resource* r) {
        auto* b = static_cast<LockBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        ExtSessionLockGlobal* owner = b->owner;
        if (owner->m_activeLockResource == r) {
            // Per ext-session-lock-v1, the session stays locked when the lock client dies after
            // locked. It stays locked before locked too: the user asked for a lock.
            owner->orphanLock(*b);
        }
        owner->m_lockBindings.erase(r);
    });

    if (self->m_locked && self->m_activeLockResource) {
        raw->finishedSent = true;
        ext_session_lock_v1_send_finished(lockRes);
        return;
    }

    self->m_activeLockResource = lockRes;
    raw->active = true;
    if (self->m_locked) {
        // The last lock client is gone. The outputs show the locked frame already, or
        // maybeEmitPendingLocked() sends locked when they do.
        raw->takeover = true;
        if (self->m_pendingLockedOutputsMask == 0) {
            raw->lockedSent = true;
            ext_session_lock_v1_send_locked(lockRes);
        }
        return;
    }
    self->m_locked = true;

    // On presentation backends (nested Wayland / DRM), wait until every enabled output
    // presents a locked frame before sending locked (ext-session-lock-v1 spec) and before
    // notifying SessionObserver (so sleep delay inhibitors stay held until locked frames latch).
    const bool deferUntilPresent =
        self->m_compositor->backend() != nullptr && self->m_compositor->backend()->name() != "headless";
    std::uint64_t enabledMask = 0;
    if (deferUntilPresent) {
        for (const OutputId oid : self->m_compositor->outputs().ids()) {
            if (const OutputHot* const oh = self->m_compositor->outputs().hot(oid);
                oh && oh->enabled && !self->m_compositor->isOutputHardwarePoweredOff(oid, *oh) && oh->bitIndex < 64) {
                enabledMask |= (std::uint64_t{1} << oh->bitIndex);
            }
        }
    }
    self->m_pendingLockedOutputsMask = enabledMask;
    self->m_compositor->setSessionLocked(true);
    if (enabledMask == 0) {
        raw->lockedSent = true;
        ext_session_lock_v1_send_locked(lockRes);
    }
}

void ExtSessionLockGlobal::lockDestroy(wl_client*, wl_resource* resource)
{
    auto* bind = static_cast<LockBinding*>(wl_resource_get_user_data(resource));
    if (bind && bind->active && bind->lockedSent && !bind->unlockedByClient) {
        wl_resource_post_error(resource, EXT_SESSION_LOCK_V1_ERROR_INVALID_DESTROY,
                               "cannot destroy an active session lock without unlock_and_destroy");
        return;
    }
    if (bind && bind->owner && bind->active && bind->takeover) {
        // Only unlock_and_destroy ends a lock that an earlier client began.
        bind->owner->orphanLock(*bind);
    } else if (bind && bind->owner && bind->active && !bind->lockedSent && !bind->finishedSent) {
        bind->active = false;
        bind->owner->m_activeLockResource = nullptr;
        bind->owner->m_pendingLockedOutputsMask = 0;
        bind->owner->m_locked = false;
        if (bind->owner->m_compositor) {
            bind->owner->m_compositor->setSessionLocked(false);
        }
    }
    wl_resource_destroy(resource);
}

void ExtSessionLockGlobal::lockUnlockAndDestroy(wl_client*, wl_resource* resource)
{
    auto* bind = static_cast<LockBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (!bind->active || !bind->lockedSent || bind->finishedSent) {
        wl_resource_post_error(resource, EXT_SESSION_LOCK_V1_ERROR_INVALID_UNLOCK,
                               "unlock_and_destroy called on an inactive or finished lock");
        return;
    }
    bind->unlockedByClient = true;
    bind->active = false;
    bind->owner->m_activeLockResource = nullptr;
    bind->owner->m_pendingLockedOutputsMask = 0;
    bind->owner->m_locked = false;
    bind->owner->m_compositor->setSessionLocked(false);
    wl_resource_destroy(resource);
}

void ExtSessionLockGlobal::lockGetLockSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                              wl_resource* surfaceRes, wl_resource* outputRes)
{
    auto* bind = static_cast<LockBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    ExtSessionLockGlobal* const self = bind->owner;
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    const SurfaceHot* const sh = surfId.isValid() ? self->m_compositor->surfaces().hot(surfId) : nullptr;
    const SurfaceCold* const sc = surfId.isValid() ? self->m_compositor->surfaces().cold(surfId) : nullptr;
    if (!sh || !sc) {
        return;
    }
    if (sh->role != SurfaceRole::None) {
        wl_resource_post_error(resource, EXT_SESSION_LOCK_V1_ERROR_ROLE, "wl_surface already has a role");
        return;
    }
    if (sh->committed.mapped || sh->committed.buffer.isValid()
        || (sc->pending.bufferAttached && sc->pending.buffer.isValid())) {
        wl_resource_post_error(resource, EXT_SESSION_LOCK_V1_ERROR_ALREADY_CONSTRUCTED,
                               "wl_surface already has a buffer attached or committed");
        return;
    }

    const OutputId outputId = self->m_compositor->outputManager().outputIdFromResource(outputRes);
    if (outputId.isValid() && bind->active && !bind->finishedSent) {
        for (const SessionLockSurfaceId existingId : self->m_compositor->sessionLockSurfaces().ids()) {
            const SessionLockSurfaceHot* const existing = self->m_compositor->sessionLockSurfaces().hot(existingId);
            if (existing && existing->active && existing->output == outputId) {
                wl_resource_post_error(resource, EXT_SESSION_LOCK_V1_ERROR_DUPLICATE_OUTPUT,
                                       "output already has an ext_session_lock_surface_v1");
                return;
            }
        }
    }

    wl_resource* lsRes =
        wl_resource_create(client, &ext_session_lock_surface_v1_interface, wl_resource_get_version(resource), id);
    if (!lsRes) {
        wl_client_post_no_memory(client);
        return;
    }

    // If this lock was finished (rejected), create an inert surface object that never maps.
    SessionLockSurfaceId lsId;
    if (bind->active && !bind->finishedSent && outputId.isValid()) {
        lsId = self->m_compositor->createSessionLockSurface(surfId, outputId, lsRes);
    }

    auto surfBinding = std::make_unique<LockSurfaceBinding>();
    surfBinding->owner = self;
    surfBinding->id = lsId;
    LockSurfaceBinding* raw = surfBinding.get();
    self->m_surfaceBindings[lsRes] = std::move(surfBinding);

    static constexpr struct ext_session_lock_surface_v1_interface kLsIface = {
        .destroy = &lockSurfDestroy,
        .ack_configure = &lockSurfAckConfigure,
    };
    wl_resource_set_implementation(lsRes, &kLsIface, raw, [](wl_resource* r) {
        auto* b = static_cast<LockSurfaceBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        ExtSessionLockGlobal* owner = b->owner;
        const SessionLockSurfaceId lid = b->id;
        if (owner->m_compositor && lid.isValid()) {
            owner->m_compositor->destroySessionLockSurface(lid);
        }
        owner->m_surfaceBindings.erase(r);
    });

    if (lsId.isValid()) {
        if (const OutputHot* const oh = self->m_compositor->outputs().hot(outputId)) {
            const std::uint32_t w = static_cast<std::uint32_t>(std::max<std::int32_t>(1, oh->logicalGeometry.width));
            const std::uint32_t h = static_cast<std::uint32_t>(std::max<std::int32_t>(1, oh->logicalGeometry.height));
            (void)self->sendSurfaceConfigure(lsId, w, h);
        }
    }
}

void ExtSessionLockGlobal::lockSurfDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtSessionLockGlobal::lockSurfAckConfigure(wl_client*, wl_resource* resource, std::uint32_t serial)
{
    auto* bind = static_cast<LockSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor || !bind->id.isValid()) {
        return;
    }
    const SessionLockSurfaceHot* const lh = bind->owner->m_compositor->sessionLockSurfaces().hot(bind->id);
    SessionLockSurfaceCold* const lc = bind->owner->m_compositor->sessionLockSurfaces().cold(bind->id);
    if (!lh || !lh->active || !lc) {
        return;
    }
    auto it = std::find_if(lc->pendingConfigures.begin(), lc->pendingConfigures.end(),
                           [serial](const SessionLockConfigure& cfg) {
                               return cfg.serial == serial;
                           });
    if (it == lc->pendingConfigures.end()) {
        wl_resource_post_error(resource, EXT_SESSION_LOCK_SURFACE_V1_ERROR_INVALID_SERIAL,
                               "unknown ext_session_lock_surface_v1 configure serial");
        return;
    }
    const SessionLockConfigure acked = *it;
    lc->pendingConfigures.erase(lc->pendingConfigures.begin(), std::next(it));
    if (SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(lh->surface)) {
        sc->pending.lockState.hasAckedSerial = true;
        sc->pending.lockState.ackedSerial = acked.serial;
        sc->pending.lockState.ackedWidth = acked.width;
        sc->pending.lockState.ackedHeight = acked.height;
    }
}

} // namespace Phosphor
