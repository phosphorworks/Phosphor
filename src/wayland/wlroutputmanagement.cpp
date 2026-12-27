// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlrOutputManagement.h>

#include <core/Compositor.h>

#include "wlr-output-management-unstable-v1-server-protocol.h"

#include <algorithm>
#include <cmath>

namespace Phosphor {
namespace {

constexpr std::int32_t kMaxOutputDim = 16384;
constexpr double kMinOutputScale = 0.25;
constexpr double kMaxOutputScale = 8.0;

} // namespace

WlrOutputManagementGlobal::~WlrOutputManagementGlobal()
{
    destroy();
}

bool WlrOutputManagementGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_serial = 1;
    m_global = wl_global_create(display, &zwlr_output_manager_v1_interface, static_cast<int>(Version), this,
                                &WlrOutputManagementGlobal::bind);
    return m_global != nullptr;
}

void WlrOutputManagementGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void WlrOutputManagementGlobal::clearBindings()
{
    m_configHeads.clear();
    m_configs.clear();
    m_modes.clear();
    m_heads.clear();
    m_managers.clear();
}

void WlrOutputManagementGlobal::notifyOutputsChanged()
{
    if (!m_compositor || m_inApply) {
        return;
    }
    ++m_serial;
    if (m_serial == 0) {
        m_serial = 1;
    }
    std::vector<wl_resource*> mgrs;
    mgrs.reserve(m_managers.size());
    for (const auto& [res, m] : m_managers) {
        if (m && !m->stopped) {
            mgrs.push_back(res);
        }
    }
    for (wl_resource* res : mgrs) {
        const auto it = m_managers.find(res);
        if (it != m_managers.end() && it->second && !it->second->stopped) {
            syncManager(*it->second);
        }
    }
}

void WlrOutputManagementGlobal::syncManager(ManagerBinding& mgr)
{
    if (!m_compositor || mgr.stopped) {
        return;
    }
    wl_client* const client = wl_resource_get_client(mgr.resource);
    const int ver = wl_resource_get_version(mgr.resource);

    // Retire heads for removed outputs.
    std::vector<OutputId> removed;
    for (const auto& [oid, hres] : mgr.headsByOutput) {
        if (!m_compositor->outputs().alive(oid)) {
            removed.push_back(oid);
        }
    }
    for (const OutputId oid : removed) {
        wl_resource* const hres = mgr.headsByOutput[oid];
        mgr.headsByOutput.erase(oid);
        if (const auto hit = m_heads.find(hres); hit != m_heads.end() && hit->second && !hit->second->finished) {
            hit->second->finished = true;
            for (wl_resource* mres : hit->second->modeResources) {
                if (m_modes.find(mres) != m_modes.end()) {
                    zwlr_output_mode_v1_send_finished(mres);
                }
            }
            hit->second->modeResources.clear();
            zwlr_output_head_v1_send_finished(hres);
        }
    }

    // Create heads for new outputs and send updated state for all live heads.
    for (const OutputId oid : m_compositor->outputs().ids()) {
        auto it = mgr.headsByOutput.find(oid);
        if (it == mgr.headsByOutput.end()) {
            wl_resource* const headRes = wl_resource_create(client, &zwlr_output_head_v1_interface, ver, 0);
            if (!headRes) {
                continue;
            }
            auto hb = std::make_unique<HeadBinding>(HeadBinding{this, headRes, mgr.resource, oid, false, {}});
            HeadBinding* const rawHead = hb.get();
            m_heads.emplace(headRes, std::move(hb));
            mgr.headsByOutput.emplace(oid, headRes);

            static const struct zwlr_output_head_v1_interface kHeadIface = {
                .release = &WlrOutputManagementGlobal::headRelease,
            };
            wl_resource_set_implementation(headRes, &kHeadIface, rawHead, [](wl_resource* r) {
                auto* h = static_cast<HeadBinding*>(wl_resource_get_user_data(r));
                if (!h || !h->owner) {
                    return;
                }
                WlrOutputManagementGlobal* const owner = h->owner;
                if (const auto mit = owner->m_managers.find(h->managerResource);
                    mit != owner->m_managers.end() && mit->second) {
                    const auto oit = mit->second->headsByOutput.find(h->output);
                    if (oit != mit->second->headsByOutput.end() && oit->second == r) {
                        mit->second->headsByOutput.erase(oit);
                    }
                }
                owner->m_heads.erase(r);
            });

            zwlr_output_manager_v1_send_head(mgr.resource, headRes);
            sendHeadState(mgr, *rawHead, /*isInitial=*/true);
        } else {
            if (const auto hit = m_heads.find(it->second); hit != m_heads.end() && hit->second) {
                sendHeadState(mgr, *hit->second, /*isInitial=*/false);
            }
        }
    }

    zwlr_output_manager_v1_send_done(mgr.resource, m_serial);
}

void WlrOutputManagementGlobal::sendHeadState(ManagerBinding& mgr, HeadBinding& head, bool isInitial)
{
    const OutputHot* const oh = m_compositor->outputs().hot(head.output);
    const OutputCold* const oc = m_compositor->outputs().cold(head.output);
    if (!oh || !oc) {
        return;
    }
    wl_client* const client = wl_resource_get_client(mgr.resource);
    const int ver = wl_resource_get_version(head.resource);
    const int modeVer = std::min(ver, 3);

    if (isInitial) {
        zwlr_output_head_v1_send_name(head.resource, oc->name.c_str());
        zwlr_output_head_v1_send_description(head.resource,
                                             oc->description.empty() ? oc->name.c_str() : oc->description.c_str());
        if (oh->physicalWidthMm > 0 && oh->physicalHeightMm > 0) {
            zwlr_output_head_v1_send_physical_size(head.resource, oh->physicalWidthMm, oh->physicalHeightMm);
        }
        if (ver >= ZWLR_OUTPUT_HEAD_V1_MAKE_SINCE_VERSION) {
            if (!oc->make.empty()) {
                zwlr_output_head_v1_send_make(head.resource, oc->make.c_str());
            }
            if (!oc->model.empty()) {
                zwlr_output_head_v1_send_model(head.resource, oc->model.c_str());
            }
            if (!oc->serial.empty()) {
                zwlr_output_head_v1_send_serial_number(head.resource, oc->serial.c_str());
            }
        }
    }

    // Ensure every advertised mode (plus the current mode) has a mode resource.
    std::vector<OutputModeInfo> desiredModes = oc->modes;
    bool hasCurrentInModes = false;
    for (const OutputModeInfo& m : desiredModes) {
        if (m.width == oh->pixelWidth && m.height == oh->pixelHeight && m.refreshMilliHz == oh->refreshMilliHz) {
            hasCurrentInModes = true;
            break;
        }
    }
    if (!hasCurrentInModes) {
        desiredModes.push_back(
            OutputModeInfo{oh->pixelWidth, oh->pixelHeight, oh->refreshMilliHz, desiredModes.empty()});
    }

    // Retire any advertised mode resources that are no longer present in desiredModes.
    for (auto it = head.modeResources.begin(); it != head.modeResources.end();) {
        wl_resource* const mres = *it;
        bool stillPresent = false;
        if (const auto mit = m_modes.find(mres); mit != m_modes.end() && mit->second) {
            for (const OutputModeInfo& dm : desiredModes) {
                if (mit->second->mode.width == dm.width && mit->second->mode.height == dm.height
                    && mit->second->mode.refreshMilliHz == dm.refreshMilliHz) {
                    stillPresent = true;
                    break;
                }
            }
        }
        if (!stillPresent) {
            zwlr_output_mode_v1_send_finished(mres);
            it = head.modeResources.erase(it);
        } else {
            ++it;
        }
    }

    wl_resource* currentModeRes = nullptr;
    for (const OutputModeInfo& dm : desiredModes) {
        wl_resource* found = nullptr;
        for (wl_resource* mres : head.modeResources) {
            if (const auto mit = m_modes.find(mres); mit != m_modes.end() && mit->second) {
                if (mit->second->mode.width == dm.width && mit->second->mode.height == dm.height
                    && mit->second->mode.refreshMilliHz == dm.refreshMilliHz) {
                    found = mres;
                    break;
                }
            }
        }
        if (!found) {
            wl_resource* const modeRes = wl_resource_create(client, &zwlr_output_mode_v1_interface, modeVer, 0);
            if (modeRes) {
                auto mb = std::make_unique<ModeBinding>(ModeBinding{this, modeRes, head.resource, head.output, dm});
                ModeBinding* const rawMode = mb.get();
                m_modes.emplace(modeRes, std::move(mb));
                head.modeResources.push_back(modeRes);

                static const struct zwlr_output_mode_v1_interface kModeIface = {
                    .release = &WlrOutputManagementGlobal::modeRelease,
                };
                wl_resource_set_implementation(modeRes, &kModeIface, rawMode, [](wl_resource* r) {
                    auto* mbPtr = static_cast<ModeBinding*>(wl_resource_get_user_data(r));
                    if (!mbPtr || !mbPtr->owner) {
                        return;
                    }
                    WlrOutputManagementGlobal* const owner = mbPtr->owner;
                    if (const auto hit = owner->m_heads.find(mbPtr->headResource);
                        hit != owner->m_heads.end() && hit->second) {
                        auto& vec = hit->second->modeResources;
                        vec.erase(std::remove(vec.begin(), vec.end(), r), vec.end());
                    }
                    owner->m_modes.erase(r);
                });

                zwlr_output_head_v1_send_mode(head.resource, modeRes);
                zwlr_output_mode_v1_send_size(modeRes, dm.width, dm.height);
                if (dm.refreshMilliHz > 0) {
                    zwlr_output_mode_v1_send_refresh(modeRes, dm.refreshMilliHz);
                }
                if (dm.preferred) {
                    zwlr_output_mode_v1_send_preferred(modeRes);
                }
                found = modeRes;
            }
        }
        if (dm.width == oh->pixelWidth && dm.height == oh->pixelHeight && dm.refreshMilliHz == oh->refreshMilliHz) {
            currentModeRes = found;
        }
    }

    zwlr_output_head_v1_send_enabled(head.resource, oh->enabled ? 1 : 0);
    if (oh->enabled) {
        if (currentModeRes) {
            zwlr_output_head_v1_send_current_mode(head.resource, currentModeRes);
        }
        zwlr_output_head_v1_send_position(head.resource, oh->logicalGeometry.x, oh->logicalGeometry.y);
        zwlr_output_head_v1_send_transform(head.resource, oh->transform);
        zwlr_output_head_v1_send_scale(head.resource, wl_fixed_from_double(oh->fractionalScale));
        if (ver >= ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_SINCE_VERSION) {
            zwlr_output_head_v1_send_adaptive_sync(head.resource,
                                                   oh->adaptiveSync ? ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED
                                                                    : ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_DISABLED);
        }
    }
}

void WlrOutputManagementGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlrOutputManagementGlobal*>(data);
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!self->m_compositor->isClientPrivileged(client)) {
        wl_client_post_implementation_error(client, "zwlr_output_manager_v1 is restricted to privileged clients");
        return;
    }
    const std::uint32_t clamped = std::min(version, Version);
    wl_resource* const res =
        wl_resource_create(client, &zwlr_output_manager_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto binding = std::make_unique<ManagerBinding>(ManagerBinding{self, res, false, {}});
    ManagerBinding* const raw = binding.get();
    self->m_managers.emplace(res, std::move(binding));

    static const struct zwlr_output_manager_v1_interface kMgrIface = {
        .create_configuration = &WlrOutputManagementGlobal::managerCreateConfig,
        .stop = &WlrOutputManagementGlobal::managerStop,
    };
    wl_resource_set_implementation(res, &kMgrIface, raw, [](wl_resource* r) {
        auto* m = static_cast<ManagerBinding*>(wl_resource_get_user_data(r));
        if (m && m->owner) {
            m->owner->m_managers.erase(r);
        }
    });

    self->syncManager(*raw);
}

void WlrOutputManagementGlobal::managerCreateConfig(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                    std::uint32_t serial)
{
    auto* mgr = static_cast<ManagerBinding*>(wl_resource_get_user_data(resource));
    if (!mgr || !mgr->owner || !mgr->owner->m_compositor) {
        return;
    }
    WlrOutputManagementGlobal* const self = mgr->owner;
    wl_resource* const cfgRes =
        wl_resource_create(client, &zwlr_output_configuration_v1_interface, wl_resource_get_version(resource), id);
    if (!cfgRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto cfg = std::make_unique<ConfigBinding>();
    cfg->owner = self;
    cfg->resource = cfgRes;
    cfg->serial = serial;
    for (const auto& [oid, _] : mgr->headsByOutput) {
        cfg->expectedOutputs.insert(oid);
    }
    ConfigBinding* const raw = cfg.get();
    self->m_configs.emplace(cfgRes, std::move(cfg));

    static const struct zwlr_output_configuration_v1_interface kCfgIface = {
        .enable_head = &WlrOutputManagementGlobal::configEnableHead,
        .disable_head = &WlrOutputManagementGlobal::configDisableHead,
        .apply = &WlrOutputManagementGlobal::configApply,
        .test = &WlrOutputManagementGlobal::configTest,
        .destroy = &WlrOutputManagementGlobal::configDestroy,
    };
    wl_resource_set_implementation(cfgRes, &kCfgIface, raw, [](wl_resource* r) {
        auto* c = static_cast<ConfigBinding*>(wl_resource_get_user_data(r));
        if (!c || !c->owner) {
            return;
        }
        WlrOutputManagementGlobal* const owner = c->owner;
        for (auto& [chRes, ch] : owner->m_configHeads) {
            if (ch && ch->configResource == r) {
                ch->configResource = nullptr;
            }
        }
        owner->m_configs.erase(r);
    });
}

void WlrOutputManagementGlobal::managerStop(wl_client*, wl_resource* resource)
{
    auto* mgr = static_cast<ManagerBinding*>(wl_resource_get_user_data(resource));
    if (!mgr || mgr->stopped) {
        return;
    }
    mgr->stopped = true;
    zwlr_output_manager_v1_send_finished(resource);
    wl_resource_destroy(resource);
}

void WlrOutputManagementGlobal::headRelease(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlrOutputManagementGlobal::modeRelease(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlrOutputManagementGlobal::configEnableHead(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                 wl_resource* headRes)
{
    auto* cfg = static_cast<ConfigBinding*>(wl_resource_get_user_data(resource));
    if (!cfg || !cfg->owner) {
        return;
    }
    if (cfg->used) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
                               "configuration has already been tested or applied");
        return;
    }
    const auto hit = cfg->owner->m_heads.find(headRes);
    const OutputId oid = (hit != cfg->owner->m_heads.end() && hit->second) ? hit->second->output : OutputId{};
    WlrOutputManagementGlobal* const self = cfg->owner;

    if (oid.isValid() && cfg->configuredHeads.find(oid) != cfg->configuredHeads.end()) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_CONFIGURED_HEAD,
                               "head has already been configured in this configuration");
        return;
    }

    wl_resource* const chRes =
        wl_resource_create(client, &zwlr_output_configuration_head_v1_interface, wl_resource_get_version(resource), id);
    if (!chRes) {
        wl_client_post_no_memory(client);
        return;
    }

    if (oid.isValid()) {
        ConfigHeadState st;
        st.output = oid;
        st.enabled = true;
        cfg->configuredHeads.emplace(oid, st);
    }

    auto chb = std::make_unique<ConfigHeadBinding>(ConfigHeadBinding{self, chRes, resource, oid});
    ConfigHeadBinding* const raw = chb.get();
    self->m_configHeads.emplace(chRes, std::move(chb));

    static const struct zwlr_output_configuration_head_v1_interface kChIface = {
        .set_mode = &WlrOutputManagementGlobal::configHeadSetMode,
        .set_custom_mode = &WlrOutputManagementGlobal::configHeadSetCustomMode,
        .set_position = &WlrOutputManagementGlobal::configHeadSetPosition,
        .set_transform = &WlrOutputManagementGlobal::configHeadSetTransform,
        .set_scale = &WlrOutputManagementGlobal::configHeadSetScale,
        .set_adaptive_sync = &WlrOutputManagementGlobal::configHeadSetAdaptiveSync,
    };
    wl_resource_set_implementation(chRes, &kChIface, raw, [](wl_resource* r) {
        auto* b = static_cast<ConfigHeadBinding*>(wl_resource_get_user_data(r));
        if (b && b->owner) {
            b->owner->m_configHeads.erase(r);
        }
    });
}

void WlrOutputManagementGlobal::configDisableHead(wl_client*, wl_resource* resource, wl_resource* headRes)
{
    auto* cfg = static_cast<ConfigBinding*>(wl_resource_get_user_data(resource));
    if (!cfg || !cfg->owner) {
        return;
    }
    if (cfg->used) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
                               "configuration has already been tested or applied");
        return;
    }
    const auto hit = cfg->owner->m_heads.find(headRes);
    if (hit == cfg->owner->m_heads.end() || !hit->second) {
        return;
    }
    const OutputId oid = hit->second->output;
    if (cfg->configuredHeads.find(oid) != cfg->configuredHeads.end()) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_CONFIGURED_HEAD,
                               "head has already been configured in this configuration");
        return;
    }
    ConfigHeadState st;
    st.output = oid;
    st.enabled = false;
    cfg->configuredHeads.emplace(oid, st);
}

void WlrOutputManagementGlobal::configApply(wl_client*, wl_resource* resource)
{
    auto* cfg = static_cast<ConfigBinding*>(wl_resource_get_user_data(resource));
    if (!cfg || !cfg->owner) {
        return;
    }
    cfg->owner->executeConfig(*cfg, /*commit=*/true);
}

void WlrOutputManagementGlobal::configTest(wl_client*, wl_resource* resource)
{
    auto* cfg = static_cast<ConfigBinding*>(wl_resource_get_user_data(resource));
    if (!cfg || !cfg->owner) {
        return;
    }
    cfg->owner->executeConfig(*cfg, /*commit=*/false);
}

void WlrOutputManagementGlobal::configDestroy(wl_client*, wl_resource* resource)
{
    if (auto* cfg = static_cast<ConfigBinding*>(wl_resource_get_user_data(resource)); cfg && cfg->owner) {
        // Per wlr-output-management-unstable-v1, destroying the configuration
        // also destroys all zwlr_output_configuration_head_v1 objects created via it.
        std::vector<wl_resource*> childHeads;
        for (const auto& [chRes, ch] : cfg->owner->m_configHeads) {
            if (ch && ch->configResource == resource) {
                childHeads.push_back(chRes);
            }
        }
        for (wl_resource* chRes : childHeads) {
            if (cfg->owner->m_configHeads.find(chRes) != cfg->owner->m_configHeads.end()) {
                wl_resource_destroy(chRes);
            }
        }
    }
    wl_resource_destroy(resource);
}

void WlrOutputManagementGlobal::configHeadSetMode(wl_client*, wl_resource* resource, wl_resource* modeRes)
{
    auto* ch = static_cast<ConfigHeadBinding*>(wl_resource_get_user_data(resource));
    if (!ch || !ch->owner || !ch->configResource) {
        return;
    }
    const auto cit = ch->owner->m_configs.find(ch->configResource);
    if (cit == ch->owner->m_configs.end() || !cit->second || cit->second->used) {
        return;
    }
    const auto sit = cit->second->configuredHeads.find(ch->output);
    if (sit == cit->second->configuredHeads.end()) {
        return;
    }
    if (sit->second.hasMode) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "mode already set on configuration head");
        return;
    }
    const auto mit = ch->owner->m_modes.find(modeRes);
    if (mit == ch->owner->m_modes.end() || !mit->second || mit->second->output != ch->output) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_MODE,
                               "mode does not belong to this head");
        return;
    }
    sit->second.hasMode = true;
    sit->second.width = mit->second->mode.width;
    sit->second.height = mit->second->mode.height;
    sit->second.refreshMilliHz = mit->second->mode.refreshMilliHz;
}

void WlrOutputManagementGlobal::configHeadSetCustomMode(wl_client*, wl_resource* resource, std::int32_t width,
                                                        std::int32_t height, std::int32_t refresh)
{
    auto* ch = static_cast<ConfigHeadBinding*>(wl_resource_get_user_data(resource));
    if (!ch || !ch->owner || !ch->configResource) {
        return;
    }
    const auto cit = ch->owner->m_configs.find(ch->configResource);
    if (cit == ch->owner->m_configs.end() || !cit->second || cit->second->used) {
        return;
    }
    const auto sit = cit->second->configuredHeads.find(ch->output);
    if (sit == cit->second->configuredHeads.end()) {
        return;
    }
    if (sit->second.hasMode) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "mode already set on configuration head");
        return;
    }
    if (width <= 0 || height <= 0 || refresh < 0) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_CUSTOM_MODE,
                               "custom mode dimensions or refresh are invalid");
        return;
    }
    sit->second.hasMode = true;
    sit->second.width = width;
    sit->second.height = height;
    sit->second.refreshMilliHz = refresh > 0 ? refresh : 60000;
}

void WlrOutputManagementGlobal::configHeadSetPosition(wl_client*, wl_resource* resource, std::int32_t x, std::int32_t y)
{
    auto* ch = static_cast<ConfigHeadBinding*>(wl_resource_get_user_data(resource));
    if (!ch || !ch->owner || !ch->configResource) {
        return;
    }
    const auto cit = ch->owner->m_configs.find(ch->configResource);
    if (cit == ch->owner->m_configs.end() || !cit->second || cit->second->used) {
        return;
    }
    const auto sit = cit->second->configuredHeads.find(ch->output);
    if (sit == cit->second->configuredHeads.end()) {
        return;
    }
    if (sit->second.hasPosition) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "position already set on configuration head");
        return;
    }
    sit->second.hasPosition = true;
    sit->second.x = x;
    sit->second.y = y;
}

void WlrOutputManagementGlobal::configHeadSetTransform(wl_client*, wl_resource* resource, std::int32_t transform)
{
    auto* ch = static_cast<ConfigHeadBinding*>(wl_resource_get_user_data(resource));
    if (!ch || !ch->owner || !ch->configResource) {
        return;
    }
    const auto cit = ch->owner->m_configs.find(ch->configResource);
    if (cit == ch->owner->m_configs.end() || !cit->second || cit->second->used) {
        return;
    }
    const auto sit = cit->second->configuredHeads.find(ch->output);
    if (sit == cit->second->configuredHeads.end()) {
        return;
    }
    if (sit->second.hasTransform) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "transform already set on configuration head");
        return;
    }
    if (transform < 0 || transform > 7) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_TRANSFORM,
                               "transform outside wl_output.transform enum");
        return;
    }
    sit->second.hasTransform = true;
    sit->second.transform = transform;
}

void WlrOutputManagementGlobal::configHeadSetScale(wl_client*, wl_resource* resource, wl_fixed_t scale)
{
    auto* ch = static_cast<ConfigHeadBinding*>(wl_resource_get_user_data(resource));
    if (!ch || !ch->owner || !ch->configResource) {
        return;
    }
    const auto cit = ch->owner->m_configs.find(ch->configResource);
    if (cit == ch->owner->m_configs.end() || !cit->second || cit->second->used) {
        return;
    }
    const auto sit = cit->second->configuredHeads.find(ch->output);
    if (sit == cit->second->configuredHeads.end()) {
        return;
    }
    if (sit->second.hasScale) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "scale already set on configuration head");
        return;
    }
    const double s = wl_fixed_to_double(scale);
    if (!std::isfinite(s) || s <= 0.0) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_SCALE,
                               "scale must be positive");
        return;
    }
    sit->second.hasScale = true;
    sit->second.scale = s;
}

void WlrOutputManagementGlobal::configHeadSetAdaptiveSync(wl_client*, wl_resource* resource, std::uint32_t state)
{
    auto* ch = static_cast<ConfigHeadBinding*>(wl_resource_get_user_data(resource));
    if (!ch || !ch->owner || !ch->configResource) {
        return;
    }
    const auto cit = ch->owner->m_configs.find(ch->configResource);
    if (cit == ch->owner->m_configs.end() || !cit->second || cit->second->used) {
        return;
    }
    const auto sit = cit->second->configuredHeads.find(ch->output);
    if (sit == cit->second->configuredHeads.end()) {
        return;
    }
    if (sit->second.hasAdaptiveSync) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "adaptive_sync already set on configuration head");
        return;
    }
    if (state != ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_DISABLED
        && state != ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED) {
        wl_resource_post_error(resource, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_ADAPTIVE_SYNC_STATE,
                               "invalid adaptive_sync state");
        return;
    }
    sit->second.hasAdaptiveSync = true;
    sit->second.adaptiveSync = (state == ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED);
}

void WlrOutputManagementGlobal::executeConfig(ConfigBinding& cfg, bool commit)
{
    if (!m_compositor) {
        return;
    }
    if (cfg.used) {
        wl_resource_post_error(cfg.resource, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
                               "configuration has already been tested or applied");
        return;
    }
    cfg.used = true;

    if (cfg.serial != m_serial) {
        zwlr_output_configuration_v1_send_cancelled(cfg.resource);
        return;
    }

    // Per spec, every currently existing head advertised at serial must be configured.
    for (const OutputId oid : cfg.expectedOutputs) {
        if (m_compositor->outputs().alive(oid) && cfg.configuredHeads.find(oid) == cfg.configuredHeads.end()) {
            wl_resource_post_error(cfg.resource, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_UNCONFIGURED_HEAD,
                                   "not all heads were configured");
            return;
        }
    }

    // A tool can turn an output on and name no mode. It gets the mode that the user gave it before.
    std::vector<OutputId> headsWithStoredMode;
    for (auto& [oid, st] : cfg.configuredHeads) {
        const OutputHot* const hot = m_compositor->outputs().hot(oid);
        if (!hot || hot->enabled || !st.enabled || st.hasMode) {
            continue;
        }
        if (const std::optional<OutputModeInfo> mode = m_compositor->storedOutputMode(oid)) {
            st.hasMode = true;
            st.width = mode->width;
            st.height = mode->height;
            st.refreshMilliHz = mode->refreshMilliHz;
            headsWithStoredMode.push_back(oid);
        }
    }

    // Atomic validation phase across all heads before mutating any output.
    std::vector<OutputConfigProposal> proposals;
    proposals.reserve(cfg.configuredHeads.size());
    for (const auto& [oid, st] : cfg.configuredHeads) {
        if (!m_compositor->outputs().alive(oid)) {
            zwlr_output_configuration_v1_send_cancelled(cfg.resource);
            return;
        }
        if (st.enabled) {
            if (st.hasMode
                && (st.width < 1 || st.height < 1 || st.width > kMaxOutputDim || st.height > kMaxOutputDim)) {
                zwlr_output_configuration_v1_send_failed(cfg.resource);
                return;
            }
            if (st.hasScale && (!std::isfinite(st.scale) || st.scale < kMinOutputScale || st.scale > kMaxOutputScale)) {
                zwlr_output_configuration_v1_send_failed(cfg.resource);
                return;
            }
            if (st.hasTransform && (st.transform < 0 || st.transform > 7)) {
                zwlr_output_configuration_v1_send_failed(cfg.resource);
                return;
            }
        }
        OutputConfigProposal prop;
        prop.output = oid;
        prop.enabled = st.enabled;
        prop.hasMode = st.hasMode;
        prop.width = st.width;
        prop.height = st.height;
        prop.refreshMilliHz = st.refreshMilliHz;
        prop.hasPosition = st.hasPosition;
        prop.x = st.x;
        prop.y = st.y;
        prop.hasTransform = st.hasTransform;
        prop.transform = st.transform;
        prop.hasScale = st.hasScale;
        prop.scale = st.scale;
        prop.hasAdaptiveSync = st.hasAdaptiveSync;
        prop.adaptiveSync = st.adaptiveSync;
        proposals.push_back(prop);
    }

    if (IBackend* const backend = m_compositor->backend()) {
        bool isAccepted = backend->applyOutputConfiguration(proposals, commit);
        if (!isAccepted && !headsWithStoredMode.empty()) {
            // The tool did not ask for the stored modes, so they must not make its request fail.
            for (const OutputId oid : headsWithStoredMode) {
                cfg.configuredHeads.at(oid).hasMode = false;
                std::ranges::find(proposals, oid, &OutputConfigProposal::output)->hasMode = false;
            }
            isAccepted = backend->applyOutputConfiguration(proposals, commit);
        }
        if (!isAccepted) {
            zwlr_output_configuration_v1_send_failed(cfg.resource);
            return;
        }
    }

    if (!commit) {
        zwlr_output_configuration_v1_send_succeeded(cfg.resource);
        return;
    }

    std::vector<OutputId> turnedOff;
    struct Mirror
    {
        OutputId output;
        OutputId source;
        bool isFollowing = false;
        std::int32_t x = 0; ///< The position before the request
        std::int32_t y = 0;
        std::size_t depth = 0; ///< The number of outputs between it and the end of its chain of sources
    };
    std::vector<Mirror> mirrors;
    for (const auto& [oid, st] : cfg.configuredHeads) {
        const OutputHot& hot = *m_compositor->outputs().hot(oid);
        if (hot.enabled && !st.enabled) {
            turnedOff.push_back(oid);
        }
        if (hot.mirrorOf.isValid()) {
            Mirror mirror{oid, hot.mirrorOf, m_compositor->followsMirrorSource(oid), hot.logicalGeometry.x,
                          hot.logicalGeometry.y};
            for (const OutputHot* source = m_compositor->outputs().hot(hot.mirrorOf); source;
                 source = m_compositor->outputs().hot(source->mirrorOf)) {
                ++mirror.depth;
            }
            mirrors.push_back(mirror);
        }
    }
    std::ranges::sort(mirrors, {}, &Mirror::depth);

    m_inApply = true;
    {
        const OutputChangeScope changes(*m_compositor);
        for (const auto& [oid, st] : cfg.configuredHeads) {
            m_compositor->forgetDueOutputConfiguration(oid);
            (void)m_compositor->setOutputEnabled(oid, st.enabled);
            if (st.enabled) {
                if (st.hasMode) {
                    (void)m_compositor->setOutputMode(
                        oid, st.width, st.height,
                        m_compositor->outputRefreshFor(oid, st.width, st.height, st.refreshMilliHz));
                }
                if (st.hasTransform) {
                    (void)m_compositor->setOutputTransform(oid, st.transform);
                }
                if (st.hasScale) {
                    (void)m_compositor->setOutputScale(oid, st.scale);
                }
                if (st.hasPosition) {
                    (void)m_compositor->setOutputPosition(oid, st.x, st.y);
                }
                if (st.hasAdaptiveSync) {
                    (void)m_compositor->setOutputAdaptiveSync(oid, st.adaptiveSync);
                }
            }
        }
        // The heads have no order, so a source can have moved its mirror after the mirror got its own position.
        for (const Mirror& mirror : mirrors) {
            const ConfigHeadState& st = cfg.configuredHeads.at(mirror.output);
            const bool hasRequest = st.enabled && st.hasPosition;
            const std::int32_t x = hasRequest ? st.x : mirror.x;
            const std::int32_t y = hasRequest ? st.y : mirror.y;
            // Tools send the position of each head, also of one that the user did not move.
            const bool isMoved = x != mirror.x || y != mirror.y;
            const auto& source = m_compositor->outputs().hot(mirror.source)->logicalGeometry;
            const bool isOnSource = x == source.x && y == source.y;
            (void)m_compositor->setOutputMirror(mirror.output, OutputId{});
            if (isOnSource || (mirror.isFollowing && !isMoved)) {
                (void)m_compositor->setOutputMirror(mirror.output, mirror.source);
            } else {
                (void)m_compositor->setOutputPosition(mirror.output, x, y);
            }
        }
        // The commit gave the backend the flag of the request, but a VRR mode of the host decides over it.
        m_compositor->syncOutputsAdaptiveSync();
    }
    m_inApply = false;

    // The change is active also when the file cannot be written, so the tool gets no failure. The observer reports it.
    m_compositor->acceptOutputEntries();
    (void)m_compositor->saveCurrentOutputConfigProfile(turnedOff);
    zwlr_output_configuration_v1_send_succeeded(cfg.resource);
    notifyOutputsChanged();
}

} // namespace Phosphor
