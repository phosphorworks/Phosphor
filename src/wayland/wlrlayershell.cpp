// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlrLayerShell.h>

#include <core/Compositor.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define namespace namespace_
#include "wlr-layer-shell-unstable-v1-server-protocol.h"
#undef namespace
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#include <wayland-server-core.h>

#include <algorithm>

namespace Phosphor {

namespace {

[[nodiscard]] std::uint32_t maxLayerShellVersion() noexcept
{
#ifdef ZWLR_LAYER_SURFACE_V1_SET_EXCLUSIVE_EDGE_SINCE_VERSION
    constexpr std::uint32_t kTarget = WlrLayerShellGlobal::Version;
#else
    constexpr std::uint32_t kTarget = 4;
#endif
    return std::min<std::uint32_t>(kTarget, static_cast<std::uint32_t>(zwlr_layer_shell_v1_interface.version));
}

[[nodiscard]] bool isValidLayer(std::uint32_t layer) noexcept
{
    return layer <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
}

} // namespace

WlrLayerShellGlobal::~WlrLayerShellGlobal()
{
    destroy();
    clearBindings();
}

bool WlrLayerShellGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_global = wl_global_create(display, &zwlr_layer_shell_v1_interface, static_cast<int>(maxLayerShellVersion()), this,
                                &bindShell);
    return m_global != nullptr;
}

void WlrLayerShellGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void WlrLayerShellGlobal::clearBindings()
{
    for (auto& [res, _] : m_bindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bindings.clear();
    m_compositor = nullptr;
}

std::uint32_t WlrLayerShellGlobal::sendConfigure(LayerSurfaceId layerId, std::uint32_t width, std::uint32_t height)
{
    if (!m_compositor) {
        return 0;
    }
    LayerSurfaceHot* const lh = m_compositor->layerSurfaces().hot(layerId);
    LayerSurfaceCold* const lc = m_compositor->layerSurfaces().cold(layerId);
    if (!lh || !lc || !lc->resource || lh->closed) {
        return 0;
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    lh->lastSentSerial = serial;
    lh->lastSentWidth = width;
    lh->lastSentHeight = height;
    lh->initialConfigureSent = true;
    lc->pendingConfigureSerials.push_back(serial);
    if (lc->pendingConfigureSerials.size() > 128) {
        lc->pendingConfigureSerials.erase(lc->pendingConfigureSerials.begin());
    }
    zwlr_layer_surface_v1_send_configure(lc->resource, serial, width, height);
    return serial;
}

void WlrLayerShellGlobal::sendClosed(LayerSurfaceId layerId)
{
    if (!m_compositor) {
        return;
    }
    LayerSurfaceHot* const lh = m_compositor->layerSurfaces().hot(layerId);
    LayerSurfaceCold* const lc = m_compositor->layerSurfaces().cold(layerId);
    if (!lh || !lc || !lc->resource || lh->closed) {
        return;
    }
    lh->closed = true;
    zwlr_layer_surface_v1_send_closed(lc->resource);
}

void WlrLayerShellGlobal::bindShell(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlrLayerShellGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &zwlr_layer_shell_v1_interface,
                                          static_cast<int>(std::min(version, maxLayerShellVersion())), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwlr_layer_shell_v1_interface kShellIface = {
        .get_layer_surface = &shellGetLayerSurface,
        .destroy = &shellDestroy,
    };
    wl_resource_set_implementation(res, &kShellIface, self, nullptr);
}

void WlrLayerShellGlobal::shellDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlrLayerShellGlobal::shellGetLayerSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                               wl_resource* surfaceRes, wl_resource* outputRes, std::uint32_t layer,
                                               const char* namespaceName)
{
    auto* self = static_cast<WlrLayerShellGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    if (!isValidLayer(layer)) {
        wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER, "invalid layer value");
        return;
    }
    // Privileged policy (workspace#6): sandboxed clients cannot create OVERLAY layer surfaces.
    if (layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY && !self->m_compositor->isClientPrivileged(client)) {
        wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
                               "overlay layer is restricted to privileged clients");
        return;
    }

    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    const SurfaceHot* const sh = surfId.isValid() ? self->m_compositor->surfaces().hot(surfId) : nullptr;
    const SurfaceCold* const sc = surfId.isValid() ? self->m_compositor->surfaces().cold(surfId) : nullptr;
    if (!sh || !sc) {
        return;
    }
    if (sh->role != SurfaceRole::None) {
        wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_ROLE, "wl_surface already has a role");
        return;
    }
    if (sh->committed.mapped || sh->committed.buffer.isValid()
        || (sc->pending.bufferAttached && sc->pending.buffer.isValid())) {
        wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED,
                               "wl_surface already has a buffer attached");
        return;
    }

    OutputId targetOutput;
    if (outputRes) {
        targetOutput = self->m_compositor->outputManager().outputIdFromResource(outputRes);
    } else if (!self->m_compositor->outputs().empty()) {
        targetOutput = self->m_compositor->outputs().ids().front();
    }

    wl_resource* lsRes =
        wl_resource_create(client, &zwlr_layer_surface_v1_interface, wl_resource_get_version(resource), id);
    if (!lsRes) {
        wl_client_post_no_memory(client);
        return;
    }

    const LayerSurfaceId lsId =
        self->m_compositor->createLayerSurface(surfId, targetOutput, layer, namespaceName ? namespaceName : "", lsRes);
    if (!lsId.isValid()) {
        wl_resource_destroy(lsRes);
        wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_ROLE, "failed to assign layer surface role");
        return;
    }

    auto binding = std::make_unique<LayerSurfaceBinding>();
    binding->owner = self;
    binding->id = lsId;
    LayerSurfaceBinding* raw = binding.get();
    self->m_bindings[lsRes] = std::move(binding);

    static constexpr struct zwlr_layer_surface_v1_interface kLsIface = {
        .set_size = &lsSetSize,
        .set_anchor = &lsSetAnchor,
        .set_exclusive_zone = &lsSetExclusiveZone,
        .set_margin = &lsSetMargin,
        .set_keyboard_interactivity = &lsSetKeyboardInteractivity,
        .get_popup = &lsGetPopup,
        .ack_configure = &lsAckConfigure,
        .destroy = &lsDestroy,
        .set_layer = &lsSetLayer,
#ifdef ZWLR_LAYER_SURFACE_V1_SET_EXCLUSIVE_EDGE_SINCE_VERSION
        .set_exclusive_edge = &lsSetExclusiveEdge,
#endif
    };
    wl_resource_set_implementation(lsRes, &kLsIface, raw, [](wl_resource* r) {
        auto* b = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlrLayerShellGlobal* owner = b->owner;
        const LayerSurfaceId lid = b->id;
        if (owner->m_compositor) {
            owner->m_compositor->destroyLayerSurface(lid);
        }
        owner->m_bindings.erase(r);
    });

    if (!targetOutput.isValid()) {
        self->sendClosed(lsId);
    }
}

void WlrLayerShellGlobal::lsSetSize(wl_client*, wl_resource* resource, std::uint32_t width, std::uint32_t height)
{
    auto* bind = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    const LayerSurfaceHot* const lh = bind->owner->m_compositor->layerSurfaces().hot(bind->id);
    SurfaceCold* const sc = lh ? bind->owner->m_compositor->surfaces().cold(lh->surface) : nullptr;
    if (!sc) {
        return;
    }
    sc->pending.layerState.sizeChanged = true;
    sc->pending.layerState.desiredWidth = width;
    sc->pending.layerState.desiredHeight = height;
}

void WlrLayerShellGlobal::lsSetAnchor(wl_client*, wl_resource* resource, std::uint32_t anchor)
{
    constexpr std::uint32_t kAllAnchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
        | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    if ((anchor & ~kAllAnchors) != 0) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR, "invalid anchor bitmask");
        return;
    }
    auto* bind = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    const LayerSurfaceHot* const lh = bind->owner->m_compositor->layerSurfaces().hot(bind->id);
    SurfaceCold* const sc = lh ? bind->owner->m_compositor->surfaces().cold(lh->surface) : nullptr;
    if (!sc) {
        return;
    }
    sc->pending.layerState.anchorChanged = true;
    sc->pending.layerState.anchor = anchor;
}

void WlrLayerShellGlobal::lsSetExclusiveZone(wl_client*, wl_resource* resource, std::int32_t zone)
{
    auto* bind = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    const LayerSurfaceHot* const lh = bind->owner->m_compositor->layerSurfaces().hot(bind->id);
    SurfaceCold* const sc = lh ? bind->owner->m_compositor->surfaces().cold(lh->surface) : nullptr;
    if (!sc) {
        return;
    }
    sc->pending.layerState.exclusiveZoneChanged = true;
    sc->pending.layerState.exclusiveZone = zone;
}

void WlrLayerShellGlobal::lsSetMargin(wl_client*, wl_resource* resource, std::int32_t top, std::int32_t right,
                                      std::int32_t bottom, std::int32_t left)
{
    auto* bind = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    const LayerSurfaceHot* const lh = bind->owner->m_compositor->layerSurfaces().hot(bind->id);
    SurfaceCold* const sc = lh ? bind->owner->m_compositor->surfaces().cold(lh->surface) : nullptr;
    if (!sc) {
        return;
    }
    sc->pending.layerState.marginChanged = true;
    sc->pending.layerState.marginTop = top;
    sc->pending.layerState.marginRight = right;
    sc->pending.layerState.marginBottom = bottom;
    sc->pending.layerState.marginLeft = left;
}

void WlrLayerShellGlobal::lsSetKeyboardInteractivity(wl_client*, wl_resource* resource, std::uint32_t mode)
{
    const int ver = wl_resource_get_version(resource);
    const std::uint32_t maxMode = (ver >= ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND_SINCE_VERSION)
        ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND
        : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE;
    if (mode > maxMode) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY,
                               "invalid keyboard interactivity mode");
        return;
    }
    auto* bind = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    const LayerSurfaceHot* const lh = bind->owner->m_compositor->layerSurfaces().hot(bind->id);
    SurfaceCold* const sc = lh ? bind->owner->m_compositor->surfaces().cold(lh->surface) : nullptr;
    if (!sc) {
        return;
    }
    sc->pending.layerState.keyboardInteractivityChanged = true;
    sc->pending.layerState.keyboardInteractivity = mode;
}

void WlrLayerShellGlobal::lsGetPopup(wl_client*, wl_resource* resource, wl_resource* popupRes)
{
    auto* bind = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor || !popupRes) {
        return;
    }
    const LayerSurfaceHot* const lh = bind->owner->m_compositor->layerSurfaces().hot(bind->id);
    if (!lh || lh->closed) {
        return;
    }
    const XdgPopupId popId = bind->owner->m_compositor->xdgShell().popupIdFromResource(popupRes);
    if (!popId.isValid()) {
        return;
    }
    if (!bind->owner->m_compositor->attachPopupToLayerSurface(popId, bind->id)) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                               "xdg_popup already has a parent or has already been committed");
    }
}

void WlrLayerShellGlobal::lsAckConfigure(wl_client*, wl_resource* resource, std::uint32_t serial)
{
    auto* bind = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    const LayerSurfaceHot* const lh = bind->owner->m_compositor->layerSurfaces().hot(bind->id);
    LayerSurfaceCold* const lc = bind->owner->m_compositor->layerSurfaces().cold(bind->id);
    if (!lh || !lc) {
        return;
    }
    auto it = std::find(lc->pendingConfigureSerials.begin(), lc->pendingConfigureSerials.end(), serial);
    if (it == lc->pendingConfigureSerials.end()) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                               "unknown layer_surface configure serial");
        return;
    }
    lc->pendingConfigureSerials.erase(lc->pendingConfigureSerials.begin(), std::next(it));
    if (SurfaceCold* const sc = bind->owner->m_compositor->surfaces().cold(lh->surface)) {
        sc->pending.layerState.hasAckedSerial = true;
        sc->pending.layerState.ackedSerial = serial;
    }
}

void WlrLayerShellGlobal::lsDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlrLayerShellGlobal::lsSetLayer(wl_client* client, wl_resource* resource, std::uint32_t layer)
{
    auto* bind = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (!isValidLayer(layer)) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE, "invalid layer value");
        return;
    }
    if (layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY && !bind->owner->m_compositor->isClientPrivileged(client)) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                               "overlay layer is restricted to privileged clients");
        return;
    }
    const LayerSurfaceHot* const lh = bind->owner->m_compositor->layerSurfaces().hot(bind->id);
    SurfaceCold* const sc = lh ? bind->owner->m_compositor->surfaces().cold(lh->surface) : nullptr;
    if (!sc) {
        return;
    }
    sc->pending.layerState.layerChanged = true;
    sc->pending.layerState.layer = layer;
}

void WlrLayerShellGlobal::lsSetExclusiveEdge(wl_client*, wl_resource* resource, std::uint32_t edge)
{
    const bool validSingleOrZero = (edge == 0u) || (edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP)
        || (edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) || (edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT)
        || (edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    if (!validSingleOrZero) {
#ifdef ZWLR_LAYER_SURFACE_V1_SET_EXCLUSIVE_EDGE_SINCE_VERSION
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE,
                               "exclusive edge must be 0 or a single anchor edge");
#endif
        return;
    }
    auto* bind = static_cast<LayerSurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    const LayerSurfaceHot* const lh = bind->owner->m_compositor->layerSurfaces().hot(bind->id);
    SurfaceCold* const sc = lh ? bind->owner->m_compositor->surfaces().cold(lh->surface) : nullptr;
    if (!sc) {
        return;
    }
    sc->pending.layerState.exclusiveEdgeChanged = true;
    sc->pending.layerState.exclusiveEdge = edge;
}

} // namespace Phosphor
