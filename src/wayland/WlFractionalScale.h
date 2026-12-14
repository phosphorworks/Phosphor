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
 * @brief Server implementation of wp_fractional_scale_manager_v1 / wp_fractional_scale_v1 (version 1).
 */
class WlFractionalScaleGlobal
{
public:
    WlFractionalScaleGlobal() = default;
    ~WlFractionalScaleGlobal();

    WlFractionalScaleGlobal(const WlFractionalScaleGlobal&) = delete;
    WlFractionalScaleGlobal& operator=(const WlFractionalScaleGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    void onSurfaceDestroyed(SurfaceId surfaceId);

    /// Send preferred_scale (in 1/120th units) if the surface has a fractional scale object and scale changed.
    void sendPreferredScale(SurfaceId surfaceId, double fractionalScale);

    [[nodiscard]] static std::uint32_t scaleToWire120(double fractionalScale) noexcept;

private:
    struct FractionalScaleBinding
    {
        WlFractionalScaleGlobal* owner = nullptr;
        SurfaceId surface;
    };

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetFractionalScale(wl_client* client, wl_resource* resource, std::uint32_t id,
                                      wl_resource* surfaceRes);
    static void fsDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<FractionalScaleBinding>> m_bindings;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
};

} // namespace Phosphor
