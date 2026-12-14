// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XwaylandShell.h>

#include <core/Compositor.h>

#include "xwayland-shell-v1-server-protocol.h"

namespace Phosphor {

XwaylandShellGlobal::~XwaylandShellGlobal()
{
    destroy();
}

bool XwaylandShellGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_global = wl_global_create(display, &xwayland_shell_v1_interface, static_cast<int>(Version), this,
                                &XwaylandShellGlobal::bindGlobal);
    return m_global != nullptr;
}

void XwaylandShellGlobal::destroy()
{
    clearBindings();
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_allowedClient = nullptr;
    m_compositor = nullptr;
}

void XwaylandShellGlobal::clearBindings()
{
    for (auto& [sid, binding] : m_surfaceBindings) {
        if (binding && binding->resource) {
            wl_resource_set_user_data(binding->resource, nullptr);
        }
    }
    m_surfaceBindings.clear();
}

bool XwaylandShellGlobal::isClientAllowed(const wl_client* client) const noexcept
{
    if (!client) {
        return false;
    }
    if (m_allowedClient) {
        return client == m_allowedClient;
    }
    return m_compositor && m_compositor->isTestMode();
}

bool XwaylandShellGlobal::postAlreadyAssociatedError(SurfaceId surfaceId)
{
    const auto it = m_surfaceBindings.find(surfaceId);
    if (it != m_surfaceBindings.end() && it->second && it->second->resource) {
        wl_resource_post_error(it->second->resource, XWAYLAND_SURFACE_V1_ERROR_ALREADY_ASSOCIATED,
                               "wl_surface is already associated with an X11 window");
        return true;
    }
    return false;
}

void XwaylandShellGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    const auto it = m_surfaceBindings.find(surfaceId);
    if (it == m_surfaceBindings.end()) {
        return;
    }
    if (it->second && it->second->resource) {
        wl_resource_set_user_data(it->second->resource, nullptr);
    }
    m_surfaceBindings.erase(it);
}

void XwaylandShellGlobal::bindGlobal(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XwaylandShellGlobal*>(data);
    if (!self || !self->isClientAllowed(client)) {
        wl_client_post_implementation_error(client, "only the Xwayland server may bind xwayland_shell_v1");
        return;
    }
    wl_resource* const res = wl_resource_create(client, &xwayland_shell_v1_interface, static_cast<int>(version), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct xwayland_shell_v1_interface kShellImpl = {
        .destroy = &XwaylandShellGlobal::shellDestroy,
        .get_xwayland_surface = &XwaylandShellGlobal::shellGetXwaylandSurface,
    };
    wl_resource_set_implementation(res, &kShellImpl, self, nullptr);
}

void XwaylandShellGlobal::shellDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void XwaylandShellGlobal::shellGetXwaylandSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                  wl_resource* surfaceRes)
{
    auto* self = static_cast<XwaylandShellGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfaceId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    SurfaceHot* const sh = self->m_compositor->surfaces().hot(surfaceId);
    if (!sh) {
        wl_resource_post_error(resource, XWAYLAND_SHELL_V1_ERROR_ROLE, "invalid wl_surface");
        return;
    }
    if ((sh->role != SurfaceRole::None && sh->role != SurfaceRole::XwaylandSurface)
        || self->m_surfaceBindings.contains(surfaceId)) {
        wl_resource_post_error(resource, XWAYLAND_SHELL_V1_ERROR_ROLE, "wl_surface already has a role");
        return;
    }

    wl_resource* const xwRes =
        wl_resource_create(client, &xwayland_surface_v1_interface, wl_resource_get_version(resource), id);
    if (!xwRes) {
        wl_client_post_no_memory(client);
        return;
    }

    sh->role = SurfaceRole::XwaylandSurface;

    auto binding = std::make_unique<SurfaceBinding>();
    binding->owner = self;
    binding->resource = xwRes;
    binding->surface = surfaceId;
    SurfaceBinding* const raw = binding.get();
    self->m_surfaceBindings.emplace(surfaceId, std::move(binding));

    static const struct xwayland_surface_v1_interface kSurfImpl = {
        .set_serial = &XwaylandShellGlobal::surfaceSetSerial,
        .destroy = &XwaylandShellGlobal::surfaceDestroy,
    };
    wl_resource_set_implementation(xwRes, &kSurfImpl, raw, [](wl_resource* r) {
        if (auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r))) {
            if (b->owner) {
                if (b->owner->m_compositor) {
                    if (SurfaceCold* const sc = b->owner->m_compositor->surfaces().cold(b->surface)) {
                        sc->pending.hasXwaylandSerial = false;
                        sc->pending.xwaylandSerial = 0;
                    }
                }
                b->owner->m_surfaceBindings.erase(b->surface);
            }
        }
    });
}

void XwaylandShellGlobal::surfaceSetSerial(wl_client* /*client*/, wl_resource* resource, std::uint32_t serialLo,
                                           std::uint32_t serialHi)
{
    auto* binding = static_cast<SurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!binding || !binding->owner || !binding->owner->m_compositor) {
        return;
    }
    const std::uint64_t serial = (static_cast<std::uint64_t>(serialHi) << 32) | static_cast<std::uint64_t>(serialLo);
    if (serial == 0) {
        wl_resource_post_error(resource, XWAYLAND_SURFACE_V1_ERROR_INVALID_SERIAL,
                               "xwayland_surface_v1 serial must be non-zero");
        return;
    }
    SurfaceCold* const sc = binding->owner->m_compositor->surfaces().cold(binding->surface);
    if (!sc) {
        return;
    }
    sc->pending.hasXwaylandSerial = true;
    sc->pending.xwaylandSerial = serial;
}

void XwaylandShellGlobal::surfaceDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace Phosphor
