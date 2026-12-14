// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlSubcompositor.h>
#include <core/Compositor.h>

#include <wayland-server-protocol.h>

#include <memory>

namespace Phosphor {

namespace {

void resourceDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace

void WlSubcompositorGlobal::subcompositorGetSubsurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                       wl_resource* surfaceResource, wl_resource* parentResource)
{
    auto* self = static_cast<WlSubcompositorGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    Compositor* const comp = self->m_compositor;
    const SurfaceId surfId = comp->surfaceIdFromResource(surfaceResource);
    const SurfaceId parentId = comp->surfaceIdFromResource(parentResource);
    if (!surfId.isValid() || !parentId.isValid()) {
        wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "invalid wl_surface");
        return;
    }
    if (surfId == parentId || comp->isSubsurfaceAncestor(surfId, parentId)) {
        wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                               "parent surface cannot be the surface itself or a descendant");
        return;
    }
    if (const SurfaceHot* const sh = comp->surfaces().hot(surfId)) {
        if (sh->role != SurfaceRole::None || sh->xdgSurface.isValid()) {
            wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "surface already has a role");
            return;
        }
    }

    wl_resource* const subRes = wl_resource_create(client, &wl_subsurface_interface, 1, id);
    if (!subRes) {
        wl_client_post_no_memory(client);
        return;
    }

    const SubsurfaceId subId = comp->createSubsurface(surfId, parentId, subRes);
    if (!subId.isValid()) {
        wl_resource_destroy(subRes);
        wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "surface already has a role");
        return;
    }

    static const struct wl_subsurface_interface kSubsurfaceImpl = {
        .destroy = resourceDestroy,
        .set_position =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t x, std::int32_t y) {
                auto* b = static_cast<SubsurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                const SubsurfaceHot* const sub = b->compositor->subsurfaces().hot(b->id);
                if (!sub) {
                    return;
                }
                if (SurfaceCold* const parentCold = b->compositor->surfaces().cold(sub->parentSurface)) {
                    if (parentCold->pending.subsurfacePositionOps.size() < MaxPendingSubsurfaceOps) {
                        parentCold->pending.subsurfacePositionOps.push_back(SubsurfacePositionOp{b->id, x, y});
                    }
                }
            },
        .place_above =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* siblingResource) {
                auto* b = static_cast<SubsurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                const SubsurfaceHot* const sub = b->compositor->subsurfaces().hot(b->id);
                const SurfaceId siblingId = b->compositor->surfaceIdFromResource(siblingResource);
                if (!sub || !siblingId.isValid() || siblingId == sub->surface) {
                    wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE, "invalid sibling surface");
                    return;
                }
                bool validSibling = (siblingId == sub->parentSurface);
                if (!validSibling) {
                    if (const SurfaceHot* const sibSurf = b->compositor->surfaces().hot(siblingId)) {
                        if (const SubsurfaceHot* const sibSub = b->compositor->subsurfaces().hot(sibSurf->subsurface)) {
                            validSibling = (sibSub->parentSurface == sub->parentSurface);
                        }
                    }
                }
                if (!validSibling) {
                    wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                                           "sibling surface is not the parent or a sibling subsurface");
                    return;
                }
                if (SurfaceCold* const parentCold = b->compositor->surfaces().cold(sub->parentSurface)) {
                    if (parentCold->pending.subsurfaceOrderOps.size() < MaxPendingSubsurfaceOps) {
                        parentCold->pending.subsurfaceOrderOps.push_back(
                            SubsurfaceOrderOp{b->id, siblingId, SubsurfaceOrderOp::Kind::PlaceAbove});
                    }
                }
            },
        .place_below =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* siblingResource) {
                auto* b = static_cast<SubsurfaceBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                const SubsurfaceHot* const sub = b->compositor->subsurfaces().hot(b->id);
                const SurfaceId siblingId = b->compositor->surfaceIdFromResource(siblingResource);
                if (!sub || !siblingId.isValid() || siblingId == sub->surface) {
                    wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE, "invalid sibling surface");
                    return;
                }
                bool validSibling = (siblingId == sub->parentSurface);
                if (!validSibling) {
                    if (const SurfaceHot* const sibSurf = b->compositor->surfaces().hot(siblingId)) {
                        if (const SubsurfaceHot* const sibSub = b->compositor->subsurfaces().hot(sibSurf->subsurface)) {
                            validSibling = (sibSub->parentSurface == sub->parentSurface);
                        }
                    }
                }
                if (!validSibling) {
                    wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                                           "sibling surface is not the parent or a sibling subsurface");
                    return;
                }
                if (SurfaceCold* const parentCold = b->compositor->surfaces().cold(sub->parentSurface)) {
                    if (parentCold->pending.subsurfaceOrderOps.size() < MaxPendingSubsurfaceOps) {
                        parentCold->pending.subsurfaceOrderOps.push_back(
                            SubsurfaceOrderOp{b->id, siblingId, SubsurfaceOrderOp::Kind::PlaceBelow});
                    }
                }
            },
        .set_sync =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* b = static_cast<SubsurfaceBinding*>(wl_resource_get_user_data(r));
                if (b && b->compositor) {
                    b->compositor->setSubsurfaceSync(b->id, true);
                }
            },
        .set_desync =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* b = static_cast<SubsurfaceBinding*>(wl_resource_get_user_data(r));
                if (b && b->compositor) {
                    b->compositor->setSubsurfaceSync(b->id, false);
                }
            },
    };

    auto binding = std::make_unique<SubsurfaceBinding>(SubsurfaceBinding{self, comp, subId});
    SubsurfaceBinding* const raw = binding.get();
    self->m_subsurfaceBindings.emplace(subRes, std::move(binding));

    wl_resource_set_implementation(subRes, &kSubsurfaceImpl, raw, [](wl_resource* r) {
        auto* b = static_cast<SubsurfaceBinding*>(wl_resource_get_user_data(r));
        if (!b) {
            return;
        }
        WlSubcompositorGlobal* const owner = b->owner;
        if (b->compositor) {
            b->compositor->destroySubsurface(b->id);
        }
        if (owner) {
            owner->m_subsurfaceBindings.erase(r);
        }
    });
}

WlSubcompositorGlobal::~WlSubcompositorGlobal()
{
    destroy();
    clearBindings();
}

bool WlSubcompositorGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_global = wl_global_create(display, &wl_subcompositor_interface, Version, this, &WlSubcompositorGlobal::bind);
    return m_global != nullptr;
}

void WlSubcompositorGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void WlSubcompositorGlobal::clearBindings()
{
    m_subsurfaceBindings.clear();
}

void WlSubcompositorGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    static const struct wl_subcompositor_interface kSubcompositorImpl = {
        .destroy = resourceDestroy,
        .get_subsurface = &WlSubcompositorGlobal::subcompositorGetSubsurface,
    };

    wl_resource* const res = wl_resource_create(client, &wl_subcompositor_interface, static_cast<int>(version), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kSubcompositorImpl, data, nullptr);
}

} // namespace Phosphor
