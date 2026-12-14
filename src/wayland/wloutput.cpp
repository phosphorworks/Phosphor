// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlOutput.h>
#include <core/Compositor.h>

#include "xdg-output-unstable-v1-server-protocol.h"
#include <wayland-server-protocol.h>

#include <algorithm>
#include <memory>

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
    if (m_xdgOutputManagerGlobal) {
        wl_global_destroy(m_xdgOutputManagerGlobal);
        m_xdgOutputManagerGlobal = nullptr;
    }
    m_display = nullptr;
    m_compositor = nullptr;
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
    if (it->second->global) {
        wl_global_destroy(it->second->global);
        it->second->global = nullptr;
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
        sendWlOutputInfo(*m_compositor, outputId, res, /*isInitial=*/false, /*sendDone=*/false);
    }
    for (wl_resource* xdgRes : it->second->xdgOutputResources) {
        sendXdgOutputInfo(*m_compositor, outputId, xdgRes, nullptr, /*isInitial=*/false);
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
                                       bool sendDone)
{
    const OutputHot* const hot = compositor.outputs().hot(outputId);
    const OutputCold* const cold = compositor.outputs().cold(outputId);
    if (!hot || !cold) {
        return;
    }
    const int version = wl_resource_get_version(resource);

    wl_output_send_geometry(resource, hot->logicalGeometry.x, hot->logicalGeometry.y, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            cold->make.c_str(), cold->model.c_str(), hot->transform);
    wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, hot->pixelWidth, hot->pixelHeight,
                        hot->refreshMilliHz);

    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) {
        wl_output_send_scale(resource, hot->wlScale);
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
                                        wl_resource* wlOutputResource, bool isInitial)
{
    const OutputHot* const hot = compositor.outputs().hot(outputId);
    const OutputCold* const cold = compositor.outputs().cold(outputId);
    if (!hot || !cold) {
        return;
    }
    const int version = wl_resource_get_version(xdgResource);

    zxdg_output_v1_send_logical_position(xdgResource, hot->logicalGeometry.x, hot->logicalGeometry.y);
    zxdg_output_v1_send_logical_size(xdgResource, hot->logicalGeometry.width, hot->logicalGeometry.height);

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
    if (!binding || !binding->manager || !binding->manager->m_compositor) {
        return;
    }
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
    binding->wlOutputResources.push_back(res);
    sendWlOutputInfo(*binding->manager->m_compositor, binding->outputId, res, /*isInitial=*/true, /*sendDone=*/true);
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
                    sendXdgOutputInfo(*mgr->m_compositor, binding->outputId, xdgRes, wlOutputRes, /*isInitial=*/true);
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
