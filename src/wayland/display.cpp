// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/Display.h>

#include <cstddef>
#include <utility>

namespace Phosphor {

Display::~Display()
{
    destroy();
}

bool Display::create()
{
    if (m_display) {
        return true;
    }
    m_display = wl_display_create();
    if (!m_display) {
        return false;
    }
    m_clientCreated.display = this;
    m_clientCreated.listener.notify = &Display::handleClientCreated;
    wl_display_add_client_created_listener(m_display, &m_clientCreated.listener);
    m_clientListenerRegistered = true;
    return true;
}

bool Display::openSocket(std::string_view preferredName)
{
    if (!m_display) {
        return false;
    }
    if (!preferredName.empty()) {
        std::string name(preferredName);
        if (wl_display_add_socket(m_display, name.c_str()) != 0) {
            return false;
        }
        m_socketName = std::move(name);
        return true;
    }
    const char* autoName = wl_display_add_socket_auto(m_display);
    if (!autoName) {
        return false;
    }
    m_socketName = autoName;
    return true;
}

void Display::destroy()
{
    if (!m_display || m_destroying) {
        return;
    }
    struct DestroyGuard
    {
        Display& self;
        ~DestroyGuard()
        {
            self.m_flushingClients = false;
            self.m_flushPending = false;
            self.m_destroying = false;
        }
    };
    m_destroying = true;
    m_flushPending = false;
    const DestroyGuard guard{*this};
    if (m_clientListenerRegistered) {
        wl_list_remove(&m_clientCreated.listener.link);
        m_clientListenerRegistered = false;
    }
    // Destroy clients before tearing down wl_display so client destroy listeners
    // clean up cleanly while Display is still alive.
    wl_display_destroy_clients(m_display);
    wl_display_destroy(m_display);
    m_display = nullptr;
    m_socketName.clear();
    m_clients.clear();
    m_destroyNodes.clear();
}

void Display::dispatchPending(int timeoutMs)
{
    if (!m_display || m_destroying || m_flushingClients) {
        return;
    }
    wl_event_loop_dispatch(wl_display_get_event_loop(m_display), timeoutMs);
    flushClients();
}

void Display::flushClients()
{
    if (!m_display || m_destroying) {
        return;
    }
    // wl_display_flush_clients() iterates display->client_list with
    // wl_list_for_each_safe(), which cannot survive a nested flush destroying
    // the next client in the list. Record a pending pass and drain it once the
    // outer flush returns.
    if (m_flushingClients) {
        m_flushPending = true;
        return;
    }
    struct FlushGuard
    {
        Display& self;
        ~FlushGuard()
        {
            self.m_flushingClients = false;
            self.m_flushPending = false;
        }
    };
    m_flushingClients = true;
    const FlushGuard guard{*this};
    do {
        m_flushPending = false;
        wl_display_flush_clients(m_display);
    } while (m_flushPending && m_display && !m_destroying);
}

ClientId Display::trackClient(wl_client* client)
{
    if (!client) {
        return {};
    }
    if (const ClientId existing = findClient(client); existing.isValid()) {
        return existing;
    }
    ClientHot hot;
    hot.wlClient = client;
    wl_client_get_credentials(client, &hot.pid, &hot.uid, &hot.gid);

    ClientCold cold;
    cold.display = this;
    const ClientId id = m_clients.emplace(hot, cold);
    if (ClientCold* c = m_clients.cold(id)) {
        c->id = id;
    }
    return id;
}

ClientId Display::findClient(wl_client* client) const noexcept
{
    const auto& hotTable = m_clients.hotTable();
    const auto& ids = m_clients.ids();
    for (std::size_t i = 0; i < hotTable.size(); ++i) {
        if (hotTable[i].wlClient == client) {
            return ids[i];
        }
    }
    return {};
}

void Display::handleClientCreated(wl_listener* listener, void* data)
{
    auto* created =
        reinterpret_cast<ClientCreatedNode*>(reinterpret_cast<char*>(listener) - offsetof(ClientCreatedNode, listener));
    Display* const self = created->display;
    if (!self) {
        return;
    }
    auto* client = static_cast<wl_client*>(data);
    const ClientId id = self->trackClient(client);
    auto node = std::make_unique<ClientDestroyNode>();
    node->display = self;
    node->id = id;
    node->listener.notify = &Display::handleClientDestroyed;
    wl_client_add_destroy_listener(client, &node->listener);
    self->m_destroyNodes.emplace(id, std::move(node));
}

void Display::handleClientDestroyed(wl_listener* listener, void* /*data*/)
{
    auto* node =
        reinterpret_cast<ClientDestroyNode*>(reinterpret_cast<char*>(listener) - offsetof(ClientDestroyNode, listener));
    wl_list_remove(&node->listener.link);
    Display* const disp = node->display;
    const ClientId id = node->id;
    if (disp) {
        disp->m_clients.erase(id);
        disp->m_destroyNodes.erase(id);
    }
}

} // namespace Phosphor
