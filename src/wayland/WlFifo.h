// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of wp_fifo_manager_v1 / wp_fifo_v1 (version 1).
 *
 * Uses CommitQueueManager cached-state locks to block wait_barrier commits
 * until the surface's active set_barrier clears on the next refresh cycle.
 */
class WlFifoGlobal
{
public:
    WlFifoGlobal() = default;
    ~WlFifoGlobal();

    WlFifoGlobal(const WlFifoGlobal&) = delete;
    WlFifoGlobal& operator=(const WlFifoGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void shutdown();

    /// Track an enqueued commit's set_barrier / wait_barrier flags and lock @p commitId if gated.
    void onCommitEnqueued(SurfaceId surfaceId, CommitId commitId, bool hasSetBarrier, bool hasWaitBarrier);

    /// Update queued set_barrier accounting once a commit has been applied.
    void onCommitApplied(SurfaceId surfaceId, bool hadSetBarrier);

    /// Non-draining helper called at the end of applyCommittedSnapshot(): if no FIFO
    /// barrier is active on @p surfaceId, unlock the next blocked FIFO commit so the
    /// active CommitQueueManager::drainReadyForSurface loop drains it without re-entrancy.
    void unlockNextBlockedIfBarrierClear(SurfaceId surfaceId);

    /// Forget the blocked commits of @p surfaceId, which applied without their barrier.
    void forgetBlockedCommits(SurfaceId surfaceId);

    /// Clear active FIFO barrier and release any blocked FIFO commit on @p surfaceId.
    void releaseBarrierForSurface(SurfaceId surfaceId);

    /// Clear barriers for all surfaces currently active on @p outputId (or all when invalid).
    void onOutputPresented(OutputId outputId);

    /// Release barriers for occluded/off-screen surfaces so they make forward progress.
    void releaseOccludedBarriers();

    void onSurfaceDestroyed(SurfaceId surfaceId);

private:
    struct FifoBinding
    {
        WlFifoGlobal* owner = nullptr;
        SurfaceId surface;
    };

    struct BlockedCommit
    {
        SurfaceId surface;
        CommitId commitId;
    };

#ifdef PHOSPHOR_HAVE_FIFO_V1
    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetFifo(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes);

    static void fifoSetBarrier(wl_client* client, wl_resource* resource);
    static void fifoWaitBarrier(wl_client* client, wl_resource* resource);
    static void fifoDestroy(wl_client* client, wl_resource* resource);
#endif

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<FifoBinding>> m_bindings;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
    std::unordered_map<SurfaceId, std::uint32_t> m_queuedSetBarrierCount;
    std::vector<BlockedCommit> m_blockedCommits;
};

} // namespace Phosphor
