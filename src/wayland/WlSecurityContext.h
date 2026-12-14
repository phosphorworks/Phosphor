// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct wl_client;
struct wl_display;
struct wl_event_source;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of wp_security_context_manager_v1 / wp_security_context_v1 (version 1).
 *
 * Accepts connections on listen_fd and marks every resulting wl_client as
 * sandboxed so Compositor::filterGlobal denies privileged protocols and
 * nested security contexts. Committed contexts outlive their creator client
 * until close_fd hangs up or the compositor shuts down.
 */
class WlSecurityContextGlobal
{
public:
    WlSecurityContextGlobal() = default;
    ~WlSecurityContextGlobal();

    WlSecurityContextGlobal(const WlSecurityContextGlobal&) = delete;
    WlSecurityContextGlobal& operator=(const WlSecurityContextGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept
    {
        return m_global != nullptr && global == m_global;
    }

    [[nodiscard]] std::size_t activeListenerCount() const noexcept
    {
        return m_activeListeners.size();
    }

private:
    struct PendingContext
    {
        WlSecurityContextGlobal* owner = nullptr;
        int listenFd = -1;
        int closeFd = -1;
        std::string sandboxEngine;
        std::string appId;
        std::string instanceId;
        bool hasSandboxEngine = false;
        bool hasAppId = false;
        bool hasInstanceId = false;
        bool committed = false;

        ~PendingContext();
    };

    struct ActiveListener
    {
        WlSecurityContextGlobal* owner = nullptr;
        int listenFd = -1;
        int closeFd = -1;
        wl_event_source* listenSource = nullptr;
        wl_event_source* closeSource = nullptr;
        std::string sandboxEngine;
        std::string appId;
        std::string instanceId;

        ~ActiveListener();
    };

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrCreateListener(wl_client* client, wl_resource* resource, std::uint32_t id, int listenFd,
                                  int closeFd);

    static void ctxDestroy(wl_client* client, wl_resource* resource);
    static void ctxSetSandboxEngine(wl_client* client, wl_resource* resource, const char* name);
    static void ctxSetAppId(wl_client* client, wl_resource* resource, const char* appId);
    static void ctxSetInstanceId(wl_client* client, wl_resource* resource, const char* instanceId);
    static void ctxCommit(wl_client* client, wl_resource* resource);

    static int onListenReadable(int fd, std::uint32_t mask, void* data);
    static int onCloseHangup(int fd, std::uint32_t mask, void* data);
    void removeActiveListener(ActiveListener* listener);

    Compositor* m_compositor = nullptr;
    wl_display* m_display = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<PendingContext>> m_pendingBindings;
    std::vector<std::unique_ptr<ActiveListener>> m_activeListeners;
};

} // namespace Phosphor
