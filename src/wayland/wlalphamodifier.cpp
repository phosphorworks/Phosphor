// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlAlphaModifier.h>

#include <core/Compositor.h>

#ifdef PHOSPHOR_HAVE_ALPHA_MODIFIER_V1
#include "alpha-modifier-v1-server-protocol.h"
#endif

#include <wayland-server-core.h>

#include <algorithm>
#include <limits>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxAlphaModifierVersion = 1;

} // namespace

WlAlphaModifierGlobal::~WlAlphaModifierGlobal()
{
    shutdown();
}

bool WlAlphaModifierGlobal::init(Compositor* compositor, wl_display* display)
{
    shutdown();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
#ifdef PHOSPHOR_HAVE_ALPHA_MODIFIER_V1
    m_global = wl_global_create(display, &wp_alpha_modifier_v1_interface, kMaxAlphaModifierVersion, this, &bindManager);
    return m_global != nullptr;
#else
    return true;
#endif
}

void WlAlphaModifierGlobal::shutdown()
{
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_surfaceToRes.clear();
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void WlAlphaModifierGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!surfaceId.isValid()) {
        return;
    }
    m_surfaceToRes.erase(surfaceId);
    for (auto& [res, binding] : m_bindings) {
        if (binding && binding->surface == surfaceId) {
            binding->surface = SurfaceId{};
        }
    }
}

#ifdef PHOSPHOR_HAVE_ALPHA_MODIFIER_V1

void WlAlphaModifierGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlAlphaModifierGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_alpha_modifier_v1_interface,
                                          static_cast<int>(std::min(version, kMaxAlphaModifierVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_alpha_modifier_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_surface = &mgrGetSurface,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlAlphaModifierGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlAlphaModifierGlobal::mgrGetSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                          wl_resource* surfaceRes)
{
    auto* self = static_cast<WlAlphaModifierGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_ALPHA_MODIFIER_V1_ERROR_ALREADY_CONSTRUCTED,
                               "surface already has a wp_alpha_modifier_surface_v1 object");
        return;
    }

    wl_resource* surfAlphaRes =
        wl_resource_create(client, &wp_alpha_modifier_surface_v1_interface, wl_resource_get_version(resource), id);
    if (!surfAlphaRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<AlphaSurfaceBinding>();
    binding->owner = self;
    binding->surface = surfId;
    AlphaSurfaceBinding* raw = binding.get();
    self->m_bindings[surfAlphaRes] = std::move(binding);
    self->m_surfaceToRes[surfId] = surfAlphaRes;

    static constexpr struct wp_alpha_modifier_surface_v1_interface kSurfIface = {
        .destroy = &alphaSurfDestroy,
        .set_multiplier = &alphaSurfSetMultiplier,
    };
    wl_resource_set_implementation(surfAlphaRes, &kSurfIface, raw, [](wl_resource* r) {
        auto* b = static_cast<AlphaSurfaceBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlAlphaModifierGlobal* owner = b->owner;
        const SurfaceId sid = b->surface;
        if (sid.isValid()) {
            auto it = owner->m_surfaceToRes.find(sid);
            if (it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
            // Per alpha-modifier-v1.xml, destroying the surface object resets the multiplier to 1.0
            // on the next wl_surface.commit.
            if (owner->m_compositor) {
                if (SurfaceCold* const sc = owner->m_compositor->surfaces().cold(sid)) {
                    sc->pending.alphaMultiplierChanged = true;
                    sc->pending.alphaMultiplier = 1.0f;
                }
            }
        }
        owner->m_bindings.erase(r);
    });
}

void WlAlphaModifierGlobal::alphaSurfDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlAlphaModifierGlobal::alphaSurfSetMultiplier(wl_client*, wl_resource* resource, std::uint32_t factor)
{
    auto* bind = static_cast<AlphaSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        wl_resource_post_error(resource, WP_ALPHA_MODIFIER_SURFACE_V1_ERROR_NO_SURFACE,
                               "associated wl_surface has been destroyed");
        return;
    }
    const double normalized =
        static_cast<double>(factor) / static_cast<double>(std::numeric_limits<std::uint32_t>::max());
    sc->pending.alphaMultiplierChanged = true;
    sc->pending.alphaMultiplier = static_cast<float>(std::clamp(normalized, 0.0, 1.0));
}

#endif

} // namespace Phosphor
