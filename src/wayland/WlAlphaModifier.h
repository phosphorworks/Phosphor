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
 * @brief Server implementation of wp_alpha_modifier_v1 / wp_alpha_modifier_surface_v1 (version 1).
 */
class WlAlphaModifierGlobal
{
public:
    WlAlphaModifierGlobal() = default;
    ~WlAlphaModifierGlobal();

    WlAlphaModifierGlobal(const WlAlphaModifierGlobal&) = delete;
    WlAlphaModifierGlobal& operator=(const WlAlphaModifierGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void shutdown();

    void onSurfaceDestroyed(SurfaceId surfaceId);

private:
    struct AlphaSurfaceBinding
    {
        WlAlphaModifierGlobal* owner = nullptr;
        SurfaceId surface;
    };

#ifdef PHOSPHOR_HAVE_ALPHA_MODIFIER_V1
    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetSurface(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes);

    static void alphaSurfDestroy(wl_client* client, wl_resource* resource);
    static void alphaSurfSetMultiplier(wl_client* client, wl_resource* resource, std::uint32_t factor);
#endif

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<AlphaSurfaceBinding>> m_bindings;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
};

} // namespace Phosphor
