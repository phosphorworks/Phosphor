// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlSinglePixelBuffer.h>

#include <core/Compositor.h>

#include "single-pixel-buffer-v1-server-protocol.h"
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include <algorithm>
#include <limits>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxSinglePixelVersion = 1;

} // namespace

WlSinglePixelBufferGlobal::~WlSinglePixelBufferGlobal()
{
    destroy();
}

bool WlSinglePixelBufferGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_global = wl_global_create(display, &wp_single_pixel_buffer_manager_v1_interface, kMaxSinglePixelVersion, this,
                                &bindManager);
    return m_global != nullptr;
}

void WlSinglePixelBufferGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void WlSinglePixelBufferGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlSinglePixelBufferGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_single_pixel_buffer_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxSinglePixelVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_single_pixel_buffer_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .create_u32_rgba_buffer = &mgrCreateU32RgbaBuffer,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlSinglePixelBufferGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSinglePixelBufferGlobal::mgrCreateU32RgbaBuffer(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                       std::uint32_t r, std::uint32_t g, std::uint32_t b,
                                                       std::uint32_t a)
{
    auto* self = static_cast<WlSinglePixelBufferGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }

    wl_resource* bufRes = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!bufRes) {
        wl_client_post_no_memory(client);
        return;
    }

    static constexpr struct wl_buffer_interface kBufIface = {
        .destroy = &bufferDestroy,
    };
    wl_resource_set_implementation(bufRes, &kBufIface, nullptr, nullptr);

    constexpr double kInvMax = 1.0 / static_cast<double>(std::numeric_limits<std::uint32_t>::max());
    BufferHot hot;
    hot.width = 1;
    hot.height = 1;
    hot.isSinglePixel = true;
    hot.singlePixelRgba = {
        static_cast<float>(static_cast<double>(r) * kInvMax),
        static_cast<float>(static_cast<double>(g) * kInvMax),
        static_cast<float>(static_cast<double>(b) * kInvMax),
        static_cast<float>(static_cast<double>(a) * kInvMax),
    };
    (void)self->m_compositor->registerBuffer(bufRes, hot);
}

void WlSinglePixelBufferGlobal::bufferDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace Phosphor
