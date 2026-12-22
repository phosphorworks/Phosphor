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

/// Implements wl_compositor (up to v7), wl_surface (up to v7), and wl_region (v1).
/// Owns all per-resource binding nodes as member maps (destroyed after Display::destroy).
class WlCompositorGlobal
{
public:
    WlCompositorGlobal() = default;
    ~WlCompositorGlobal();

    WlCompositorGlobal(const WlCompositorGlobal&) = delete;
    WlCompositorGlobal& operator=(const WlCompositorGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] SurfaceId surfaceIdFromResource(wl_resource* surfaceResource) const noexcept;
    [[nodiscard]] RegionId regionIdFromResource(wl_resource* regionResource) const noexcept;

    static constexpr std::uint32_t Version = 7;
    static constexpr std::size_t MaxPendingFrameCallbacks = 64;

private:
    struct SurfaceBinding
    {
        WlCompositorGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        SurfaceId id;
    };

    struct RegionBinding
    {
        WlCompositorGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        RegionId id;
    };

    struct FrameCallbackBinding
    {
        WlCompositorGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        FrameCallbackId id;
    };

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void compositorCreateSurface(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void compositorCreateRegion(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void compositorRelease(wl_client* client, wl_resource* resource);
    static void surfaceFrame(wl_client* client, wl_resource* resource, std::uint32_t callbackId);
    static void surfaceGetRelease(wl_client* client, wl_resource* resource, std::uint32_t callbackId);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<SurfaceBinding>> m_surfaceBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<RegionBinding>> m_regionBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<FrameCallbackBinding>> m_callbackBindings;
};

} // namespace Phosphor
