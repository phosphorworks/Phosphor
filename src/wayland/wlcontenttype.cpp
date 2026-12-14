// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlContentType.h>

#include <core/Compositor.h>

#include "content-type-v1-server-protocol.h"
#include <wayland-server-core.h>

#include <algorithm>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxContentTypeVersion = 1;

} // namespace

WlContentTypeGlobal::~WlContentTypeGlobal()
{
    destroy();
    clearBindings();
}

bool WlContentTypeGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_global =
        wl_global_create(display, &wp_content_type_manager_v1_interface, kMaxContentTypeVersion, this, &bindManager);
    return m_global != nullptr;
}

void WlContentTypeGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void WlContentTypeGlobal::clearBindings()
{
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_surfaceToRes.clear();
    m_compositor = nullptr;
}

void WlContentTypeGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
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

void WlContentTypeGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlContentTypeGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_content_type_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxContentTypeVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_content_type_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_surface_content_type = &mgrGetSurfaceContentType,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlContentTypeGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlContentTypeGlobal::mgrGetSurfaceContentType(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                   wl_resource* surfaceRes)
{
    auto* self = static_cast<WlContentTypeGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_CONTENT_TYPE_MANAGER_V1_ERROR_ALREADY_CONSTRUCTED,
                               "wl_surface already has a wp_content_type_v1 object");
        return;
    }

    wl_resource* ctRes =
        wl_resource_create(client, &wp_content_type_v1_interface, wl_resource_get_version(resource), id);
    if (!ctRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<ContentTypeBinding>();
    binding->owner = self;
    binding->surface = surfId;
    ContentTypeBinding* raw = binding.get();
    self->m_bindings[ctRes] = std::move(binding);
    self->m_surfaceToRes[surfId] = ctRes;

    static constexpr struct wp_content_type_v1_interface kCtIface = {
        .destroy = &ctDestroy,
        .set_content_type = &ctSetContentType,
    };
    wl_resource_set_implementation(ctRes, &kCtIface, raw, [](wl_resource* r) {
        auto* b = static_cast<ContentTypeBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlContentTypeGlobal* owner = b->owner;
        const SurfaceId sid = b->surface;
        if (sid.isValid()) {
            auto it = owner->m_surfaceToRes.find(sid);
            if (it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
            if (owner->m_compositor) {
                if (SurfaceCold* const sc = owner->m_compositor->surfaces().cold(sid)) {
                    sc->pending.contentTypeChanged = true;
                    sc->pending.contentType = WP_CONTENT_TYPE_V1_TYPE_NONE;
                }
            }
        }
        owner->m_bindings.erase(r);
    });
}

void WlContentTypeGlobal::ctDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlContentTypeGlobal::ctSetContentType(wl_client*, wl_resource* resource, std::uint32_t contentType)
{
    auto* bind = static_cast<ContentTypeBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor || !bind->surface.isValid()) {
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        return;
    }
    if (contentType > WP_CONTENT_TYPE_V1_TYPE_GAME) {
        return;
    }
    sc->pending.contentTypeChanged = true;
    sc->pending.contentType = contentType;
}

} // namespace Phosphor
