// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlFifo.h>

#include <core/Compositor.h>

#ifdef PHOSPHOR_HAVE_FIFO_V1
#include "fifo-v1-server-protocol.h"
#endif

#include <wayland-server-core.h>

#include <algorithm>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxFifoVersion = 1;

} // namespace

WlFifoGlobal::~WlFifoGlobal()
{
    shutdown();
}

bool WlFifoGlobal::init(Compositor* compositor, wl_display* display)
{
    shutdown();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
#ifdef PHOSPHOR_HAVE_FIFO_V1
    m_global = wl_global_create(display, &wp_fifo_manager_v1_interface, kMaxFifoVersion, this, &bindManager);
    return m_global != nullptr;
#else
    return true;
#endif
}

void WlFifoGlobal::shutdown()
{
    m_blockedCommits.clear();
    m_queuedSetBarrierCount.clear();
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_surfaceToRes.clear();
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void WlFifoGlobal::onCommitEnqueued(SurfaceId surfaceId, CommitId commitId, bool hasSetBarrier, bool hasWaitBarrier)
{
    if (!m_compositor || !surfaceId.isValid() || !commitId.isValid()) {
        return;
    }

    // Per fifo-v1.xml, wait_barrier is ignored on a synchronized subsurface.
    if (hasWaitBarrier && !m_compositor->isEffectivelySynchronized(surfaceId)) {
        const SurfaceHot* const sh = m_compositor->surfaces().hot(surfaceId);
        const auto qIt = m_queuedSetBarrierCount.find(surfaceId);
        const bool hasQueuedBarrier = (qIt != m_queuedSetBarrierCount.end() && qIt->second > 0);
        if ((sh && sh->committed.fifoBarrierActive) || hasQueuedBarrier) {
            if (m_compositor->commitQueues().lock(commitId)) {
                m_blockedCommits.push_back(BlockedCommit{surfaceId, commitId});
            }
        }
    }

    if (hasSetBarrier) {
        ++m_queuedSetBarrierCount[surfaceId];
    }
}

void WlFifoGlobal::onCommitApplied(SurfaceId surfaceId, bool hadSetBarrier)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    if (hadSetBarrier) {
        auto it = m_queuedSetBarrierCount.find(surfaceId);
        if (it != m_queuedSetBarrierCount.end()) {
            if (it->second <= 1) {
                m_queuedSetBarrierCount.erase(it);
            } else {
                --it->second;
            }
        }
    }
}

void WlFifoGlobal::unlockNextBlockedIfBarrierClear(SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    const SurfaceHot* const sh = m_compositor->surfaces().hot(surfaceId);
    if (!sh || sh->committed.fifoBarrierActive) {
        return;
    }
    auto it = std::find_if(m_blockedCommits.begin(), m_blockedCommits.end(), [surfaceId](const BlockedCommit& b) {
        return b.surface == surfaceId;
    });
    // Only the commit at the head of the queue can pass. A commit behind a queued set_barrier must
    // keep its lock, or it applies in the same frame as that barrier and replaces its content.
    if (it != m_blockedCommits.end() && m_compositor->commitQueues().isHead(it->commitId)) {
        const CommitId cid = it->commitId;
        m_blockedCommits.erase(it);
        (void)m_compositor->commitQueues().unlock(cid);
    }
}

void WlFifoGlobal::forgetBlockedCommits(SurfaceId surfaceId)
{
    std::erase_if(m_blockedCommits, [surfaceId](const BlockedCommit& blocked) {
        return blocked.surface == surfaceId;
    });
}

void WlFifoGlobal::releaseBarrierForSurface(SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    SurfaceHot* sh = m_compositor->surfaces().hot(surfaceId);
    if (sh) {
        sh->committed.fifoBarrierActive = false;
    }

    // Unlock queued wait_barrier commits one at a time in FIFO order; stop if
    // the unlocked commit remains queued (behind another lock such as an acquire
    // fence or timer) or if applying it arms a new set_barrier.
    while (true) {
        auto it = std::find_if(m_blockedCommits.begin(), m_blockedCommits.end(), [surfaceId](const BlockedCommit& b) {
            return b.surface == surfaceId;
        });
        if (it == m_blockedCommits.end()) {
            break;
        }
        const CommitId cid = it->commitId;
        if (m_compositor->commitQueues().isQueued(cid) && !m_compositor->commitQueues().isHead(cid)) {
            // An earlier commit of the surface is still queued. This one waits for it, and for the
            // barrier that it may set.
            break;
        }
        m_blockedCommits.erase(it);
        if (m_compositor->commitQueues().unlock(cid)) {
            m_compositor->applyCommits();
        }
        if (m_compositor->commitQueues().isQueued(cid)) {
            break;
        }
        sh = m_compositor->surfaces().hot(surfaceId);
        if (!sh || sh->committed.fifoBarrierActive) {
            break;
        }
    }
}

void WlFifoGlobal::onOutputPresented(OutputId outputId)
{
    if (!m_compositor) {
        return;
    }
    const OutputHot* const oh = outputId.isValid() ? m_compositor->outputs().hot(outputId) : nullptr;
    const std::uint64_t outBit = (oh && oh->bitIndex < 64) ? (1ULL << oh->bitIndex) : 0ULL;

    std::vector<SurfaceId> surfacesToRelease;
    m_compositor->surfaces().forEach([&](SurfaceId sid, const SurfaceHot& sh, const SurfaceCold&) {
        if (!sh.committed.fifoBarrierActive) {
            return;
        }
        const bool onOutput = !outputId.isValid() || sh.committed.primaryOutput == outputId
            || (outBit != 0 && (sh.committed.activeOutputsMask & outBit) != 0);
        if (onOutput) {
            surfacesToRelease.push_back(sid);
        }
    });

    for (const SurfaceId sid : surfacesToRelease) {
        releaseBarrierForSurface(sid);
    }
}

void WlFifoGlobal::releaseOccludedBarriers()
{
    if (!m_compositor) {
        return;
    }
    // Clear barriers for occluded, off-screen, or hardware DPMS-off surfaces so clients never deadlock.
    std::vector<SurfaceId> surfacesToRelease;
    m_compositor->surfaces().forEach([&](SurfaceId sid, const SurfaceHot& sh, const SurfaceCold&) {
        if (!sh.committed.fifoBarrierActive) {
            return;
        }
        bool hasActivePresentableOutput = false;
        if (sh.committed.visible) {
            if (sh.committed.activeOutputsMask != 0) {
                for (const OutputId oid : m_compositor->outputs().ids()) {
                    const OutputHot* const oh = m_compositor->outputs().hot(oid);
                    if (oh && oh->enabled && oh->bitIndex < 64
                        && (sh.committed.activeOutputsMask & (std::uint64_t{1} << oh->bitIndex)) != 0
                        && !m_compositor->isOutputHardwareSleeping(oid, *oh)) {
                        hasActivePresentableOutput = true;
                        break;
                    }
                }
            } else if (sh.committed.primaryOutput.isValid()) {
                const OutputHot* const oh = m_compositor->outputs().hot(sh.committed.primaryOutput);
                if (oh && oh->enabled && !m_compositor->isOutputHardwareSleeping(sh.committed.primaryOutput, *oh)) {
                    hasActivePresentableOutput = true;
                }
            }
        }
        if (!hasActivePresentableOutput) {
            surfacesToRelease.push_back(sid);
        }
    });

    for (const SurfaceId sid : surfacesToRelease) {
        releaseBarrierForSurface(sid);
    }
}

void WlFifoGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!surfaceId.isValid()) {
        return;
    }
    m_surfaceToRes.erase(surfaceId);
    m_queuedSetBarrierCount.erase(surfaceId);
    for (auto& [res, binding] : m_bindings) {
        if (binding && binding->surface == surfaceId) {
            binding->surface = SurfaceId{};
        }
    }
    m_blockedCommits.erase(std::remove_if(m_blockedCommits.begin(), m_blockedCommits.end(),
                                          [surfaceId](const BlockedCommit& b) {
                                              return b.surface == surfaceId;
                                          }),
                           m_blockedCommits.end());
}

#ifdef PHOSPHOR_HAVE_FIFO_V1

void WlFifoGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlFifoGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_fifo_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxFifoVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_fifo_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_fifo = &mgrGetFifo,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlFifoGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlFifoGlobal::mgrGetFifo(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes)
{
    auto* self = static_cast<WlFifoGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS,
                               "surface already has a wp_fifo_v1 object");
        return;
    }

    wl_resource* fifoRes = wl_resource_create(client, &wp_fifo_v1_interface, wl_resource_get_version(resource), id);
    if (!fifoRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<FifoBinding>();
    binding->owner = self;
    binding->surface = surfId;
    FifoBinding* raw = binding.get();
    self->m_bindings[fifoRes] = std::move(binding);
    self->m_surfaceToRes[surfId] = fifoRes;

    static constexpr struct wp_fifo_v1_interface kFifoIface = {
        .set_barrier = &fifoSetBarrier,
        .wait_barrier = &fifoWaitBarrier,
        .destroy = &fifoDestroy,
    };
    wl_resource_set_implementation(fifoRes, &kFifoIface, raw, [](wl_resource* r) {
        auto* b = static_cast<FifoBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlFifoGlobal* owner = b->owner;
        if (b->surface.isValid()) {
            auto it = owner->m_surfaceToRes.find(b->surface);
            if (it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
        }
        owner->m_bindings.erase(r);
    });
}

void WlFifoGlobal::fifoSetBarrier(wl_client*, wl_resource* resource)
{
    auto* bind = static_cast<FifoBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        wl_resource_post_error(resource, WP_FIFO_V1_ERROR_SURFACE_DESTROYED, "associated wl_surface was destroyed");
        return;
    }
    sc->pending.fifoSetBarrier = true;
}

void WlFifoGlobal::fifoWaitBarrier(wl_client*, wl_resource* resource)
{
    auto* bind = static_cast<FifoBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        wl_resource_post_error(resource, WP_FIFO_V1_ERROR_SURFACE_DESTROYED, "associated wl_surface was destroyed");
        return;
    }
    sc->pending.fifoWaitBarrier = true;
}

void WlFifoGlobal::fifoDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

#endif

} // namespace Phosphor
