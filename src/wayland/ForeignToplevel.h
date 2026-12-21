// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements ext_foreign_toplevel_list_v1 (v1) and
 *        zwlr_foreign_toplevel_manager_v1 (v3, privileged).
 *
 * Exposes mapped XdgToplevel views (title, app_id, identifier, output
 * membership, state, parent) and dispatches privileged control requests
 * (activate, close, maximize, minimize, fullscreen, set_rectangle).
 */
class ForeignToplevelGlobal
{
public:
    ForeignToplevelGlobal() = default;
    ~ForeignToplevelGlobal();

    ForeignToplevelGlobal(const ForeignToplevelGlobal&) = delete;
    ForeignToplevelGlobal& operator=(const ForeignToplevelGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept
    {
        return global != nullptr && global == m_wlrGlobal;
    }

    void onViewMapped(ViewId viewId);
    void onViewUpdated(ViewId viewId);
    void onViewClosed(ViewId viewId);
    void onViewDestroyed(ViewId viewId);
    void onOutputsChanged();
    void onWlOutputResourceDestroyed(wl_resource* outputRes);
    [[nodiscard]] ViewId viewIdFromExtHandle(wl_resource* handleRes) const noexcept;
    [[nodiscard]] std::string_view identifierForView(ViewId viewId) const noexcept;
    [[nodiscard]] ViewId viewIdFromIdentifier(std::string_view identifier) const noexcept;

    static constexpr std::uint32_t ExtVersion = 1;
    static constexpr std::uint32_t WlrVersion = 3;
    static constexpr std::size_t kMaxProtocolIdentifierBytes = 32;

private:
    struct ExtListBinding
    {
        ForeignToplevelGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        bool stopped = false;
        std::unordered_map<ViewId, wl_resource*> handlesByView;
    };

    struct ExtHandleBinding
    {
        ForeignToplevelGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_resource* listResource = nullptr;
        ViewId view;
        bool closed = false;
    };

    struct WlrManagerBinding
    {
        ForeignToplevelGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        bool stopped = false;
        std::unordered_map<ViewId, wl_resource*> handlesByView;
    };

    struct WlrHandleBinding
    {
        ForeignToplevelGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_resource* managerResource = nullptr;
        ViewId view;
        bool closed = false;
        std::vector<wl_resource*> enteredOutputs;
    };

    [[nodiscard]] static bool isValidProtocolIdentifier(std::string_view candidate) noexcept;
    [[nodiscard]] bool isIdentifierInUse(std::string_view candidate) const noexcept;
    [[nodiscard]] const std::string& ensureIdentifierForView(ViewId viewId);

    void sendExtHandleCreateAndUpdate(ExtListBinding& list, ViewId viewId);
    void sendExtHandleUpdate(wl_resource* handleRes, ViewId viewId, bool isInitial);
    void sendWlrHandleCreateAndUpdate(WlrManagerBinding& mgr, ViewId viewId);
    void sendWlrHandleUpdate(WlrManagerBinding& mgr, WlrHandleBinding& hb, bool isInitial);

    static void bindExt(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void extListStop(wl_client* client, wl_resource* resource);
    static void extListDestroy(wl_client* client, wl_resource* resource);
    static void extHandleDestroy(wl_client* client, wl_resource* resource);

    static void bindWlr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void wlrManagerStop(wl_client* client, wl_resource* resource);
    static void wlrHandleSetMaximized(wl_client* client, wl_resource* resource);
    static void wlrHandleUnsetMaximized(wl_client* client, wl_resource* resource);
    static void wlrHandleSetMinimized(wl_client* client, wl_resource* resource);
    static void wlrHandleUnsetMinimized(wl_client* client, wl_resource* resource);
    static void wlrHandleActivate(wl_client* client, wl_resource* resource, wl_resource* seatRes);
    static void wlrHandleClose(wl_client* client, wl_resource* resource);
    static void wlrHandleSetRectangle(wl_client* client, wl_resource* resource, wl_resource* surfaceRes, std::int32_t x,
                                      std::int32_t y, std::int32_t width, std::int32_t height);
    static void wlrHandleDestroy(wl_client* client, wl_resource* resource);
    static void wlrHandleSetFullscreen(wl_client* client, wl_resource* resource, wl_resource* outputRes);
    static void wlrHandleUnsetFullscreen(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_extGlobal = nullptr;
    wl_global* m_wlrGlobal = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<ExtListBinding>> m_extLists;
    std::unordered_map<wl_resource*, std::unique_ptr<ExtHandleBinding>> m_extHandles;
    std::unordered_map<wl_resource*, std::unique_ptr<WlrManagerBinding>> m_wlrManagers;
    std::unordered_map<wl_resource*, std::unique_ptr<WlrHandleBinding>> m_wlrHandles;
    std::unordered_map<ViewId, std::string> m_activeIdentifiers;
    std::unordered_map<ViewId, std::vector<std::string>> m_retiredStableIds;
    std::uint64_t m_nextIdentifier = 0;
};

} // namespace Phosphor
