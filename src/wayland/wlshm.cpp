// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlShm.h>
#include <core/Compositor.h>

#include <wayland-server-protocol.h>

namespace Phosphor {

bool WlShmManager::init(wl_display* display)
{
    if (!display) {
        return false;
    }
    if (wl_display_init_shm(display) != 0) {
        return false;
    }
    // ARGB8888 and XRGB8888 are registered automatically by wl_display_init_shm.
    return true;
}

BufferId WlShmManager::trackBufferResource(Compositor& compositor, wl_resource* bufferResource)
{
    if (!bufferResource) {
        return {};
    }
    BufferHot hot;
    if (wl_shm_buffer* const shm = wl_shm_buffer_get(bufferResource)) {
        hot.isShm = true;
        hot.width = wl_shm_buffer_get_width(shm);
        hot.height = wl_shm_buffer_get_height(shm);
        hot.stride = wl_shm_buffer_get_stride(shm);
        hot.shmFormat = wl_shm_buffer_get_format(shm);
    }
    return compositor.registerBuffer(bufferResource, hot);
}

} // namespace Phosphor
