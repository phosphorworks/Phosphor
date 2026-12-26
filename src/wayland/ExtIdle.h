// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include <sys/types.h>

struct wl_client;
struct wl_display;
struct wl_event_source;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of ext_idle_notifier_v1 (version 2) and
 *        zwp_idle_inhibit_manager_v1 (version 1), plus internal compositor
 *        watchers for PhosphorEngineRuntime::IIdleSource.
 */
class ExtIdleGlobal
{
public:
    ExtIdleGlobal() = default;
    ~ExtIdleGlobal();

    ExtIdleGlobal(const ExtIdleGlobal&) = delete;
    ExtIdleGlobal& operator=(const ExtIdleGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Reset idle timers on user input and emit resumed to any idled notifications.
    void notifyUserActivity(std::uint64_t nowNs);

    /// Monotonic timestamp (nanoseconds) of the last recorded user activity, or 0 if uninitialized.
    [[nodiscard]] std::uint64_t lastActivityNs() const noexcept
    {
        return m_lastActivityNs;
    }

    /// Advance idle state against @p nowNs (called on timer fire, visibility update, and tests).
    void advanceTimers(std::uint64_t nowNs);

    void onSurfaceDestroyed(SurfaceId surfaceId);

    /// True if at least one active idle inhibitor is attached to a mapped visible surface
    /// or held externally (for example via org.freedesktop.ScreenSaver).
    [[nodiscard]] bool isInhibited() const noexcept;

    /// A zwp_idle_inhibitor_v1 on a mapped visible surface.
    struct SurfaceInhibitor
    {
        std::uint64_t id = 0;
        SurfaceId surface;
        pid_t pid = 0;
    };
    /// The oldest first.
    [[nodiscard]] std::vector<SurfaceInhibitor> surfaceInhibitors() const;
    [[nodiscard]] std::uint32_t surfaceInhibitorCount() const noexcept;

    /// @p onChanged comes after the number of surface inhibitors changed, or an internal watcher became idle or
    /// active. One observer. Null removes it.
    void setObserver(void* userData, void (*onChanged)(void*)) noexcept;

    /// Set count of active external idle inhibitors (such as org.freedesktop.ScreenSaver).
    void setExternalInhibitCount(std::uint32_t count);
    [[nodiscard]] std::uint32_t externalInhibitCount() const noexcept
    {
        return m_externalInhibitCount;
    }

    // ── Internal compositor watchers (for PhosphorIdleSource / IIdleSource) ──
    [[nodiscard]] std::uint64_t addInternalWatcher(std::uint32_t timeoutMs, bool respectInhibitors, void* userData,
                                                   void (*onIdled)(void*), void (*onResumed)(void*));
    void updateInternalWatcherTimeout(std::uint64_t watcherId, std::uint32_t timeoutMs);
    void removeInternalWatcher(std::uint64_t watcherId);
    [[nodiscard]] bool isInternalWatcherIdle(std::uint64_t watcherId) const noexcept;

    static constexpr std::uint32_t IdleInhibitVersion = 1;

private:
    struct NotificationBinding
    {
        ExtIdleGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        std::uint64_t createdAtNs = 0;
        std::uint32_t timeoutMs = 0;
        bool respectInhibitors = true;
        bool isIdle = false;
    };

    struct InhibitorBinding
    {
        ExtIdleGlobal* owner = nullptr;
        std::uint64_t id = 0;
        SurfaceId surface;
    };

    struct InternalWatcher
    {
        std::uint64_t id = 0;
        std::uint64_t createdAtNs = 0;
        std::uint32_t timeoutMs = 0;
        bool respectInhibitors = true;
        bool isIdle = false;
        void* userData = nullptr;
        void (*onIdled)(void*) = nullptr;
        void (*onResumed)(void*) = nullptr;
    };

    static void bindIdleNotifier(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void notifierDestroy(wl_client* client, wl_resource* resource);
    static void notifierGetNotification(wl_client* client, wl_resource* resource, std::uint32_t id,
                                        std::uint32_t timeout, wl_resource* seatRes);
    static void notifierGetInputNotification(wl_client* client, wl_resource* resource, std::uint32_t id,
                                             std::uint32_t timeout, wl_resource* seatRes);
    static void notificationDestroy(wl_client* client, wl_resource* resource);

    static void bindIdleInhibit(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void inhibitMgrDestroy(wl_client* client, wl_resource* resource);
    static void inhibitMgrCreateInhibitor(wl_client* client, wl_resource* resource, std::uint32_t id,
                                          wl_resource* surfaceRes);
    static void inhibitorDestroy(wl_client* client, wl_resource* resource);

    static int onTimerFired(void* data);

    void createNotification(wl_client* client, wl_resource* notifierRes, std::uint32_t id, std::uint32_t timeoutMs,
                            bool respectInhibitors);
    void rearmTimer(std::uint64_t nowNs);
    [[nodiscard]] bool isActive(const InhibitorBinding& binding) const noexcept;
    void notifyObserver();

    Compositor* m_compositor = nullptr;
    wl_global* m_notifierGlobal = nullptr;
    wl_global* m_inhibitGlobal = nullptr;
    wl_event_source* m_timerSource = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<NotificationBinding>> m_notifications;
    std::unordered_map<wl_resource*, std::unique_ptr<InhibitorBinding>> m_inhibitors;
    std::vector<InternalWatcher> m_internalWatchers;
    std::uint64_t m_nextInternalId = 1;
    std::uint64_t m_lastActivityNs = 0;
    std::uint64_t m_lastUninhibitedNs = 0;
    std::uint32_t m_externalInhibitCount = 0;
    std::uint32_t m_surfaceInhibitCount = 0; ///< At the last advanceTimers().
    std::uint64_t m_nextInhibitorId = 1;
    void* m_observerData = nullptr;
    void (*m_onChanged)(void*) = nullptr;
    bool m_wasInhibited = false;
    bool m_destroyed = false;
};

} // namespace Phosphor
