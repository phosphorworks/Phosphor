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

/// Implements wl_subcompositor (v1) and wl_subsurface (v1) with synchronized
/// commit locking onto the parent surface's commit cycle.
class WlSubcompositorGlobal
{
public:
    WlSubcompositorGlobal() = default;
    ~WlSubcompositorGlobal();

    WlSubcompositorGlobal(const WlSubcompositorGlobal&) = delete;
    WlSubcompositorGlobal& operator=(const WlSubcompositorGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    static constexpr std::uint32_t Version = 1;
    static constexpr std::size_t MaxPendingSubsurfaceOps = 256;

private:
    struct SubsurfaceBinding
    {
        WlSubcompositorGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        SubsurfaceId id;
    };

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void subcompositorGetSubsurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                           wl_resource* surfaceResource, wl_resource* parentResource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<SubsurfaceBinding>> m_subsurfaceBindings;
};

} // namespace Phosphor
