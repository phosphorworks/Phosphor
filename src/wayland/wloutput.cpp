// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlOutput.h>
#include <core/Compositor.h>

#include "xdg-output-unstable-v1-server-protocol.h"
#include <wayland-server-protocol.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace Phosphor {

namespace {

void removeResource(std::vector<wl_resource*>& list, wl_resource* res)
{
    list.erase(std::remove(list.begin(), list.end(), res), list.end());
}

void wlOutputRelease(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

const struct wl_output_interface kWlOutputImpl = {
    .release = wlOutputRelease,
};

void xdgOutputDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

const struct zxdg_output_v1_interface kXdgOutputImpl = {
    .destroy = xdgOutputDestroy,
};

void xdgOutputManagerDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace

WlOutputManager::~WlOutputManager()
{
    destroy();
}

bool WlOutputManager::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_display = display;
    m_xdgOutputManagerGlobal = wl_global_create(display, &zxdg_output_manager_v1_interface, XdgOutputManagerVersion,
                                                this, &WlOutputManager::bindXdgOutputManager);
    return m_xdgOutputManagerGlobal != nullptr;
}

void WlOutputManager::destroy()
{
    for (auto& [id, binding] : m_outputs) {
        for (wl_resource* res : binding->wlOutputResources) {
            wl_resource_set_user_data(res, nullptr);
        }
        for (wl_resource* res : binding->xdgOutputResources) {
            wl_resource_set_user_data(res, nullptr);
        }
        if (binding->global) {
            wl_global_destroy(binding->global);
            binding->global = nullptr;
        }
    }
    m_outputs.clear();
    for (wl_global* const global : m_withdrawnGlobals) {
        wl_global_destroy(global);
    }
    m_withdrawnGlobals.clear();
    if (m_xdgOutputManagerGlobal) {
        wl_global_destroy(m_xdgOutputManagerGlobal);
        m_xdgOutputManagerGlobal = nullptr;
    }
    m_display = nullptr;
    m_xwaylandClient = nullptr;
    m_xwaylandScale = 1.0;
    m_compositor = nullptr;
}

double WlOutputManager::scaleForClient(const wl_client* client) const noexcept
{
    if (client && m_xwaylandClient && client == m_xwaylandClient && std::isfinite(m_xwaylandScale)
        && m_xwaylandScale >= 1.0) {
        return m_xwaylandScale;
    }
    return 1.0;
}

void WlOutputManager::setXwaylandClient(wl_client* client) noexcept
{
    m_xwaylandClient = client;
}

void WlOutputManager::setXwaylandScale(double scale)
{
    const double clamped = (std::isfinite(scale) && scale >= 1.0) ? std::clamp(scale, 1.0, 4.0) : 1.0;
    if (std::abs(clamped - m_xwaylandScale) < 1e-6) {
        return;
    }
    m_xwaylandScale = clamped;
    if (!m_compositor || !m_xwaylandClient) {
        return;
    }
    for (const auto& [outId, binding] : m_outputs) {
        if (!binding) {
            continue;
        }
        for (wl_resource* res : binding->wlOutputResources) {
            if (wl_resource_get_client(res) == m_xwaylandClient) {
                sendWlOutputInfo(*m_compositor, outId, res, /*isInitial=*/false, /*sendDone=*/false, clamped);
            }
        }
        for (wl_resource* xdgRes : binding->xdgOutputResources) {
            if (wl_resource_get_client(xdgRes) == m_xwaylandClient) {
                sendXdgOutputInfo(*m_compositor, outId, xdgRes, nullptr, /*isInitial=*/false, clamped);
            }
        }
        for (wl_resource* res : binding->wlOutputResources) {
            if (wl_resource_get_client(res) == m_xwaylandClient
                && wl_resource_get_version(res) >= WL_OUTPUT_DONE_SINCE_VERSION) {
                wl_output_send_done(res);
            }
        }
    }
}

bool WlOutputManager::publishOutput(OutputId outputId)
{
    if (!m_display || !m_compositor || !m_compositor->outputs().alive(outputId)) {
        return false;
    }
    auto binding = std::make_unique<OutputBindingData>();
    binding->manager = this;
    binding->outputId = outputId;
    binding->global = wl_global_create(m_display, &wl_output_interface, WlOutputVersion, binding.get(),
                                       &WlOutputManager::bindWlOutput);
    if (!binding->global) {
        return false;
    }
    m_outputs.emplace(outputId, std::move(binding));
    return true;
}

void WlOutputManager::unpublishOutput(OutputId outputId)
{
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end()) {
        return;
    }
    for (wl_resource* res : it->second->wlOutputResources) {
        wl_resource_set_user_data(res, nullptr);
    }
    for (wl_resource* res : it->second->xdgOutputResources) {
        wl_resource_set_user_data(res, nullptr);
    }
    if (wl_global* const global = std::exchange(it->second->global, nullptr)) {
        // A client can bind the global before it reads that the output is gone. libwayland ends a client that binds a
        // destroyed global, and for Xwayland that ends every X11 window. So the global stays, and no client sees it.
        wl_global_set_user_data(global, nullptr);
        wl_global_remove(global);
        m_withdrawnGlobals.push_back(global);
        if (m_withdrawnGlobals.size() > MaxWithdrawnGlobals) {
            wl_global_destroy(m_withdrawnGlobals.front());
            m_withdrawnGlobals.pop_front();
        }
    }
    m_outputs.erase(it);
}

void WlOutputManager::notifyOutputUpdated(OutputId outputId)
{
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end() || !m_compositor) {
        return;
    }
    // Emit wl_output updates without done, then zxdg_output updates (emitting
    // zxdg_output.done only for v < 3), then a single wl_output.done per bound
    // wl_output so v3 zxdg_output clients receive one synchronized commit.
    for (wl_resource* res : it->second->wlOutputResources) {
        const double s = scaleForClient(wl_resource_get_client(res));
        sendWlOutputInfo(*m_compositor, outputId, res, /*isInitial=*/false, /*sendDone=*/false, s);
    }
    for (wl_resource* xdgRes : it->second->xdgOutputResources) {
        const double s = scaleForClient(wl_resource_get_client(xdgRes));
        sendXdgOutputInfo(*m_compositor, outputId, xdgRes, nullptr, /*isInitial=*/false, s);
    }
    for (wl_resource* res : it->second->wlOutputResources) {
        if (wl_resource_get_version(res) >= WL_OUTPUT_DONE_SINCE_VERSION) {
            wl_output_send_done(res);
        }
    }
}

std::vector<wl_resource*> WlOutputManager::outputResourcesForClient(OutputId outputId, wl_client* client) const
{
    std::vector<wl_resource*> result;
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end()) {
        return result;
    }
    for (wl_resource* res : it->second->wlOutputResources) {
        if (wl_resource_get_client(res) == client) {
            result.push_back(res);
        }
    }
    return result;
}

void WlOutputManager::sendWlOutputInfo(Compositor& compositor, OutputId outputId, wl_resource* resource, bool isInitial,
                                       bool sendDone, double xwaylandScale)
{
    const OutputHot* const hot = compositor.outputs().hot(outputId);
    const OutputCold* const cold = compositor.outputs().cold(outputId);
    if (!hot || !cold) {
        return;
    }
    const int version = wl_resource_get_version(resource);
    const bool scaledForXwayland = (xwaylandScale > 1.0001);
    const std::int32_t geomX = scaledForXwayland
        ? static_cast<std::int32_t>(std::lround(static_cast<double>(hot->logicalGeometry.x) * xwaylandScale))
        : hot->logicalGeometry.x;
    const std::int32_t geomY = scaledForXwayland
        ? static_cast<std::int32_t>(std::lround(static_cast<double>(hot->logicalGeometry.y) * xwaylandScale))
        : hot->logicalGeometry.y;
    std::int32_t modeW = scaledForXwayland
        ? std::max<std::int32_t>(
              1,
              static_cast<std::int32_t>(std::lround(static_cast<double>(hot->logicalGeometry.width) * xwaylandScale)))
        : hot->pixelWidth;
    std::int32_t modeH = scaledForXwayland
        ? std::max<std::int32_t>(
              1,
              static_cast<std::int32_t>(std::lround(static_cast<double>(hot->logicalGeometry.height) * xwaylandScale)))
        : hot->pixelHeight;
    if (scaledForXwayland
        && (hot->transform == WL_OUTPUT_TRANSFORM_90 || hot->transform == WL_OUTPUT_TRANSFORM_270
            || hot->transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 || hot->transform == WL_OUTPUT_TRANSFORM_FLIPPED_270)) {
        std::swap(modeW, modeH);
    }
    const std::int32_t wlScale = scaledForXwayland ? 1 : hot->wlScale;

    wl_output_send_geometry(resource, geomX, geomY, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, cold->make.c_str(),
                            cold->model.c_str(), hot->transform);
    wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, modeW, modeH, hot->refreshMilliHz);

    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) {
        wl_output_send_scale(resource, wlScale);
    }
    if (isInitial && version >= WL_OUTPUT_NAME_SINCE_VERSION) {
        wl_output_send_name(resource, cold->name.c_str());
    }
    if (version >= WL_OUTPUT_DESCRIPTION_SINCE_VERSION) {
        wl_output_send_description(resource, cold->description.c_str());
    }
    if (sendDone && version >= WL_OUTPUT_DONE_SINCE_VERSION) {
        wl_output_send_done(resource);
    }
}

void WlOutputManager::sendXdgOutputInfo(Compositor& compositor, OutputId outputId, wl_resource* xdgResource,
                                        wl_resource* wlOutputResource, bool isInitial, double xwaylandScale)
{
    const OutputHot* const hot = compositor.outputs().hot(outputId);
    const OutputCold* const cold = compositor.outputs().cold(outputId);
    if (!hot || !cold) {
        return;
    }
    const int version = wl_resource_get_version(xdgResource);
    const bool scaledForXwayland = (xwaylandScale > 1.0001);
    const std::int32_t lx = scaledForXwayland
        ? static_cast<std::int32_t>(std::lround(static_cast<double>(hot->logicalGeometry.x) * xwaylandScale))
        : hot->logicalGeometry.x;
    const std::int32_t ly = scaledForXwayland
        ? static_cast<std::int32_t>(std::lround(static_cast<double>(hot->logicalGeometry.y) * xwaylandScale))
        : hot->logicalGeometry.y;
    const std::int32_t lw = scaledForXwayland
        ? std::max<std::int32_t>(
              1,
              static_cast<std::int32_t>(std::lround(static_cast<double>(hot->logicalGeometry.width) * xwaylandScale)))
        : hot->logicalGeometry.width;
    const std::int32_t lh = scaledForXwayland
        ? std::max<std::int32_t>(
              1,
              static_cast<std::int32_t>(std::lround(static_cast<double>(hot->logicalGeometry.height) * xwaylandScale)))
        : hot->logicalGeometry.height;

    zxdg_output_v1_send_logical_position(xdgResource, lx, ly);
    zxdg_output_v1_send_logical_size(xdgResource, lw, lh);

    if (isInitial && version >= ZXDG_OUTPUT_V1_NAME_SINCE_VERSION) {
        zxdg_output_v1_send_name(xdgResource, cold->name.c_str());
    }
    if (version >= ZXDG_OUTPUT_V1_DESCRIPTION_SINCE_VERSION) {
        zxdg_output_v1_send_description(xdgResource, cold->description.c_str());
    }

    if (version >= 3) {
        if (wlOutputResource && wl_resource_get_version(wlOutputResource) >= WL_OUTPUT_DONE_SINCE_VERSION) {
            wl_output_send_done(wlOutputResource);
        }
    } else {
        zxdg_output_v1_send_done(xdgResource);
    }
}

void WlOutputManager::bindWlOutput(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* binding = static_cast<OutputBindingData*>(data);
    wl_resource* const res = wl_resource_create(client, &wl_output_interface, static_cast<int>(version), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kWlOutputImpl, binding, [](wl_resource* r) {
        if (auto* b = static_cast<OutputBindingData*>(wl_resource_get_user_data(r))) {
            removeResource(b->wlOutputResources, r);
            if (b->manager && b->manager->m_compositor) {
                b->manager->m_compositor->onWlOutputResourceDestroyed(r);
            }
        }
    });
    if (!binding || !binding->manager || !binding->manager->m_compositor) {
        // The output is gone (see unpublishOutput). The client has its object, and reads the removal next.
        return;
    }
    binding->wlOutputResources.push_back(res);
    const double xwScale = binding->manager->scaleForClient(client);
    sendWlOutputInfo(*binding->manager->m_compositor, binding->outputId, res, /*isInitial=*/true, /*sendDone=*/true,
                     xwScale);
    binding->manager->m_compositor->onWlOutputResourceBound(binding->outputId, res);
}

void WlOutputManager::bindXdgOutputManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* manager = static_cast<WlOutputManager*>(data);
    wl_resource* const res =
        wl_resource_create(client, &zxdg_output_manager_v1_interface, static_cast<int>(version), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }

    static const struct zxdg_output_manager_v1_interface kManagerImpl = {
        .destroy = xdgOutputManagerDestroy,
        .get_xdg_output =
            [](wl_client* c, wl_resource* managerRes, std::uint32_t xdgId, wl_resource* wlOutputRes) {
                auto* mgr = static_cast<WlOutputManager*>(wl_resource_get_user_data(managerRes));
                auto* binding = static_cast<OutputBindingData*>(wl_resource_get_user_data(wlOutputRes));
                wl_resource* const xdgRes =
                    wl_resource_create(c, &zxdg_output_v1_interface, wl_resource_get_version(managerRes), xdgId);
                if (!xdgRes) {
                    wl_client_post_no_memory(c);
                    return;
                }
                wl_resource_set_implementation(xdgRes, &kXdgOutputImpl, binding, [](wl_resource* r) {
                    if (auto* b = static_cast<OutputBindingData*>(wl_resource_get_user_data(r))) {
                        removeResource(b->xdgOutputResources, r);
                    }
                });
                if (mgr && mgr->m_compositor && binding) {
                    binding->xdgOutputResources.push_back(xdgRes);
                    const double xwScale = mgr->scaleForClient(c);
                    sendXdgOutputInfo(*mgr->m_compositor, binding->outputId, xdgRes, wlOutputRes, /*isInitial=*/true,
                                      xwScale);
                }
            },
    };

    wl_resource_set_implementation(res, &kManagerImpl, manager, nullptr);
}

OutputId WlOutputManager::outputIdFromResource(wl_resource* outputResource) const noexcept
{
    if (!outputResource) {
        return {};
    }
    for (const auto& [outId, data] : m_outputs) {
        if (!data) {
            continue;
        }
        for (wl_resource* r : data->wlOutputResources) {
            if (r == outputResource) {
                return outId;
            }
        }
    }
    return {};
}

} // namespace Phosphor
