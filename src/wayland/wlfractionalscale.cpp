// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlFractionalScale.h>

#include <core/Compositor.h>

#include "fractional-scale-v1-server-protocol.h"
#include <wayland-server-core.h>

#include <algorithm>
#include <cmath>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxFractionalScaleVersion = 1;

} // namespace

WlFractionalScaleGlobal::~WlFractionalScaleGlobal()
{
    destroy();
    clearBindings();
}

bool WlFractionalScaleGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_global = wl_global_create(display, &wp_fractional_scale_manager_v1_interface, kMaxFractionalScaleVersion, this,
                                &bindManager);
    return m_global != nullptr;
}

void WlFractionalScaleGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void WlFractionalScaleGlobal::clearBindings()
{
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_surfaceToRes.clear();
    m_compositor = nullptr;
}

void WlFractionalScaleGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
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

std::uint32_t WlFractionalScaleGlobal::scaleToWire120(double fractionalScale) noexcept
{
    if (!std::isfinite(fractionalScale) || fractionalScale <= 0.0) {
        return 120u;
    }
    const long scaled = std::lround(fractionalScale * 120.0);
    return static_cast<std::uint32_t>(std::clamp<long>(scaled, 1L, 12000L));
}

void WlFractionalScaleGlobal::sendPreferredScale(SurfaceId surfaceId, double fractionalScale)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    const auto it = m_surfaceToRes.find(surfaceId);
    if (it == m_surfaceToRes.end() || !it->second) {
        return;
    }
    SurfaceHot* const sh = m_compositor->surfaces().hot(surfaceId);
    if (!sh) {
        return;
    }
    const std::uint32_t wireScale = scaleToWire120(fractionalScale);
    if (sh->committed.lastSentFractionalScale != wireScale) {
        sh->committed.lastSentFractionalScale = wireScale;
        wp_fractional_scale_v1_send_preferred_scale(it->second, wireScale);
    }
}

void WlFractionalScaleGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlFractionalScaleGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_fractional_scale_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxFractionalScaleVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_fractional_scale_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_fractional_scale = &mgrGetFractionalScale,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlFractionalScaleGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlFractionalScaleGlobal::mgrGetFractionalScale(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                    wl_resource* surfaceRes)
{
    auto* self = static_cast<WlFractionalScaleGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
                               "surface already has a wp_fractional_scale_v1 object");
        return;
    }

    wl_resource* fsRes =
        wl_resource_create(client, &wp_fractional_scale_v1_interface, wl_resource_get_version(resource), id);
    if (!fsRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<FractionalScaleBinding>();
    binding->owner = self;
    binding->surface = surfId;
    FractionalScaleBinding* raw = binding.get();
    self->m_bindings[fsRes] = std::move(binding);
    self->m_surfaceToRes[surfId] = fsRes;

    static constexpr struct wp_fractional_scale_v1_interface kFsIface = {
        .destroy = &fsDestroy,
    };
    wl_resource_set_implementation(fsRes, &kFsIface, raw, [](wl_resource* r) {
        auto* b = static_cast<FractionalScaleBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlFractionalScaleGlobal* owner = b->owner;
        const SurfaceId sid = b->surface;
        if (sid.isValid()) {
            auto it = owner->m_surfaceToRes.find(sid);
            if (it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
            if (owner->m_compositor) {
                if (SurfaceHot* const sh = owner->m_compositor->surfaces().hot(sid)) {
                    sh->committed.lastSentFractionalScale = 0;
                }
            }
        }
        owner->m_bindings.erase(r);
    });

    // Send initial preferred_scale from the surface's primary output or the first enabled output.
    double initialScale = 1.0;
    if (const SurfaceHot* const sh = self->m_compositor->surfaces().hot(surfId)) {
        OutputId outId = sh->committed.primaryOutput;
        if (!outId.isValid() && !self->m_compositor->outputs().empty()) {
            outId = self->m_compositor->outputs().ids().front();
        }
        if (const OutputHot* const oh = self->m_compositor->outputs().hot(outId)) {
            initialScale = oh->fractionalScale;
        }
    }
    self->sendPreferredScale(surfId, initialScale);
}

void WlFractionalScaleGlobal::fsDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace Phosphor
