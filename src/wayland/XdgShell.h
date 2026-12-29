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
 * @brief Implements xdg_wm_base (up to v7), xdg_positioner (up to v7), xdg_surface (up to v7),
 *        xdg_toplevel (up to v7), and xdg_popup (up to v7).
 *
 * Owns all protocol resource bindings as member maps (destroyed after
 * Display::destroy so resource destructors remain valid during shutdown).
 */
class XdgShellGlobal
{
public:
    XdgShellGlobal() = default;
    ~XdgShellGlobal();

    XdgShellGlobal(const XdgShellGlobal&) = delete;
    XdgShellGlobal& operator=(const XdgShellGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Send an xdg_toplevel.configure + xdg_surface.configure pair and return the serial. It sends nothing and returns
    /// 0 while a null buffer of the client waits in the queue.
    std::uint32_t sendToplevelConfigure(XdgToplevelId toplevelId, std::int32_t width, std::int32_t height);
    /// Send a configure that changes the states only. While the client has a resize pending, it
    /// repeats the size of the last configure, because the view geometry still holds the old size.
    /// Otherwise it sends the size that the client committed. It sends nothing before the first configure.
    std::uint32_t sendToplevelStateConfigure(XdgToplevelId toplevelId);
    /// True when a configure of the toplevel carries the tiled states: the view is tiled, not maximized or
    /// fullscreen, and the client bound a version that has them.
    [[nodiscard]] bool wantsTiledStates(XdgToplevelId toplevelId) const;

    /// Send an xdg_popup.configure + xdg_surface.configure pair and return the serial.
    std::uint32_t sendPopupConfigure(XdgPopupId popupId, std::int32_t x, std::int32_t y, std::int32_t width,
                                     std::int32_t height);

    /// Send xdg_toplevel.close.
    void sendToplevelClose(XdgToplevelId toplevelId);

    /// Send xdg_popup.popup_done when a popup is dismissed (e.g. parent destroyed).
    void sendPopupDone(XdgPopupId popupId);

    /// Resolve an xdg_toplevel wl_resource* back to its generational XdgToplevelId.
    [[nodiscard]] XdgToplevelId toplevelIdFromResource(wl_resource* resource) const noexcept;

    /// Resolve an xdg_popup wl_resource* back to its generational XdgPopupId.
    [[nodiscard]] XdgPopupId popupIdFromResource(wl_resource* resource) const noexcept;

    /// Post an xdg_wm_base protocol error for the wm_base that created an xdg_surface,
    /// falling back to XDG_SURFACE_ERROR_NOT_CONSTRUCTED on the xdg_surface if wm_base is gone.
    void postWmBaseError(XdgSurfaceId xdgSurfaceId, std::uint32_t errorCode, const char* message) const;

    static constexpr std::uint32_t Version = 7;

private:
    struct WmBaseBinding
    {
        XdgShellGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        wl_resource* resource = nullptr;
        std::uint32_t liveSurfaceCount = 0;
    };

    template<typename IdType>
    struct ResourceBinding
    {
        XdgShellGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        WmBaseBinding* wmBase = nullptr;
        IdType id;
    };

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void wmBaseDestroy(wl_client* client, wl_resource* resource);
    static void wmBaseCreatePositioner(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void wmBaseGetXdgSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                    wl_resource* surfaceResource);
    static void xdgSurfaceGetToplevel(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void xdgSurfaceGetPopup(wl_client* client, wl_resource* resource, std::uint32_t id,
                                   wl_resource* parentResource, wl_resource* positionerResource);
    static void popupReposition(wl_client* client, wl_resource* resource, wl_resource* positionerResource,
                                std::uint32_t token);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<WmBaseBinding>> m_wmBaseBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<ResourceBinding<XdgPositionerId>>> m_positionerBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<ResourceBinding<XdgSurfaceId>>> m_surfaceBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<ResourceBinding<XdgToplevelId>>> m_toplevelBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<ResourceBinding<XdgPopupId>>> m_popupBindings;
};

} // namespace Phosphor
