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
 * @brief Server implementation of zwlr_layer_shell_v1 (up to version 5) and zwlr_layer_surface_v1.
 *
 * Enforces sandbox privilege policy on the OVERLAY layer (workspace#6),
 * computes anchored geometry and per-output exclusive insets, and supports
 * xdg_popup parenting via zwlr_layer_surface_v1.get_popup.
 */
class WlrLayerShellGlobal
{
public:
    WlrLayerShellGlobal() = default;
    ~WlrLayerShellGlobal();

    WlrLayerShellGlobal(const WlrLayerShellGlobal&) = delete;
    WlrLayerShellGlobal& operator=(const WlrLayerShellGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Send zwlr_layer_surface_v1.configure and return its serial. It sends nothing and returns 0 while a null buffer
    /// of the client waits in the queue.
    std::uint32_t sendConfigure(LayerSurfaceId layerId, std::uint32_t width, std::uint32_t height);

    /// Send zwlr_layer_surface_v1.closed (for example when the bound output is removed).
    void sendClosed(LayerSurfaceId layerId);

    static constexpr std::uint32_t Version = 5;

private:
    struct LayerSurfaceBinding
    {
        WlrLayerShellGlobal* owner = nullptr;
        LayerSurfaceId id;
    };

    static void bindShell(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void shellGetLayerSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                     wl_resource* surfaceRes, wl_resource* outputRes, std::uint32_t layer,
                                     const char* namespaceName);
    static void shellDestroy(wl_client* client, wl_resource* resource);

    static void lsSetSize(wl_client* client, wl_resource* resource, std::uint32_t width, std::uint32_t height);
    static void lsSetAnchor(wl_client* client, wl_resource* resource, std::uint32_t anchor);
    static void lsSetExclusiveZone(wl_client* client, wl_resource* resource, std::int32_t zone);
    static void lsSetMargin(wl_client* client, wl_resource* resource, std::int32_t top, std::int32_t right,
                            std::int32_t bottom, std::int32_t left);
    static void lsSetKeyboardInteractivity(wl_client* client, wl_resource* resource, std::uint32_t mode);
    static void lsGetPopup(wl_client* client, wl_resource* resource, wl_resource* popupRes);
    static void lsAckConfigure(wl_client* client, wl_resource* resource, std::uint32_t serial);
    static void lsDestroy(wl_client* client, wl_resource* resource);
    static void lsSetLayer(wl_client* client, wl_resource* resource, std::uint32_t layer);
    static void lsSetExclusiveEdge(wl_client* client, wl_resource* resource, std::uint32_t edge);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<LayerSurfaceBinding>> m_bindings;
};

} // namespace Phosphor
