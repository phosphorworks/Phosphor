// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/ExtBackgroundEffect.h>

#include <core/Compositor.h>

#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
#include "ext-background-effect-v1-server-protocol.h"
#endif

#include <wayland-server-core.h>

#include <algorithm>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxBackgroundEffectVersion = 1;

} // namespace

ExtBackgroundEffectGlobal::~ExtBackgroundEffectGlobal()
{
    destroy();
    clearBindings();
}

bool ExtBackgroundEffectGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    m_global = wl_global_create(display, &ext_background_effect_manager_v1_interface, kMaxBackgroundEffectVersion, this,
                                &bindManager);
    return m_global != nullptr;
#else
    return true;
#endif
}

void ExtBackgroundEffectGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void ExtBackgroundEffectGlobal::clearBindings()
{
    for (wl_resource* res : m_managerResources) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_managerResources.clear();
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_surfaceToRes.clear();
    m_compositor = nullptr;
}

void ExtBackgroundEffectGlobal::notifyCapabilitiesChanged()
{
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    if (!m_compositor) {
        return;
    }
    const std::uint32_t caps = m_compositor->isBackgroundBlurAvailable()
        ? static_cast<std::uint32_t>(EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR)
        : 0u;
    for (wl_resource* res : m_managerResources) {
        if (res) {
            ext_background_effect_manager_v1_send_capabilities(res, caps);
        }
    }
#endif
}

void ExtBackgroundEffectGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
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

#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT

void ExtBackgroundEffectGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<ExtBackgroundEffectGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &ext_background_effect_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxBackgroundEffectVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct ext_background_effect_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_background_effect = &mgrGetBackgroundEffect,
    };
    self->m_managerResources.push_back(res);
    wl_resource_set_implementation(res, &kMgrIface, self, [](wl_resource* r) {
        auto* owner = static_cast<ExtBackgroundEffectGlobal*>(wl_resource_get_user_data(r));
        if (!owner) {
            return;
        }
        owner->m_managerResources.erase(
            std::remove(owner->m_managerResources.begin(), owner->m_managerResources.end(), r),
            owner->m_managerResources.end());
    });

    const std::uint32_t caps = (self->m_compositor && self->m_compositor->isBackgroundBlurAvailable())
        ? static_cast<std::uint32_t>(EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR)
        : 0u;
    ext_background_effect_manager_v1_send_capabilities(res, caps);
}

void ExtBackgroundEffectGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtBackgroundEffectGlobal::mgrGetBackgroundEffect(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                       wl_resource* surfaceRes)
{
    auto* self = static_cast<ExtBackgroundEffectGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, EXT_BACKGROUND_EFFECT_MANAGER_V1_ERROR_BACKGROUND_EFFECT_EXISTS,
                               "wl_surface already has an ext_background_effect_surface_v1 object");
        return;
    }

    wl_resource* effRes =
        wl_resource_create(client, &ext_background_effect_surface_v1_interface, wl_resource_get_version(resource), id);
    if (!effRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<EffectSurfaceBinding>();
    binding->owner = self;
    binding->surface = surfId;
    EffectSurfaceBinding* raw = binding.get();
    self->m_bindings[effRes] = std::move(binding);
    self->m_surfaceToRes[surfId] = effRes;

    static constexpr struct ext_background_effect_surface_v1_interface kSurfIface = {
        .destroy = &surfDestroy,
        .set_blur_region = &surfSetBlurRegion,
    };
    wl_resource_set_implementation(effRes, &kSurfIface, raw, [](wl_resource* r) {
        auto* b = static_cast<EffectSurfaceBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        ExtBackgroundEffectGlobal* owner = b->owner;
        const SurfaceId sid = b->surface;
        if (sid.isValid()) {
            auto it = owner->m_surfaceToRes.find(sid);
            if (it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
            if (owner->m_compositor) {
                if (SurfaceCold* const sc = owner->m_compositor->surfaces().cold(sid)) {
                    sc->pending.blurRegionChanged = true;
                    sc->pending.hasBlurRegion = false;
                    sc->pending.blurRegion.clear();
                }
            }
        }
        owner->m_bindings.erase(r);
    });
}

void ExtBackgroundEffectGlobal::surfDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtBackgroundEffectGlobal::surfSetBlurRegion(wl_client*, wl_resource* resource, wl_resource* regionRes)
{
    auto* bind = static_cast<EffectSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        wl_resource_post_error(resource, EXT_BACKGROUND_EFFECT_SURFACE_V1_ERROR_SURFACE_DESTROYED,
                               "associated wl_surface has been destroyed");
        return;
    }
    sc->pending.blurRegionChanged = true;
    if (!regionRes) {
        sc->pending.hasBlurRegion = false;
        sc->pending.blurRegion.clear();
        return;
    }
    if (const RegionCold* const rc = bind->owner->m_compositor->regionColdFromResource(regionRes)) {
        sc->pending.hasBlurRegion = !rc->region.isEmpty();
        sc->pending.blurRegion = rc->region;
    } else {
        sc->pending.hasBlurRegion = false;
        sc->pending.blurRegion.clear();
    }
}

#endif

} // namespace Phosphor
