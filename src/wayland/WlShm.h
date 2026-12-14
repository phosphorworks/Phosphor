// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>

namespace Phosphor {

class Compositor;

/// Configures libwayland-server's wl_shm (v2) with ARGB8888 / XRGB8888 and
/// tracks SHM buffer metadata in the compositor's buffer table.
class WlShmManager
{
public:
    WlShmManager() = default;
    ~WlShmManager() = default;

    [[nodiscard]] bool init(wl_display* display);

    /// Inspect a wl_buffer resource and record/update its BufferId metadata.
    [[nodiscard]] BufferId trackBufferResource(Compositor& compositor, wl_resource* bufferResource);
};

} // namespace Phosphor
