// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <unordered_map>

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of zwp_pointer_gestures_v1 (version 3)
 *        (workspace#6 Phase 9).
 *
 * Delivers touchpad swipe, pinch, and hold gestures to the client that owns the
 * current pointer focus surface, and cancels any in-progress gesture when focus
 * changes, the surface unmaps or is destroyed, or the session pauses/locks.
 */
class WlPointerGesturesGlobal
{
public:
    static constexpr std::uint32_t ProtocolVersion = 3;

    WlPointerGesturesGlobal() = default;
    ~WlPointerGesturesGlobal();

    WlPointerGesturesGlobal(const WlPointerGesturesGlobal&) = delete;
    WlPointerGesturesGlobal& operator=(const WlPointerGesturesGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    void sendSwipeBegin(std::uint32_t timeMs, std::uint32_t fingers);
    void sendSwipeUpdate(std::uint32_t timeMs, double dx, double dy);
    void sendSwipeEnd(std::uint32_t timeMs, bool cancelled);

    void sendPinchBegin(std::uint32_t timeMs, std::uint32_t fingers);
    void sendPinchUpdate(std::uint32_t timeMs, double dx, double dy, double scale, double rotation);
    void sendPinchEnd(std::uint32_t timeMs, bool cancelled);

    void sendHoldBegin(std::uint32_t timeMs, std::uint32_t fingers);
    void sendHoldEnd(std::uint32_t timeMs, bool cancelled);

    /// Cancel any active swipe, pinch, or hold gesture with cancelled=1.
    void cancelActiveGesture(std::uint32_t timeMs = 0);

    void onPointerFocusChanged(SurfaceId newFocus, std::uint32_t timeMs = 0);
    void onSurfaceDestroyed(SurfaceId surfaceId);
    void onSurfaceUnmapped(SurfaceId surfaceId);

    [[nodiscard]] bool hasActiveGesture() const noexcept
    {
        return m_activeKind != ActiveKind::None;
    }

private:
    enum class ActiveKind : std::uint8_t {
        None = 0,
        Swipe = 1,
        Pinch = 2,
        Hold = 3,
    };

    struct GestureBinding
    {
        WlPointerGesturesGlobal* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        bool active = false;
    };

    [[nodiscard]] wl_resource* resolveTargetSurface(SurfaceId& outSurface, wl_client*& outClient) const noexcept;

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrGetSwipeGesture(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* pointerRes);
    static void mgrGetPinchGesture(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* pointerRes);
    static void mgrRelease(wl_client* client, wl_resource* resource);
    static void mgrGetHoldGesture(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* pointerRes);
    static void gestureDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_display* m_display = nullptr;
    wl_global* m_global = nullptr;

    std::unordered_map<wl_resource*, std::unique_ptr<GestureBinding>> m_swipeBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<GestureBinding>> m_pinchBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<GestureBinding>> m_holdBindings;

    ActiveKind m_activeKind = ActiveKind::None;
    SurfaceId m_activeSurface;
    wl_client* m_activeClient = nullptr;
    std::uint32_t m_lastTimeMs = 0;
};

} // namespace Phosphor
