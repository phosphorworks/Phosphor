// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of zxdg_decoration_manager_v1 / zxdg_toplevel_decoration_v1 (up to version 2).
 *
 * Negotiates server-side vs client-side decorations according to Compositor::decorationMode().
 */
class XdgDecorationGlobal
{
public:
    XdgDecorationGlobal() = default;
    ~XdgDecorationGlobal();

    XdgDecorationGlobal(const XdgDecorationGlobal&) = delete;
    XdgDecorationGlobal& operator=(const XdgDecorationGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Re-evaluate and send configure to all active decoration bindings after policy changes.
    void reconfigureAll();

    /// Called when client explicitly sends xdg_toplevel.destroy. Posts ORPHANED if decoration is still alive.
    void onToplevelClientDestroyed(XdgToplevelId toplevelId);

    /// Called during compositor teardown or client disconnect to detach silently.
    void onToplevelDestroyed(XdgToplevelId toplevelId);

    /// Called on wl_surface.commit to complete deferred decoration resets after a v2 destroy.
    void onSurfaceCommitted(SurfaceId surfaceId);

private:
    struct DecorationBinding
    {
        XdgDecorationGlobal* owner = nullptr;
        XdgToplevelId toplevel;
        std::uint32_t requestedMode = 0;
        std::uint32_t lastConfiguredMode = 0;
    };

    [[nodiscard]] std::uint32_t resolveConfiguredMode(std::uint32_t requestedMode) const noexcept;
    void applyConfiguredMode(wl_resource* resource, DecorationBinding& binding, bool sendToplevelConfigure,
                             bool onlyIfChanged = false);

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetToplevelDecoration(wl_client* client, wl_resource* resource, std::uint32_t id,
                                         wl_resource* toplevelRes);

    static void decDestroy(wl_client* client, wl_resource* resource);
    static void decSetMode(wl_client* client, wl_resource* resource, std::uint32_t mode);
    static void decUnsetMode(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<DecorationBinding>> m_bindings;
    std::unordered_map<XdgToplevelId, wl_resource*> m_toplevelToRes;
    std::unordered_set<XdgToplevelId> m_pendingClientSideReset;
};

} // namespace Phosphor
