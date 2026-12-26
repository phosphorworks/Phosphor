// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XdgShell.h>
#include <core/Compositor.h>

#include "xdg-shell-server-protocol.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

namespace Phosphor {

namespace {

[[nodiscard]] std::uint32_t maxXdgWmBaseVersion() noexcept
{
#ifdef XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT_SINCE_VERSION
    constexpr std::uint32_t kTarget = XdgShellGlobal::Version;
#else
    constexpr std::uint32_t kTarget = 6;
#endif
    return std::min<std::uint32_t>(kTarget, static_cast<std::uint32_t>(xdg_wm_base_interface.version));
}

void resourceDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

[[nodiscard]] RectI resolvePositionerGeometry(const XdgPositionerHot& pos) noexcept
{
    std::int32_t x = pos.anchorRect.x + pos.offsetX;
    std::int32_t y = pos.anchorRect.y + pos.offsetY;

    // Anchor point on the anchor rectangle.
    switch (pos.anchor) {
    case XDG_POSITIONER_ANCHOR_RIGHT:
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        x += pos.anchorRect.width;
        break;
    case XDG_POSITIONER_ANCHOR_TOP:
    case XDG_POSITIONER_ANCHOR_BOTTOM:
    case XDG_POSITIONER_ANCHOR_NONE:
        x += pos.anchorRect.width / 2;
        break;
    case XDG_POSITIONER_ANCHOR_LEFT:
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
    default:
        break;
    }

    switch (pos.anchor) {
    case XDG_POSITIONER_ANCHOR_BOTTOM:
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        y += pos.anchorRect.height;
        break;
    case XDG_POSITIONER_ANCHOR_LEFT:
    case XDG_POSITIONER_ANCHOR_RIGHT:
    case XDG_POSITIONER_ANCHOR_NONE:
        y += pos.anchorRect.height / 2;
        break;
    case XDG_POSITIONER_ANCHOR_TOP:
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
    default:
        break;
    }

    // Gravity direction relative to the anchor point.
    switch (pos.gravity) {
    case XDG_POSITIONER_GRAVITY_LEFT:
    case XDG_POSITIONER_GRAVITY_TOP_LEFT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
        x -= pos.width;
        break;
    case XDG_POSITIONER_GRAVITY_TOP:
    case XDG_POSITIONER_GRAVITY_BOTTOM:
    case XDG_POSITIONER_GRAVITY_NONE:
        x -= pos.width / 2;
        break;
    case XDG_POSITIONER_GRAVITY_RIGHT:
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
    default:
        break;
    }

    switch (pos.gravity) {
    case XDG_POSITIONER_GRAVITY_TOP:
    case XDG_POSITIONER_GRAVITY_TOP_LEFT:
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
        y -= pos.height;
        break;
    case XDG_POSITIONER_GRAVITY_LEFT:
    case XDG_POSITIONER_GRAVITY_RIGHT:
    case XDG_POSITIONER_GRAVITY_NONE:
        y -= pos.height / 2;
        break;
    case XDG_POSITIONER_GRAVITY_BOTTOM:
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
    default:
        break;
    }

    return RectI{x, y, pos.width, pos.height};
}

} // namespace

// ── xdg_wm_base handlers ─────────────────────────────────────────────────────

void XdgShellGlobal::wmBaseDestroy(wl_client* /*client*/, wl_resource* resource)
{
    if (auto* b = static_cast<WmBaseBinding*>(wl_resource_get_user_data(resource))) {
        if (b->liveSurfaceCount > 0) {
            wl_resource_post_error(resource, XDG_WM_BASE_ERROR_DEFUNCT_SURFACES,
                                   "xdg_wm_base destroyed while xdg_surface objects still exist");
            return;
        }
    }
    wl_resource_destroy(resource);
}

void XdgShellGlobal::wmBaseCreatePositioner(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* wb = static_cast<WmBaseBinding*>(wl_resource_get_user_data(resource));
    if (!wb || !wb->owner || !wb->compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource* const posRes =
        wl_resource_create(client, &xdg_positioner_interface, wl_resource_get_version(resource), id);
    if (!posRes) {
        wl_client_post_no_memory(client);
        return;
    }

    static const struct xdg_positioner_interface kPositionerImpl = {
        .destroy = resourceDestroy,
        .set_size =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t width, std::int32_t height) {
                if (width <= 0 || height <= 0) {
                    wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT, "positioner size must be positive");
                    return;
                }
                if (auto* b = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r))) {
                    if (XdgPositionerHot* p = b->compositor->xdgPositioners().hot(b->id)) {
                        p->width = width;
                        p->height = height;
                    }
                }
            },
        .set_anchor_rect =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t x, std::int32_t y, std::int32_t width,
               std::int32_t height) {
                if (width < 0 || height < 0) {
                    wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT, "anchor rect must be non-negative");
                    return;
                }
                if (auto* b = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r))) {
                    if (XdgPositionerHot* p = b->compositor->xdgPositioners().hot(b->id)) {
                        p->anchorRect = RectI{x, y, width, height};
                        p->hasAnchorRect = true;
                    }
                }
            },
        .set_anchor =
            [](wl_client* /*c*/, wl_resource* r, std::uint32_t anchor) {
                if (anchor > XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT) {
                    wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid anchor enum value");
                    return;
                }
                if (auto* b = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r))) {
                    if (XdgPositionerHot* p = b->compositor->xdgPositioners().hot(b->id)) {
                        p->anchor = anchor;
                    }
                }
            },
        .set_gravity =
            [](wl_client* /*c*/, wl_resource* r, std::uint32_t gravity) {
                if (gravity > XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT) {
                    wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid gravity enum value");
                    return;
                }
                if (auto* b = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r))) {
                    if (XdgPositionerHot* p = b->compositor->xdgPositioners().hot(b->id)) {
                        p->gravity = gravity;
                    }
                }
            },
        .set_constraint_adjustment =
            [](wl_client* /*c*/, wl_resource* r, std::uint32_t constraintAdjustment) {
                if (auto* b = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r))) {
                    if (XdgPositionerHot* p = b->compositor->xdgPositioners().hot(b->id)) {
                        p->constraintAdjustment = constraintAdjustment;
                    }
                }
            },
        .set_offset =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t x, std::int32_t y) {
                if (auto* b = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r))) {
                    if (XdgPositionerHot* p = b->compositor->xdgPositioners().hot(b->id)) {
                        p->offsetX = x;
                        p->offsetY = y;
                    }
                }
            },
        .set_reactive =
            [](wl_client* /*c*/, wl_resource* r) {
                if (auto* b = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r))) {
                    if (XdgPositionerHot* p = b->compositor->xdgPositioners().hot(b->id)) {
                        p->reactive = true;
                    }
                }
            },
        .set_parent_size =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t parentWidth, std::int32_t parentHeight) {
                if (auto* b = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r))) {
                    if (XdgPositionerHot* p = b->compositor->xdgPositioners().hot(b->id)) {
                        p->hasParentSize = true;
                        p->parentWidth = parentWidth;
                        p->parentHeight = parentHeight;
                    }
                }
            },
        .set_parent_configure =
            [](wl_client* /*c*/, wl_resource* r, std::uint32_t serial) {
                if (auto* b = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r))) {
                    if (XdgPositionerHot* p = b->compositor->xdgPositioners().hot(b->id)) {
                        p->parentConfigure = serial;
                    }
                }
            },
    };

    const XdgPositionerId posId = wb->compositor->createXdgPositioner(posRes);
    auto binding = std::make_unique<ResourceBinding<XdgPositionerId>>(
        ResourceBinding<XdgPositionerId>{wb->owner, wb->compositor, wb, posId});
    auto* const raw = binding.get();
    wb->owner->m_positionerBindings.emplace(posRes, std::move(binding));

    wl_resource_set_implementation(posRes, &kPositionerImpl, raw, [](wl_resource* r) {
        auto* pb = static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(r));
        if (!pb) {
            return;
        }
        XdgShellGlobal* const owner = pb->owner;
        if (pb->compositor) {
            pb->compositor->destroyXdgPositioner(pb->id);
        }
        if (owner) {
            owner->m_positionerBindings.erase(r);
        }
    });
}

void XdgShellGlobal::wmBaseGetXdgSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                         wl_resource* surfaceResource)
{
    auto* wb = static_cast<WmBaseBinding*>(wl_resource_get_user_data(resource));
    if (!wb || !wb->owner || !wb->compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    const SurfaceId surfId = wb->compositor->surfaceIdFromResource(surfaceResource);
    if (!surfId.isValid()) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE, "invalid wl_surface");
        return;
    }
    if (const SurfaceHot* const sh = wb->compositor->surfaces().hot(surfId)) {
        if (sh->xdgSurface.isValid() || sh->role != SurfaceRole::None) {
            wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE, "wl_surface already has a role or xdg_surface");
            return;
        }
        const SurfaceCold* const sc = wb->compositor->surfaces().cold(surfId);
        if (sh->committed.buffer.isValid() || (sc && sc->pending.bufferAttached && sc->pending.buffer.isValid())) {
            wl_resource_post_error(resource, XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE,
                                   "wl_surface must not have a buffer attached before xdg_surface creation");
            return;
        }
    }

    wl_resource* const xdgRes =
        wl_resource_create(client, &xdg_surface_interface, wl_resource_get_version(resource), id);
    if (!xdgRes) {
        wl_client_post_no_memory(client);
        return;
    }

    const XdgSurfaceId xdgId = wb->compositor->createXdgSurface(surfId, xdgRes);
    if (!xdgId.isValid()) {
        wl_resource_destroy(xdgRes);
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE, "wl_surface already has a role or xdg_surface");
        return;
    }

    static const struct xdg_surface_interface kXdgSurfaceImpl = {
        .destroy =
            [](wl_client* /*c*/, wl_resource* r) {
                if (auto* b = static_cast<ResourceBinding<XdgSurfaceId>*>(wl_resource_get_user_data(r))) {
                    if (b->compositor) {
                        if (const XdgSurfaceHot* xdg = b->compositor->xdgSurfaces().hot(b->id)) {
                            if (xdg->toplevel.isValid() || xdg->popup.isValid()) {
                                wl_resource_post_error(r, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                                                       "xdg_surface destroyed before its role object");
                                return;
                            }
                        }
                    }
                }
                wl_resource_destroy(r);
            },
        .get_toplevel = &XdgShellGlobal::xdgSurfaceGetToplevel,
        .get_popup = &XdgShellGlobal::xdgSurfaceGetPopup,
        .set_window_geometry =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t x, std::int32_t y, std::int32_t width,
               std::int32_t height) {
                if (width <= 0 || height <= 0) {
                    wl_resource_post_error(r, XDG_SURFACE_ERROR_INVALID_SIZE, "window geometry must be positive");
                    return;
                }
                auto* b = static_cast<ResourceBinding<XdgSurfaceId>*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                const XdgSurfaceHot* const xdg = b->compositor->xdgSurfaces().hot(b->id);
                if (!xdg || (!xdg->toplevel.isValid() && !xdg->popup.isValid())) {
                    wl_resource_post_error(r, XDG_SURFACE_ERROR_NOT_CONSTRUCTED, "xdg_surface has no role object yet");
                    return;
                }
                if (SurfaceCold* sc = b->compositor->surfaces().cold(xdg->surface)) {
                    sc->pending.xdgState.hasWindowGeometry = true;
                    sc->pending.xdgState.windowGeometry = RectI{x, y, width, height};
                }
            },
        .ack_configure =
            [](wl_client* /*c*/, wl_resource* r, std::uint32_t serial) {
                auto* b = static_cast<ResourceBinding<XdgSurfaceId>*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                const XdgSurfaceHot* const xdg = b->compositor->xdgSurfaces().hot(b->id);
                XdgSurfaceCold* const xdgc = b->compositor->xdgSurfaces().cold(b->id);
                if (!xdg || !xdgc || (!xdg->toplevel.isValid() && !xdg->popup.isValid())) {
                    wl_resource_post_error(r, XDG_SURFACE_ERROR_NOT_CONSTRUCTED, "xdg_surface has no role object yet");
                    return;
                }
                if (xdg->queuedResets > 0) {
                    xdgc->configureSerials.reset();
                }
                const ConfigureSerials::Answer answer = xdgc->configureSerials.acknowledge(serial);
                if (answer == ConfigureSerials::Answer::Late) {
                    return;
                }
                if (answer == ConfigureSerials::Answer::Unknown) {
                    wl_resource_post_error(r, XDG_SURFACE_ERROR_INVALID_SERIAL,
                                           "ack_configure serial does not match an unacknowledged configure");
                    return;
                }
                if (SurfaceCold* sc = b->compositor->surfaces().cold(xdg->surface)) {
                    sc->pending.xdgState.hasAckedSerial = true;
                    sc->pending.xdgState.ackedSerial = serial;
                }
            },
    };

    ++wb->liveSurfaceCount;
    auto binding = std::make_unique<ResourceBinding<XdgSurfaceId>>(
        ResourceBinding<XdgSurfaceId>{wb->owner, wb->compositor, wb, xdgId});
    auto* const raw = binding.get();
    wb->owner->m_surfaceBindings.emplace(xdgRes, std::move(binding));

    wl_resource_set_implementation(xdgRes, &kXdgSurfaceImpl, raw, [](wl_resource* r) {
        auto* xb = static_cast<ResourceBinding<XdgSurfaceId>*>(wl_resource_get_user_data(r));
        if (!xb) {
            return;
        }
        XdgShellGlobal* const owner = xb->owner;
        if (xb->wmBase && xb->wmBase->liveSurfaceCount > 0) {
            --xb->wmBase->liveSurfaceCount;
        }
        if (xb->compositor) {
            xb->compositor->destroyXdgSurface(xb->id);
        }
        if (owner) {
            owner->m_surfaceBindings.erase(r);
        }
    });
}

// ── xdg_surface role constructors ────────────────────────────────────────────

void XdgShellGlobal::xdgSurfaceGetToplevel(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* b = static_cast<ResourceBinding<XdgSurfaceId>*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource* const tlRes =
        wl_resource_create(client, &xdg_toplevel_interface, wl_resource_get_version(resource), id);
    if (!tlRes) {
        wl_client_post_no_memory(client);
        return;
    }
    const XdgToplevelId tlId = b->compositor->createXdgToplevel(b->id, tlRes);
    if (!tlId.isValid()) {
        wl_resource_destroy(tlRes);
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "xdg_surface already has a role");
        return;
    }

    static const struct xdg_toplevel_interface kToplevelImpl = {
        .destroy =
            [](wl_client*, wl_resource* r) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (tb && tb->compositor) {
                    tb->compositor->xdgDecoration().onToplevelClientDestroyed(tb->id);
                }
                wl_resource_destroy(r);
            },
        .set_parent =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* parentResource) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                XdgToplevelId parentId;
                if (parentResource) {
                    auto* pb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(parentResource));
                    if (!pb || pb->id == tb->id || tb->compositor->isToplevelAncestor(tb->id, pb->id)) {
                        wl_resource_post_error(r, XDG_TOPLEVEL_ERROR_INVALID_PARENT,
                                               "toplevel parent cannot be itself or a descendant");
                        return;
                    }
                    parentId = pb->id;
                }
                tb->compositor->setToplevelParent(tb->id, parentId);
            },
        .set_title =
            [](wl_client* /*c*/, wl_resource* r, const char* title) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                if (XdgToplevelCold* c = tb->compositor->xdgToplevels().cold(tb->id)) {
                    c->title = title ? title : "";
                }
                if (const XdgToplevelHot* h = tb->compositor->xdgToplevels().hot(tb->id)) {
                    if (ViewCold* vc = tb->compositor->views().cold(h->view)) {
                        vc->title = title ? title : "";
                    }
                    tb->compositor->notifyViewMetadataChanged(h->view);
                }
            },
        .set_app_id =
            [](wl_client* /*c*/, wl_resource* r, const char* appId) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                if (XdgToplevelCold* c = tb->compositor->xdgToplevels().cold(tb->id)) {
                    c->appId = appId ? appId : "";
                }
                if (const XdgToplevelHot* h = tb->compositor->xdgToplevels().hot(tb->id)) {
                    if (ViewCold* vc = tb->compositor->views().cold(h->view)) {
                        vc->appId = appId ? appId : "";
                    }
                    tb->compositor->notifyViewMetadataChanged(h->view);
                }
            },
        .show_window_menu = [](wl_client*, wl_resource*, wl_resource*, std::uint32_t, std::int32_t, std::int32_t) { },
        .move =
            [](wl_client* c, wl_resource* r, wl_resource* /*seat*/, std::uint32_t serial) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (tb && tb->compositor) {
                    tb->compositor->requestInteractiveMove(tb->id, c, serial);
                }
            },
        .resize =
            [](wl_client* c, wl_resource* r, wl_resource* /*seat*/, std::uint32_t serial, std::uint32_t edges) {
                constexpr std::uint32_t kAllEdges = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM
                    | XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
                constexpr std::uint32_t kVerticalBoth = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
                constexpr std::uint32_t kHorizontalBoth =
                    XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
                if ((edges & ~kAllEdges) != 0 || (edges & kVerticalBoth) == kVerticalBoth
                    || (edges & kHorizontalBoth) == kHorizontalBoth) {
                    wl_resource_post_error(r, XDG_TOPLEVEL_ERROR_INVALID_RESIZE_EDGE, "invalid resize edges");
                    return;
                }
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (tb && tb->compositor) {
                    tb->compositor->requestInteractiveResize(tb->id, c, serial, edges);
                }
            },
        .set_max_size =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t width, std::int32_t height) {
                if (width < 0 || height < 0) {
                    wl_resource_post_error(r, XDG_TOPLEVEL_ERROR_INVALID_SIZE, "max size must be non-negative");
                    return;
                }
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                if (const XdgToplevelHot* h = tb->compositor->xdgToplevels().hot(tb->id)) {
                    if (SurfaceCold* sc = tb->compositor->surfaces().cold(h->surface)) {
                        sc->pending.xdgState.hasMaxSize = true;
                        sc->pending.xdgState.maxWidth = width;
                        sc->pending.xdgState.maxHeight = height;
                    }
                }
            },
        .set_min_size =
            [](wl_client* /*c*/, wl_resource* r, std::int32_t width, std::int32_t height) {
                if (width < 0 || height < 0) {
                    wl_resource_post_error(r, XDG_TOPLEVEL_ERROR_INVALID_SIZE, "min size must be non-negative");
                    return;
                }
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                if (const XdgToplevelHot* h = tb->compositor->xdgToplevels().hot(tb->id)) {
                    if (SurfaceCold* sc = tb->compositor->surfaces().cold(h->surface)) {
                        sc->pending.xdgState.hasMinSize = true;
                        sc->pending.xdgState.minWidth = width;
                        sc->pending.xdgState.minHeight = height;
                    }
                }
            },
        .set_maximized =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                tb->compositor->handleToplevelStateRequest(tb->id, /*fullscreen=*/false, /*enable=*/true, OutputId{});
            },
        .unset_maximized =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                tb->compositor->handleToplevelStateRequest(tb->id, /*fullscreen=*/false, /*enable=*/false, OutputId{});
            },
        .set_fullscreen =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* output) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                // A null or stale output leaves the choice to the compositor: the output of the view.
                const OutputId targetOutput = output ? tb->compositor->outputIdFromResource(output) : OutputId{};
                tb->compositor->handleToplevelStateRequest(tb->id, /*fullscreen=*/true, /*enable=*/true, targetOutput);
            },
        .unset_fullscreen =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                tb->compositor->handleToplevelStateRequest(tb->id, /*fullscreen=*/true, /*enable=*/false, OutputId{});
            },
        .set_minimized =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
                if (!tb || !tb->compositor) {
                    return;
                }
                if (const XdgToplevelHot* h = tb->compositor->xdgToplevels().hot(tb->id)) {
                    tb->compositor->setViewMinimized(h->view, true);
                }
            },
    };

    auto binding = std::make_unique<ResourceBinding<XdgToplevelId>>(
        ResourceBinding<XdgToplevelId>{b->owner, b->compositor, b->wmBase, tlId});
    auto* const raw = binding.get();
    b->owner->m_toplevelBindings.emplace(tlRes, std::move(binding));

    wl_resource_set_implementation(tlRes, &kToplevelImpl, raw, [](wl_resource* r) {
        auto* tb = static_cast<ResourceBinding<XdgToplevelId>*>(wl_resource_get_user_data(r));
        if (!tb) {
            return;
        }
        XdgShellGlobal* const owner = tb->owner;
        if (tb->compositor) {
            tb->compositor->destroyXdgToplevel(tb->id);
        }
        if (owner) {
            owner->m_toplevelBindings.erase(r);
        }
    });
}

void XdgShellGlobal::popupReposition(wl_client* /*client*/, wl_resource* resource, wl_resource* positionerResource,
                                     std::uint32_t token)
{
    auto* b = static_cast<ResourceBinding<XdgPopupId>*>(wl_resource_get_user_data(resource));
    auto* pb = positionerResource
        ? static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(positionerResource))
        : nullptr;
    if (!b || !b->compositor) {
        return;
    }
    XdgPopupHot* const pop = b->compositor->xdgPopups().hot(b->id);
    XdgPopupCold* const popc = b->compositor->xdgPopups().cold(b->id);
    if (!pop || !popc) {
        return;
    }
    wl_resource* const wmBaseRes = (b->wmBase && b->wmBase->resource) ? b->wmBase->resource : resource;
    const XdgPositionerHot* const pos = pb ? b->compositor->xdgPositioners().hot(pb->id) : nullptr;
    if (!pos || pos->width <= 0 || pos->height <= 0 || !pos->hasAnchorRect) {
        wl_resource_post_error(wmBaseRes, XDG_WM_BASE_ERROR_INVALID_POSITIONER, "incomplete xdg_positioner");
        return;
    }

    pop->pendingGeometry = resolvePositionerGeometry(*pos);
    pop->hasPendingGeometry = true;
    pop->pendingGeometrySerial.reset();
    popc->repositionToken = token;
    const XdgSurfaceHot* const xdg = b->compositor->xdgSurfaces().hot(pop->xdgSurface);
    if (!xdg || !xdg->initialConfigureSent || xdg->queuedResets > 0) {
        return; // The popup is not mapped. The first configure of its next map carries the geometry.
    }
    pop->pendingGeometrySerial = b->compositor->xdgShell().sendPopupConfigure(
        b->id, pop->pendingGeometry.x, pop->pendingGeometry.y, pop->pendingGeometry.width, pop->pendingGeometry.height);
}

void XdgShellGlobal::xdgSurfaceGetPopup(wl_client* client, wl_resource* resource, std::uint32_t id,
                                        wl_resource* parentResource, wl_resource* positionerResource)
{
    auto* b = static_cast<ResourceBinding<XdgSurfaceId>*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource* const wmBaseRes = (b->wmBase && b->wmBase->resource) ? b->wmBase->resource : resource;

    auto* pb = positionerResource
        ? static_cast<ResourceBinding<XdgPositionerId>*>(wl_resource_get_user_data(positionerResource))
        : nullptr;
    const XdgPositionerHot* const pos = pb ? b->compositor->xdgPositioners().hot(pb->id) : nullptr;
    if (!pos || pos->width <= 0 || pos->height <= 0 || !pos->hasAnchorRect) {
        wl_resource_post_error(wmBaseRes, XDG_WM_BASE_ERROR_INVALID_POSITIONER, "incomplete xdg_positioner");
        return;
    }

    XdgSurfaceId parentId;
    if (parentResource) {
        auto* parentXdg = static_cast<ResourceBinding<XdgSurfaceId>*>(wl_resource_get_user_data(parentResource));
        const XdgSurfaceHot* const parentHot = parentXdg ? b->compositor->xdgSurfaces().hot(parentXdg->id) : nullptr;
        if (!parentXdg || parentXdg->id == b->id || !parentHot
            || (!parentHot->toplevel.isValid() && !parentHot->popup.isValid())) {
            wl_resource_post_error(wmBaseRes, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT,
                                   "popup parent must be a constructed xdg_toplevel or xdg_popup");
            return;
        }
        parentId = parentXdg->id;
    }

    wl_resource* const popRes = wl_resource_create(client, &xdg_popup_interface, wl_resource_get_version(resource), id);
    if (!popRes) {
        wl_client_post_no_memory(client);
        return;
    }
    const RectI geom = resolvePositionerGeometry(*pos);
    const XdgPopupId popId = b->compositor->createXdgPopup(b->id, parentId, geom, popRes);
    if (!popId.isValid()) {
        wl_resource_destroy(popRes);
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "xdg_surface already has a role");
        return;
    }

    static const struct xdg_popup_interface kPopupImpl = {
        .destroy = resourceDestroy,
        .grab =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* /*seat*/, std::uint32_t /*serial*/) {
                auto* popb = static_cast<ResourceBinding<XdgPopupId>*>(wl_resource_get_user_data(r));
                if (!popb || !popb->compositor) {
                    return;
                }
                if (XdgPopupHot* p = popb->compositor->xdgPopups().hot(popb->id)) {
                    if (const SurfaceHot* sh = popb->compositor->surfaces().hot(p->surface)) {
                        if (sh->committed.mapped) {
                            wl_resource_post_error(r, XDG_POPUP_ERROR_INVALID_GRAB,
                                                   "xdg_popup.grab must be called before mapping");
                            return;
                        }
                    }
                    p->grabbed = true;
                }
            },
        .reposition = &XdgShellGlobal::popupReposition,
    };

    auto binding = std::make_unique<ResourceBinding<XdgPopupId>>(
        ResourceBinding<XdgPopupId>{b->owner, b->compositor, b->wmBase, popId});
    auto* const raw = binding.get();
    b->owner->m_popupBindings.emplace(popRes, std::move(binding));

    wl_resource_set_implementation(popRes, &kPopupImpl, raw, [](wl_resource* r) {
        auto* popb = static_cast<ResourceBinding<XdgPopupId>*>(wl_resource_get_user_data(r));
        if (!popb) {
            return;
        }
        XdgShellGlobal* const owner = popb->owner;
        if (popb->compositor) {
            popb->compositor->destroyXdgPopup(popb->id);
        }
        if (owner) {
            owner->m_popupBindings.erase(r);
        }
    });
}

// ── XdgShellGlobal lifecycle & configure helpers ─────────────────────────────

XdgShellGlobal::~XdgShellGlobal()
{
    destroy();
    clearBindings();
}

bool XdgShellGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_global = wl_global_create(display, &xdg_wm_base_interface, static_cast<int>(maxXdgWmBaseVersion()), this,
                                &XdgShellGlobal::bind);
    return m_global != nullptr;
}

void XdgShellGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void XdgShellGlobal::clearBindings()
{
    m_popupBindings.clear();
    m_toplevelBindings.clear();
    m_surfaceBindings.clear();
    m_positionerBindings.clear();
    m_wmBaseBindings.clear();
}

std::uint32_t XdgShellGlobal::sendToplevelStateConfigure(XdgToplevelId toplevelId)
{
    if (!m_compositor) {
        return 0;
    }
    const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(toplevelId);
    const XdgSurfaceHot* const xdg = tl ? m_compositor->xdgSurfaces().hot(tl->xdgSurface) : nullptr;
    if (!tl || !xdg || !xdg->initialConfigureSent) {
        return 0; // The first configure carries the states.
    }
    // While the client has not committed for the last configure, the view geometry still holds the
    // size before that configure. Repeat the configured size then. After that commit the view
    // geometry is the size that the client has, which it may have set itself.
    const bool configurePending = static_cast<std::int32_t>(xdg->lastAckedSerial - xdg->lastSentSerial) < 0;
    const ViewHot* const vh = m_compositor->views().hot(tl->view);
    if (configurePending || !vh) {
        return sendToplevelConfigure(toplevelId, tl->lastConfiguredWidth, tl->lastConfiguredHeight);
    }
    return sendToplevelConfigure(toplevelId, vh->geometry.width, vh->geometry.height);
}

bool XdgShellGlobal::wantsTiledStates(XdgToplevelId toplevelId) const
{
    if (!m_compositor) {
        return false;
    }
    const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(toplevelId);
    const XdgToplevelCold* const tlc = m_compositor->xdgToplevels().cold(toplevelId);
    // A tiled window has neighbors on its edges: the client drops its shadows and resize margins there, so they
    // do not draw over or take input from the next tile.
    return tl && tlc && tlc->resource && !tl->maximized && !tl->fullscreen
        && wl_resource_get_version(tlc->resource) >= XDG_TOPLEVEL_STATE_TILED_LEFT_SINCE_VERSION
        && m_compositor->isViewTiled(tl->view);
}

std::uint32_t XdgShellGlobal::sendToplevelConfigure(XdgToplevelId toplevelId, std::int32_t width, std::int32_t height)
{
    if (!m_compositor) {
        return 0;
    }
    XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(toplevelId);
    const XdgToplevelCold* const tlc = m_compositor->xdgToplevels().cold(toplevelId);
    if (!tl || !tlc || !tlc->resource) {
        return 0;
    }
    XdgSurfaceHot* const xdg = m_compositor->xdgSurfaces().hot(tl->xdgSurface);
    XdgSurfaceCold* const xdgc = m_compositor->xdgSurfaces().cold(tl->xdgSurface);
    if (!xdg || !xdgc || !xdgc->resource) {
        return 0;
    }

    if (wl_resource_get_version(tlc->resource) >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
        wl_array caps;
        wl_array_init(&caps);
        auto pushCap = [&](std::uint32_t cap) {
            auto* slot = static_cast<std::uint32_t*>(wl_array_add(&caps, sizeof(std::uint32_t)));
            if (slot) {
                *slot = cap;
            }
        };
        pushCap(XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE);
        pushCap(XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
        xdg_toplevel_send_wm_capabilities(tlc->resource, &caps);
        wl_array_release(&caps);
    }

    wl_array states;
    wl_array_init(&states);
    auto pushState = [&](std::uint32_t st) {
        auto* slot = static_cast<std::uint32_t*>(wl_array_add(&states, sizeof(std::uint32_t)));
        if (slot) {
            *slot = st;
        }
    };
    if (tl->maximized) {
        pushState(XDG_TOPLEVEL_STATE_MAXIMIZED);
    }
    if (tl->fullscreen) {
        pushState(XDG_TOPLEVEL_STATE_FULLSCREEN);
    }
    if (tl->resizing) {
        pushState(XDG_TOPLEVEL_STATE_RESIZING);
    }
    if (tl->activated) {
        pushState(XDG_TOPLEVEL_STATE_ACTIVATED);
    }
    const bool tiled = wantsTiledStates(toplevelId);
    if (tiled) {
        pushState(XDG_TOPLEVEL_STATE_TILED_LEFT);
        pushState(XDG_TOPLEVEL_STATE_TILED_RIGHT);
        pushState(XDG_TOPLEVEL_STATE_TILED_TOP);
        pushState(XDG_TOPLEVEL_STATE_TILED_BOTTOM);
#ifdef XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT_SINCE_VERSION
        if (wl_resource_get_version(tlc->resource) >= XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT_SINCE_VERSION) {
            pushState(XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT);
            pushState(XDG_TOPLEVEL_STATE_CONSTRAINED_RIGHT);
            pushState(XDG_TOPLEVEL_STATE_CONSTRAINED_TOP);
            pushState(XDG_TOPLEVEL_STATE_CONSTRAINED_BOTTOM);
        }
#endif
    }
    xdg_toplevel_send_configure(tlc->resource, width, height, &states);
    wl_array_release(&states);

    tl->lastConfiguredWidth = width;
    tl->lastConfiguredHeight = height;
    tl->lastConfiguredResizing = tl->resizing;
    tl->lastConfiguredTiled = tiled;

    const std::uint32_t serial = m_compositor->display().nextSerial();
    xdg->lastSentSerial = serial;
    xdgc->configureSerials.add(serial);
    xdg_surface_send_configure(xdgc->resource, serial);
    return serial;
}

std::uint32_t XdgShellGlobal::sendPopupConfigure(XdgPopupId popupId, std::int32_t x, std::int32_t y, std::int32_t width,
                                                 std::int32_t height)
{
    if (!m_compositor) {
        return 0;
    }
    const XdgPopupHot* const pop = m_compositor->xdgPopups().hot(popupId);
    XdgPopupCold* const popc = m_compositor->xdgPopups().cold(popupId);
    if (!pop || !popc || !popc->resource) {
        return 0;
    }
    XdgSurfaceHot* const xdg = m_compositor->xdgSurfaces().hot(pop->xdgSurface);
    XdgSurfaceCold* const xdgc = m_compositor->xdgSurfaces().cold(pop->xdgSurface);
    if (!xdg || !xdgc || !xdgc->resource) {
        return 0;
    }

    if (const std::optional<std::uint32_t> token = std::exchange(popc->repositionToken, std::nullopt);
        token && wl_resource_get_version(popc->resource) >= XDG_POPUP_REPOSITIONED_SINCE_VERSION) {
        xdg_popup_send_repositioned(popc->resource, *token);
    }
    xdg_popup_send_configure(popc->resource, x, y, width, height);
    const std::uint32_t serial = m_compositor->display().nextSerial();
    xdg->lastSentSerial = serial;
    xdgc->configureSerials.add(serial);
    xdg_surface_send_configure(xdgc->resource, serial);
    return serial;
}

void XdgShellGlobal::sendToplevelClose(XdgToplevelId toplevelId)
{
    if (!m_compositor) {
        return;
    }
    if (const XdgToplevelCold* const tlc = m_compositor->xdgToplevels().cold(toplevelId)) {
        if (tlc->resource) {
            xdg_toplevel_send_close(tlc->resource);
        }
    }
}

void XdgShellGlobal::sendPopupDone(XdgPopupId popupId)
{
    if (!m_compositor) {
        return;
    }
    if (const XdgPopupCold* const popc = m_compositor->xdgPopups().cold(popupId)) {
        if (popc->resource) {
            xdg_popup_send_popup_done(popc->resource);
        }
    }
}

XdgToplevelId XdgShellGlobal::toplevelIdFromResource(wl_resource* resource) const noexcept
{
    if (!resource) {
        return {};
    }
    const auto it = m_toplevelBindings.find(resource);
    if (it == m_toplevelBindings.end() || !it->second) {
        return {};
    }
    return it->second->id;
}

XdgPopupId XdgShellGlobal::popupIdFromResource(wl_resource* resource) const noexcept
{
    if (!resource) {
        return {};
    }
    const auto it = m_popupBindings.find(resource);
    if (it == m_popupBindings.end() || !it->second) {
        return {};
    }
    return it->second->id;
}

void XdgShellGlobal::postWmBaseError(XdgSurfaceId xdgSurfaceId, std::uint32_t errorCode, const char* message) const
{
    if (!m_compositor || !xdgSurfaceId.isValid()) {
        return;
    }
    const XdgSurfaceCold* const xdgc = m_compositor->xdgSurfaces().cold(xdgSurfaceId);
    if (!xdgc || !xdgc->resource) {
        return;
    }
    const auto it = m_surfaceBindings.find(xdgc->resource);
    if (it != m_surfaceBindings.end() && it->second && it->second->wmBase && it->second->wmBase->resource) {
        wl_resource_post_error(it->second->wmBase->resource, errorCode, "%s", message);
        return;
    }
    wl_resource_post_error(xdgc->resource, XDG_SURFACE_ERROR_NOT_CONSTRUCTED, "%s", message);
}

void XdgShellGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgShellGlobal*>(data);
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }

    static const struct xdg_wm_base_interface kWmBaseImpl = {
        .destroy = &XdgShellGlobal::wmBaseDestroy,
        .create_positioner = &XdgShellGlobal::wmBaseCreatePositioner,
        .get_xdg_surface = &XdgShellGlobal::wmBaseGetXdgSurface,
        .pong = [](wl_client*, wl_resource*, std::uint32_t) { },
    };

    const std::uint32_t boundVer = std::min(version, maxXdgWmBaseVersion());
    wl_resource* const res = wl_resource_create(client, &xdg_wm_base_interface, static_cast<int>(boundVer), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto binding = std::make_unique<WmBaseBinding>(WmBaseBinding{self, self->m_compositor, res, 0});
    WmBaseBinding* const raw = binding.get();
    self->m_wmBaseBindings.emplace(res, std::move(binding));

    wl_resource_set_implementation(res, &kWmBaseImpl, raw, [](wl_resource* r) {
        auto* wb = static_cast<WmBaseBinding*>(wl_resource_get_user_data(r));
        if (!wb) {
            return;
        }
        XdgShellGlobal* const owner = wb->owner;
        // Clear dangling wmBase pointers on any surviving child bindings if a client
        // disconnected abruptly before destroying xdg_surface resources.
        if (owner) {
            for (auto& [sr, sb] : owner->m_surfaceBindings) {
                if (sb && sb->wmBase == wb) {
                    sb->wmBase = nullptr;
                }
            }
            for (auto& [tr, tb] : owner->m_toplevelBindings) {
                if (tb && tb->wmBase == wb) {
                    tb->wmBase = nullptr;
                }
            }
            for (auto& [pr, pb] : owner->m_popupBindings) {
                if (pb && pb->wmBase == wb) {
                    pb->wmBase = nullptr;
                }
            }
            for (auto& [posr, posb] : owner->m_positionerBindings) {
                if (posb && posb->wmBase == wb) {
                    posb->wmBase = nullptr;
                }
            }
            owner->m_wmBaseBindings.erase(r);
        }
    });
}

} // namespace Phosphor
