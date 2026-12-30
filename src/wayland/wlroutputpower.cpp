// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlrOutputPower.h>

#include <core/Compositor.h>

#include "wlr-output-power-management-unstable-v1-server-protocol.h"

#include <algorithm>
#include <vector>

namespace Phosphor {

WlrOutputPowerGlobal::~WlrOutputPowerGlobal()
{
    destroy();
}

bool WlrOutputPowerGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_global = wl_global_create(display, &zwlr_output_power_manager_v1_interface, static_cast<int>(Version), this,
                                &WlrOutputPowerGlobal::bind);
    return m_global != nullptr;
}

void WlrOutputPowerGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void WlrOutputPowerGlobal::clearBindings()
{
    m_bindings.clear();
}

void WlrOutputPowerGlobal::onOutputPowerChanged(OutputId outputId, bool powerOn)
{
    const std::uint32_t mode = powerOn ? ZWLR_OUTPUT_POWER_V1_MODE_ON : ZWLR_OUTPUT_POWER_V1_MODE_OFF;
    std::vector<wl_resource*> targets;
    for (const auto& [res, b] : m_bindings) {
        if (b && !b->failed && b->output == outputId) {
            b->madeDark = b->madeDark && !powerOn;
            targets.push_back(res);
        }
    }
    for (wl_resource* res : targets) {
        if (m_bindings.find(res) != m_bindings.end()) {
            zwlr_output_power_v1_send_mode(res, mode);
        }
    }
}

void WlrOutputPowerGlobal::releaseDarkOutput(PowerBinding& binding)
{
    if (!binding.madeDark || !m_compositor) {
        return;
    }
    binding.madeDark = false;
    const auto holdsIt = [&binding](const auto& entry) {
        return entry.second && entry.second->madeDark && entry.second->output == binding.output;
    };
    if (!std::ranges::any_of(m_bindings, holdsIt)) {
        m_compositor->wakeOutputOnInput(binding.output);
    }
}

void WlrOutputPowerGlobal::onOutputRemoved(OutputId outputId)
{
    std::vector<wl_resource*> targets;
    for (const auto& [res, b] : m_bindings) {
        if (b && !b->failed && b->output == outputId) {
            b->failed = true;
            b->output = OutputId{};
            targets.push_back(res);
        }
    }
    for (wl_resource* res : targets) {
        if (m_bindings.find(res) != m_bindings.end()) {
            zwlr_output_power_v1_send_failed(res);
        }
    }
}

void WlrOutputPowerGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlrOutputPowerGlobal*>(data);
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!self->m_compositor->isClientPrivileged(client)) {
        wl_client_post_implementation_error(client, "zwlr_output_power_manager_v1 is restricted to privileged clients");
        return;
    }
    const std::uint32_t clamped = std::min(version, Version);
    wl_resource* const res =
        wl_resource_create(client, &zwlr_output_power_manager_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct zwlr_output_power_manager_v1_interface kMgrIface = {
        .get_output_power = &WlrOutputPowerGlobal::managerGetOutputPower,
        .destroy = &WlrOutputPowerGlobal::managerDestroy,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlrOutputPowerGlobal::managerGetOutputPower(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                 wl_resource* outputRes)
{
    auto* self = static_cast<WlrOutputPowerGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    wl_resource* const powerRes =
        wl_resource_create(client, &zwlr_output_power_v1_interface, wl_resource_get_version(resource), id);
    if (!powerRes) {
        wl_client_post_no_memory(client);
        return;
    }
    const OutputId outputId = self->m_compositor->outputManager().outputIdFromResource(outputRes);
    const OutputHot* const oh = outputId.isValid() ? self->m_compositor->outputs().hot(outputId) : nullptr;

    auto binding = std::make_unique<PowerBinding>(PowerBinding{self, powerRes, oh ? outputId : OutputId{}, !oh});
    PowerBinding* const raw = binding.get();
    self->m_bindings.emplace(powerRes, std::move(binding));

    static const struct zwlr_output_power_v1_interface kPowerIface = {
        .set_mode = &WlrOutputPowerGlobal::powerSetMode,
        .destroy = &WlrOutputPowerGlobal::powerDestroy,
    };
    wl_resource_set_implementation(powerRes, &kPowerIface, raw, [](wl_resource* r) {
        auto* b = static_cast<PowerBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        b->owner->releaseDarkOutput(*b);
        b->owner->m_bindings.erase(r);
    });

    if (!oh) {
        zwlr_output_power_v1_send_failed(powerRes);
        return;
    }
    zwlr_output_power_v1_send_mode(powerRes,
                                   oh->powerOn ? ZWLR_OUTPUT_POWER_V1_MODE_ON : ZWLR_OUTPUT_POWER_V1_MODE_OFF);
}

void WlrOutputPowerGlobal::managerDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlrOutputPowerGlobal::powerSetMode(wl_client*, wl_resource* resource, std::uint32_t mode)
{
    auto* b = static_cast<PowerBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor) {
        return;
    }
    if (mode != ZWLR_OUTPUT_POWER_V1_MODE_OFF && mode != ZWLR_OUTPUT_POWER_V1_MODE_ON) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_POWER_V1_ERROR_INVALID_MODE, "invalid output power mode");
        return;
    }
    if (b->failed || !b->output.isValid()) {
        return;
    }
    const bool powerOn = (mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
    if (!b->owner->m_compositor->setOutputPowerMode(b->output, powerOn)) {
        // This object can do nothing more for the output.
        b->owner->releaseDarkOutput(*b);
        b->failed = true;
        b->output = OutputId{};
        zwlr_output_power_v1_send_failed(resource);
        return;
    }
    if (!powerOn) {
        b->owner->m_compositor->forgetOutputWake(b->output);
        b->madeDark = true;
    }
}

void WlrOutputPowerGlobal::powerDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace Phosphor
