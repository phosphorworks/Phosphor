// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/CommitQueue.h>
#include <core/Trace.h>

#include <algorithm>
#include <utility>

namespace Phosphor {

void CommitQueueManager::markSurfaceReady(SurfaceId surface)
{
    if (m_readySet.insert(surface).second) {
        m_surfacesWithReadyCommits.push_back(surface);
    }
}

CommitId CommitQueueManager::enqueue(SurfaceId surface, SurfaceStateSnapshot&& snapshot, std::uint32_t initialLocks)
{
    PHOSPHOR_ZONE_SCOPED_N("CommitQueue::enqueue");
    auto& queue = m_queues[surface];
    if (queue.size() >= MaxPendingCommitsPerSurface) {
        return {};
    }

    const std::uint32_t idx = m_nextIndex++;
    if (m_nextIndex == 0) {
        m_nextIndex = 1;
        ++m_generation;
        if (m_generation == 0) {
            m_generation = 1;
        }
    }
    const CommitId id = CommitId::pack(idx, m_generation);

    QueuedCommit entry;
    entry.id = id;
    entry.surface = surface;
    entry.cachedStateLocks = initialLocks;
    entry.state = std::move(snapshot);
    queue.push_back(std::move(entry));
    m_index.emplace(id, CommitLocator{surface});

    if (initialLocks == 0 && queue.size() == 1) {
        markSurfaceReady(surface);
    }
    return id;
}

bool CommitQueueManager::lock(CommitId commitId)
{
    const auto locIt = m_index.find(commitId);
    if (locIt == m_index.end()) {
        return false;
    }
    auto qIt = m_queues.find(locIt->second.surface);
    if (qIt == m_queues.end()) {
        return false;
    }
    for (QueuedCommit& entry : qIt->second) {
        if (entry.id == commitId) {
            ++entry.cachedStateLocks;
            return true;
        }
    }
    return false;
}

bool CommitQueueManager::unlock(CommitId commitId)
{
    const auto locIt = m_index.find(commitId);
    if (locIt == m_index.end()) {
        return false;
    }
    const SurfaceId surface = locIt->second.surface;
    auto qIt = m_queues.find(surface);
    if (qIt == m_queues.end()) {
        return false;
    }
    for (std::size_t i = 0; i < qIt->second.size(); ++i) {
        QueuedCommit& entry = qIt->second[i];
        if (entry.id == commitId) {
            if (entry.cachedStateLocks == 0) {
                return false;
            }
            --entry.cachedStateLocks;
            if (entry.cachedStateLocks == 0 && i == 0) {
                markSurfaceReady(surface);
            }
            return true;
        }
    }
    return false;
}

std::uint32_t CommitQueueManager::lockCount(CommitId commitId) const noexcept
{
    const auto locIt = m_index.find(commitId);
    if (locIt == m_index.end()) {
        return 0;
    }
    const auto qIt = m_queues.find(locIt->second.surface);
    if (qIt == m_queues.end()) {
        return 0;
    }
    for (const QueuedCommit& entry : qIt->second) {
        if (entry.id == commitId) {
            return entry.cachedStateLocks;
        }
    }
    return 0;
}

bool CommitQueueManager::isQueued(CommitId commitId) const noexcept
{
    return m_index.find(commitId) != m_index.end();
}

bool CommitQueueManager::isHead(CommitId commitId) const noexcept
{
    const auto loc = m_index.find(commitId);
    if (loc == m_index.end()) {
        return false;
    }
    const auto it = m_queues.find(loc->second.surface);
    return it != m_queues.end() && !it->second.empty() && it->second.front().id == commitId;
}

std::size_t CommitQueueManager::pendingCount(SurfaceId surface) const noexcept
{
    const auto it = m_queues.find(surface);
    return it == m_queues.end() ? 0 : it->second.size();
}

const SurfaceStateSnapshot* CommitQueueManager::newestAttach(SurfaceId surface) const noexcept
{
    const auto it = m_queues.find(surface);
    if (it == m_queues.end()) {
        return nullptr;
    }
    const auto commit = std::ranges::find_if(it->second.rbegin(), it->second.rend(), [](const QueuedCommit& entry) {
        return entry.state.bufferAttached;
    });
    return commit == it->second.rend() ? nullptr : &commit->state;
}

std::size_t CommitQueueManager::applyAllForSurface(SurfaceId surface, const ApplyCallback& onApply)
{
    if (const auto it = m_queues.find(surface); it != m_queues.end()) {
        for (QueuedCommit& entry : it->second) {
            entry.cachedStateLocks = 0;
        }
    }
    return drainReadyForSurface(surface, onApply);
}

std::size_t CommitQueueManager::drainReadyForSurface(SurfaceId surface, const ApplyCallback& onApply)
{
    std::size_t applied = 0;
    while (true) {
        auto qIt = m_queues.find(surface);
        if (qIt == m_queues.end() || qIt->second.empty()) {
            break;
        }
        if (qIt->second.front().cachedStateLocks != 0) {
            break;
        }
        QueuedCommit ready = std::move(qIt->second.front());
        qIt->second.pop_front();
        m_index.erase(ready.id);
        ++applied;
        if (onApply) {
            onApply(surface, std::move(ready.state));
        }
    }
    return applied;
}

std::size_t CommitQueueManager::drainReady(const ApplyCallback& onApply)
{
    PHOSPHOR_ZONE_SCOPED_N("CommitQueue::drainReady");
    if (m_draining) {
        return 0;
    }
    m_draining = true;
    struct ResetDraining
    {
        bool& flag;
        ~ResetDraining()
        {
            flag = false;
        }
    } guard{m_draining};

    std::size_t totalApplied = 0;
    // Drain in waves because applying a parent commit can unlock synchronized subsurface commits.
    while (!m_surfacesWithReadyCommits.empty()) {
        m_waveScratch.clear();
        m_waveScratch.swap(m_surfacesWithReadyCommits);
        m_readySet.clear();
        for (const SurfaceId surface : m_waveScratch) {
            totalApplied += drainReadyForSurface(surface, onApply);
        }
    }
    return totalApplied;
}

std::vector<SurfaceStateSnapshot> CommitQueueManager::purgeSurface(SurfaceId surface)
{
    std::vector<SurfaceStateSnapshot> dropped;
    auto qIt = m_queues.find(surface);
    if (qIt == m_queues.end()) {
        return dropped;
    }
    dropped.reserve(qIt->second.size());
    for (QueuedCommit& entry : qIt->second) {
        m_index.erase(entry.id);
        dropped.push_back(std::move(entry.state));
    }
    m_queues.erase(qIt);
    m_readySet.erase(surface);
    return dropped;
}

void CommitQueueManager::clear()
{
    m_queues.clear();
    m_index.clear();
    m_surfacesWithReadyCommits.clear();
    m_readySet.clear();
    m_waveScratch.clear();
}

} // namespace Phosphor
