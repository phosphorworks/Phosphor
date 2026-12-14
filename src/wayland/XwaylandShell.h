// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <unordered_map>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements xwayland_shell_v1 (v1) for race-free X11 window to
 *        wl_surface association via monotonic 64-bit serials.
 *
 * The global is exposed only to the active Xwayland wl_client (plus optional
 * test-mode override for protocol unit tests).
 */
class XwaylandShellGlobal
{
public:
    static constexpr std::uint32_t Version = 1;

    XwaylandShellGlobal() = default;
    ~XwaylandShellGlobal();

    XwaylandShellGlobal(const XwaylandShellGlobal&) = delete;
    XwaylandShellGlobal& operator=(const XwaylandShellGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    void setAllowedClient(wl_client* client) noexcept
    {
        m_allowedClient = client;
    }

    [[nodiscard]] wl_client* allowedClient() const noexcept
    {
        return m_allowedClient;
    }

    [[nodiscard]] bool isGlobal(const wl_global* global) const noexcept
    {
        return global != nullptr && global == m_global;
    }

    [[nodiscard]] bool isClientAllowed(const wl_client* client) const noexcept;

    /// Post xwayland_surface_v1::already_associated protocol error on @p surfaceId if bound.
    [[nodiscard]] bool postAlreadyAssociatedError(SurfaceId surfaceId);

    /// Clean up tracking when @p surfaceId is destroyed.
    void onSurfaceDestroyed(SurfaceId surfaceId);

private:
    struct SurfaceBinding
    {
        XwaylandShellGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        SurfaceId surface;
    };

    static void bindGlobal(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void shellDestroy(wl_client* client, wl_resource* resource);
    static void shellGetXwaylandSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                        wl_resource* surfaceRes);
    static void surfaceSetSerial(wl_client* client, wl_resource* resource, std::uint32_t serialLo,
                                 std::uint32_t serialHi);
    static void surfaceDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    wl_client* m_allowedClient = nullptr;
    std::unordered_map<SurfaceId, std::unique_ptr<SurfaceBinding>> m_surfaceBindings;
};

} // namespace Phosphor
