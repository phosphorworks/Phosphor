// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/ColorState.h>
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
 * @brief Server implementation of wp_color_representation_manager_v1 (version 1).
 *
 * Manages per-surface double-buffered alpha mode, YUV/RGB matrix coefficients,
 * quantization range, and 4:2:0 chroma sample siting.
 */
class WpColorRepresentationGlobal
{
public:
    WpColorRepresentationGlobal() = default;
    ~WpColorRepresentationGlobal();

    WpColorRepresentationGlobal(const WpColorRepresentationGlobal&) = delete;
    WpColorRepresentationGlobal& operator=(const WpColorRepresentationGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    void onSurfaceDestroyed(SurfaceId surfaceId);

    /// Post a wp_color_representation_surface_v1::pixel_format error on @p surfaceId's
    /// active protocol object when the committed pixel format conflicts with set metadata.
    /// Returns true if an error was posted.
    bool postPixelFormatError(SurfaceId surfaceId, const char* message);

    [[nodiscard]] bool isPublished() const noexcept
    {
        return m_global != nullptr;
    }

private:
    struct SurfaceBinding
    {
        WpColorRepresentationGlobal* owner = nullptr;
        SurfaceId surface;
        ColorRepresentationState pending{};
    };

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetSurface(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes);

    static void surfDestroy(wl_client* client, wl_resource* resource);
    static void surfSetAlphaMode(wl_client* client, wl_resource* resource, std::uint32_t alphaMode);
    static void surfSetCoefficientsAndRange(wl_client* client, wl_resource* resource, std::uint32_t coefficients,
                                            std::uint32_t range);
    static void surfSetChromaLocation(wl_client* client, wl_resource* resource, std::uint32_t chromaLocation);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<SurfaceBinding>> m_surfaces;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
};

} // namespace Phosphor
