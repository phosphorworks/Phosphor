// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <wayland-server-core.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Implements xdg_system_bell_v1 (v1) for client system bell requests
 *        with bounded per-client and global monotonic rate limiting
 *        (workspace#188).
 */
class XdgSystemBellGlobal
{
public:
    XdgSystemBellGlobal() = default;
    ~XdgSystemBellGlobal();

    XdgSystemBellGlobal(const XdgSystemBellGlobal&) = delete;
    XdgSystemBellGlobal& operator=(const XdgSystemBellGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isActive() const noexcept
    {
#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
        return m_global != nullptr;
#else
        return false;
#endif
    }

    /// Validate @p surfaceResource, apply monotonic rate limiting, and forward to Compositor.
    [[nodiscard]] bool handleRing(wl_client* client, wl_resource* surfaceResource);

    /// Number of clients currently tracked in the bounded cooldown table.
    [[nodiscard]] std::size_t trackedClientCount() const noexcept;

    static constexpr std::uint32_t Version = 1;
    static constexpr std::uint64_t kPerClientCooldownNs = 100'000'000ULL;
    static constexpr std::uint64_t kGlobalCooldownNs = 50'000'000ULL;
    static constexpr std::size_t kMaxTrackedClients = 128;

private:
    struct ClientCooldown
    {
        wl_listener destroyListener{};
        wl_client* client = nullptr;
        std::uint64_t lastAcceptedNs = 0;
        bool hasAccepted = false;
        bool active = false;
    };

#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bellDestroy(wl_client* client, wl_resource* resource);
    static void bellRing(wl_client* client, wl_resource* resource, wl_resource* surfaceResource);
    static void onClientDestroyed(wl_listener* listener, void* data);
#endif

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::vector<wl_resource*> m_resources;
    std::array<ClientCooldown, kMaxTrackedClients> m_clientCooldowns{};
    std::uint64_t m_lastGlobalRingNs = 0;
    bool m_hasLastGlobalRing = false;
};

} // namespace Phosphor
