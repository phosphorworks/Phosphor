// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/SlotMap.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Phosphor {

struct ClientHot
{
    wl_client* wlClient = nullptr;
    pid_t pid = 0;
    uid_t uid = 0;
    gid_t gid = 0;
    bool sandboxed = false;
    /// The client was here when explicit synchronization went off.
    bool keepsExplicitSync = false;
};

struct ClientCold
{
    class Display* display = nullptr;
    ClientId id;
    std::string sandboxEngine;
    std::string sandboxAppId;
    std::string sandboxInstanceId;
};

/**
 * @brief Owns the Wayland server wl_display, listening socket, and connected
 *        client SlotMap.
 *
 * Non-QObject core class: the Qt boundary integrates wl_event_loop_get_fd()
 * with QSocketNotifier so all protocol dispatch runs on the single main thread.
 */
class Display
{
public:
    Display() = default;
    ~Display();

    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    [[nodiscard]] bool create();
    [[nodiscard]] bool openSocket(std::string_view preferredName = {});
    void destroy();

    [[nodiscard]] wl_display* wlDisplay() const noexcept
    {
        return m_display;
    }

    [[nodiscard]] wl_event_loop* eventLoop() const noexcept
    {
        return m_display ? wl_display_get_event_loop(m_display) : nullptr;
    }

    [[nodiscard]] int eventLoopFd() const noexcept
    {
        wl_event_loop* loop = eventLoop();
        return loop ? wl_event_loop_get_fd(loop) : -1;
    }

    [[nodiscard]] const std::string& socketName() const noexcept
    {
        return m_socketName;
    }

    void dispatchPending(int timeoutMs = 0);
    void flushClients();

    [[nodiscard]] std::uint32_t nextSerial() noexcept
    {
        if (!m_display) {
            return 0;
        }
        std::uint32_t serial = wl_display_next_serial(m_display);
        if (serial == 0) {
            serial = wl_display_next_serial(m_display);
        }
        return serial;
    }

    [[nodiscard]] ClientId trackClient(wl_client* client);
    [[nodiscard]] ClientId findClient(wl_client* client) const noexcept;
    void setClientSandboxed(wl_client* client, bool sandboxed) noexcept
    {
        if (ClientHot* ch = m_clients.hot(findClient(client))) {
            ch->sandboxed = sandboxed;
        }
    }
    void setClientSandboxMetadata(wl_client* client, std::string engine, std::string appId, std::string instanceId)
    {
        const ClientId cid = findClient(client);
        if (ClientHot* ch = m_clients.hot(cid)) {
            ch->sandboxed = true;
        }
        if (ClientCold* cc = m_clients.cold(cid)) {
            cc->sandboxEngine = std::move(engine);
            cc->sandboxAppId = std::move(appId);
            cc->sandboxInstanceId = std::move(instanceId);
        }
    }
    [[nodiscard]] const ClientCold* clientCold(wl_client* client) const noexcept
    {
        return m_clients.cold(findClient(client));
    }
    [[nodiscard]] bool isClientSandboxed(wl_client* client) const noexcept
    {
        const ClientHot* ch = m_clients.hot(findClient(client));
        return ch != nullptr && ch->sandboxed;
    }
    /// The clients of now keep the explicit synchronization that the registry announced to them.
    void keepExplicitSyncOfClients() noexcept
    {
        for (const ClientId id : m_clients.ids()) {
            if (ClientHot* const ch = m_clients.hot(id)) {
                ch->keepsExplicitSync = true;
            }
        }
    }
    [[nodiscard]] bool keepsExplicitSync(wl_client* client) const noexcept
    {
        const ClientHot* const ch = m_clients.hot(findClient(client));
        return ch != nullptr && ch->keepsExplicitSync;
    }
    [[nodiscard]] std::size_t clientCount() const noexcept
    {
        return m_clients.size();
    }

private:
    struct ClientCreatedNode
    {
        wl_listener listener{};
        Display* display = nullptr;
    };

    struct ClientDestroyNode
    {
        wl_listener listener{};
        Display* display = nullptr;
        ClientId id;
    };

    static void handleClientCreated(wl_listener* listener, void* data);
    static void handleClientDestroyed(wl_listener* listener, void* data);

    wl_display* m_display = nullptr;
    ClientCreatedNode m_clientCreated{};
    bool m_clientListenerRegistered = false;
    bool m_flushingClients = false;
    bool m_flushPending = false;
    bool m_destroying = false;
    std::string m_socketName;
    SlotMap<ClientId, ClientHot, ClientCold> m_clients;
    std::unordered_map<ClientId, std::unique_ptr<ClientDestroyNode>> m_destroyNodes;
};

} // namespace Phosphor
