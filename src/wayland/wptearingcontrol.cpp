// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WpTearingControl.h>

#include <core/Compositor.h>

#include <wayland-server-core.h>

#ifdef PHOSPHOR_HAVE_TEARING_CONTROL
#include "tearing-control-v1-server-protocol.h"
#endif

#include <algorithm>

namespace Phosphor {

namespace {
constexpr std::uint32_t kMaxTearingControlVersion = 1;
} // namespace

WpTearingControlGlobal::~WpTearingControlGlobal()
{
    destroy();
}

bool WpTearingControlGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    m_compositor = compositor;
#ifdef PHOSPHOR_HAVE_TEARING_CONTROL
    if (!compositor || !display) {
        return false;
    }
    m_global = wl_global_create(display, &wp_tearing_control_manager_v1_interface,
                                static_cast<int>(kMaxTearingControlVersion), this, &bindManager);
    return m_global != nullptr;
#else
    (void)display;
    return true;
#endif
}

void WpTearingControlGlobal::clearBindings()
{
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_surfaceToRes.clear();
}

void WpTearingControlGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    clearBindings();
    m_compositor = nullptr;
}

void WpTearingControlGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!surfaceId.isValid()) {
        return;
    }
    m_surfaceToRes.erase(surfaceId);
    for (auto& [res, binding] : m_bindings) {
        if (binding && binding->surface == surfaceId) {
            binding->surface = SurfaceId{};
        }
    }
}

#ifdef PHOSPHOR_HAVE_TEARING_CONTROL

void WpTearingControlGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WpTearingControlGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_tearing_control_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxTearingControlVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_tearing_control_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_tearing_control = &mgrGetTearingControl,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WpTearingControlGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpTearingControlGlobal::mgrGetTearingControl(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                  wl_resource* surfaceRes)
{
    auto* self = static_cast<WpTearingControlGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_TEARING_CONTROL_MANAGER_V1_ERROR_TEARING_CONTROL_EXISTS,
                               "wl_surface already has a wp_tearing_control_v1 object");
        return;
    }

    wl_resource* ctrlRes =
        wl_resource_create(client, &wp_tearing_control_v1_interface, wl_resource_get_version(resource), id);
    if (!ctrlRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<TearingBinding>();
    binding->owner = self;
    binding->surface = surfId;
    TearingBinding* raw = binding.get();
    self->m_bindings.emplace(ctrlRes, std::move(binding));
    self->m_surfaceToRes[surfId] = ctrlRes;

    static constexpr struct wp_tearing_control_v1_interface kCtrlIface = {
        .set_presentation_hint = &ctrlSetPresentationHint,
        .destroy = &ctrlDestroy,
    };
    wl_resource_set_implementation(ctrlRes, &kCtrlIface, raw, [](wl_resource* r) {
        auto* b = static_cast<TearingBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WpTearingControlGlobal* owner = b->owner;
        if (b->surface.isValid()) {
            if (owner->m_compositor) {
                owner->m_compositor->setSurfacePendingTearingHint(b->surface, TearingHint::Vsync);
            }
            if (auto it = owner->m_surfaceToRes.find(b->surface);
                it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
        }
        owner->m_bindings.erase(r);
    });
}

void WpTearingControlGlobal::ctrlSetPresentationHint(wl_client*, wl_resource* resource, std::uint32_t hint)
{
    auto* b = static_cast<TearingBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor || !b->surface.isValid()) {
        return;
    }
    if (hint != WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC
        && hint != WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC) {
        wl_client* const client = wl_resource_get_client(resource);
        if (wl_resource* const dispRes = client ? wl_client_get_object(client, 1) : nullptr) {
            wl_resource_post_error(dispRes, WL_DISPLAY_ERROR_INVALID_METHOD, "invalid presentation_hint value");
        } else if (client) {
            wl_client_post_implementation_error(client, "invalid presentation_hint value %u", hint);
        }
        return;
    }
    const TearingHint mapped =
        (hint == WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC) ? TearingHint::Async : TearingHint::Vsync;
    b->owner->m_compositor->setSurfacePendingTearingHint(b->surface, mapped);
}

void WpTearingControlGlobal::ctrlDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

#endif // PHOSPHOR_HAVE_TEARING_CONTROL

} // namespace Phosphor
