// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlPointerGestures.h>

#include <core/Compositor.h>

#include "pointer-gestures-unstable-v1-server-protocol.h"

#include <algorithm>

namespace Phosphor {

WlPointerGesturesGlobal::~WlPointerGesturesGlobal()
{
    destroy();
}

bool WlPointerGesturesGlobal::init(Compositor& compositor, wl_display* display)
{
    destroy();
    if (!display) {
        return false;
    }
    m_compositor = &compositor;
    m_display = display;

    const std::uint32_t ver =
        std::min<std::uint32_t>(ProtocolVersion, static_cast<std::uint32_t>(zwp_pointer_gestures_v1_interface.version));
    m_global = wl_global_create(display, &zwp_pointer_gestures_v1_interface, static_cast<int>(ver), this,
                                &WlPointerGesturesGlobal::bindManager);
    return m_global != nullptr;
}

void WlPointerGesturesGlobal::clearBindings()
{
    for (auto& [res, _] : m_swipeBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_swipeBindings.clear();
    for (auto& [res, _] : m_pinchBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_pinchBindings.clear();
    for (auto& [res, _] : m_holdBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_holdBindings.clear();

    m_activeKind = ActiveKind::None;
    m_activeSurface = {};
    m_activeClient = nullptr;
    m_lastTimeMs = 0;
}

void WlPointerGesturesGlobal::destroy()
{
    clearBindings();
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_display = nullptr;
    m_compositor = nullptr;
}

wl_resource* WlPointerGesturesGlobal::resolveTargetSurface(SurfaceId& outSurface, wl_client*& outClient) const noexcept
{
    outSurface = {};
    outClient = nullptr;
    if (!m_compositor) {
        return nullptr;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    if (!focus.isValid()) {
        return nullptr;
    }
    const SurfaceHot* const sh = m_compositor->surfaces().hot(focus);
    const SurfaceCold* const sc = m_compositor->surfaces().cold(focus);
    if (!sh || !sh->committed.mapped || !sc || !sc->resource) {
        return nullptr;
    }
    outSurface = focus;
    outClient = wl_resource_get_client(sc->resource);
    return sc->resource;
}

void WlPointerGesturesGlobal::sendSwipeBegin(std::uint32_t timeMs, std::uint32_t fingers)
{
    if (!m_compositor || !m_display) {
        return;
    }
    if (m_activeKind != ActiveKind::None) {
        cancelActiveGesture(timeMs);
    }
    SurfaceId targetSurf;
    wl_client* targetClient = nullptr;
    wl_resource* const surfRes = resolveTargetSurface(targetSurf, targetClient);
    if (!surfRes || !targetClient) {
        return;
    }

    const std::uint32_t serial = wl_display_next_serial(m_display);
    m_activeKind = ActiveKind::Swipe;
    m_activeSurface = targetSurf;
    m_activeClient = targetClient;
    m_lastTimeMs = timeMs;

    for (const auto& [res, b] : m_swipeBindings) {
        if (b && b->client == targetClient) {
            b->active = true;
            zwp_pointer_gesture_swipe_v1_send_begin(res, serial, timeMs, surfRes, fingers);
        }
    }
}

void WlPointerGesturesGlobal::sendSwipeUpdate(std::uint32_t timeMs, double dx, double dy)
{
    if (m_activeKind != ActiveKind::Swipe || !m_activeClient) {
        return;
    }
    m_lastTimeMs = timeMs;
    const wl_fixed_t fdx = wl_fixed_from_double(dx);
    const wl_fixed_t fdy = wl_fixed_from_double(dy);
    for (const auto& [res, b] : m_swipeBindings) {
        if (b && b->active && b->client == m_activeClient) {
            zwp_pointer_gesture_swipe_v1_send_update(res, timeMs, fdx, fdy);
        }
    }
}

void WlPointerGesturesGlobal::sendSwipeEnd(std::uint32_t timeMs, bool cancelled)
{
    if (m_activeKind != ActiveKind::Swipe || !m_display) {
        return;
    }
    wl_client* const client = m_activeClient;
    m_activeKind = ActiveKind::None;
    m_activeSurface = {};
    m_activeClient = nullptr;
    m_lastTimeMs = timeMs;
    if (!client) {
        return;
    }
    const std::uint32_t serial = wl_display_next_serial(m_display);
    for (const auto& [res, b] : m_swipeBindings) {
        if (b && b->active) {
            b->active = false;
            if (b->client == client) {
                zwp_pointer_gesture_swipe_v1_send_end(res, serial, timeMs, cancelled ? 1u : 0u);
            }
        }
    }
}

void WlPointerGesturesGlobal::sendPinchBegin(std::uint32_t timeMs, std::uint32_t fingers)
{
    if (!m_compositor || !m_display) {
        return;
    }
    if (m_activeKind != ActiveKind::None) {
        cancelActiveGesture(timeMs);
    }
    SurfaceId targetSurf;
    wl_client* targetClient = nullptr;
    wl_resource* const surfRes = resolveTargetSurface(targetSurf, targetClient);
    if (!surfRes || !targetClient) {
        return;
    }

    const std::uint32_t serial = wl_display_next_serial(m_display);
    m_activeKind = ActiveKind::Pinch;
    m_activeSurface = targetSurf;
    m_activeClient = targetClient;
    m_lastTimeMs = timeMs;

    for (const auto& [res, b] : m_pinchBindings) {
        if (b && b->client == targetClient) {
            b->active = true;
            zwp_pointer_gesture_pinch_v1_send_begin(res, serial, timeMs, surfRes, fingers);
        }
    }
}

void WlPointerGesturesGlobal::sendPinchUpdate(std::uint32_t timeMs, double dx, double dy, double scale, double rotation)
{
    if (m_activeKind != ActiveKind::Pinch || !m_activeClient) {
        return;
    }
    m_lastTimeMs = timeMs;
    const wl_fixed_t fdx = wl_fixed_from_double(dx);
    const wl_fixed_t fdy = wl_fixed_from_double(dy);
    const wl_fixed_t fscale = wl_fixed_from_double(scale);
    const wl_fixed_t frot = wl_fixed_from_double(rotation);
    for (const auto& [res, b] : m_pinchBindings) {
        if (b && b->active && b->client == m_activeClient) {
            zwp_pointer_gesture_pinch_v1_send_update(res, timeMs, fdx, fdy, fscale, frot);
        }
    }
}

void WlPointerGesturesGlobal::sendPinchEnd(std::uint32_t timeMs, bool cancelled)
{
    if (m_activeKind != ActiveKind::Pinch || !m_display) {
        return;
    }
    wl_client* const client = m_activeClient;
    m_activeKind = ActiveKind::None;
    m_activeSurface = {};
    m_activeClient = nullptr;
    m_lastTimeMs = timeMs;
    if (!client) {
        return;
    }
    const std::uint32_t serial = wl_display_next_serial(m_display);
    for (const auto& [res, b] : m_pinchBindings) {
        if (b && b->active) {
            b->active = false;
            if (b->client == client) {
                zwp_pointer_gesture_pinch_v1_send_end(res, serial, timeMs, cancelled ? 1u : 0u);
            }
        }
    }
}

void WlPointerGesturesGlobal::sendHoldBegin(std::uint32_t timeMs, std::uint32_t fingers)
{
    if (!m_compositor || !m_display) {
        return;
    }
    if (m_activeKind != ActiveKind::None) {
        cancelActiveGesture(timeMs);
    }
    SurfaceId targetSurf;
    wl_client* targetClient = nullptr;
    wl_resource* const surfRes = resolveTargetSurface(targetSurf, targetClient);
    if (!surfRes || !targetClient) {
        return;
    }

    const std::uint32_t serial = wl_display_next_serial(m_display);
    m_activeKind = ActiveKind::Hold;
    m_activeSurface = targetSurf;
    m_activeClient = targetClient;
    m_lastTimeMs = timeMs;

    for (const auto& [res, b] : m_holdBindings) {
        if (b && b->client == targetClient) {
            b->active = true;
            zwp_pointer_gesture_hold_v1_send_begin(res, serial, timeMs, surfRes, fingers);
        }
    }
}

void WlPointerGesturesGlobal::sendHoldEnd(std::uint32_t timeMs, bool cancelled)
{
    if (m_activeKind != ActiveKind::Hold || !m_display) {
        return;
    }
    wl_client* const client = m_activeClient;
    m_activeKind = ActiveKind::None;
    m_activeSurface = {};
    m_activeClient = nullptr;
    m_lastTimeMs = timeMs;
    if (!client) {
        return;
    }
    const std::uint32_t serial = wl_display_next_serial(m_display);
    for (const auto& [res, b] : m_holdBindings) {
        if (b && b->active) {
            b->active = false;
            if (b->client == client) {
                zwp_pointer_gesture_hold_v1_send_end(res, serial, timeMs, cancelled ? 1u : 0u);
            }
        }
    }
}

void WlPointerGesturesGlobal::cancelActiveGesture(std::uint32_t timeMs)
{
    const std::uint32_t ts = (timeMs != 0) ? timeMs : m_lastTimeMs;
    switch (m_activeKind) {
    case ActiveKind::Swipe:
        sendSwipeEnd(ts, /*cancelled=*/true);
        break;
    case ActiveKind::Pinch:
        sendPinchEnd(ts, /*cancelled=*/true);
        break;
    case ActiveKind::Hold:
        sendHoldEnd(ts, /*cancelled=*/true);
        break;
    case ActiveKind::None:
        break;
    }
}

void WlPointerGesturesGlobal::onPointerFocusChanged(SurfaceId newFocus, std::uint32_t timeMs)
{
    if (m_activeKind != ActiveKind::None && m_activeSurface != newFocus) {
        cancelActiveGesture(timeMs);
    }
}

void WlPointerGesturesGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (m_activeKind != ActiveKind::None && m_activeSurface == surfaceId) {
        cancelActiveGesture(m_lastTimeMs);
    }
}

void WlPointerGesturesGlobal::onSurfaceUnmapped(SurfaceId surfaceId)
{
    if (m_activeKind != ActiveKind::None && m_activeSurface == surfaceId) {
        cancelActiveGesture(m_lastTimeMs);
    }
}

void WlPointerGesturesGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    const std::uint32_t ver = std::min<std::uint32_t>(
        version,
        std::min<std::uint32_t>(ProtocolVersion,
                                static_cast<std::uint32_t>(zwp_pointer_gestures_v1_interface.version)));
    wl_resource* const res = wl_resource_create(client, &zwp_pointer_gestures_v1_interface, static_cast<int>(ver), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwp_pointer_gestures_v1_interface kIface = {
        .get_swipe_gesture = &WlPointerGesturesGlobal::mgrGetSwipeGesture,
        .get_pinch_gesture = &WlPointerGesturesGlobal::mgrGetPinchGesture,
        .release = &WlPointerGesturesGlobal::mgrRelease,
        .get_hold_gesture = &WlPointerGesturesGlobal::mgrGetHoldGesture,
    };
    wl_resource_set_implementation(res, &kIface, data, nullptr);
}

void WlPointerGesturesGlobal::mgrRelease(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlPointerGesturesGlobal::gestureDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlPointerGesturesGlobal::mgrGetSwipeGesture(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                 wl_resource* /*pointerRes*/)
{
    auto* const self = static_cast<WlPointerGesturesGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const res =
        wl_resource_create(client, &zwp_pointer_gesture_swipe_v1_interface, wl_resource_get_version(resource), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<GestureBinding>(GestureBinding{self, client, res});
    GestureBinding* const raw = b.get();
    self->m_swipeBindings.emplace(res, std::move(b));

    static constexpr struct zwp_pointer_gesture_swipe_v1_interface kSwipeIface = {
        .destroy = &WlPointerGesturesGlobal::gestureDestroy,
    };
    wl_resource_set_implementation(res, &kSwipeIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<GestureBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_swipeBindings.erase(r);
        }
    });
}

void WlPointerGesturesGlobal::mgrGetPinchGesture(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                 wl_resource* /*pointerRes*/)
{
    auto* const self = static_cast<WlPointerGesturesGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const res =
        wl_resource_create(client, &zwp_pointer_gesture_pinch_v1_interface, wl_resource_get_version(resource), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<GestureBinding>(GestureBinding{self, client, res});
    GestureBinding* const raw = b.get();
    self->m_pinchBindings.emplace(res, std::move(b));

    static constexpr struct zwp_pointer_gesture_pinch_v1_interface kPinchIface = {
        .destroy = &WlPointerGesturesGlobal::gestureDestroy,
    };
    wl_resource_set_implementation(res, &kPinchIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<GestureBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_pinchBindings.erase(r);
        }
    });
}

void WlPointerGesturesGlobal::mgrGetHoldGesture(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                wl_resource* /*pointerRes*/)
{
    auto* const self = static_cast<WlPointerGesturesGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const res =
        wl_resource_create(client, &zwp_pointer_gesture_hold_v1_interface, wl_resource_get_version(resource), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<GestureBinding>(GestureBinding{self, client, res});
    GestureBinding* const raw = b.get();
    self->m_holdBindings.emplace(res, std::move(b));

    static constexpr struct zwp_pointer_gesture_hold_v1_interface kHoldIface = {
        .destroy = &WlPointerGesturesGlobal::gestureDestroy,
    };
    wl_resource_set_implementation(res, &kHoldIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<GestureBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_holdBindings.erase(r);
        }
    });
}

} // namespace Phosphor
