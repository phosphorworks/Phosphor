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
 * @brief Implements xdg_wm_dialog_v1 (v1) and xdg_dialog_v1 for dialog and
 *        modal hints on xdg_toplevel windows (workspace#6 Phase 6).
 */
class XdgDialogGlobal
{
public:
    XdgDialogGlobal() = default;
    ~XdgDialogGlobal();

    XdgDialogGlobal(const XdgDialogGlobal&) = delete;
    XdgDialogGlobal& operator=(const XdgDialogGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Clear tracking when a toplevel is destroyed before its xdg_dialog_v1 object.
    void onToplevelDestroyed(XdgToplevelId toplevel);

    static constexpr std::uint32_t Version = 1;

private:
    struct DialogBinding
    {
        XdgDialogGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        XdgToplevelId toplevel;
    };

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void getXdgDialog(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* toplevelResource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<DialogBinding>> m_dialogBindings;
    std::unordered_map<XdgToplevelId, wl_resource*> m_toplevelDialogs;
};

} // namespace Phosphor
