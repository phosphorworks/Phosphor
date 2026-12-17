// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/SurfaceState.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct wl_client;
struct wl_display;
struct wl_event_source;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of wp_linux_drm_syncobj_manager_v1 (version 1)
 *        and CPU-side acquire/release synchronization (workspace#6, #32).
 *
 * Waits on client acquire fences (explicit syncobj eventfd or implicit dma-buf
 * sync_file) via wl_event_loop_add_fd while holding a CommitQueueManager lock
 * so the GPU never waits on an unsignaled client fence.
 */
class WlSyncObjGlobal
{
public:
    WlSyncObjGlobal() = default;
    ~WlSyncObjGlobal();

    WlSyncObjGlobal(const WlSyncObjGlobal&) = delete;
    WlSyncObjGlobal& operator=(const WlSyncObjGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    /// Destroy the Wayland global before wl_display_destroy while keeping m_drmFd open.
    void destroyGlobal();
    void shutdown();

    /// Configure the DRM render node path used for libdrm syncobj ioctls.
    /// Falls back to scanning /dev/dri/renderD* when empty.
    void setDrmRenderNodePath(std::string_view path);

    /// Destroy a DRM syncobj handle on this global's open DRM fd.
    void destroyDrmHandle(std::uint32_t drmHandle) const noexcept;

    [[nodiscard]] int drmFd() const noexcept
    {
        return m_drmFd;
    }

    [[nodiscard]] bool isGlobal(const wl_global* global) const noexcept
    {
        return m_global != nullptr && global == m_global;
    }

    [[nodiscard]] bool hasSyncObjSurface(SurfaceId surfaceId) const noexcept;

    /// Validate explicit sync points on wl_surface.commit.
    /// Returns false and posts the protocol error on the syncobj surface if invalid.
    [[nodiscard]] bool validateCommit(SurfaceId surfaceId, bool hasNonNullBuffer, bool isDmabufBuffer,
                                      const SyncPointSnapshot& points) const;

    /// Attach an event-loop acquire fence waiter for a queued commit if not yet signaled.
    /// Locks @p commitId in CommitQueueManager while waiting, unlocking once signaled.
    /// Handles both explicit syncobj acquire points and implicit dma-buf sync_file export.
    void armAcquireWaiter(SurfaceId surfaceId, CommitId commitId, BufferId bufferId, const SyncPointSnapshot& points);

    /// Watch a GPU render-done sync_file fd for an asynchronous dma-buf release and
    /// invoke Compositor::finishDmabufAsyncRelease(bufferId) once readable.
    /// Takes ownership of @p syncFd.
    void watchReleaseFence(BufferId bufferId, int syncFd);

    /// Signal an explicit release point immediately on the CPU (for buffers never sampled).
    void signalReleasePointCpu(SyncTimelineId timelineId, std::uint64_t point) const noexcept;

    /// Transfer a GPU render-done sync_file fd into an explicit release timeline point.
    /// Does not close @p syncFd. Falls back to CPU signal if transfer fails.
    void signalReleasePointFromSyncFd(SyncTimelineId timelineId, std::uint64_t point, int syncFd) const noexcept;

    void onSurfaceDestroyed(SurfaceId surfaceId);
    void onBufferDestroyed(BufferId bufferId);

    /// Look up the SyncTimelineId bound to a timeline wl_resource.
    [[nodiscard]] SyncTimelineId timelineIdFromResource(wl_resource* resource) const noexcept;

private:
    struct SyncSurfaceBinding
    {
        WlSyncObjGlobal* owner = nullptr;
        SurfaceId surface;
    };

    struct TimelineBinding
    {
        WlSyncObjGlobal* owner = nullptr;
        SyncTimelineId timelineId;
    };

    struct AcquireWaiter
    {
        WlSyncObjGlobal* owner = nullptr;
        SurfaceId surface;
        CommitId commitId;
        int watchFd = -1;
        wl_event_source* eventSource = nullptr;
        bool isEventFd = false;

        ~AcquireWaiter();
    };

    struct ReleaseWaiter
    {
        WlSyncObjGlobal* owner = nullptr;
        BufferId bufferId;
        int syncFd = -1;
        wl_event_source* eventSource = nullptr;

        ~ReleaseWaiter();
    };

    void openDrmNode(std::string_view preferredPath);
    void closeDrmNode() noexcept;
    void addAcquireWatchFd(SurfaceId surfaceId, CommitId commitId, int fd, bool isEventFd);
    void completeAcquireWaiter(AcquireWaiter* waiter);
    void completeReleaseWaiter(ReleaseWaiter* waiter);

    static int onAcquireFdReadable(int fd, std::uint32_t mask, void* data);
    static int onReleaseFdReadable(int fd, std::uint32_t mask, void* data);

#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetSurface(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes);
    static void mgrImportTimeline(wl_client* client, wl_resource* resource, std::uint32_t id, std::int32_t fd);

    static void syncSurfDestroy(wl_client* client, wl_resource* resource);
    static void syncSurfSetAcquirePoint(wl_client* client, wl_resource* resource, wl_resource* timelineRes,
                                        std::uint32_t pointHi, std::uint32_t pointLo);
    static void syncSurfSetReleasePoint(wl_client* client, wl_resource* resource, wl_resource* timelineRes,
                                        std::uint32_t pointHi, std::uint32_t pointLo);

    static void timelineDestroy(wl_client* client, wl_resource* resource);
#endif

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    int m_drmFd = -1;
    std::string m_drmPath;

    std::unordered_map<wl_resource*, std::unique_ptr<SyncSurfaceBinding>> m_surfaceBindings;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
    std::unordered_map<wl_resource*, std::unique_ptr<TimelineBinding>> m_timelineBindings;
    std::vector<std::unique_ptr<AcquireWaiter>> m_acquireWaiters;
    std::vector<std::unique_ptr<ReleaseWaiter>> m_releaseWaiters;
};

} // namespace Phosphor
