// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <wayland-util.h>

#include <cstdint>
#include <memory>
#include <unordered_map>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of wp_pointer_warp_v1 (version 1).
 *
 * Allows a client with pointer focus to reposition the pointer to a valid
 * surface-local coordinate on its focused wl_surface.
 */
class WpPointerWarpGlobal
{
public:
    WpPointerWarpGlobal() = default;
    ~WpPointerWarpGlobal();

    WpPointerWarpGlobal(const WpPointerWarpGlobal&) = delete;
    WpPointerWarpGlobal& operator=(const WpPointerWarpGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isPublished() const noexcept
    {
        return m_global != nullptr;
    }

private:
    struct WarpBinding
    {
        WpPointerWarpGlobal* owner = nullptr;
    };

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void reqDestroy(wl_client* client, wl_resource* resource);
    static void reqWarpPointer(wl_client* client, wl_resource* resource, wl_resource* surfaceRes,
                               wl_resource* pointerRes, wl_fixed_t x, wl_fixed_t y, std::uint32_t serial);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<WarpBinding>> m_bindings;
};

} // namespace Phosphor
