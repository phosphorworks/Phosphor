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
struct wl_event_source;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of wp_commit_timing_manager_v1 / wp_commit_timer_v1 (version 1).
 *
 * Holds a CommitQueueManager cached-state lock on commits whose target monotonic
 * timestamp lies in the future, unlocking them when the deadline arrives.
 */
class WlCommitTimingGlobal
{
public:
    WlCommitTimingGlobal() = default;
    ~WlCommitTimingGlobal();

    WlCommitTimingGlobal(const WlCommitTimingGlobal&) = delete;
    WlCommitTimingGlobal& operator=(const WlCommitTimingGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void shutdown();

    /// Lock @p commitId until @p targetTimeNs if it lies ahead of @p nowNs.
    void gateCommit(SurfaceId surfaceId, CommitId commitId, std::uint64_t targetTimeNs, std::uint64_t nowNs);

    /// Unlock all timed commits whose targetTimeNs <= nowNs. Returns count unlocked.
    std::size_t advanceTime(std::uint64_t nowNs);

    void onSurfaceDestroyed(SurfaceId surfaceId);

    [[nodiscard]] std::size_t pendingTimerCount() const noexcept
    {
        return m_timedCommits.size();
    }

private:
    struct TimerBinding
    {
        WlCommitTimingGlobal* owner = nullptr;
        SurfaceId surface;
    };

    struct TimedCommit
    {
        SurfaceId surface;
        CommitId commitId;
        std::uint64_t targetTimeNs = 0;
    };

    void rearmTimer(std::uint64_t nowNs);
    static int onTimerExpired(void* data);

#ifdef PHOSPHOR_HAVE_COMMIT_TIMING_V1
    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetTimer(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes);

    static void timerSetTimestamp(wl_client* client, wl_resource* resource, std::uint32_t tvSecHi,
                                  std::uint32_t tvSecLo, std::uint32_t tvNsec);
    static void timerDestroy(wl_client* client, wl_resource* resource);
#endif

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    wl_event_source* m_timerSource = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<TimerBinding>> m_bindings;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
    std::vector<TimedCommit> m_timedCommits;
};

} // namespace Phosphor
