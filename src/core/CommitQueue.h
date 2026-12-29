// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/SurfaceState.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Phosphor {

/**
 * @brief Per-surface FIFO commit queues with unified ref-counted
 *        cached-state locks (workspace#32 section 2).
 *
 * Every gate on a queued surface commit (synchronized subsurfaces, acquire
 * fences, wp_fifo_v1, wp_commit_timing_v1, layout transactions) increments and
 * decrements one lock count on the queued commit record. A commit applies only
 * when its cachedStateLocks reaches 0 and no earlier commit is queued ahead of
 * it on the same surface.
 */
class CommitQueueManager
{
public:
    static constexpr std::size_t MaxPendingCommitsPerSurface = 256;

    using ApplyCallback = std::function<void(SurfaceId, SurfaceStateSnapshot&&)>;

    CommitQueueManager() = default;

    /// Enqueue a snapshot on @p surface with @p initialLocks active locks.
    /// Returns an invalid CommitId{} if @p surface already reached MaxPendingCommitsPerSurface.
    [[nodiscard]] CommitId enqueue(SurfaceId surface, SurfaceStateSnapshot&& snapshot, std::uint32_t initialLocks = 0);

    /// Increment the lock count on a still-queued commit. Returns false if unknown/applied.
    bool lock(CommitId commitId);

    /// Decrement the lock count on a still-queued commit. Returns false if unknown, applied, or already 0.
    bool unlock(CommitId commitId);

    [[nodiscard]] std::uint32_t lockCount(CommitId commitId) const noexcept;
    [[nodiscard]] bool isQueued(CommitId commitId) const noexcept;
    /// True when @p commitId is queued and no earlier commit of its surface is queued ahead of it.
    [[nodiscard]] bool isHead(CommitId commitId) const noexcept;
    [[nodiscard]] std::size_t pendingCount(SurfaceId surface) const noexcept;

    /// The newest queued commit of @p surface that attaches a buffer or removes it. Null when no queued commit does.
    [[nodiscard]] const SurfaceStateSnapshot* newestAttach(SurfaceId surface) const noexcept;

    /// Apply every head-of-queue commit whose cachedStateLocks == 0, in FIFO order per surface.
    /// Returns the number of commits applied.
    std::size_t drainReady(const ApplyCallback& onApply);

    /// Drain ready commits for a single surface.
    std::size_t drainReadyForSurface(SurfaceId surface, const ApplyCallback& onApply);

    /// Apply each queued commit of @p surface in FIFO order, also those that still have locks.
    std::size_t applyAllForSurface(SurfaceId surface, const ApplyCallback& onApply);

    /// Drop all queued commits for a destroyed surface (returns dropped snapshots so the
    /// caller can clean up frame callbacks).
    std::vector<SurfaceStateSnapshot> purgeSurface(SurfaceId surface);

    void clear();

private:
    void markSurfaceReady(SurfaceId surface);

    struct CommitLocator
    {
        SurfaceId surface;
    };

    std::uint32_t m_nextIndex = 1;
    std::uint32_t m_generation = 1;
    std::unordered_map<SurfaceId, std::deque<QueuedCommit>> m_queues;
    std::unordered_map<CommitId, CommitLocator> m_index;
    std::vector<SurfaceId> m_surfacesWithReadyCommits;
    std::unordered_set<SurfaceId> m_readySet;
    std::vector<SurfaceId> m_waveScratch;
    bool m_draining = false;
};

} // namespace Phosphor
