// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XdgSystemBell.h>

#include <core/Compositor.h>

#include <wayland-server-core.h>

#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
#include "xdg-system-bell-v1-server-protocol.h"
#endif

#include <algorithm>
#include <cstddef>

namespace Phosphor {

XdgSystemBellGlobal::~XdgSystemBellGlobal()
{
    destroy();
    clearBindings();
}

bool XdgSystemBellGlobal::init(Compositor& compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!display) {
        return false;
    }
#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
    m_compositor = &compositor;
    m_global = wl_global_create(display, &xdg_system_bell_v1_interface, static_cast<int>(Version), this,
                                &XdgSystemBellGlobal::bind);
    if (!m_global) {
        m_compositor = nullptr;
        return false;
    }
    return true;
#else
    (void)compositor;
    return true;
#endif
}

void XdgSystemBellGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void XdgSystemBellGlobal::clearBindings()
{
    for (wl_resource* res : m_resources) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_resources.clear();
    for (ClientCooldown& slot : m_clientCooldowns) {
        if (slot.active) {
            wl_list_remove(&slot.destroyListener.link);
            slot = ClientCooldown{};
        }
    }
    m_lastGlobalRingNs = 0;
    m_hasLastGlobalRing = false;
    m_compositor = nullptr;
}

std::size_t XdgSystemBellGlobal::trackedClientCount() const noexcept
{
    std::size_t count = 0;
    for (const ClientCooldown& slot : m_clientCooldowns) {
        if (slot.active) {
            ++count;
        }
    }
    return count;
}

bool XdgSystemBellGlobal::handleRing(wl_client* client, wl_resource* surfaceResource)
{
#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
    if (!m_compositor || !m_global || !client) {
        return false;
    }

    SurfaceId surfaceId;
    if (surfaceResource) {
        if (wl_resource_get_client(surfaceResource) != client) {
            return false;
        }
        surfaceId = m_compositor->surfaceIdFromResource(surfaceResource);
        if (!surfaceId.isValid()) {
            return false;
        }
    }

    const std::uint64_t nowNs = m_compositor->currentMonotonicNs();

    ClientCooldown* clientSlot = nullptr;
    for (ClientCooldown& slot : m_clientCooldowns) {
        if (slot.active && slot.client == client) {
            clientSlot = &slot;
            break;
        }
    }

    if (clientSlot && clientSlot->hasAccepted && nowNs >= clientSlot->lastAcceptedNs
        && (nowNs - clientSlot->lastAcceptedNs) < kPerClientCooldownNs) {
        return false;
    }

    if (m_hasLastGlobalRing && nowNs >= m_lastGlobalRingNs && (nowNs - m_lastGlobalRingNs) < kGlobalCooldownNs) {
        return false;
    }

    if (!clientSlot) {
        ClientCooldown* freeSlot = nullptr;
        ClientCooldown* oldestSlot = nullptr;
        for (ClientCooldown& slot : m_clientCooldowns) {
            if (!slot.active) {
                freeSlot = &slot;
                break;
            }
            if (!oldestSlot || slot.lastAcceptedNs < oldestSlot->lastAcceptedNs) {
                oldestSlot = &slot;
            }
        }
        if (freeSlot) {
            clientSlot = freeSlot;
        } else if (oldestSlot) {
            wl_list_remove(&oldestSlot->destroyListener.link);
            *oldestSlot = ClientCooldown{};
            clientSlot = oldestSlot;
        }
        if (clientSlot) {
            clientSlot->client = client;
            clientSlot->active = true;
            clientSlot->destroyListener.notify = &XdgSystemBellGlobal::onClientDestroyed;
            wl_client_add_destroy_listener(client, &clientSlot->destroyListener);
        }
    }

    if (clientSlot) {
        clientSlot->lastAcceptedNs = nowNs;
        clientSlot->hasAccepted = true;
    }
    m_lastGlobalRingNs = nowNs;
    m_hasLastGlobalRing = true;

    m_compositor->handleSystemBell(surfaceId);
    return true;
#else
    (void)client;
    (void)surfaceResource;
    return false;
#endif
}

#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL

void XdgSystemBellGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgSystemBellGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* const res =
        wl_resource_create(client, &xdg_system_bell_v1_interface, static_cast<int>(std::min(version, Version)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct xdg_system_bell_v1_interface kImpl = {
        .destroy = &XdgSystemBellGlobal::bellDestroy,
        .ring = &XdgSystemBellGlobal::bellRing,
    };
    self->m_resources.push_back(res);
    wl_resource_set_implementation(res, &kImpl, self, [](wl_resource* r) {
        auto* owner = static_cast<XdgSystemBellGlobal*>(wl_resource_get_user_data(r));
        if (!owner) {
            return;
        }
        owner->m_resources.erase(std::remove(owner->m_resources.begin(), owner->m_resources.end(), r),
                                 owner->m_resources.end());
    });
}

void XdgSystemBellGlobal::bellDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void XdgSystemBellGlobal::bellRing(wl_client* client, wl_resource* resource, wl_resource* surfaceResource)
{
    auto* self = static_cast<XdgSystemBellGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    (void)self->handleRing(client, surfaceResource);
}

void XdgSystemBellGlobal::onClientDestroyed(wl_listener* listener, void* /*data*/)
{
    auto* slot = reinterpret_cast<ClientCooldown*>(reinterpret_cast<char*>(listener)
                                                   - offsetof(ClientCooldown, destroyListener));
    wl_list_remove(&slot->destroyListener.link);
    *slot = ClientCooldown{};
}

#endif // PHOSPHOR_HAVE_XDG_SYSTEM_BELL

} // namespace Phosphor
