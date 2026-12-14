// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlSyncObj.h>

#include <backend/DmabufTypes.h>
#include <core/Compositor.h>

#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
#include "linux-drm-syncobj-v1-server-protocol.h"
#endif

#include <wayland-server-core.h>
#include <xf86drm.h>

#include <algorithm>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxSyncObjVersion = 1;

[[nodiscard]] bool fdSupportsSyncObjTimeline(int fd) noexcept
{
    if (fd < 0) {
        return false;
    }
    std::uint64_t cap = 0;
    return drmGetCap(fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap) == 0 && cap != 0;
}

[[nodiscard]] std::int64_t realMonotonicNowNs() noexcept
{
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<std::int64_t>(ts.tv_nsec);
}

} // namespace

WlSyncObjGlobal::AcquireWaiter::~AcquireWaiter()
{
    if (eventSource) {
        wl_event_source_remove(eventSource);
        eventSource = nullptr;
    }
    if (watchFd >= 0) {
        ::close(watchFd);
        watchFd = -1;
    }
}

WlSyncObjGlobal::ReleaseWaiter::~ReleaseWaiter()
{
    if (eventSource) {
        wl_event_source_remove(eventSource);
        eventSource = nullptr;
    }
    if (syncFd >= 0) {
        ::close(syncFd);
        syncFd = -1;
    }
}

WlSyncObjGlobal::~WlSyncObjGlobal()
{
    shutdown();
}

void WlSyncObjGlobal::openDrmNode(std::string_view preferredPath)
{
    closeDrmNode();
    if (!preferredPath.empty()) {
        const std::string pathStr(preferredPath);
        const int fd = ::open(pathStr.c_str(), O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            if (fdSupportsSyncObjTimeline(fd)) {
                m_drmFd = fd;
                m_drmPath = pathStr;
                return;
            }
            ::close(fd);
        }
    }
    for (int idx = 128; idx < 192; ++idx) {
        const std::string candidate = "/dev/dri/renderD" + std::to_string(idx);
        const int fd = ::open(candidate.c_str(), O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            if (fdSupportsSyncObjTimeline(fd)) {
                m_drmFd = fd;
                m_drmPath = candidate;
                return;
            }
            ::close(fd);
        }
    }
}

void WlSyncObjGlobal::closeDrmNode() noexcept
{
    if (m_drmFd >= 0) {
        ::close(m_drmFd);
        m_drmFd = -1;
    }
    m_drmPath.clear();
}

void WlSyncObjGlobal::destroyDrmHandle(std::uint32_t drmHandle) const noexcept
{
    if (drmHandle != 0 && m_drmFd >= 0) {
        (void)drmSyncobjDestroy(m_drmFd, drmHandle);
    }
}

bool WlSyncObjGlobal::init(Compositor* compositor, wl_display* display)
{
    const std::string savedPath = m_drmPath;
    shutdown();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    openDrmNode(savedPath);

#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    // Only advertise wp_linux_drm_syncobj_manager_v1 when a DRM render node with
    // DRM_CAP_SYNCOBJ_TIMELINE is open.
    if (m_drmFd >= 0) {
        m_global = wl_global_create(display, &wp_linux_drm_syncobj_manager_v1_interface, kMaxSyncObjVersion, this,
                                    &bindManager);
        if (!m_global) {
            return false;
        }
    }
#endif
    return true;
}

void WlSyncObjGlobal::setDrmRenderNodePath(std::string_view path)
{
    if (path == m_drmPath && m_drmFd >= 0) {
        return;
    }
    // Never swap the DRM fd while live timeline handles belong to the current fd.
    if (!m_timelineBindings.empty() || (m_compositor && !m_compositor->syncTimelines().empty())) {
        return;
    }
    openDrmNode(path);
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    if (m_drmFd < 0 && m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    } else if (!m_global && m_drmFd >= 0 && m_compositor && m_compositor->display().wlDisplay()) {
        m_global = wl_global_create(m_compositor->display().wlDisplay(), &wp_linux_drm_syncobj_manager_v1_interface,
                                    kMaxSyncObjVersion, this, &bindManager);
    }
#endif
}

void WlSyncObjGlobal::destroyGlobal()
{
    m_acquireWaiters.clear();
    m_releaseWaiters.clear();
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void WlSyncObjGlobal::shutdown()
{
    destroyGlobal();

    for (auto& [res, _] : m_surfaceBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_surfaceBindings.clear();
    m_surfaceToRes.clear();

    for (auto& [res, _] : m_timelineBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_timelineBindings.clear();

    closeDrmNode();
    m_compositor = nullptr;
}

bool WlSyncObjGlobal::hasSyncObjSurface(SurfaceId surfaceId) const noexcept
{
    return surfaceId.isValid() && m_surfaceToRes.find(surfaceId) != m_surfaceToRes.end();
}

SyncTimelineId WlSyncObjGlobal::timelineIdFromResource(wl_resource* resource) const noexcept
{
    if (!resource) {
        return {};
    }
    auto it = m_timelineBindings.find(resource);
    if (it == m_timelineBindings.end() || !it->second) {
        return {};
    }
    return it->second->timelineId;
}

bool WlSyncObjGlobal::validateCommit(SurfaceId surfaceId, bool hasNonNullBuffer, bool isDmabufBuffer,
                                     const SyncPointSnapshot& points) const
{
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    auto it = m_surfaceToRes.find(surfaceId);
    if (it == m_surfaceToRes.end() || !it->second) {
        return true;
    }
    wl_resource* const syncRes = it->second;

    if (!hasNonNullBuffer) {
        if (points.hasAcquire || points.hasRelease) {
            wl_resource_post_error(syncRes, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
                                   "sync point set without attaching a non-null buffer");
            return false;
        }
        return true;
    }

    if (!isDmabufBuffer) {
        wl_resource_post_error(syncRes, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_UNSUPPORTED_BUFFER,
                               "explicit sync surface committed a non-dmabuf buffer");
        return false;
    }

    if (!points.hasAcquire) {
        wl_resource_post_error(syncRes, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
                               "explicit sync surface committed a dma-buf without an acquire point");
        return false;
    }
    if (!points.hasRelease) {
        wl_resource_post_error(syncRes, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_RELEASE_POINT,
                               "explicit sync surface committed a dma-buf without a release point");
        return false;
    }
    if (points.acquireTimeline == points.releaseTimeline && points.acquirePoint >= points.releasePoint) {
        wl_resource_post_error(syncRes, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_CONFLICTING_POINTS,
                               "acquire point >= release point on the same timeline");
        return false;
    }
#else
    (void)surfaceId;
    (void)hasNonNullBuffer;
    (void)isDmabufBuffer;
    (void)points;
#endif
    return true;
}

void WlSyncObjGlobal::addAcquireWatchFd(SurfaceId surfaceId, CommitId commitId, int fd, bool isEventFd)
{
    if (!m_compositor || fd < 0) {
        if (fd >= 0) {
            ::close(fd);
        }
        return;
    }
    wl_event_loop* const loop = m_compositor->display().eventLoop();
    if (!loop) {
        ::close(fd);
        return;
    }
    if (!m_compositor->commitQueues().lock(commitId)) {
        ::close(fd);
        return;
    }

    auto waiter = std::make_unique<AcquireWaiter>();
    waiter->owner = this;
    waiter->surface = surfaceId;
    waiter->commitId = commitId;
    waiter->watchFd = fd;
    waiter->isEventFd = isEventFd;
    AcquireWaiter* raw = waiter.get();

    waiter->eventSource = wl_event_loop_add_fd(loop, fd, WL_EVENT_READABLE, &onAcquireFdReadable, raw);
    if (!waiter->eventSource) {
        (void)m_compositor->commitQueues().unlock(commitId);
        return;
    }
    m_acquireWaiters.push_back(std::move(waiter));
}

void WlSyncObjGlobal::armAcquireWaiter(SurfaceId surfaceId, CommitId commitId, BufferId bufferId,
                                       const SyncPointSnapshot& points)
{
    if (!m_compositor || !commitId.isValid() || !bufferId.isValid()) {
        return;
    }

    // 1. Explicit syncobj timeline acquire point (CPU eventfd wait before latch).
    if (points.hasAcquire && points.acquireTimeline.isValid() && m_drmFd >= 0) {
        const SyncTimelineHot* const tl = m_compositor->syncTimelines().hot(points.acquireTimeline);
        if (!tl || tl->drmHandle == 0) {
            return;
        }
        std::uint32_t handle = tl->drmHandle;
        std::uint64_t pt = points.acquirePoint;
        // Non-blocking check: if already signaled, apply without locking.
        if (drmSyncobjTimelineWait(m_drmFd, &handle, &pt, 1, 0, 0, nullptr) == 0) {
            return;
        }

        const int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (efd >= 0) {
            if (drmSyncobjEventfd(m_drmFd, handle, pt, efd, 0) == 0) {
                addAcquireWatchFd(surfaceId, commitId, efd, /*isEventFd=*/true);
                return;
            }
            ::close(efd);
        }

        // Fallback if kernel lacks DRM_IOCTL_SYNCOBJ_EVENTFD: bounded absolute CLOCK_MONOTONIC wait (100ms).
        const std::int64_t absDeadlineNs = realMonotonicNowNs() + 100'000'000LL;
        (void)drmSyncobjTimelineWait(m_drmFd, &handle, &pt, 1, absDeadlineNs, 0, nullptr);
        return;
    }

    // 2. Implicit sync for dma-bufs without an explicit acquire point:
    //    export sync_file for read (waits on prior writers) and poll via wl_event_loop.
    const BufferHot* const bh = m_compositor->buffers().hot(bufferId);
    const BufferCold* const bc = m_compositor->buffers().cold(bufferId);
    if (!bh || !bc || !bh->isDmabuf || bc->dmabuf.planeCount == 0 || bc->dmabuf.planes[0].fd < 0) {
        return;
    }

    const int syncFd = exportDmabufSyncFile(bc->dmabuf.planes[0].fd, /*forWrite=*/false);
    if (syncFd < 0) {
        return;
    }

    struct pollfd pfd{};
    pfd.fd = syncFd;
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, 0);
    if (rc > 0 && (pfd.revents & (POLLIN | POLLERR)) != 0) {
        ::close(syncFd);
        return;
    }
    addAcquireWatchFd(surfaceId, commitId, syncFd, /*isEventFd=*/false);
}

void WlSyncObjGlobal::watchReleaseFence(BufferId bufferId, int syncFd)
{
    if (!m_compositor) {
        if (syncFd >= 0) {
            ::close(syncFd);
        }
        return;
    }
    if (syncFd < 0) {
        m_compositor->finishDmabufAsyncRelease(bufferId);
        return;
    }

    // Fast path: fence already signaled.
    struct pollfd pfd{};
    pfd.fd = syncFd;
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, 0);
    if (rc > 0 && (pfd.revents & (POLLIN | POLLERR)) != 0) {
        ::close(syncFd);
        m_compositor->finishDmabufAsyncRelease(bufferId);
        return;
    }

    wl_event_loop* const loop = m_compositor->display().eventLoop();
    if (!loop) {
        (void)waitSyncFile(syncFd, 100);
        ::close(syncFd);
        m_compositor->finishDmabufAsyncRelease(bufferId);
        return;
    }

    auto waiter = std::make_unique<ReleaseWaiter>();
    waiter->owner = this;
    waiter->bufferId = bufferId;
    waiter->syncFd = syncFd;
    ReleaseWaiter* raw = waiter.get();
    waiter->eventSource = wl_event_loop_add_fd(loop, syncFd, WL_EVENT_READABLE, &onReleaseFdReadable, raw);
    if (!waiter->eventSource) {
        (void)waitSyncFile(syncFd, 100);
        m_compositor->finishDmabufAsyncRelease(bufferId);
        return;
    }
    m_releaseWaiters.push_back(std::move(waiter));
}

void WlSyncObjGlobal::signalReleasePointCpu(SyncTimelineId timelineId, std::uint64_t point) const noexcept
{
    if (!m_compositor || !timelineId.isValid() || m_drmFd < 0) {
        return;
    }
    const SyncTimelineHot* const tl = m_compositor->syncTimelines().hot(timelineId);
    if (!tl || tl->drmHandle == 0) {
        return;
    }
    std::uint32_t handle = tl->drmHandle;
    std::uint64_t pt = point;
    (void)drmSyncobjTimelineSignal(m_drmFd, &handle, &pt, 1);
}

void WlSyncObjGlobal::signalReleasePointFromSyncFd(SyncTimelineId timelineId, std::uint64_t point,
                                                   int syncFd) const noexcept
{
    if (!m_compositor || !timelineId.isValid() || m_drmFd < 0) {
        return;
    }
    if (syncFd < 0) {
        signalReleasePointCpu(timelineId, point);
        return;
    }
    const SyncTimelineHot* const tl = m_compositor->syncTimelines().hot(timelineId);
    if (!tl || tl->drmHandle == 0) {
        return;
    }

    std::uint32_t tmpHandle = 0;
    if (drmSyncobjCreate(m_drmFd, 0, &tmpHandle) == 0) {
        const bool imported = (drmSyncobjImportSyncFile(m_drmFd, tmpHandle, syncFd) == 0);
        const bool transferred = imported && (drmSyncobjTransfer(m_drmFd, tl->drmHandle, point, tmpHandle, 0, 0) == 0);
        (void)drmSyncobjDestroy(m_drmFd, tmpHandle);
        if (transferred) {
            return;
        }
    }
    // Fallback: wait on the sync_file and signal on CPU so client never deadlocks.
    (void)waitSyncFile(syncFd, 200);
    signalReleasePointCpu(timelineId, point);
}

void WlSyncObjGlobal::completeAcquireWaiter(AcquireWaiter* waiter)
{
    if (!waiter || !m_compositor) {
        return;
    }
    const CommitId commitId = waiter->commitId;

    if (waiter->isEventFd && waiter->watchFd >= 0) {
        std::uint64_t val = 0;
        (void)::read(waiter->watchFd, &val, sizeof(val));
    }

    auto it = std::find_if(m_acquireWaiters.begin(), m_acquireWaiters.end(),
                           [waiter](const std::unique_ptr<AcquireWaiter>& p) {
                               return p.get() == waiter;
                           });
    if (it != m_acquireWaiters.end()) {
        m_acquireWaiters.erase(it);
    }

    if (m_compositor->commitQueues().unlock(commitId)) {
        m_compositor->applyCommits();
    }
}

void WlSyncObjGlobal::completeReleaseWaiter(ReleaseWaiter* waiter)
{
    if (!waiter || !m_compositor) {
        return;
    }
    const BufferId bufId = waiter->bufferId;
    auto it = std::find_if(m_releaseWaiters.begin(), m_releaseWaiters.end(),
                           [waiter](const std::unique_ptr<ReleaseWaiter>& p) {
                               return p.get() == waiter;
                           });
    if (it != m_releaseWaiters.end()) {
        m_releaseWaiters.erase(it);
    }
    m_compositor->finishDmabufAsyncRelease(bufId);
}

int WlSyncObjGlobal::onAcquireFdReadable(int /*fd*/, std::uint32_t /*mask*/, void* data)
{
    auto* waiter = static_cast<AcquireWaiter*>(data);
    if (waiter && waiter->owner) {
        waiter->owner->completeAcquireWaiter(waiter);
    }
    return 0;
}

int WlSyncObjGlobal::onReleaseFdReadable(int /*fd*/, std::uint32_t /*mask*/, void* data)
{
    auto* waiter = static_cast<ReleaseWaiter*>(data);
    if (waiter && waiter->owner) {
        waiter->owner->completeReleaseWaiter(waiter);
    }
    return 0;
}

void WlSyncObjGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!surfaceId.isValid()) {
        return;
    }
    m_surfaceToRes.erase(surfaceId);
    for (auto& [res, binding] : m_surfaceBindings) {
        if (binding && binding->surface == surfaceId) {
            binding->surface = SurfaceId{};
        }
    }
    m_acquireWaiters.erase(std::remove_if(m_acquireWaiters.begin(), m_acquireWaiters.end(),
                                          [surfaceId](const std::unique_ptr<AcquireWaiter>& w) {
                                              return !w || w->surface == surfaceId;
                                          }),
                           m_acquireWaiters.end());
}

void WlSyncObjGlobal::onBufferDestroyed(BufferId bufferId)
{
    if (!bufferId.isValid()) {
        return;
    }
    m_releaseWaiters.erase(std::remove_if(m_releaseWaiters.begin(), m_releaseWaiters.end(),
                                          [bufferId](const std::unique_ptr<ReleaseWaiter>& w) {
                                              return !w || w->bufferId == bufferId;
                                          }),
                           m_releaseWaiters.end());
}

#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ

void WlSyncObjGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlSyncObjGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_linux_drm_syncobj_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxSyncObjVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_linux_drm_syncobj_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_surface = &mgrGetSurface,
        .import_timeline = &mgrImportTimeline,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlSyncObjGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSyncObjGlobal::mgrGetSurface(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes)
{
    auto* self = static_cast<WlSyncObjGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        wl_resource_post_error(resource, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS, "invalid surface");
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
                               "surface already has a syncobj surface object");
        return;
    }

    wl_resource* syncRes =
        wl_resource_create(client, &wp_linux_drm_syncobj_surface_v1_interface, wl_resource_get_version(resource), id);
    if (!syncRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<SyncSurfaceBinding>();
    binding->owner = self;
    binding->surface = surfId;
    SyncSurfaceBinding* raw = binding.get();
    self->m_surfaceBindings[syncRes] = std::move(binding);
    self->m_surfaceToRes[surfId] = syncRes;

    static constexpr struct wp_linux_drm_syncobj_surface_v1_interface kSurfIface = {
        .destroy = &syncSurfDestroy,
        .set_acquire_point = &syncSurfSetAcquirePoint,
        .set_release_point = &syncSurfSetReleasePoint,
    };
    wl_resource_set_implementation(syncRes, &kSurfIface, raw, [](wl_resource* r) {
        auto* b = static_cast<SyncSurfaceBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlSyncObjGlobal* owner = b->owner;
        if (b->surface.isValid()) {
            auto it = owner->m_surfaceToRes.find(b->surface);
            if (it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
            if (owner->m_compositor) {
                if (SurfaceCold* const sc = owner->m_compositor->surfaces().cold(b->surface)) {
                    owner->m_compositor->clearSyncPointRefs(sc->pending.syncPoints);
                }
            }
        }
        owner->m_surfaceBindings.erase(r);
    });
}

void WlSyncObjGlobal::mgrImportTimeline(wl_client* client, wl_resource* resource, std::uint32_t id, std::int32_t fd)
{
    auto* self = static_cast<WlSyncObjGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        if (fd >= 0) {
            ::close(fd);
        }
        return;
    }

    if (fd < 0 || self->m_drmFd < 0) {
        if (fd >= 0) {
            ::close(fd);
        }
        wl_resource_post_error(resource, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
                               "failed to import DRM syncobj timeline");
        return;
    }

    std::uint32_t drmHandle = 0;
    const int rc = drmSyncobjFDToHandle(self->m_drmFd, fd, &drmHandle);
    ::close(fd);
    if (rc != 0 || drmHandle == 0) {
        wl_resource_post_error(resource, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
                               "invalid DRM syncobj file descriptor");
        return;
    }

    wl_resource* tlRes =
        wl_resource_create(client, &wp_linux_drm_syncobj_timeline_v1_interface, wl_resource_get_version(resource), id);
    if (!tlRes) {
        (void)drmSyncobjDestroy(self->m_drmFd, drmHandle);
        wl_client_post_no_memory(client);
        return;
    }

    const SyncTimelineId tlId = self->m_compositor->createSyncTimeline(drmHandle, tlRes);
    if (!tlId.isValid()) {
        (void)drmSyncobjDestroy(self->m_drmFd, drmHandle);
        wl_resource_destroy(tlRes);
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<TimelineBinding>();
    binding->owner = self;
    binding->timelineId = tlId;
    TimelineBinding* raw = binding.get();
    self->m_timelineBindings[tlRes] = std::move(binding);

    static constexpr struct wp_linux_drm_syncobj_timeline_v1_interface kTlIface = {
        .destroy = &timelineDestroy,
    };
    wl_resource_set_implementation(tlRes, &kTlIface, raw, [](wl_resource* r) {
        auto* b = static_cast<TimelineBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlSyncObjGlobal* owner = b->owner;
        const SyncTimelineId id = b->timelineId;
        owner->m_timelineBindings.erase(r);
        if (owner->m_compositor && id.isValid()) {
            owner->m_compositor->detachSyncTimelineResource(id);
        }
    });
}

void WlSyncObjGlobal::syncSurfDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSyncObjGlobal::syncSurfSetAcquirePoint(wl_client*, wl_resource* resource, wl_resource* timelineRes,
                                              std::uint32_t pointHi, std::uint32_t pointLo)
{
    auto* bind = static_cast<SyncSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        wl_resource_post_error(resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
                               "associated wl_surface has been destroyed");
        return;
    }
    const SyncTimelineId tlId = bind->owner->timelineIdFromResource(timelineRes);
    if (!tlId.isValid()) {
        return;
    }
    bind->owner->m_compositor->refSyncTimeline(tlId);
    if (sc->pending.syncPoints.hasAcquire && sc->pending.syncPoints.acquireTimeline.isValid()) {
        bind->owner->m_compositor->unrefSyncTimeline(sc->pending.syncPoints.acquireTimeline);
    }
    sc->pending.syncPoints.hasAcquire = true;
    sc->pending.syncPoints.acquireTimeline = tlId;
    sc->pending.syncPoints.acquirePoint =
        (static_cast<std::uint64_t>(pointHi) << 32) | static_cast<std::uint64_t>(pointLo);
}

void WlSyncObjGlobal::syncSurfSetReleasePoint(wl_client*, wl_resource* resource, wl_resource* timelineRes,
                                              std::uint32_t pointHi, std::uint32_t pointLo)
{
    auto* bind = static_cast<SyncSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        wl_resource_post_error(resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
                               "associated wl_surface has been destroyed");
        return;
    }
    const SyncTimelineId tlId = bind->owner->timelineIdFromResource(timelineRes);
    if (!tlId.isValid()) {
        return;
    }
    bind->owner->m_compositor->refSyncTimeline(tlId);
    if (sc->pending.syncPoints.hasRelease && sc->pending.syncPoints.releaseTimeline.isValid()) {
        bind->owner->m_compositor->unrefSyncTimeline(sc->pending.syncPoints.releaseTimeline);
    }
    sc->pending.syncPoints.hasRelease = true;
    sc->pending.syncPoints.releaseTimeline = tlId;
    sc->pending.syncPoints.releasePoint =
        (static_cast<std::uint64_t>(pointHi) << 32) | static_cast<std::uint64_t>(pointLo);
}

void WlSyncObjGlobal::timelineDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

#endif

} // namespace Phosphor
