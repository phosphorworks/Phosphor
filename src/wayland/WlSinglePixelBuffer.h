// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of wp_single_pixel_buffer_manager_v1 (version 1).
 *
 * Creates 1x1 wl_buffer resources backed by premultiplied RGBA values rendered
 * via the SolidRect fast path with zero GPU texture allocation.
 */
class WlSinglePixelBufferGlobal
{
public:
    WlSinglePixelBufferGlobal() = default;
    ~WlSinglePixelBufferGlobal();

    WlSinglePixelBufferGlobal(const WlSinglePixelBufferGlobal&) = delete;
    WlSinglePixelBufferGlobal& operator=(const WlSinglePixelBufferGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();

private:
    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrCreateU32RgbaBuffer(wl_client* client, wl_resource* resource, std::uint32_t id, std::uint32_t r,
                                       std::uint32_t g, std::uint32_t b, std::uint32_t a);
    static void bufferDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
};

} // namespace Phosphor
