// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlCommitTiming.h>

#include <core/Compositor.h>

#ifdef PHOSPHOR_HAVE_COMMIT_TIMING_V1
#include "commit-timing-v1-server-protocol.h"
#endif

#include <wayland-server-core.h>

#include <algorithm>
#include <limits>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxCommitTimingVersion = 1;
constexpr std::uint32_t kNsecPerSec = 1'000'000'000u;

} // namespace

WlCommitTimingGlobal::~WlCommitTimingGlobal()
{
    shutdown();
}

bool WlCommitTimingGlobal::init(Compositor* compositor, wl_display* display)
{
    shutdown();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;

    if (wl_event_loop* loop = wl_display_get_event_loop(display)) {
        m_timerSource = wl_event_loop_add_timer(loop, &onTimerExpired, this);
    }

#ifdef PHOSPHOR_HAVE_COMMIT_TIMING_V1
    m_global =
        wl_global_create(display, &wp_commit_timing_manager_v1_interface, kMaxCommitTimingVersion, this, &bindManager);
    return m_global != nullptr;
#else
    return true;
#endif
}

void WlCommitTimingGlobal::shutdown()
{
    m_timedCommits.clear();
    if (m_timerSource) {
        wl_event_source_remove(m_timerSource);
        m_timerSource = nullptr;
    }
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

void WlCommitTimingGlobal::rearmTimer(std::uint64_t nowNs)
{
    if (!m_timerSource) {
        return;
    }
    if (m_timedCommits.empty()) {
        (void)wl_event_source_timer_update(m_timerSource, 0);
        return;
    }

    std::uint64_t earliestNs = std::numeric_limits<std::uint64_t>::max();
    for (const TimedCommit& tc : m_timedCommits) {
        earliestNs = std::min(earliestNs, tc.targetTimeNs);
    }
    std::uint64_t delayMs = 1;
    if (earliestNs > nowNs) {
        const std::uint64_t diffNs = earliestNs - nowNs;
        const std::uint64_t ms = (diffNs / 1'000'000ULL) + ((diffNs % 1'000'000ULL) != 0 ? 1ULL : 0ULL);
        delayMs = std::max<std::uint64_t>(1, ms);
        delayMs = std::min<std::uint64_t>(delayMs, static_cast<std::uint64_t>(std::numeric_limits<int>::max()));
    }
    (void)wl_event_source_timer_update(m_timerSource, static_cast<int>(delayMs));
}

int WlCommitTimingGlobal::onTimerExpired(void* data)
{
    auto* self = static_cast<WlCommitTimingGlobal*>(data);
    if (!self || !self->m_compositor) {
        return 0;
    }
    const std::uint64_t nowNs = self->m_compositor->currentMonotonicNs();
    if (self->advanceTime(nowNs) > 0) {
        self->m_compositor->applyCommits();
    }
    return 0;
}

void WlCommitTimingGlobal::gateCommit(SurfaceId surfaceId, CommitId commitId, std::uint64_t targetTimeNs,
                                      std::uint64_t nowNs)
{
    if (!m_compositor || !surfaceId.isValid() || !commitId.isValid()) {
        return;
    }
    // "As closely as possible to, but not before" the target: the commit is ready as soon as the
    // frame that it can reach presents at or after the target. A check against the current time
    // holds a commit for one more frame on an output that presents at the next vblank.
    if (targetTimeNs <= m_compositor->predictedPresentNs(surfaceId, nowNs)) {
        return;
    }
    if (m_compositor->commitQueues().lock(commitId)) {
        m_timedCommits.push_back(TimedCommit{surfaceId, commitId, targetTimeNs});
        rearmTimer(nowNs);
    }
}

std::size_t WlCommitTimingGlobal::advanceTime(std::uint64_t nowNs)
{
    if (!m_compositor || m_timedCommits.empty()) {
        return 0;
    }

    std::vector<CommitId> due;
    m_timedCommits.erase(std::remove_if(m_timedCommits.begin(), m_timedCommits.end(),
                                        [&](const TimedCommit& tc) {
                                            if (tc.targetTimeNs
                                                <= m_compositor->predictedPresentNs(tc.surface, nowNs)) {
                                                due.push_back(tc.commitId);
                                                return true;
                                            }
                                            return false;
                                        }),
                         m_timedCommits.end());

    std::size_t unlocked = 0;
    for (const CommitId cid : due) {
        if (m_compositor->commitQueues().unlock(cid)) {
            ++unlocked;
        }
    }

    rearmTimer(nowNs);
    return unlocked;
}

void WlCommitTimingGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!surfaceId.isValid()) {
        return;
    }
    m_surfaceToRes.erase(surfaceId);
    for (auto& [res, binding] : m_bindings) {
        if (binding && binding->surface == surfaceId) {
            binding->surface = SurfaceId{};
        }
    }
    m_timedCommits.erase(std::remove_if(m_timedCommits.begin(), m_timedCommits.end(),
                                        [surfaceId](const TimedCommit& tc) {
                                            return tc.surface == surfaceId;
                                        }),
                         m_timedCommits.end());
    if (m_compositor) {
        rearmTimer(m_compositor->currentMonotonicNs());
    }
}

#ifdef PHOSPHOR_HAVE_COMMIT_TIMING_V1

void WlCommitTimingGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlCommitTimingGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_commit_timing_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxCommitTimingVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_commit_timing_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_timer = &mgrGetTimer,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlCommitTimingGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlCommitTimingGlobal::mgrGetTimer(wl_client* client, wl_resource* resource, std::uint32_t id,
                                       wl_resource* surfaceRes)
{
    auto* self = static_cast<WlCommitTimingGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS,
                               "surface already has a wp_commit_timer_v1 object");
        return;
    }

    wl_resource* timerRes =
        wl_resource_create(client, &wp_commit_timer_v1_interface, wl_resource_get_version(resource), id);
    if (!timerRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<TimerBinding>();
    binding->owner = self;
    binding->surface = surfId;
    TimerBinding* raw = binding.get();
    self->m_bindings[timerRes] = std::move(binding);
    self->m_surfaceToRes[surfId] = timerRes;

    static constexpr struct wp_commit_timer_v1_interface kTimerIface = {
        .set_timestamp = &timerSetTimestamp,
        .destroy = &timerDestroy,
    };
    wl_resource_set_implementation(timerRes, &kTimerIface, raw, [](wl_resource* r) {
        auto* b = static_cast<TimerBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlCommitTimingGlobal* owner = b->owner;
        if (b->surface.isValid()) {
            auto it = owner->m_surfaceToRes.find(b->surface);
            if (it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
        }
        owner->m_bindings.erase(r);
    });
}

void WlCommitTimingGlobal::timerSetTimestamp(wl_client*, wl_resource* resource, std::uint32_t tvSecHi,
                                             std::uint32_t tvSecLo, std::uint32_t tvNsec)
{
    auto* bind = static_cast<TimerBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (tvNsec >= kNsecPerSec) {
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP, "tv_nsec %u >= 1000000000",
                               tvNsec);
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED,
                               "associated wl_surface was destroyed");
        return;
    }
    if (sc->pending.hasCommitTimestamp) {
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS,
                               "commit timestamp already set for this commit");
        return;
    }

    const std::uint64_t sec = (static_cast<std::uint64_t>(tvSecHi) << 32) | static_cast<std::uint64_t>(tvSecLo);
    constexpr std::uint64_t kMaxSec = std::numeric_limits<std::uint64_t>::max() / kNsecPerSec;
    if (sec > kMaxSec) {
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP, "tv_sec overflows 64-bit ns");
        return;
    }
    const std::uint64_t baseNs = sec * kNsecPerSec;
    if (baseNs > std::numeric_limits<std::uint64_t>::max() - tvNsec) {
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP, "timestamp overflows 64-bit ns");
        return;
    }

    sc->pending.hasCommitTimestamp = true;
    sc->pending.commitTargetTimeNs = baseNs + tvNsec;
}

void WlCommitTimingGlobal::timerDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

#endif

} // namespace Phosphor
