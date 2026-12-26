// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/ExtIdle.h>

#include <core/Compositor.h>

#include "ext-idle-notify-v1-server-protocol.h"
#include "idle-inhibit-unstable-v1-server-protocol.h"
#include <wayland-server-core.h>

#include <algorithm>
#include <limits>
#include <utility>

namespace Phosphor {

namespace {

#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
constexpr std::uint32_t kIdleNotifierVersion = 2;
#else
constexpr std::uint32_t kIdleNotifierVersion = 1;
#endif

} // namespace

ExtIdleGlobal::~ExtIdleGlobal()
{
    destroy();
    clearBindings();
}

bool ExtIdleGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_destroyed = false;
    const std::uint64_t nowNs = compositor->currentMonotonicNs();
    m_lastActivityNs = nowNs;
    m_lastUninhibitedNs = nowNs;
    m_wasInhibited = false;

    m_notifierGlobal =
        wl_global_create(display, &ext_idle_notifier_v1_interface, kIdleNotifierVersion, this, &bindIdleNotifier);
    m_inhibitGlobal =
        wl_global_create(display, &zwp_idle_inhibit_manager_v1_interface, IdleInhibitVersion, this, &bindIdleInhibit);
    wl_event_loop* const loop = wl_display_get_event_loop(display);
    if (loop) {
        m_timerSource = wl_event_loop_add_timer(loop, &onTimerFired, this);
    }
    return m_notifierGlobal != nullptr && m_inhibitGlobal != nullptr && m_timerSource != nullptr;
}

void ExtIdleGlobal::destroy()
{
    m_destroyed = true;
    m_internalWatchers.clear();
    if (m_timerSource) {
        wl_event_source_remove(m_timerSource);
        m_timerSource = nullptr;
    }
    if (m_inhibitGlobal) {
        wl_global_destroy(m_inhibitGlobal);
        m_inhibitGlobal = nullptr;
    }
    if (m_notifierGlobal) {
        wl_global_destroy(m_notifierGlobal);
        m_notifierGlobal = nullptr;
    }
}

void ExtIdleGlobal::clearBindings()
{
    for (auto& [res, _] : m_notifications) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_notifications.clear();
    for (auto& [res, _] : m_inhibitors) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_inhibitors.clear();
    m_internalWatchers.clear();
    m_externalInhibitCount = 0;
    m_surfaceInhibitCount = 0;
    m_observerData = nullptr;
    m_onChanged = nullptr;
    m_wasInhibited = false;
    m_compositor = nullptr;
}

bool ExtIdleGlobal::isInhibited() const noexcept
{
    if (!m_compositor) {
        return false;
    }
    return m_externalInhibitCount > 0 || surfaceInhibitorCount() > 0;
}

bool ExtIdleGlobal::isActive(const InhibitorBinding& binding) const noexcept
{
    if (!m_compositor || !binding.surface.isValid()) {
        return false;
    }
    const SurfaceHot* const sh = m_compositor->surfaces().hot(binding.surface);
    return sh && sh->committed.mapped && sh->committed.visible;
}

std::uint32_t ExtIdleGlobal::surfaceInhibitorCount() const noexcept
{
    return static_cast<std::uint32_t>(std::ranges::count_if(m_inhibitors, [this](const auto& entry) {
        return entry.second && isActive(*entry.second);
    }));
}

std::vector<ExtIdleGlobal::SurfaceInhibitor> ExtIdleGlobal::surfaceInhibitors() const
{
    std::vector<SurfaceInhibitor> active;
    for (const auto& [res, binding] : m_inhibitors) {
        if (binding && isActive(*binding)) {
            SurfaceInhibitor inhibitor{.id = binding->id, .surface = binding->surface};
            wl_client_get_credentials(wl_resource_get_client(res), &inhibitor.pid, nullptr, nullptr);
            active.push_back(inhibitor);
        }
    }
    std::ranges::sort(active, {}, &SurfaceInhibitor::id);
    return active;
}

void ExtIdleGlobal::setObserver(void* userData, void (*onChanged)(void*)) noexcept
{
    m_observerData = userData;
    m_onChanged = onChanged;
}

void ExtIdleGlobal::notifyObserver()
{
    if (m_onChanged) {
        m_onChanged(m_observerData);
    }
}

void ExtIdleGlobal::setExternalInhibitCount(std::uint32_t count)
{
    if (m_externalInhibitCount == count) {
        return;
    }
    m_externalInhibitCount = count;
    if (m_compositor && !m_destroyed) {
        advanceTimers(m_compositor->currentMonotonicNs());
    }
}

void ExtIdleGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!surfaceId.isValid()) {
        return;
    }
    bool matched = false;
    for (auto& [res, binding] : m_inhibitors) {
        if (binding && binding->surface == surfaceId) {
            binding->surface = SurfaceId{};
            matched = true;
        }
    }
    if (matched && m_compositor && !m_destroyed) {
        advanceTimers(m_compositor->currentMonotonicNs());
    }
}

void ExtIdleGlobal::notifyUserActivity(std::uint64_t nowNs)
{
    if (m_destroyed) {
        return;
    }
    m_lastActivityNs = nowNs;
    m_lastUninhibitedNs = nowNs;

    for (auto& [res, binding] : m_notifications) {
        if (binding && binding->isIdle) {
            binding->isIdle = false;
            ext_idle_notification_v1_send_resumed(res);
        }
    }

    // Collect callbacks before invoking so re-entrant updates cannot invalidate iterators.
    std::vector<std::pair<void (*)(void*), void*>> resumedCallbacks;
    bool hasResumed = false;
    for (InternalWatcher& w : m_internalWatchers) {
        if (w.isIdle) {
            w.isIdle = false;
            hasResumed = true;
            if (w.onResumed) {
                resumedCallbacks.emplace_back(w.onResumed, w.userData);
            }
        }
    }
    for (const auto& [fn, ud] : resumedCallbacks) {
        fn(ud);
    }

    rearmTimer(nowNs);
    if (hasResumed) {
        notifyObserver();
    }
}

void ExtIdleGlobal::advanceTimers(std::uint64_t nowNs)
{
    if (m_destroyed) {
        return;
    }
    const bool inhibitedNow = isInhibited();
    if (m_wasInhibited && !inhibitedNow) {
        // Inhibition just ended. Count inhibitor-respecting idle timeouts from now.
        m_lastUninhibitedNs = nowNs;
    }
    m_wasInhibited = inhibitedNow;
    const std::uint32_t surfaceCount = surfaceInhibitorCount();
    bool hasChanged = std::exchange(m_surfaceInhibitCount, surfaceCount) != surfaceCount;

    for (auto& [res, binding] : m_notifications) {
        if (!binding || binding->isIdle) {
            continue;
        }
        if (binding->respectInhibitors && inhibitedNow) {
            continue;
        }
        const std::uint64_t thresholdNs = static_cast<std::uint64_t>(binding->timeoutMs) * 1'000'000ULL;
        const std::uint64_t baseNs = binding->respectInhibitors
            ? std::max({m_lastActivityNs, m_lastUninhibitedNs, binding->createdAtNs})
            : std::max(m_lastActivityNs, binding->createdAtNs);
        const std::uint64_t elapsedNs = nowNs >= baseNs ? (nowNs - baseNs) : 0ULL;
        if (binding->timeoutMs == 0 || elapsedNs >= thresholdNs) {
            binding->isIdle = true;
            ext_idle_notification_v1_send_idled(res);
        }
    }

    std::vector<std::pair<void (*)(void*), void*>> idledCallbacks;
    for (InternalWatcher& w : m_internalWatchers) {
        if (w.isIdle || w.timeoutMs == 0) {
            continue;
        }
        if (w.respectInhibitors && inhibitedNow) {
            continue;
        }
        const std::uint64_t thresholdNs = static_cast<std::uint64_t>(w.timeoutMs) * 1'000'000ULL;
        const std::uint64_t baseNs = w.respectInhibitors
            ? std::max({m_lastActivityNs, m_lastUninhibitedNs, w.createdAtNs})
            : std::max(m_lastActivityNs, w.createdAtNs);
        const std::uint64_t elapsedNs = nowNs >= baseNs ? (nowNs - baseNs) : 0ULL;
        if (elapsedNs >= thresholdNs) {
            w.isIdle = true;
            hasChanged = true;
            if (w.onIdled) {
                idledCallbacks.emplace_back(w.onIdled, w.userData);
            }
        }
    }
    for (const auto& [fn, ud] : idledCallbacks) {
        fn(ud);
    }

    rearmTimer(nowNs);
    if (hasChanged) {
        notifyObserver();
    }
}

void ExtIdleGlobal::rearmTimer(std::uint64_t nowNs)
{
    if (!m_timerSource || m_destroyed) {
        return;
    }
    const bool inhibitedNow = isInhibited();

    bool haveNext = false;
    std::uint64_t minRemainingNs = std::numeric_limits<std::uint64_t>::max();

    auto consider = [&](std::uint32_t timeoutMs, std::uint64_t createdAtNs, bool respectInhibitors, bool isIdle) {
        if (isIdle || (respectInhibitors && inhibitedNow)) {
            return;
        }
        const std::uint64_t thresholdNs = static_cast<std::uint64_t>(timeoutMs) * 1'000'000ULL;
        const std::uint64_t baseNs = respectInhibitors ? std::max({m_lastActivityNs, m_lastUninhibitedNs, createdAtNs})
                                                       : std::max(m_lastActivityNs, createdAtNs);
        const std::uint64_t elapsedNs = nowNs >= baseNs ? (nowNs - baseNs) : 0ULL;
        const std::uint64_t remNs = thresholdNs > elapsedNs ? (thresholdNs - elapsedNs) : 0ULL;
        minRemainingNs = std::min(minRemainingNs, remNs);
        haveNext = true;
    };

    for (const auto& [res, binding] : m_notifications) {
        if (binding) {
            consider(binding->timeoutMs, binding->createdAtNs, binding->respectInhibitors, binding->isIdle);
        }
    }
    for (const InternalWatcher& w : m_internalWatchers) {
        if (w.timeoutMs > 0) {
            consider(w.timeoutMs, w.createdAtNs, w.respectInhibitors, w.isIdle);
        }
    }

    if (!haveNext) {
        wl_event_source_timer_update(m_timerSource, 0);
        return;
    }
    const std::uint64_t remMs = (minRemainingNs + 999'999ULL) / 1'000'000ULL;
    const int clampedMs = static_cast<int>(
        std::clamp<std::uint64_t>(remMs, 1ULL, static_cast<std::uint64_t>(std::numeric_limits<int>::max())));
    wl_event_source_timer_update(m_timerSource, clampedMs);
}

std::uint64_t ExtIdleGlobal::addInternalWatcher(std::uint32_t timeoutMs, bool respectInhibitors, void* userData,
                                                void (*onIdled)(void*), void (*onResumed)(void*))
{
    const std::uint64_t id = m_nextInternalId++;
    const std::uint64_t nowNs = m_compositor ? m_compositor->currentMonotonicNs() : 0ULL;
    InternalWatcher w;
    w.id = id;
    w.createdAtNs = nowNs;
    w.timeoutMs = timeoutMs;
    w.respectInhibitors = respectInhibitors;
    w.userData = userData;
    w.onIdled = onIdled;
    w.onResumed = onResumed;
    m_internalWatchers.push_back(w);
    if (m_compositor && !m_destroyed) {
        advanceTimers(nowNs);
    }
    return id;
}

void ExtIdleGlobal::updateInternalWatcherTimeout(std::uint64_t watcherId, std::uint32_t timeoutMs)
{
    void (*resumedFn)(void*) = nullptr;
    void* resumedUd = nullptr;
    const std::uint64_t nowNs = m_compositor ? m_compositor->currentMonotonicNs() : 0ULL;
    for (InternalWatcher& w : m_internalWatchers) {
        if (w.id == watcherId) {
            w.timeoutMs = timeoutMs;
            w.createdAtNs = nowNs;
            if (timeoutMs == 0 && w.isIdle) {
                w.isIdle = false;
                resumedFn = w.onResumed;
                resumedUd = w.userData;
            }
            break;
        }
    }
    if (resumedFn) {
        resumedFn(resumedUd);
    }
    if (m_compositor && !m_destroyed) {
        advanceTimers(nowNs);
    }
}

void ExtIdleGlobal::removeInternalWatcher(std::uint64_t watcherId)
{
    m_internalWatchers.erase(std::remove_if(m_internalWatchers.begin(), m_internalWatchers.end(),
                                            [watcherId](const InternalWatcher& w) {
                                                return w.id == watcherId;
                                            }),
                             m_internalWatchers.end());
    if (m_compositor) {
        rearmTimer(m_compositor->currentMonotonicNs());
    }
}

bool ExtIdleGlobal::isInternalWatcherIdle(std::uint64_t watcherId) const noexcept
{
    for (const InternalWatcher& w : m_internalWatchers) {
        if (w.id == watcherId) {
            return w.isIdle;
        }
    }
    return false;
}

int ExtIdleGlobal::onTimerFired(void* data)
{
    auto* self = static_cast<ExtIdleGlobal*>(data);
    if (self && self->m_compositor) {
        self->advanceTimers(self->m_compositor->currentMonotonicNs());
    }
    return 0;
}

void ExtIdleGlobal::bindIdleNotifier(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<ExtIdleGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &ext_idle_notifier_v1_interface,
                                          static_cast<int>(std::min(version, kIdleNotifierVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct ext_idle_notifier_v1_interface kNotifierIface = {
        .destroy = &notifierDestroy,
        .get_idle_notification = &notifierGetNotification,
#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
        .get_input_idle_notification = &notifierGetInputNotification,
#endif
    };
    wl_resource_set_implementation(res, &kNotifierIface, self, nullptr);
}

void ExtIdleGlobal::notifierDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtIdleGlobal::notifierGetNotification(wl_client* client, wl_resource* resource, std::uint32_t id,
                                            std::uint32_t timeout, wl_resource*)
{
    auto* self = static_cast<ExtIdleGlobal*>(wl_resource_get_user_data(resource));
    if (self) {
        self->createNotification(client, resource, id, timeout, /*respectInhibitors=*/true);
    }
}

void ExtIdleGlobal::notifierGetInputNotification(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                 std::uint32_t timeout, wl_resource*)
{
    auto* self = static_cast<ExtIdleGlobal*>(wl_resource_get_user_data(resource));
    if (self) {
        self->createNotification(client, resource, id, timeout, /*respectInhibitors=*/false);
    }
}

void ExtIdleGlobal::createNotification(wl_client* client, wl_resource* notifierRes, std::uint32_t id,
                                       std::uint32_t timeoutMs, bool respectInhibitors)
{
    if (!m_compositor) {
        return;
    }
    wl_resource* notifRes =
        wl_resource_create(client, &ext_idle_notification_v1_interface, wl_resource_get_version(notifierRes), id);
    if (!notifRes) {
        wl_client_post_no_memory(client);
        return;
    }

    const std::uint64_t nowNs = m_compositor->currentMonotonicNs();
    auto binding = std::make_unique<NotificationBinding>();
    binding->owner = this;
    binding->resource = notifRes;
    binding->createdAtNs = nowNs;
    binding->timeoutMs = timeoutMs;
    binding->respectInhibitors = respectInhibitors;
    NotificationBinding* raw = binding.get();
    m_notifications[notifRes] = std::move(binding);

    static constexpr struct ext_idle_notification_v1_interface kNotifIface = {
        .destroy = &notificationDestroy,
    };
    wl_resource_set_implementation(notifRes, &kNotifIface, raw, [](wl_resource* r) {
        auto* b = static_cast<NotificationBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        ExtIdleGlobal* owner = b->owner;
        owner->m_notifications.erase(r);
        if (owner->m_compositor && !owner->m_destroyed) {
            owner->rearmTimer(owner->m_compositor->currentMonotonicNs());
        }
    });

    advanceTimers(nowNs);
}

void ExtIdleGlobal::notificationDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtIdleGlobal::bindIdleInhibit(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<ExtIdleGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &zwp_idle_inhibit_manager_v1_interface,
                                          static_cast<int>(std::min(version, IdleInhibitVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwp_idle_inhibit_manager_v1_interface kInhibitIface = {
        .destroy = &inhibitMgrDestroy,
        .create_inhibitor = &inhibitMgrCreateInhibitor,
    };
    wl_resource_set_implementation(res, &kInhibitIface, self, nullptr);
}

void ExtIdleGlobal::inhibitMgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtIdleGlobal::inhibitMgrCreateInhibitor(wl_client* client, wl_resource* resource, std::uint32_t id,
                                              wl_resource* surfaceRes)
{
    auto* self = static_cast<ExtIdleGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }

    wl_resource* inhRes =
        wl_resource_create(client, &zwp_idle_inhibitor_v1_interface, wl_resource_get_version(resource), id);
    if (!inhRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<InhibitorBinding>();
    binding->owner = self;
    binding->id = self->m_nextInhibitorId++;
    binding->surface = surfId;
    InhibitorBinding* raw = binding.get();
    self->m_inhibitors[inhRes] = std::move(binding);

    static constexpr struct zwp_idle_inhibitor_v1_interface kInhIface = {
        .destroy = &inhibitorDestroy,
    };
    wl_resource_set_implementation(inhRes, &kInhIface, raw, [](wl_resource* r) {
        auto* b = static_cast<InhibitorBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        ExtIdleGlobal* owner = b->owner;
        owner->m_inhibitors.erase(r);
        if (owner->m_compositor) {
            owner->advanceTimers(owner->m_compositor->currentMonotonicNs());
        }
    });

    self->advanceTimers(self->m_compositor->currentMonotonicNs());
}

void ExtIdleGlobal::inhibitorDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace Phosphor
