// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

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
 * @brief Server implementation of wp_viewporter / wp_viewport (version 1).
 */
class WlViewporterGlobal
{
public:
    WlViewporterGlobal() = default;
    ~WlViewporterGlobal();

    WlViewporterGlobal(const WlViewporterGlobal&) = delete;
    WlViewporterGlobal& operator=(const WlViewporterGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    void onSurfaceDestroyed(SurfaceId surfaceId);

    /// Post a wp_viewport protocol error (bad_size or out_of_buffer) on the surface's viewport resource.
    void postError(SurfaceId surfaceId, std::uint32_t code, const char* message);

private:
    struct ViewportBinding
    {
        WlViewporterGlobal* owner = nullptr;
        SurfaceId surface;
    };

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetViewport(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes);

    static void vpDestroy(wl_client* client, wl_resource* resource);
    static void vpSetSource(wl_client* client, wl_resource* resource, std::int32_t x, std::int32_t y,
                            std::int32_t width, std::int32_t height);
    static void vpSetDestination(wl_client* client, wl_resource* resource, std::int32_t width, std::int32_t height);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<ViewportBinding>> m_bindings;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
};

} // namespace Phosphor
