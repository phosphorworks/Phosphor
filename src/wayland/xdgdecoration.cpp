// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XdgDecoration.h>

#include <core/Compositor.h>

#include "xdg-decoration-unstable-v1-server-protocol.h"
#include <wayland-server-core.h>

#include <algorithm>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxXdgDecorationVersion = 2;

[[nodiscard]] std::uint32_t maxXdgDecorationVersion() noexcept
{
    return std::min<std::uint32_t>(kMaxXdgDecorationVersion,
                                   static_cast<std::uint32_t>(zxdg_decoration_manager_v1_interface.version));
}

} // namespace

XdgDecorationGlobal::~XdgDecorationGlobal()
{
    destroy();
    clearBindings();
}

bool XdgDecorationGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_global = wl_global_create(display, &zxdg_decoration_manager_v1_interface,
                                static_cast<int>(maxXdgDecorationVersion()), this, &bindManager);
    return m_global != nullptr;
}

void XdgDecorationGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void XdgDecorationGlobal::clearBindings()
{
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_toplevelToRes.clear();
    m_pendingClientSideReset.clear();
    m_compositor = nullptr;
}

void XdgDecorationGlobal::reconfigureAll()
{
    if (!m_compositor) {
        return;
    }
    for (auto& [res, binding] : m_bindings) {
        if (res && binding && binding->toplevel.isValid()) {
            applyConfiguredMode(res, *binding, /*sendToplevelConfigure=*/true, /*onlyIfChanged=*/true);
        }
    }
}

std::uint32_t XdgDecorationGlobal::resolveConfiguredMode(std::uint32_t requestedMode) const noexcept
{
    if (!m_compositor || !m_compositor->decorationStyle().enabled) {
        return ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    }
    switch (m_compositor->decorationMode()) {
    case DecorationMode::ServerSide:
        return ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    case DecorationMode::ClientSide:
        return ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    case DecorationMode::Auto:
        if (requestedMode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE) {
            return ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
        }
        return ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    }
    return ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
}

void XdgDecorationGlobal::applyConfiguredMode(wl_resource* resource, DecorationBinding& binding,
                                              bool sendToplevelConfigure, bool onlyIfChanged)
{
    if (!m_compositor || !resource || !binding.toplevel.isValid()) {
        return;
    }
    const std::uint32_t configured = resolveConfiguredMode(binding.requestedMode);
    if (onlyIfChanged && binding.lastConfiguredMode == configured) {
        return;
    }
    binding.lastConfiguredMode = configured;
    zxdg_toplevel_decoration_v1_send_configure(resource, configured);
    if (const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(binding.toplevel)) {
        // A refit of an unmapped maximized view already sent the configure with its new size.
        const bool sent = m_compositor->setViewServerDecorations(
            tl->view, configured == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        if (sendToplevelConfigure && !sent) {
            if (const XdgSurfaceHot* const xdg = m_compositor->xdgSurfaces().hot(tl->xdgSurface);
                xdg && xdg->initialConfigureSent) {
                (void)m_compositor->xdgShell().sendToplevelStateConfigure(binding.toplevel);
            }
        }
    }
}

void XdgDecorationGlobal::onToplevelClientDestroyed(XdgToplevelId toplevelId)
{
    const auto it = m_toplevelToRes.find(toplevelId);
    if (it != m_toplevelToRes.end()) {
        wl_resource* const decRes = it->second;
        m_toplevelToRes.erase(it);
        for (auto& [res, binding] : m_bindings) {
            if (binding && binding->toplevel == toplevelId) {
                binding->toplevel = XdgToplevelId{};
            }
        }
        if (decRes) {
            wl_resource_post_error(decRes, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED,
                                   "xdg_toplevel destroyed before zxdg_toplevel_decoration_v1");
        }
    }
}

void XdgDecorationGlobal::onToplevelDestroyed(XdgToplevelId toplevelId)
{
    if (!toplevelId.isValid()) {
        return;
    }
    m_toplevelToRes.erase(toplevelId);
    m_pendingClientSideReset.erase(toplevelId);
    for (auto& [res, binding] : m_bindings) {
        if (binding && binding->toplevel == toplevelId) {
            binding->toplevel = XdgToplevelId{};
        }
    }
}

void XdgDecorationGlobal::onSurfaceCommitted(SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid() || m_pendingClientSideReset.empty()) {
        return;
    }
    const SurfaceHot* const sh = m_compositor->surfaces().hot(surfaceId);
    const XdgSurfaceHot* const xdg =
        (sh && sh->xdgSurface.isValid()) ? m_compositor->xdgSurfaces().hot(sh->xdgSurface) : nullptr;
    if (!xdg || !xdg->toplevel.isValid()) {
        return;
    }
    const XdgToplevelId tid = xdg->toplevel;
    if (m_pendingClientSideReset.erase(tid) > 0 && m_toplevelToRes.find(tid) == m_toplevelToRes.end()) {
        if (const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(tid)) {
            (void)m_compositor->setViewServerDecorations(tl->view, false);
        }
    }
}

void XdgDecorationGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgDecorationGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &zxdg_decoration_manager_v1_interface,
                                          static_cast<int>(std::min(version, maxXdgDecorationVersion())), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zxdg_decoration_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_toplevel_decoration = &mgrGetToplevelDecoration,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void XdgDecorationGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void XdgDecorationGlobal::mgrGetToplevelDecoration(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                   wl_resource* toplevelRes)
{
    auto* self = static_cast<XdgDecorationGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const XdgToplevelId tlId = self->m_compositor->xdgShell().toplevelIdFromResource(toplevelRes);
    const XdgToplevelHot* const tl = tlId.isValid() ? self->m_compositor->xdgToplevels().hot(tlId) : nullptr;
    if (!tl) {
        return;
    }
    if (self->m_toplevelToRes.find(tlId) != self->m_toplevelToRes.end()) {
        wl_resource_post_error(resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
                               "xdg_toplevel already has a decoration object");
        return;
    }

    const SurfaceHot* const sh = self->m_compositor->surfaces().hot(tl->surface);
    const SurfaceCold* const sc = self->m_compositor->surfaces().cold(tl->surface);
    const bool hasCommittedOrPendingBuffer = (sh && (sh->committed.mapped || sh->committed.buffer.isValid()))
        || (sc && sc->pending.bufferAttached && sc->pending.buffer.isValid());
    const int mgrVersion = wl_resource_get_version(resource);
    if (mgrVersion < 2 && hasCommittedOrPendingBuffer) {
        wl_resource_post_error(resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER,
                               "xdg_toplevel already has a buffer attached or committed");
        return;
    }

    // Re-creating a decoration object before a commit retains the prior decoration mode per v2 spec.
    self->m_pendingClientSideReset.erase(tlId);

    wl_resource* decRes = wl_resource_create(client, &zxdg_toplevel_decoration_v1_interface, mgrVersion, id);
    if (!decRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<DecorationBinding>();
    binding->owner = self;
    binding->toplevel = tlId;
    DecorationBinding* raw = binding.get();
    self->m_bindings[decRes] = std::move(binding);
    self->m_toplevelToRes[tlId] = decRes;

    static constexpr struct zxdg_toplevel_decoration_v1_interface kDecIface = {
        .destroy = &decDestroy,
        .set_mode = &decSetMode,
        .unset_mode = &decUnsetMode,
    };
    wl_resource_set_implementation(decRes, &kDecIface, raw, [](wl_resource* r) {
        auto* b = static_cast<DecorationBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        XdgDecorationGlobal* owner = b->owner;
        const XdgToplevelId tid = b->toplevel;
        if (tid.isValid()) {
            auto it = owner->m_toplevelToRes.find(tid);
            if (it != owner->m_toplevelToRes.end() && it->second == r) {
                owner->m_toplevelToRes.erase(it);
            }
            if (owner->m_compositor) {
                if (wl_resource_get_version(r) >= 2) {
                    // In zxdg_toplevel_decoration_v1 v2, defer the client-side reset until the
                    // next surface commit unless a new decoration object is created first.
                    owner->m_pendingClientSideReset.insert(tid);
                } else if (const XdgToplevelHot* const tl = owner->m_compositor->xdgToplevels().hot(tid)) {
                    (void)owner->m_compositor->setViewServerDecorations(tl->view, false);
                }
            }
        }
        owner->m_bindings.erase(r);
    });

    self->applyConfiguredMode(decRes, *raw, /*sendToplevelConfigure=*/true);
}

void XdgDecorationGlobal::decDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void XdgDecorationGlobal::decSetMode(wl_client*, wl_resource* resource, std::uint32_t mode)
{
    auto* bind = static_cast<DecorationBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE && mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE) {
        wl_resource_post_error(resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_INVALID_MODE,
                               "invalid xdg_toplevel_decoration mode");
        return;
    }
    bind->requestedMode = mode;
    bind->owner->applyConfiguredMode(resource, *bind, /*sendToplevelConfigure=*/true);
}

void XdgDecorationGlobal::decUnsetMode(wl_client*, wl_resource* resource)
{
    auto* bind = static_cast<DecorationBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    bind->requestedMode = 0;
    bind->owner->applyConfiguredMode(resource, *bind, /*sendToplevelConfigure=*/true);
}

} // namespace Phosphor
