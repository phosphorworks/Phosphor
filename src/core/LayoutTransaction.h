// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Effects.h>
#include <core/Handle.h>
#include <core/RectRegion.h>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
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
    /// The output whose layout gives the target, or an invalid id: then it is the output with the most of the target,
    /// or else the output of the view. A scrolled strip keeps columns outside its output, so their area does not
    /// tell whose they are.
    OutputId output{};
    std::uint32_t part = 0; ///< See StripId::part
    bool isInStrip = false; ///< The target is a place in the scrolled strip of that part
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
    bool resizing = false; ///< The client was told that a resize runs
    bool isResizeStep = false; ///< See LayoutTransactionTarget::resizing
    RectI placeFrame{}; ///< See LayoutTransactionTarget::placeFrame
    OutputId output{}; ///< The output whose layout gave the target
    StripId strip; ///< The strip that has the target. It has no output when none has it.
    std::array<std::int32_t, 2> scrolled{}; ///< StripPlace::scrolled of the view when it got the target
    std::array<std::int32_t, 2> parked{}; ///< StripPlace::parked of the target
    bool isOutOfView = false; ///< The view did not show when it got the target, apart from a minimize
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
 * Each output lays out its windows on its own, so more than one transaction can wait. A view is in one of them
 * at most, and an output has the targets in view of one of them at most. A target for a view on a workspace that does
 * not show ends no other target, and nothing in view waits for a transaction that has only such targets.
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
    /// A waiting target ends when @p targets has its view, or when both it and a target on its output are in view. Its
    /// held commit is released first. The transactions of the other outputs go on.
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

    /// Give the XWayland view @p view a new target inside its transaction (an XWayland
    /// scale change). The entry sends a new configure with a new _NET_WM_SYNC_REQUEST and waits
    /// for the client again, and the client gets the full timeout from @p nowNs. A commit held
    /// for the old target is released. The view crops its content to the current geometry until
    /// a commit fits or the transaction completes.
    /// The caller clamps @p targetGeometry to the size hints. Returns false when no transaction
    /// has an entry for @p view, when the entry is not an XWayland window,
    /// when the view is gone, or when @p targetGeometry is empty.
    bool retarget(Compositor& compositor, ViewId view, const RectI& targetGeometry, std::uint64_t nowNs);

    /// Give the view of @p target a new target inside its transaction. The other views keep theirs. The client gets a
    /// new configure and the full timeout from @p nowNs. A commit held for the old target is released.
    /// Returns false when no transaction has an entry for the view, or when the target is empty.
    bool replaceTarget(Compositor& compositor, const LayoutTransactionTarget& target, std::uint64_t nowNs);

    /// Remove a view from its transaction when it closes or unmaps.
    void onViewDestroyed(Compositor& compositor, ViewId view);
    /// Remove @p view from its transaction: its held commit is released, and the
    /// transaction applies no target to it. The caller gives the view its geometry.
    void removeView(Compositor& compositor, ViewId view);

    /// A transaction that ended with its targets in place.
    struct Completion
    {
        std::uint64_t id = 0;
        bool timedOut = false;
    };

    /// Complete the first transaction whose live entries all committed or whose deadline passed.
    /// Atomically applies view geometry + crop flags and unlocks all held commits.
    /// Call it again until it returns nothing: more than one transaction can be ready.
    std::optional<Completion> tryComplete(Compositor& compositor, std::uint64_t nowNs);

    /// Cancel the waiting targets that @p nextTargets replaces (see beginTransaction()), or all of them when it is
    /// empty: reset resizing flags, and unlock the held commits.
    /// An X11 window of a cancelled entry already holds the cancelled target, and the window
    /// manager ignored the X server's report of it while it waited for the sync ack. So each
    /// XWayland entry gets the view's geometry again, except a view in @p nextTargets: the
    /// transaction that cancels this one sends that view a new target. Each XWayland entry is
    /// cropped to its view until a commit fits, because a commit that the cancel releases can
    /// show a larger size.
    void cancel(Compositor& compositor, std::span<const LayoutTransactionTarget> nextTargets = {});
    /// Cancel the waiting target of @p view alone, as cancel() does. With @p getsTarget, the caller gives the view its
    /// new geometry at once; without it, the view keeps its current geometry. The other targets of the transaction go
    /// on.
    void cancelView(Compositor& compositor, ViewId view, bool getsTarget = true);

    /// True while a transaction waits, on any output.
    [[nodiscard]] bool hasActiveTransaction() const noexcept
    {
        return !m_transactions.empty();
    }

    /// True while the transaction @p id waits.
    [[nodiscard]] bool isActive(std::uint64_t id) const noexcept;
    /// True while a transaction has a target on @p output, for a workspace in view.
    [[nodiscard]] bool hasTransactionOn(OutputId output) const noexcept;
    /// The strips that scrolled a view in view that waits. The picture of such a strip has to stay, also when the strip
    /// stands still.
    [[nodiscard]] std::vector<StripId> waitingStrips(const Compositor& compositor) const;
    /// The waiting target of @p view, or null. The next call that changes a transaction invalidates it.
    [[nodiscard]] const LayoutTransactionEntry* entryFor(ViewId view) const noexcept;

    /// The newest transaction that waits, or 0.
    [[nodiscard]] std::uint64_t activeTransactionId() const noexcept
    {
        return m_transactions.empty() ? 0 : m_transactions.back().id;
    }

    /// The number of transactions that began.
    [[nodiscard]] std::uint64_t startedCount() const noexcept
    {
        return m_nextId - 1;
    }

    [[nodiscard]] std::uint64_t completedCount() const noexcept
    {
        return m_completedCount;
    }

    [[nodiscard]] std::uint64_t timedOutCount() const noexcept
    {
        return m_timedOutCount;
    }

private:
    struct Transaction
    {
        std::uint64_t id = 0;
        std::uint64_t deadlineNs = 0;
        std::uint64_t timeoutNs = 0;
        std::vector<LayoutTransactionEntry> entries;
    };

    LayoutTransactionEntry* findEntry(ViewId view) noexcept;
    /// Cancel the entries that @p replaced accepts. An X11 view that @p getsTarget accepts keeps its configure. With
    /// @p finishes, a view without a next target takes the place that the engine gave it.
    template<typename Replaced, typename GetsTarget>
    void cancelEntries(Compositor& compositor, const Replaced& replaced, const GetsTarget& getsTarget,
                       bool finishes = false);
    /// Give the view of @p entry its target. With @p timedOut, a client that did not draw yet is cropped.
    static void applyEntry(Compositor& compositor, LayoutTransactionEntry& entry, bool timedOut);
    /// End an entry whose target gets no apply. An X11 view that @p getsTarget keeps its configure. Returns true when
    /// a held commit was unlocked.
    static bool cancelEntry(Compositor& compositor, LayoutTransactionEntry& entry, bool getsTarget);
    /// Send the configure of @p target. Nothing when the view is not mapped or the target is empty.
    static std::optional<LayoutTransactionEntry> openEntry(Compositor& compositor,
                                                           const LayoutTransactionTarget& target);
    /// See LayoutTransactionTarget::output. Invalid only when the view has no output.
    static OutputId outputOf(const Compositor& compositor, const LayoutTransactionTarget& target) noexcept;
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
    std::uint64_t m_completedCount = 0;
    std::uint64_t m_timedOutCount = 0;
    std::vector<Transaction> m_transactions; ///< The oldest is first, and none is empty.
};

} // namespace Phosphor
