// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WpPointerWarp.h>

#include <core/Compositor.h>

#include <wayland-server-core.h>

#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
#include "pointer-warp-v1-server-protocol.h"

#include <algorithm>
#endif

namespace Phosphor {

#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
namespace {
constexpr std::uint32_t kMaxPointerWarpVersion = 1;
} // namespace
#endif

WpPointerWarpGlobal::~WpPointerWarpGlobal()
{
    destroy();
}

bool WpPointerWarpGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    m_compositor = compositor;
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
    if (!compositor || !display) {
        return false;
    }
    m_global = wl_global_create(display, &wp_pointer_warp_v1_interface, static_cast<int>(kMaxPointerWarpVersion), this,
                                &bindManager);
    return m_global != nullptr;
#else
    (void)display;
    return true;
#endif
}

void WpPointerWarpGlobal::clearBindings()
{
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_compositor = nullptr;
}

void WpPointerWarpGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    clearBindings();
}

#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP

void WpPointerWarpGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WpPointerWarpGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_pointer_warp_v1_interface,
                                          static_cast<int>(std::min(version, kMaxPointerWarpVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<WarpBinding>();
    binding->owner = self;
    WarpBinding* const raw = binding.get();
    self->m_bindings.emplace(res, std::move(binding));

    static constexpr struct wp_pointer_warp_v1_interface kIface = {
        .destroy = &reqDestroy,
        .warp_pointer = &reqWarpPointer,
    };
    wl_resource_set_implementation(res, &kIface, raw, [](wl_resource* r) {
        auto* b = static_cast<WarpBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        b->owner->m_bindings.erase(r);
    });
}

void WpPointerWarpGlobal::reqDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpPointerWarpGlobal::reqWarpPointer(wl_client* client, wl_resource* resource, wl_resource* surfaceRes,
                                         wl_resource* pointerRes, wl_fixed_t x, wl_fixed_t y, std::uint32_t serial)
{
    auto* b = static_cast<WarpBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor) {
        return;
    }
    (void)b->owner->m_compositor->warpPointerForClient(client, surfaceRes, pointerRes, wl_fixed_to_double(x),
                                                       wl_fixed_to_double(y), serial);
}

#endif // PHOSPHOR_HAVE_WP_POINTER_WARP

} // namespace Phosphor
