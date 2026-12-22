// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlCompositor.h>
#include <core/Compositor.h>

#include <wayland-server-protocol.h>

#include <algorithm>
#include <cstdint>
#include <memory>

namespace Phosphor {

namespace {

[[nodiscard]] std::uint32_t maxCompositorVersion() noexcept
{
#if defined(WL_COMPOSITOR_RELEASE_SINCE_VERSION) && defined(WL_SURFACE_GET_RELEASE_SINCE_VERSION)
    constexpr std::uint32_t kTarget = WlCompositorGlobal::Version;
#else
    constexpr std::uint32_t kTarget = 6;
#endif
    return std::min<std::uint32_t>(kTarget, static_cast<std::uint32_t>(wl_compositor_interface.version));
}

void regionDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace

// ── Static callbacks with access to private binding structs ──────────────────

void WlCompositorGlobal::surfaceFrame(wl_client* client, wl_resource* resource, std::uint32_t callbackId)
{
    auto* binding = resource ? static_cast<SurfaceBinding*>(wl_resource_get_user_data(resource)) : nullptr;
    if (!binding || !binding->owner || !binding->compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    SurfaceCold* const sc = binding->compositor->surfaces().cold(binding->id);
    if (!sc || sc->pending.frameCallbacks.size() >= MaxPendingFrameCallbacks) {
        wl_client_post_no_memory(client);
        return;
    }

    wl_resource* const cb = wl_resource_create(client, &wl_callback_interface, 1, callbackId);
    if (!cb) {
        wl_client_post_no_memory(client);
        return;
    }

    const FrameCallbackId cbId = binding->compositor->createFrameCallback(binding->id, cb);
    auto cbBinding =
        std::make_unique<FrameCallbackBinding>(FrameCallbackBinding{binding->owner, binding->compositor, cbId});
    FrameCallbackBinding* const raw = cbBinding.get();
    binding->owner->m_callbackBindings.emplace(cb, std::move(cbBinding));

    wl_resource_set_implementation(cb, nullptr, raw, [](wl_resource* r) {
        auto* b = static_cast<FrameCallbackBinding*>(wl_resource_get_user_data(r));
        if (!b) {
            return;
        }
        WlCompositorGlobal* const owner = b->owner;
        if (b->compositor) {
            b->compositor->unregisterFrameCallback(b->id);
        }
        if (owner) {
            owner->m_callbackBindings.erase(r);
        }
    });

    sc->pending.frameCallbacks.push_back(cbId);
}

void WlCompositorGlobal::surfaceGetRelease(wl_client* client, wl_resource* resource, std::uint32_t callbackId)
{
    auto* binding = resource ? static_cast<SurfaceBinding*>(wl_resource_get_user_data(resource)) : nullptr;
    if (!binding || !binding->owner || !binding->compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    SurfaceCold* const sc = binding->compositor->surfaces().cold(binding->id);
    if (!sc || sc->pending.releaseCallbacks.size() >= MaxPendingFrameCallbacks) {
        wl_client_post_no_memory(client);
        return;
    }

    wl_resource* const cb = wl_resource_create(client, &wl_callback_interface, 1, callbackId);
    if (!cb) {
        wl_client_post_no_memory(client);
        return;
    }

    const FrameCallbackId cbId = binding->compositor->createFrameCallback(binding->id, cb);
    auto cbBinding =
        std::make_unique<FrameCallbackBinding>(FrameCallbackBinding{binding->owner, binding->compositor, cbId});
    FrameCallbackBinding* const raw = cbBinding.get();
    binding->owner->m_callbackBindings.emplace(cb, std::move(cbBinding));

    wl_resource_set_implementation(cb, nullptr, raw, [](wl_resource* r) {
        auto* b = static_cast<FrameCallbackBinding*>(wl_resource_get_user_data(r));
        if (!b) {
            return;
        }
        WlCompositorGlobal* const owner = b->owner;
        if (b->compositor) {
            b->compositor->unregisterFrameCallback(b->id);
        }
        if (owner) {
            owner->m_callbackBindings.erase(r);
        }
    });

    sc->pending.releaseCallbacks.push_back(cbId);
}

void WlCompositorGlobal::compositorRelease(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlCompositorGlobal::compositorCreateSurface(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WlCompositorGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }

    wl_resource* const surfRes =
        wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(resource), id);
    if (!surfRes) {
        wl_client_post_no_memory(client);
        return;
    }

    static const struct wl_surface_interface kSurfaceImpl = {
        .destroy =
            [](wl_client* /*c*/, wl_resource* r) {
                if (auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r))) {
                    if (b->compositor) {
                        if (const SurfaceHot* const sh = b->compositor->surfaces().hot(b->id)) {
                            if (sh->xdgSurface.isValid()) {
                                wl_resource_post_error(r, WL_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                                                       "wl_surface destroyed while xdg_surface is still alive");
                                return;
                            }
                        }
                    }
                }
                wl_resource_destroy(r);
            },
        .attach =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* bufferResource, std::int32_t x, std::int32_t y) {
                auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (wl_resource_get_version(r) >= WL_SURFACE_OFFSET_SINCE_VERSION && (x != 0 || y != 0)) {
                    wl_resource_post_error(r, WL_SURFACE_ERROR_INVALID_OFFSET,
                                           "wl_surface.attach x and y must be 0 in version >= 5");
                    return;
                }
                SurfaceCold* const sc = b->compositor->surfaces().cold(b->id);
                if (!sc) {
                    return;
                }
                sc->pending.bufferAttached = true;
                sc->pending.buffer = bufferResource ? b->compositor->resolveBufferResource(bufferResource) : BufferId{};
                if (wl_resource_get_version(r) < WL_SURFACE_OFFSET_SINCE_VERSION) {
                    sc->pending.offsetX = x;
                    sc->pending.offsetY = y;
                }
            },
        .damage =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t x, std::int32_t y, std::int32_t width,
               std::int32_t height) {
                auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (SurfaceCold* const sc = b->compositor->surfaces().cold(b->id)) {
                    sc->pending.surfaceDamage.add(RectI{x, y, width, height});
                }
            },
        .frame = &WlCompositorGlobal::surfaceFrame,
        .set_opaque_region =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* regionResource) {
                auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                SurfaceCold* const sc = b->compositor->surfaces().cold(b->id);
                if (!sc) {
                    return;
                }
                sc->pending.opaqueRegionChanged = true;
                if (regionResource) {
                    if (auto* rb = static_cast<RegionBinding*>(wl_resource_get_user_data(regionResource))) {
                        if (const RegionCold* const rc = b->compositor->regions().cold(rb->id)) {
                            sc->pending.opaqueRegion = rc->region;
                            return;
                        }
                    }
                }
                sc->pending.opaqueRegion.clear();
            },
        .set_input_region =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* regionResource) {
                auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                SurfaceCold* const sc = b->compositor->surfaces().cold(b->id);
                if (!sc) {
                    return;
                }
                sc->pending.inputRegionChanged = true;
                if (regionResource) {
                    if (auto* rb = static_cast<RegionBinding*>(wl_resource_get_user_data(regionResource))) {
                        if (const RegionCold* const rc = b->compositor->regions().cold(rb->id)) {
                            sc->pending.hasInputRegion = true;
                            sc->pending.inputRegion = rc->region;
                            return;
                        }
                    }
                }
                sc->pending.hasInputRegion = false;
                sc->pending.inputRegion.clear();
            },
        .commit =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                b->compositor->commitSurface(b->id);
            },
        .set_buffer_transform =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t transform) {
                if (transform < WL_OUTPUT_TRANSFORM_NORMAL || transform > WL_OUTPUT_TRANSFORM_FLIPPED_270) {
                    wl_resource_post_error(r, WL_SURFACE_ERROR_INVALID_TRANSFORM, "invalid buffer transform");
                    return;
                }
                auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (SurfaceCold* const sc = b->compositor->surfaces().cold(b->id)) {
                    sc->pending.bufferTransform = transform;
                    sc->pending.transformChanged = true;
                }
            },
        .set_buffer_scale =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t scale) {
                if (scale <= 0) {
                    wl_resource_post_error(r, WL_SURFACE_ERROR_INVALID_SCALE, "buffer scale must be positive");
                    return;
                }
                auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (SurfaceCold* const sc = b->compositor->surfaces().cold(b->id)) {
                    sc->pending.bufferScale = scale;
                    sc->pending.scaleChanged = true;
                }
            },
        .damage_buffer =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t x, std::int32_t y, std::int32_t width,
               std::int32_t height) {
                auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (SurfaceCold* const sc = b->compositor->surfaces().cold(b->id)) {
                    sc->pending.bufferDamage.add(RectI{x, y, width, height});
                }
            },
        .offset =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t x, std::int32_t y) {
                auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (SurfaceCold* const sc = b->compositor->surfaces().cold(b->id)) {
                    sc->pending.offsetX = x;
                    sc->pending.offsetY = y;
                }
            },
#ifdef WL_SURFACE_GET_RELEASE_SINCE_VERSION
        .get_release = &WlCompositorGlobal::surfaceGetRelease,
#endif
    };

    const SurfaceId surfId = self->m_compositor->createSurface(surfRes);
    auto binding = std::make_unique<SurfaceBinding>(SurfaceBinding{self, self->m_compositor, surfId});
    SurfaceBinding* const raw = binding.get();
    self->m_surfaceBindings.emplace(surfRes, std::move(binding));

    wl_resource_set_implementation(surfRes, &kSurfaceImpl, raw, [](wl_resource* r) {
        auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
        if (!b) {
            return;
        }
        WlCompositorGlobal* const owner = b->owner;
        if (b->compositor) {
            b->compositor->destroySurface(b->id);
        }
        if (owner) {
            owner->m_surfaceBindings.erase(r);
        }
    });
}

void WlCompositorGlobal::compositorCreateRegion(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WlCompositorGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }

    wl_resource* const regRes = wl_resource_create(client, &wl_region_interface, 1, id);
    if (!regRes) {
        wl_client_post_no_memory(client);
        return;
    }

    static const struct wl_region_interface kRegionImpl = {
        .destroy = regionDestroy,
        .add =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t x, std::int32_t y, std::int32_t width,
               std::int32_t height) {
                auto* b = static_cast<RegionBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (RegionCold* const rc = b->compositor->regions().cold(b->id)) {
                    rc->region.add(RectI{x, y, width, height});
                }
            },
        .subtract =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t x, std::int32_t y, std::int32_t width,
               std::int32_t height) {
                auto* b = static_cast<RegionBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (RegionCold* const rc = b->compositor->regions().cold(b->id)) {
                    rc->region.subtract(RectI{x, y, width, height});
                }
            },
    };

    const RegionId regId = self->m_compositor->createRegion(regRes);
    auto binding = std::make_unique<RegionBinding>(RegionBinding{self, self->m_compositor, regId});
    RegionBinding* const raw = binding.get();
    self->m_regionBindings.emplace(regRes, std::move(binding));

    wl_resource_set_implementation(regRes, &kRegionImpl, raw, [](wl_resource* r) {
        auto* b = static_cast<RegionBinding*>(wl_resource_get_user_data(r));
        if (!b) {
            return;
        }
        WlCompositorGlobal* const owner = b->owner;
        if (b->compositor) {
            b->compositor->destroyRegion(b->id);
        }
        if (owner) {
            owner->m_regionBindings.erase(r);
        }
    });
}

SurfaceId WlCompositorGlobal::surfaceIdFromResource(wl_resource* surfaceResource) const noexcept
{
    if (!surfaceResource) {
        return {};
    }
    const auto it = m_surfaceBindings.find(surfaceResource);
    return (it != m_surfaceBindings.end() && it->second) ? it->second->id : SurfaceId{};
}

WlCompositorGlobal::~WlCompositorGlobal()
{
    destroy();
    clearBindings();
}

bool WlCompositorGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_global = wl_global_create(display, &wl_compositor_interface, static_cast<int>(maxCompositorVersion()), this,
                                &WlCompositorGlobal::bind);
    return m_global != nullptr;
}

void WlCompositorGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

RegionId WlCompositorGlobal::regionIdFromResource(wl_resource* regionResource) const noexcept
{
    if (!regionResource) {
        return {};
    }
    const auto it = m_regionBindings.find(regionResource);
    return (it != m_regionBindings.end() && it->second) ? it->second->id : RegionId{};
}

void WlCompositorGlobal::clearBindings()
{
    m_callbackBindings.clear();
    m_regionBindings.clear();
    m_surfaceBindings.clear();
}

void WlCompositorGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    static const struct wl_compositor_interface kCompositorImpl = {
        .create_surface = &WlCompositorGlobal::compositorCreateSurface,
        .create_region = &WlCompositorGlobal::compositorCreateRegion,
#ifdef WL_COMPOSITOR_RELEASE_SINCE_VERSION
        .release = &WlCompositorGlobal::compositorRelease,
#endif
    };

    const std::uint32_t boundVer = std::min(version, maxCompositorVersion());
    wl_resource* const res = wl_resource_create(client, &wl_compositor_interface, static_cast<int>(boundVer), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kCompositorImpl, data, nullptr);
}

} // namespace Phosphor
