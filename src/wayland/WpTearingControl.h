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
 * @brief Server implementation of wp_tearing_control_manager_v1 / wp_tearing_control_v1 (version 1).
 *
 * Advertised only when the active backend supports asynchronous page flips
 * (workspace#6 line 163). Stores double-buffered per-surface presentation hints
 * (vsync vs async) applied on wl_surface.commit.
 */
class WpTearingControlGlobal
{
public:
    WpTearingControlGlobal() = default;
    ~WpTearingControlGlobal();

    WpTearingControlGlobal(const WpTearingControlGlobal&) = delete;
    WpTearingControlGlobal& operator=(const WpTearingControlGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    void onSurfaceDestroyed(SurfaceId surfaceId);

    [[nodiscard]] bool isPublished() const noexcept
    {
        return m_global != nullptr;
    }

private:
    struct TearingBinding
    {
        WpTearingControlGlobal* owner = nullptr;
        SurfaceId surface;
    };

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetTearingControl(wl_client* client, wl_resource* resource, std::uint32_t id,
                                     wl_resource* surfaceRes);

    static void ctrlSetPresentationHint(wl_client* client, wl_resource* resource, std::uint32_t hint);
    static void ctrlDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<TearingBinding>> m_bindings;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
};

} // namespace Phosphor
