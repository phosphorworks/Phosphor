// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlViewporter.h>

#include <core/Compositor.h>

#include "viewporter-server-protocol.h"
#include <wayland-server-core.h>

#include <algorithm>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxViewporterVersion = 1;

} // namespace

WlViewporterGlobal::~WlViewporterGlobal()
{
    destroy();
    clearBindings();
}

bool WlViewporterGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_global = wl_global_create(display, &wp_viewporter_interface, kMaxViewporterVersion, this, &bindManager);
    return m_global != nullptr;
}

void WlViewporterGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void WlViewporterGlobal::clearBindings()
{
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_surfaceToRes.clear();
    m_compositor = nullptr;
}

void WlViewporterGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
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

void WlViewporterGlobal::postError(SurfaceId surfaceId, std::uint32_t code, const char* message)
{
    const auto it = m_surfaceToRes.find(surfaceId);
    if (it != m_surfaceToRes.end() && it->second) {
        wl_resource_post_error(it->second, code, "%s", message ? message : "viewport error");
    }
}

void WlViewporterGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlViewporterGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_viewporter_interface,
                                          static_cast<int>(std::min(version, kMaxViewporterVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_viewporter_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_viewport = &mgrGetViewport,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlViewporterGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlViewporterGlobal::mgrGetViewport(wl_client* client, wl_resource* resource, std::uint32_t id,
                                        wl_resource* surfaceRes)
{
    auto* self = static_cast<WlViewporterGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                               "surface already has a wp_viewport object");
        return;
    }

    wl_resource* vpRes = wl_resource_create(client, &wp_viewport_interface, wl_resource_get_version(resource), id);
    if (!vpRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<ViewportBinding>();
    binding->owner = self;
    binding->surface = surfId;
    ViewportBinding* raw = binding.get();
    self->m_bindings[vpRes] = std::move(binding);
    self->m_surfaceToRes[surfId] = vpRes;

    static constexpr struct wp_viewport_interface kVpIface = {
        .destroy = &vpDestroy,
        .set_source = &vpSetSource,
        .set_destination = &vpSetDestination,
    };
    wl_resource_set_implementation(vpRes, &kVpIface, raw, [](wl_resource* r) {
        auto* b = static_cast<ViewportBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlViewporterGlobal* owner = b->owner;
        const SurfaceId sid = b->surface;
        if (sid.isValid()) {
            auto it = owner->m_surfaceToRes.find(sid);
            if (it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
            if (owner->m_compositor) {
                if (SurfaceCold* const sc = owner->m_compositor->surfaces().cold(sid)) {
                    sc->pending.viewportSourceChanged = true;
                    sc->pending.hasViewportSource = false;
                    sc->pending.viewportSrcX = 0.0;
                    sc->pending.viewportSrcY = 0.0;
                    sc->pending.viewportSrcW = 0.0;
                    sc->pending.viewportSrcH = 0.0;
                    sc->pending.viewportDestChanged = true;
                    sc->pending.hasViewportDest = false;
                    sc->pending.viewportDestW = 0;
                    sc->pending.viewportDestH = 0;
                }
            }
        }
        owner->m_bindings.erase(r);
    });
}

void WlViewporterGlobal::vpDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlViewporterGlobal::vpSetSource(wl_client*, wl_resource* resource, std::int32_t x, std::int32_t y,
                                     std::int32_t width, std::int32_t height)
{
    auto* bind = static_cast<ViewportBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE, "associated wl_surface has been destroyed");
        return;
    }

    const wl_fixed_t negOne = wl_fixed_from_int(-1);
    if (x == negOne && y == negOne && width == negOne && height == negOne) {
        sc->pending.viewportSourceChanged = true;
        sc->pending.hasViewportSource = false;
        sc->pending.viewportSrcX = 0.0;
        sc->pending.viewportSrcY = 0.0;
        sc->pending.viewportSrcW = 0.0;
        sc->pending.viewportSrcH = 0.0;
        return;
    }

    if (x < 0 || y < 0 || width <= 0 || height <= 0) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid viewport source rectangle");
        return;
    }

    sc->pending.viewportSourceChanged = true;
    sc->pending.hasViewportSource = true;
    sc->pending.viewportSrcX = wl_fixed_to_double(x);
    sc->pending.viewportSrcY = wl_fixed_to_double(y);
    sc->pending.viewportSrcW = wl_fixed_to_double(width);
    sc->pending.viewportSrcH = wl_fixed_to_double(height);
}

void WlViewporterGlobal::vpSetDestination(wl_client*, wl_resource* resource, std::int32_t width, std::int32_t height)
{
    auto* bind = static_cast<ViewportBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(bind->surface);
    if (!sc) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE, "associated wl_surface has been destroyed");
        return;
    }

    if (width == -1 && height == -1) {
        sc->pending.viewportDestChanged = true;
        sc->pending.hasViewportDest = false;
        sc->pending.viewportDestW = 0;
        sc->pending.viewportDestH = 0;
        return;
    }

    if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE, "viewport destination size must be positive");
        return;
    }

    sc->pending.viewportDestChanged = true;
    sc->pending.hasViewportDest = true;
    sc->pending.viewportDestW = width;
    sc->pending.viewportDestH = height;
}

} // namespace Phosphor
