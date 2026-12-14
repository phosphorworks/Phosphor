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
 * @brief Server implementation of wp_content_type_manager_v1 / wp_content_type_v1 (version 1).
 */
class WlContentTypeGlobal
{
public:
    WlContentTypeGlobal() = default;
    ~WlContentTypeGlobal();

    WlContentTypeGlobal(const WlContentTypeGlobal&) = delete;
    WlContentTypeGlobal& operator=(const WlContentTypeGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    void onSurfaceDestroyed(SurfaceId surfaceId);

private:
    struct ContentTypeBinding
    {
        WlContentTypeGlobal* owner = nullptr;
        SurfaceId surface;
    };

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetSurfaceContentType(wl_client* client, wl_resource* resource, std::uint32_t id,
                                         wl_resource* surfaceRes);
    static void ctDestroy(wl_client* client, wl_resource* resource);
    static void ctSetContentType(wl_client* client, wl_resource* resource, std::uint32_t contentType);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<ContentTypeBinding>> m_bindings;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
};

} // namespace Phosphor
