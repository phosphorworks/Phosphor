// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/RectRegion.h>

#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Phosphor {

class CommitQueueManager;
class Compositor;

/// One window's target rectangle inside an atomic multi-window layout transaction.
struct LayoutTransactionTarget
{
    ViewId view;
    RectI targetGeometry;
    bool resizing = false;
    /// Frame of the place that the layout gives the view, or empty. A maximized or fullscreen view goes back to it.
    RectI placeFrame{};
};

/// Active per-window tracking entry inside a running layout transaction.
struct LayoutTransactionEntry
{
    ViewId view;
    SurfaceId surface;
    XdgToplevelId toplevel;
    RectI targetGeometry;
    std::uint32_t configureSerial = 0;
    std::uint64_t xwaylandSyncSerial = 0;
    CommitId lockedCommit;
    bool isXwayland = false;
    bool xwaylandSyncAcked = false;
    bool committed = false;
    bool resizing = false;
    RectI placeFrame{}; ///< See LayoutTransactionTarget::placeFrame
};

/**
 * @brief Atomic multi-window layout transaction coordinator (workspace#32, #39).
 *
 * Sends xdg_toplevel configures to all affected windows, locks their matching
 * queued commits via CommitQueueManager::lock() so no window visibly updates
 * early, and unlocks + repositions every window in the exact same frame once
 * all clients commit or the deadline expires (cropping late clients rather than
 * stretching their buffers).
 *
 * Non-QObject Qt-free core component.
 */
class LayoutTransactionManager
{
public:
    static constexpr std::uint64_t kDefaultTimeoutNs = 200'000'000ULL; // 200 ms
    static constexpr std::uint64_t kInteractiveResizeTimeoutNs = 80'000'000ULL; // 80 ms

    LayoutTransactionManager() = default;

    /// Start a new atomic layout transaction covering @p targets.
    /// Supersedes any in-flight transaction (unlocking its held commits first).
    /// Returns the non-zero transaction id, or 0 if no live views were targeted.
    std::uint64_t beginTransaction(Compositor& compositor, std::span<const LayoutTransactionTarget> targets,
                                   std::uint64_t nowNs, std::uint64_t timeoutNs = kDefaultTimeoutNs);

    /// Intercept a queued commit whose xdg_surface acked @p ackedSerial.
    /// Locks @p commitId in @p queues if it satisfies an active transaction entry.
    bool onSurfaceCommitQueued(SurfaceId surface, std::uint32_t ackedSerial, CommitId commitId,
                               CommitQueueManager& queues);

    /// Record an X11 _NET_WM_SYNC_REQUEST counter ack for @p view and lock its next
    /// (or already-queued) commit until the transaction completes.
    bool onXwaylandSyncAcked(ViewId view, std::uint64_t ackedSerial, CommitQueueManager& queues);

    /// Intercept a queued commit for an XWayland surface whose _NET_WM_SYNC_REQUEST
    /// counter was already acknowledged.
    bool onXwaylandSurfaceCommitQueued(SurfaceId surface, CommitId commitId, CommitQueueManager& queues);

    /// Give the XWayland view @p view a new target inside the active transaction (an XWayland
    /// scale change). The entry sends a new configure with a new _NET_WM_SYNC_REQUEST and waits
    /// for the client again, and the client gets the full timeout from @p nowNs. A commit held
    /// for the old target is released. The view crops its content to the current geometry until
    /// a commit fits or the transaction completes.
    /// The caller clamps @p targetGeometry to the size hints. Returns false when no transaction
    /// is active, when it has no entry for @p view, when the entry is not an XWayland window,
    /// when the view is gone, or when @p targetGeometry is empty.
    bool retarget(Compositor& compositor, ViewId view, const RectI& targetGeometry, std::uint64_t nowNs);

    /// Remove a view from the active transaction when it closes or unmaps.
    void onViewDestroyed(Compositor& compositor, ViewId view);
    /// Remove @p view from the active transaction: its held commit is released, and the
    /// transaction applies no target to it. The caller gives the view its geometry.
    void removeView(Compositor& compositor, ViewId view);

    /// Complete the active transaction if all live entries committed or nowNs >= deadline.
    /// Atomically applies view geometry + crop flags and unlocks all held commits.
    /// Returns true if a transaction completed on this call.
    bool tryComplete(Compositor& compositor, std::uint64_t nowNs);

    /// Cancel any in-flight transaction, reset resizing flags, and unlock all held commits.
    /// An X11 window of a cancelled entry already holds the cancelled target, and the window
    /// manager ignored the X server's report of it while it waited for the sync ack. So each
    /// XWayland entry gets the view's geometry again, except a view in @p nextTargets: the
    /// transaction that cancels this one sends that view a new target. Each XWayland entry is
    /// cropped to its view until a commit fits, because a commit that the cancel releases can
    /// show a larger size.
    void cancel(Compositor& compositor, std::span<const LayoutTransactionTarget> nextTargets = {});

    [[nodiscard]] bool hasActiveTransaction() const noexcept
    {
        return m_active;
    }

    [[nodiscard]] std::uint64_t activeTransactionId() const noexcept
    {
        return m_active ? m_activeId : 0;
    }

    [[nodiscard]] std::uint64_t completedCount() const noexcept
    {
        return m_completedCount;
    }

    [[nodiscard]] std::uint64_t timedOutCount() const noexcept
    {
        return m_timedOutCount;
    }

    [[nodiscard]] const std::vector<LayoutTransactionEntry>& activeEntries() const noexcept
    {
        return m_entries;
    }

private:
    /// The entry ends: an XWayland client that has not acked the sync request is no longer
    /// awaited, and a view that stays keeps no stale pending target.
    static void endEntry(Compositor& compositor, const LayoutTransactionEntry& entry, bool keepPending);

    static std::uint64_t deadlineFrom(std::uint64_t nowNs, std::uint64_t timeoutNs) noexcept
    {
        const std::uint64_t maxU64 = std::numeric_limits<std::uint64_t>::max();
        return (timeoutNs > maxU64 - nowNs) ? maxU64 : (nowNs + timeoutNs);
    }

    static bool serialReached(std::uint32_t acked, std::uint32_t expected) noexcept
    {
        return static_cast<std::int32_t>(acked - expected) >= 0;
    }

    std::uint64_t m_nextId = 1;
    std::uint64_t m_activeId = 0;
    std::uint64_t m_startNs = 0;
    std::uint64_t m_deadlineNs = 0;
    std::uint64_t m_timeoutNs = 0;
    std::uint64_t m_completedCount = 0;
    std::uint64_t m_timedOutCount = 0;
    bool m_active = false;
    std::vector<LayoutTransactionEntry> m_entries;
};

} // namespace Phosphor
