// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/LayoutTransaction.h>

#include <core/CommitQueue.h>
#include <core/Compositor.h>

#include <algorithm>
#include <limits>
#include <unordered_map>
#include <utility>

namespace Phosphor {

namespace {

bool isOutOfView(const Compositor& compositor, ViewId view)
{
    const ViewHot* const vh = compositor.views().hot(view);
    return vh && vh->mapped && !compositor.isViewOfShownWorkspace(compositor.shownTabFor(view));
}

} // namespace

void LayoutTransactionManager::endEntry(Compositor& compositor, const LayoutTransactionEntry& entry, bool keepPending)
{
    if (entry.isXwayland && entry.xwaylandSyncSerial != 0 && !entry.xwaylandSyncAcked) {
        compositor.endXwaylandTransactionConfigure(entry.view, entry.xwaylandSyncSerial);
    }
    ViewHot* const vh = compositor.views().hot(entry.view);
    if (vh && !keepPending) {
        vh->pendingGeometry = vh->geometry;
    }
    compositor.noteStripChange(entry.output);
    // The picture of the strip had the view away from its place.
    if (vh && vh->strip.left() != std::array<std::int32_t, 2>{}) {
        compositor.damageAllOutputs();
    }
}

const LayoutTransactionEntry* LayoutTransactionManager::entryFor(ViewId view) const noexcept
{
    if (!view.isValid()) {
        return nullptr;
    }
    for (const Transaction& transaction : m_transactions) {
        for (const LayoutTransactionEntry& entry : transaction.entries) {
            if (entry.view == view) {
                return &entry;
            }
        }
    }
    return nullptr;
}

LayoutTransactionEntry* LayoutTransactionManager::findEntry(ViewId view) noexcept
{
    return const_cast<LayoutTransactionEntry*>(std::as_const(*this).entryFor(view));
}

bool LayoutTransactionManager::isActive(std::uint64_t id) const noexcept
{
    return id != 0 && std::any_of(m_transactions.cbegin(), m_transactions.cend(), [id](const Transaction& transaction) {
               return transaction.id == id;
           });
}

bool LayoutTransactionManager::hasTransactionOn(OutputId output) const noexcept
{
    if (!output.isValid()) {
        return false;
    }
    return std::any_of(m_transactions.cbegin(), m_transactions.cend(), [output](const Transaction& transaction) {
        return std::any_of(transaction.entries.cbegin(), transaction.entries.cend(),
                           [output](const LayoutTransactionEntry& entry) {
                               return entry.output == output && !entry.isOutOfView;
                           });
    });
}

std::vector<StripId> LayoutTransactionManager::waitingStrips(const Compositor& compositor) const
{
    std::vector<StripId> strips;
    for (const Transaction& transaction : m_transactions) {
        for (const LayoutTransactionEntry& entry : transaction.entries) {
            const ViewHot* const vh = compositor.views().hot(entry.view);
            if (vh && compositor.outputs().hot(vh->strip.id.output) && vh->strip.left() != std::array<std::int32_t, 2>{}
                && !std::ranges::contains(strips, vh->strip.id) && !isOutOfView(compositor, entry.view)) {
                strips.push_back(vh->strip.id);
            }
        }
    }
    return strips;
}

OutputId LayoutTransactionManager::outputOf(const Compositor& compositor,
                                            const LayoutTransactionTarget& target) noexcept
{
    if (compositor.outputs().hot(target.output)) {
        return target.output;
    }
    if (const OutputId most = compositor.outputForFrame(target.targetGeometry); most.isValid()) {
        return most;
    }
    const ViewHot* const vh = compositor.views().hot(target.view);
    return vh ? vh->output : OutputId{};
}

bool LayoutTransactionManager::cancelEntry(Compositor& compositor, LayoutTransactionEntry& entry, bool getsTarget)
{
    // A released commit applies later, when the queue drains, and can show a size that is
    // larger than the view. The crop holds until a commit fits or a layout applies.
    if (entry.isXwayland) {
        compositor.cropViewUntilLayoutCompletes(entry.view);
    }
    bool unlocked = false;
    if (entry.lockedCommit.isValid()) {
        (void)compositor.commitQueues().unlock(entry.lockedCommit);
        entry.lockedCommit = {};
        unlocked = true;
    }
    if (entry.resizing) {
        if (XdgToplevelHot* const tl = compositor.xdgToplevels().hot(entry.toplevel)) {
            tl->resizing = false;
        }
    }
    endEntry(compositor, entry, /*keepPending=*/false);
    if (!getsTarget && !compositor.isShuttingDown()) {
        if (!entry.isXwayland && (entry.resizing || entry.configureSerial != 0)) {
            const XdgToplevelHot* const tl = compositor.xdgToplevels().hot(entry.toplevel);
            const XdgSurfaceHot* const xdg = tl ? compositor.xdgSurfaces().hot(tl->xdgSurface) : nullptr;
            const ViewHot* const vh = compositor.views().hot(entry.view);
            if (xdg && xdg->configured && vh && vh->mapped) {
                if (!vh->geometry.isEmpty()) {
                    const std::uint32_t serial = compositor.xdgShell().sendToplevelConfigure(
                        entry.toplevel, vh->geometry.width, vh->geometry.height);
                    const bool sizeDiffers = entry.targetGeometry.width != vh->geometry.width
                        || entry.targetGeometry.height != vh->geometry.height;
                    if (serial != 0 && (unlocked || entry.configureSerial != 0) && sizeDiffers) {
                        compositor.cropViewUntilLayoutCompletes(entry.view, serial);
                    }
                } else {
                    (void)compositor.xdgShell().sendToplevelStateConfigure(entry.toplevel);
                }
            }
        }
        if (entry.isXwayland) {
            compositor.restoreXwaylandViewAfterCancelledLayout(entry.view);
        }
    }
    return unlocked;
}

template<typename Replaced, typename GetsTarget>
void LayoutTransactionManager::cancelEntries(Compositor& compositor, const Replaced& replaced,
                                             const GetsTarget& getsTarget, bool finishes)
{
    // The entries leave first, so an observer sees no half-cancelled transaction.
    std::vector<LayoutTransactionEntry> cancelled;
    for (Transaction& transaction : m_transactions) {
        const auto split = std::stable_partition(transaction.entries.begin(), transaction.entries.end(),
                                                 [&](const LayoutTransactionEntry& entry) {
                                                     return !replaced(entry);
                                                 });
        cancelled.insert(cancelled.end(), split, transaction.entries.end());
        transaction.entries.erase(split, transaction.entries.end());
    }
    std::erase_if(m_transactions, [](const Transaction& transaction) {
        return transaction.entries.empty();
    });

    bool applied = false;
    bool unlocked = false;
    for (LayoutTransactionEntry& entry : cancelled) {
        // Only the last step of a resize counts, and that one gives the place.
        if (finishes && !entry.isResizeStep && !getsTarget(entry.view)) {
            applyEntry(compositor, entry, /*timedOut=*/true);
            applied = true;
        } else {
            unlocked = cancelEntry(compositor, entry, getsTarget(entry.view)) || unlocked;
        }
    }
    if (applied || unlocked) {
        compositor.drainUnlockedCommits();
    }
    if (applied) {
        compositor.damageAllOutputs();
    }
}

void LayoutTransactionManager::cancel(Compositor& compositor, std::span<const LayoutTransactionTarget> nextTargets)
{
    if (m_transactions.empty()) {
        return;
    }
    // The same targets that beginTransaction() keeps: the last target of each view, and only one
    // with a size. A target it skips sends its view nothing.
    const auto targetedNext = [nextTargets](ViewId view) {
        if (!view.isValid()) {
            return false;
        }
        const auto last =
            std::find_if(nextTargets.rbegin(), nextTargets.rend(), [view](const LayoutTransactionTarget& target) {
                return target.view == view;
            });
        return last != nextTargets.rend() && last->targetGeometry.width > 0 && last->targetGeometry.height > 0;
    };
    std::vector<OutputId> nextOutputs;
    for (const LayoutTransactionTarget& target : nextTargets) {
        if (const OutputId output = outputOf(compositor, target);
            output.isValid() && !isOutOfView(compositor, target.view)) {
            nextOutputs.push_back(output);
        }
    }
    const auto replaced = [&](const LayoutTransactionEntry& entry) {
        return nextTargets.empty()
            || std::any_of(nextTargets.begin(), nextTargets.end(),
                           [&entry](const LayoutTransactionTarget& target) {
                               return target.view == entry.view;
                           })
            || (!entry.isOutOfView
                && std::find(nextOutputs.cbegin(), nextOutputs.cend(), entry.output) != nextOutputs.cend());
    };
    // The next layout of an output can leave a window out, for example when it is for one other window. The engine
    // sends the place of the first window only once, so that window takes it now.
    cancelEntries(compositor, replaced, targetedNext, /*finishes=*/!nextTargets.empty());
}

void LayoutTransactionManager::cancelView(Compositor& compositor, ViewId view, bool getsTarget)
{
    cancelEntries(
        compositor,
        [view](const LayoutTransactionEntry& entry) {
            return entry.view == view;
        },
        [view, getsTarget](ViewId candidate) {
            return getsTarget && candidate == view;
        });
}

std::optional<LayoutTransactionEntry> LayoutTransactionManager::openEntry(Compositor& compositor,
                                                                          const LayoutTransactionTarget& target)
{
    ViewHot* const vh = compositor.views().hot(target.view);
    if (!vh || !vh->mapped) {
        return std::nullopt;
    }
    if (target.targetGeometry.width <= 0 || target.targetGeometry.height <= 0) {
        return std::nullopt;
    }

    LayoutTransactionEntry entry;
    entry.view = target.view;
    entry.surface = vh->surface;
    entry.toplevel = vh->toplevel;
    entry.isXwayland = vh->isXwayland;
    entry.resizing = target.resizing;
    entry.isResizeStep = target.resizing;
    entry.placeFrame = target.placeFrame;
    entry.output = outputOf(compositor, target);
    if (target.isInStrip) {
        entry.strip = {.output = entry.output, .part = target.part};
    }
    entry.scrolled = vh->strip.scrolled;
    entry.isOutOfView = isOutOfView(compositor, target.view);

    const ViewSizeHints effectiveHints = compositor.effectiveViewSizeHints(target.view);
    // A maximized or fullscreen window keeps the size of its output, as setViewMaximized() gives it.
    const bool inState = compositor.isViewMaximized(target.view) || compositor.isViewFullscreen(target.view);
    const RectI clampedGeom =
        inState ? target.targetGeometry : clampRectToSizeHints(target.targetGeometry, effectiveHints);
    entry.targetGeometry = clampedGeom;

    vh->pendingGeometry = clampedGeom;

    if (XdgToplevelHot* const tl = compositor.xdgToplevels().hot(vh->toplevel)) {
        const XdgSurfaceHot* const xdg = compositor.xdgSurfaces().hot(tl->xdgSurface);
        const bool noPendingConfigure =
            (xdg != nullptr && xdg->configured && xdg->lastSentSerial == xdg->lastAckedSerial);
        const bool sizeMatches = (clampedGeom.width == vh->geometry.width && clampedGeom.height == vh->geometry.height)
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
    return entry;
}

std::uint64_t LayoutTransactionManager::beginTransaction(Compositor& compositor,
                                                         std::span<const LayoutTransactionTarget> targets,
                                                         std::uint64_t nowNs, std::uint64_t timeoutNs)
{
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
    if (deduped.empty()) {
        return 0;
    }
    cancel(compositor, deduped);

    Transaction transaction;
    transaction.entries.reserve(deduped.size());

    std::vector<std::pair<OutputId, std::vector<OverviewStripPlace>>> places; // Once for each output
    for (const LayoutTransactionTarget& target : deduped) {
        if (std::optional<LayoutTransactionEntry> entry = openEntry(compositor, target)) {
            const RectI frame = compositor.contentToFrameGeometry(entry->view, entry->targetGeometry);
            if (entry->strip.output.isValid() && compositor.isOutOfView(frame)) {
                auto known = std::ranges::find(places, entry->strip.output, &decltype(places)::value_type::first);
                if (known == places.end()) {
                    known = places.emplace(known, entry->strip.output, compositor.stripPlacesOn(entry->strip.output));
                }
                entry->parked = Compositor::parkedFrom(known->second, entry->view, frame).value_or(entry->parked);
            }
            transaction.entries.push_back(*entry);
        }
    }

    if (transaction.entries.empty()) {
        return 0;
    }

    transaction.id = m_nextId++;
    transaction.timeoutNs = timeoutNs;
    transaction.deadlineNs = deadlineFrom(nowNs, timeoutNs);
    m_transactions.push_back(std::move(transaction));
    return m_transactions.back().id;
}

bool LayoutTransactionManager::onSurfaceCommitQueued(SurfaceId surface, std::uint32_t ackedSerial, CommitId commitId,
                                                     CommitQueueManager& queues)
{
    if (!surface.isValid() || !commitId.isValid()) {
        return false;
    }
    for (Transaction& transaction : m_transactions) {
        for (LayoutTransactionEntry& entry : transaction.entries) {
            if (entry.isXwayland || entry.surface != surface || entry.committed) {
                continue;
            }
            if (serialReached(ackedSerial, entry.configureSerial) && queues.lock(commitId)) {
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
    LayoutTransactionEntry* const entry = findEntry(view);
    if (!entry || !entry->isXwayland || entry->committed || entry->xwaylandSyncSerial == 0
        || ackedSerial < entry->xwaylandSyncSerial) {
        return false;
    }
    entry->xwaylandSyncAcked = true;
    // Mark committed once the sync counter advances; if a Wayland commit
    // arrives concurrently it is also locked cleanly in onXwaylandSurfaceCommitQueued.
    entry->committed = true;
    return true;
}

bool LayoutTransactionManager::onXwaylandSurfaceCommitQueued(SurfaceId surface, CommitId commitId,
                                                             CommitQueueManager& queues)
{
    if (!surface.isValid() || !commitId.isValid()) {
        return false;
    }
    for (Transaction& transaction : m_transactions) {
        for (LayoutTransactionEntry& entry : transaction.entries) {
            if (!entry.isXwayland || entry.surface != surface || !entry.xwaylandSyncAcked
                || entry.lockedCommit.isValid()) {
                continue;
            }
            if (queues.lock(commitId)) {
                entry.lockedCommit = commitId;
                entry.committed = true;
                return true;
            }
        }
    }
    return false;
}

bool LayoutTransactionManager::retarget(Compositor& compositor, ViewId view, const RectI& targetGeometry,
                                        std::uint64_t nowNs)
{
    ViewHot* const vh = compositor.views().hot(view);
    LayoutTransactionEntry* const entry = findEntry(view);
    if (!vh || !entry || !entry->isXwayland || targetGeometry.width <= 0 || targetGeometry.height <= 0) {
        return false;
    }
    // A commit held for the old target shows the old size: it is no answer to the new one.
    // Released, it must not block the commit after it. The client can still commit the old
    // size, and no entry holds that commit: the sync alarm waits for the new request, so a
    // late ack of the old one raises none. Until a commit fits or the transaction completes,
    // the view crops the old size to its current geometry.
    if (entry->lockedCommit.isValid()) {
        (void)compositor.commitQueues().unlock(entry->lockedCommit);
        entry->lockedCommit = {};
    }
    compositor.cropViewUntilLayoutCompletes(view);
    entry->targetGeometry = targetGeometry;
    vh->pendingGeometry = targetGeometry;
    std::uint64_t syncSerial = 0;
    const bool waitingSync =
        compositor.beginXwaylandTransactionConfigure(view, targetGeometry, entry->resizing, syncSerial);
    entry->xwaylandSyncSerial = syncSerial;
    entry->xwaylandSyncAcked = false;
    entry->committed = !(waitingSync && syncSerial != 0);
    // The client gets the full timeout to answer the new request.
    for (Transaction& transaction : m_transactions) {
        if (entry >= transaction.entries.data() && entry < transaction.entries.data() + transaction.entries.size()) {
            transaction.deadlineNs = std::max(transaction.deadlineNs, deadlineFrom(nowNs, transaction.timeoutNs));
        }
    }
    return true;
}

bool LayoutTransactionManager::replaceTarget(Compositor& compositor, const LayoutTransactionTarget& target,
                                             std::uint64_t nowNs)
{
    if (target.targetGeometry.width <= 0 || target.targetGeometry.height <= 0) {
        return false;
    }
    for (Transaction& transaction : m_transactions) {
        for (LayoutTransactionEntry& entry : transaction.entries) {
            if (entry.view != target.view) {
                continue;
            }
            const bool unlocked = cancelEntry(compositor, entry, /*getsTarget=*/true);
            std::optional<LayoutTransactionEntry> next = openEntry(compositor, target);
            if (!next) {
                if (unlocked) {
                    compositor.drainUnlockedCommits();
                }
                return false;
            }
            next->strip = entry.strip;
            next->scrolled = entry.scrolled;
            next->parked = next->strip.output.isValid()
                ? compositor
                      .parkedOffset(next->view, next->strip.output,
                                    compositor.contentToFrameGeometry(next->view, next->targetGeometry))
                      .value_or(entry.parked)
                : entry.parked;
            entry = *next;
            transaction.deadlineNs = std::max(transaction.deadlineNs, deadlineFrom(nowNs, transaction.timeoutNs));
            if (unlocked) {
                compositor.drainUnlockedCommits();
            }
            return true;
        }
    }
    return false;
}

void LayoutTransactionManager::onViewDestroyed(Compositor& compositor, ViewId view)
{
    removeView(compositor, view);
}

void LayoutTransactionManager::removeView(Compositor& compositor, ViewId view)
{
    const LayoutTransactionEntry* const found = entryFor(view);
    if (!found) {
        return;
    }
    const LayoutTransactionEntry entry = *found;
    for (Transaction& transaction : m_transactions) {
        std::erase_if(transaction.entries, [view](const LayoutTransactionEntry& candidate) {
            return candidate.view == view;
        });
    }
    std::erase_if(m_transactions, [](const Transaction& transaction) {
        return transaction.entries.empty();
    });
    if (entry.lockedCommit.isValid()) {
        (void)compositor.commitQueues().unlock(entry.lockedCommit);
    }
    // An unmapped view stays, and keeps no target of a layout that left it.
    endEntry(compositor, entry, /*keepPending=*/false);
}

void LayoutTransactionManager::applyEntry(Compositor& compositor, LayoutTransactionEntry& entry, bool timedOut)
{
    bool stillExternallyLocked = false;
    if (entry.lockedCommit.isValid()) {
        const CommitId commitId = entry.lockedCommit;
        (void)compositor.commitQueues().unlock(commitId);
        stillExternallyLocked = compositor.commitQueues().lockCount(commitId) > 0;
        entry.lockedCommit = {};
    }
    const bool cropLateClient = timedOut && (!entry.committed || stillExternallyLocked);
    compositor.setMorphTargetSize(entry.view, entry.targetGeometry, entry.isResizeStep);
    // Before the observers of the new geometry, because they can give the view another one.
    compositor.takeStripPlace(entry);
    compositor.applyTransactionViewGeometry(entry.view, entry.targetGeometry, cropLateClient, entry.configureSerial,
                                            entry.placeFrame, entry.output);
    endEntry(compositor, entry, /*keepPending=*/true);
}

std::optional<LayoutTransactionManager::Completion> LayoutTransactionManager::tryComplete(Compositor& compositor,
                                                                                          std::uint64_t nowNs)
{
    // Remove the views that died without going through onViewDestroyed.
    std::vector<ViewId> gone;
    for (const Transaction& transaction : m_transactions) {
        for (const LayoutTransactionEntry& entry : transaction.entries) {
            if (const ViewHot* const vh = compositor.views().hot(entry.view); !vh || !vh->mapped) {
                gone.push_back(entry.view);
            }
        }
    }
    for (const ViewId view : gone) {
        removeView(compositor, view);
    }

    const auto allCommitted = [&compositor](const Transaction& transaction) {
        return std::all_of(
            transaction.entries.cbegin(), transaction.entries.cend(), [&compositor](const LayoutTransactionEntry& e) {
                // Do not complete early if explicit sync, FIFO, or commit timing holds another lock on
                // this commit.
                return e.committed
                    && (!e.lockedCommit.isValid() || compositor.commitQueues().lockCount(e.lockedCommit) <= 1);
            });
    };
    const auto ready = std::find_if(m_transactions.begin(), m_transactions.end(), [&](const Transaction& transaction) {
        return nowNs >= transaction.deadlineNs || allCommitted(transaction);
    });
    if (ready == m_transactions.end()) {
        return std::nullopt;
    }
    const Completion completion{.id = ready->id, .timedOut = !allCommitted(*ready)};

    // Take the entries out before unlocking/applying so any
    // re-entrant observer cannot observe a half-completed transaction.
    std::vector<LayoutTransactionEntry> completedEntries = std::move(ready->entries);
    m_transactions.erase(ready);
    ++m_completedCount;
    if (completion.timedOut) {
        ++m_timedOutCount;
    }

    // Apply all target geometries atomically in the same frame and unlock held commits.
    for (LayoutTransactionEntry& entry : completedEntries) {
        applyEntry(compositor, entry, completion.timedOut);
    }

    // Drain the newly unlocked commits into the scene in the exact same frame.
    compositor.drainUnlockedCommits();
    compositor.damageAllOutputs();
    return completion;
}

} // namespace Phosphor
