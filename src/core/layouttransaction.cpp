// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/LayoutTransaction.h>

#include <core/CommitQueue.h>
#include <core/Compositor.h>

#include <algorithm>
#include <limits>
#include <unordered_map>

namespace Phosphor {

void LayoutTransactionManager::cancel(Compositor& compositor)
{
    if (!m_active) {
        return;
    }
    CommitQueueManager& queues = compositor.commitQueues();
    for (LayoutTransactionEntry& entry : m_entries) {
        if (entry.lockedCommit.isValid()) {
            (void)queues.unlock(entry.lockedCommit);
            entry.lockedCommit = {};
        }
        if (entry.resizing) {
            if (XdgToplevelHot* const tl = compositor.xdgToplevels().hot(entry.toplevel)) {
                tl->resizing = false;
            }
        }
        if (ViewHot* const vh = compositor.views().hot(entry.view)) {
            vh->pendingGeometry = vh->geometry;
        }
    }
    m_entries.clear();
    m_active = false;
    m_activeId = 0;
    m_startNs = 0;
    m_deadlineNs = 0;
}

std::uint64_t LayoutTransactionManager::beginTransaction(Compositor& compositor,
                                                         std::span<const LayoutTransactionTarget> targets,
                                                         std::uint64_t nowNs, std::uint64_t timeoutNs)
{
    if (m_active) {
        cancel(compositor);
    }

    // Deduplicate targets by ViewId (last target wins) before sending any configure.
    std::vector<LayoutTransactionTarget> deduped;
    deduped.reserve(targets.size());
    std::unordered_map<ViewId, std::size_t> viewToIndex;
    viewToIndex.reserve(targets.size());
    for (const LayoutTransactionTarget& target : targets) {
        if (!target.view.isValid()) {
            continue;
        }
        const auto [it, inserted] = viewToIndex.emplace(target.view, deduped.size());
        if (inserted) {
            deduped.push_back(target);
        } else {
            deduped[it->second] = target;
        }
    }

    m_entries.clear();
    m_entries.reserve(deduped.size());

    for (const LayoutTransactionTarget& target : deduped) {
        ViewHot* const vh = compositor.views().hot(target.view);
        if (!vh || !vh->mapped) {
            continue;
        }
        if (target.targetGeometry.width <= 0 || target.targetGeometry.height <= 0) {
            continue;
        }

        LayoutTransactionEntry entry;
        entry.view = target.view;
        entry.surface = vh->surface;
        entry.toplevel = vh->toplevel;
        entry.isXwayland = vh->isXwayland;
        entry.resizing = target.resizing;

        const ViewSizeHints effectiveHints = compositor.effectiveViewSizeHints(target.view);
        const RectI clampedGeom = clampRectToSizeHints(target.targetGeometry, effectiveHints);
        entry.targetGeometry = clampedGeom;

        vh->pendingGeometry = clampedGeom;

        if (XdgToplevelHot* const tl = compositor.xdgToplevels().hot(vh->toplevel)) {
            const XdgSurfaceHot* const xdg = compositor.xdgSurfaces().hot(tl->xdgSurface);
            const bool noPendingConfigure =
                (xdg != nullptr && xdg->configured && xdg->lastSentSerial == xdg->lastAckedSerial);
            const bool sizeMatches =
                (clampedGeom.width == vh->geometry.width && clampedGeom.height == vh->geometry.height)
                && (clampedGeom.width == tl->lastConfiguredWidth && clampedGeom.height == tl->lastConfiguredHeight)
                && !vh->croppedLateClient && noPendingConfigure;
            const bool resizingNeedsClear = (!target.resizing && (tl->resizing || tl->lastConfiguredResizing));
            if (sizeMatches && !resizingNeedsClear) {
                // Skip redundant configure for unchanged-size windows so untouched
                // or position-only neighbors do not stall the transaction. Their
                // position updates atomically in tryComplete.
                entry.resizing = false;
                entry.committed = true;
            } else {
                tl->resizing = target.resizing;
                const std::uint32_t serial =
                    compositor.xdgShell().sendToplevelConfigure(vh->toplevel, clampedGeom.width, clampedGeom.height);
                entry.configureSerial = serial;
                entry.committed = (serial == 0);
            }
        } else if (vh->isXwayland) {
            std::uint64_t syncSerial = 0;
            const bool waitingSync =
                compositor.beginXwaylandTransactionConfigure(target.view, clampedGeom, target.resizing, syncSerial);
            entry.xwaylandSyncSerial = syncSerial;
            entry.committed = !(waitingSync && syncSerial != 0);
        } else {
            // Synthetic headless view with no Wayland toplevel client applies immediately.
            entry.committed = true;
        }

        m_entries.push_back(entry);
    }

    if (m_entries.empty()) {
        return 0;
    }

    m_active = true;
    m_activeId = m_nextId++;
    m_startNs = nowNs;
    const std::uint64_t maxU64 = std::numeric_limits<std::uint64_t>::max();
    m_deadlineNs = (timeoutNs > maxU64 - nowNs) ? maxU64 : (nowNs + timeoutNs);
    return m_activeId;
}

bool LayoutTransactionManager::onSurfaceCommitQueued(SurfaceId surface, std::uint32_t ackedSerial, CommitId commitId,
                                                     CommitQueueManager& queues)
{
    if (!m_active || !surface.isValid() || !commitId.isValid()) {
        return false;
    }

    for (LayoutTransactionEntry& entry : m_entries) {
        if (entry.isXwayland || entry.surface != surface || entry.committed) {
            continue;
        }
        if (serialReached(ackedSerial, entry.configureSerial)) {
            if (queues.lock(commitId)) {
                entry.lockedCommit = commitId;
                entry.committed = true;
                return true;
            }
        }
    }
    return false;
}

bool LayoutTransactionManager::onXwaylandSyncAcked(ViewId view, std::uint64_t ackedSerial,
                                                   CommitQueueManager& /*queues*/)
{
    if (!m_active || !view.isValid() || ackedSerial == 0) {
        return false;
    }
    for (LayoutTransactionEntry& entry : m_entries) {
        if (!entry.isXwayland || entry.view != view || entry.committed) {
            continue;
        }
        if (entry.xwaylandSyncSerial != 0 && ackedSerial >= entry.xwaylandSyncSerial) {
            entry.xwaylandSyncAcked = true;
            // Mark committed once the sync counter advances; if a Wayland commit
            // arrives concurrently it is also locked cleanly in onXwaylandSurfaceCommitQueued.
            entry.committed = true;
            return true;
        }
    }
    return false;
}

bool LayoutTransactionManager::onXwaylandSurfaceCommitQueued(SurfaceId surface, CommitId commitId,
                                                             CommitQueueManager& queues)
{
    if (!m_active || !surface.isValid() || !commitId.isValid()) {
        return false;
    }
    for (LayoutTransactionEntry& entry : m_entries) {
        if (!entry.isXwayland || entry.surface != surface || !entry.xwaylandSyncAcked || entry.lockedCommit.isValid()) {
            continue;
        }
        if (queues.lock(commitId)) {
            entry.lockedCommit = commitId;
            entry.committed = true;
            return true;
        }
    }
    return false;
}

void LayoutTransactionManager::onViewDestroyed(ViewId view, CommitQueueManager& queues)
{
    if (!m_active || !view.isValid()) {
        return;
    }
    for (auto it = m_entries.begin(); it != m_entries.end();) {
        if (it->view == view) {
            if (it->lockedCommit.isValid()) {
                (void)queues.unlock(it->lockedCommit);
            }
            it = m_entries.erase(it);
        } else {
            ++it;
        }
    }
    if (m_entries.empty()) {
        m_active = false;
        m_activeId = 0;
    }
}

bool LayoutTransactionManager::tryComplete(Compositor& compositor, std::uint64_t nowNs)
{
    if (!m_active) {
        return false;
    }

    // Prune any views that died without going through onViewDestroyed.
    for (auto it = m_entries.begin(); it != m_entries.end();) {
        const ViewHot* const vh = compositor.views().hot(it->view);
        if (!vh || !vh->mapped) {
            if (it->lockedCommit.isValid()) {
                (void)compositor.commitQueues().unlock(it->lockedCommit);
            }
            it = m_entries.erase(it);
        } else {
            ++it;
        }
    }

    if (m_entries.empty()) {
        m_active = false;
        m_activeId = 0;
        return false;
    }

    const bool allCommitted =
        std::all_of(m_entries.cbegin(), m_entries.cend(), [&compositor](const LayoutTransactionEntry& e) {
            if (!e.committed) {
                return false;
            }
            // Do not complete early if explicit sync, FIFO, or commit timing holds another lock on this commit.
            if (e.lockedCommit.isValid() && compositor.commitQueues().lockCount(e.lockedCommit) > 1) {
                return false;
            }
            return true;
        });
    const bool timedOut = !allCommitted && (nowNs >= m_deadlineNs);

    if (!allCommitted && !timedOut) {
        return false;
    }

    // Snapshot entries and clear active state before unlocking/applying so any
    // re-entrant observer cannot observe a half-completed transaction.
    auto completedEntries = std::move(m_entries);
    m_entries.clear();
    m_active = false;
    m_activeId = 0;
    ++m_completedCount;
    if (timedOut) {
        ++m_timedOutCount;
    }

    // Apply all target geometries atomically in the same frame and unlock held commits.
    for (LayoutTransactionEntry& entry : completedEntries) {
        bool stillExternallyLocked = false;
        if (entry.lockedCommit.isValid()) {
            const CommitId commitId = entry.lockedCommit;
            (void)compositor.commitQueues().unlock(commitId);
            stillExternallyLocked = compositor.commitQueues().lockCount(commitId) > 0;
            entry.lockedCommit = {};
        }
        const bool cropLateClient = timedOut && (!entry.committed || stillExternallyLocked);
        compositor.applyTransactionViewGeometry(entry.view, entry.targetGeometry, cropLateClient,
                                                entry.configureSerial);
    }

    // Drain the newly unlocked commits into the scene in the exact same frame.
    compositor.drainUnlockedCommits();
    compositor.damageAllOutputs();
    return true;
}

} // namespace Phosphor
