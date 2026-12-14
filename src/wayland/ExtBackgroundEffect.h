// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of ext_background_effect_manager_v1 / ext_background_effect_surface_v1 (version 1).
 *
 * Advertises CAPABILITY_BLUR when backdrop blur is enabled, broadcasts updates
 * when configuration changes, and stores committed blur regions on SurfaceCold.
 */
class ExtBackgroundEffectGlobal
{
public:
    ExtBackgroundEffectGlobal() = default;
    ~ExtBackgroundEffectGlobal();

    ExtBackgroundEffectGlobal(const ExtBackgroundEffectGlobal&) = delete;
    ExtBackgroundEffectGlobal& operator=(const ExtBackgroundEffectGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    void onSurfaceDestroyed(SurfaceId surfaceId);
    void notifyCapabilitiesChanged();

private:
    struct EffectSurfaceBinding
    {
        ExtBackgroundEffectGlobal* owner = nullptr;
        SurfaceId surface;
    };

#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetBackgroundEffect(wl_client* client, wl_resource* resource, std::uint32_t id,
                                       wl_resource* surfaceRes);

    static void surfDestroy(wl_client* client, wl_resource* resource);
    static void surfSetBlurRegion(wl_client* client, wl_resource* resource, wl_resource* regionRes);
#endif

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::vector<wl_resource*> m_managerResources;
    std::unordered_map<wl_resource*, std::unique_ptr<EffectSurfaceBinding>> m_bindings;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
};

} // namespace Phosphor
