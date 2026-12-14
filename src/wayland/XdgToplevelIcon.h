// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/SurfaceState.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <unordered_map>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements xdg_toplevel_icon_manager_v1 (v1) and xdg_toplevel_icon_v1
 *        for client-provided toplevel icons (workspace#6 Phase 6).
 */
class XdgToplevelIconGlobal
{
public:
    XdgToplevelIconGlobal() = default;
    ~XdgToplevelIconGlobal();

    XdgToplevelIconGlobal(const XdgToplevelIconGlobal&) = delete;
    XdgToplevelIconGlobal& operator=(const XdgToplevelIconGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Post XDG_TOPLEVEL_ICON_V1_ERROR_NO_BUFFER on any live icon referencing @p buffer.
    void onBufferDestroyed(BufferId buffer);

    static constexpr std::uint32_t Version = 1;

private:
    struct IconBinding
    {
        XdgToplevelIconGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        wl_resource* resource = nullptr;
        ToplevelIconData data;
        bool immutable = false;
    };

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void createIcon(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void setIcon(wl_client* client, wl_resource* resource, wl_resource* toplevelResource,
                        wl_resource* iconResource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<IconBinding>> m_iconBindings;
};

} // namespace Phosphor
