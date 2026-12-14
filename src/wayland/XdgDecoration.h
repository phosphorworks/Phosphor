// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <cstdint>
#include <memory>
#include <unordered_map>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of zxdg_decoration_manager_v1 / zxdg_toplevel_decoration_v1 (version 1).
 *
 * Advertises client-side decorations by default so clients decorate themselves
 * without waiting indefinitely for negotiation.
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

    /// Called when client explicitly sends xdg_toplevel.destroy. Posts ORPHANED if decoration is still alive.
    void onToplevelClientDestroyed(XdgToplevelId toplevelId);

    /// Called during compositor teardown or client disconnect to detach silently.
    void onToplevelDestroyed(XdgToplevelId toplevelId);

private:
    struct DecorationBinding
    {
        XdgDecorationGlobal* owner = nullptr;
        XdgToplevelId toplevel;
    };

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
};

} // namespace Phosphor
