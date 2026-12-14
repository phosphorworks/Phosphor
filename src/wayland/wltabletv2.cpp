// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlTabletV2.h>

#include <core/Compositor.h>

#include "tablet-v2-server-protocol.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace Phosphor {

WlTabletV2Global::~WlTabletV2Global()
{
    destroy();
}

bool WlTabletV2Global::init(Compositor& compositor, wl_display* display)
{
    destroy();
    if (!display) {
        return false;
    }
    m_compositor = &compositor;
    m_display = display;

    const std::uint32_t ver =
        std::min<std::uint32_t>(ProtocolVersion, static_cast<std::uint32_t>(zwp_tablet_manager_v2_interface.version));
    m_global = wl_global_create(display, &zwp_tablet_manager_v2_interface, static_cast<int>(ver), this,
                                &WlTabletV2Global::bindManager);
    return m_global != nullptr;
}

void WlTabletV2Global::clearBindings()
{
    for (auto& [res, _] : m_ringBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_ringBindings.clear();
    for (auto& [res, _] : m_stripBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_stripBindings.clear();
    for (auto& [res, _] : m_groupBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_groupBindings.clear();
    for (auto& [res, _] : m_padBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_padBindings.clear();
    for (auto& [res, _] : m_toolBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_toolBindings.clear();
    for (auto& [res, _] : m_tabletBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_tabletBindings.clear();
    for (auto& [res, _] : m_seatBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_seatBindings.clear();

    for (auto& [_, tool] : m_tools) {
        tool.focusedSurface = {};
        tool.focusedClient = nullptr;
        tool.focusedTabletId = 0;
        tool.inProximity = false;
        tool.tipDown = false;
        tool.pressedButtons.clear();
    }
    for (auto& [_, pad] : m_pads) {
        pad.focusedSurface = {};
        pad.focusedClient = nullptr;
        pad.pressedButtons.clear();
    }
}

void WlTabletV2Global::destroy()
{
    clearBindings();
    m_tablets.clear();
    m_tools.clear();
    m_pads.clear();
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_display = nullptr;
    m_compositor = nullptr;
}

bool WlTabletV2Global::hasTablet(std::uint32_t tabletId) const noexcept
{
    return m_tablets.contains(tabletId);
}

bool WlTabletV2Global::hasTool(std::uint32_t toolId) const noexcept
{
    return m_tools.contains(toolId);
}

bool WlTabletV2Global::hasPad(std::uint32_t padId) const noexcept
{
    return m_pads.contains(padId);
}

wl_resource* WlTabletV2Global::surfaceResource(SurfaceId surfaceId, wl_client*& outClient,
                                               bool requireMapped) const noexcept
{
    outClient = nullptr;
    if (!m_compositor || !surfaceId.isValid()) {
        return nullptr;
    }
    const SurfaceHot* const sh = m_compositor->surfaces().hot(surfaceId);
    const SurfaceCold* const sc = m_compositor->surfaces().cold(surfaceId);
    if (!sh || (requireMapped && !sh->committed.mapped) || !sc || !sc->resource) {
        return nullptr;
    }
    outClient = wl_resource_get_client(sc->resource);
    return sc->resource;
}

bool WlTabletV2Global::matchesGroupModeSwitchSerial(wl_client* client, std::uint32_t padId, std::uint32_t groupIndex,
                                                    std::uint32_t serial) const noexcept
{
    if (!client) {
        return false;
    }
    for (const auto& [_, b] : m_groupBindings) {
        if (b && b->client == client && b->padId == padId && b->groupIndex == groupIndex && b->hasModeSwitchSerial
            && b->lastModeSwitchSerial == serial) {
            return true;
        }
    }
    return false;
}

wl_resource* WlTabletV2Global::findClientTabletResource(wl_client* client, std::uint32_t tabletId) const noexcept
{
    if (!client) {
        return nullptr;
    }
    wl_resource* fallback = nullptr;
    for (const auto& [res, b] : m_tabletBindings) {
        if (!b || b->removed || b->client != client) {
            continue;
        }
        if (tabletId != 0 && b->tabletId == tabletId) {
            return res;
        }
        if (!fallback) {
            fallback = res;
        }
    }
    return tabletId == 0 ? fallback : nullptr;
}

void WlTabletV2Global::announceTabletToSeat(wl_resource* seatRes, wl_client* client, const TabletDeviceInfo& info)
{
    if (!seatRes || !client) {
        return;
    }
    const int ver = wl_resource_get_version(seatRes);
    wl_resource* const tabRes = wl_resource_create(client, &zwp_tablet_v2_interface, ver, 0);
    if (!tabRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<TabletResourceBinding>(TabletResourceBinding{this, client, tabRes, info.id, false});
    TabletResourceBinding* const raw = b.get();
    m_tabletBindings.emplace(tabRes, std::move(b));

    static constexpr struct zwp_tablet_v2_interface kTabletIface = {
        .destroy = &WlTabletV2Global::tabletDestroy,
    };
    wl_resource_set_implementation(tabRes, &kTabletIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<TabletResourceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_tabletBindings.erase(r);
        }
    });

    zwp_tablet_seat_v2_send_tablet_added(seatRes, tabRes);
    if (!info.name.empty()) {
        zwp_tablet_v2_send_name(tabRes, info.name.c_str());
    }
    if (info.vendorId != 0 || info.productId != 0) {
        zwp_tablet_v2_send_id(tabRes, info.vendorId, info.productId);
    }
    if (!info.path.empty()) {
        zwp_tablet_v2_send_path(tabRes, info.path.c_str());
    }
    zwp_tablet_v2_send_done(tabRes);
}

void WlTabletV2Global::announceToolToSeat(wl_resource* seatRes, wl_client* client, const TabletToolInfo& info)
{
    if (!seatRes || !client) {
        return;
    }
    const int ver = wl_resource_get_version(seatRes);
    wl_resource* const toolRes = wl_resource_create(client, &zwp_tablet_tool_v2_interface, ver, 0);
    if (!toolRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<ToolResourceBinding>(ToolResourceBinding{this, client, toolRes, info.id, false, false});
    ToolResourceBinding* const raw = b.get();
    m_toolBindings.emplace(toolRes, std::move(b));

    static constexpr struct zwp_tablet_tool_v2_interface kToolIface = {
        .set_cursor = &WlTabletV2Global::toolSetCursor,
        .destroy = &WlTabletV2Global::toolDestroy,
    };
    wl_resource_set_implementation(toolRes, &kToolIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<ToolResourceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_toolBindings.erase(r);
        }
    });

    zwp_tablet_seat_v2_send_tool_added(seatRes, toolRes);
    zwp_tablet_tool_v2_send_type(toolRes, info.type);
    if (info.hardwareSerial != 0) {
        zwp_tablet_tool_v2_send_hardware_serial(toolRes, static_cast<std::uint32_t>(info.hardwareSerial >> 32),
                                                static_cast<std::uint32_t>(info.hardwareSerial & 0xFFFFFFFFu));
    }
    if (info.hardwareIdWacom != 0) {
        zwp_tablet_tool_v2_send_hardware_id_wacom(toolRes, static_cast<std::uint32_t>(info.hardwareIdWacom >> 32),
                                                  static_cast<std::uint32_t>(info.hardwareIdWacom & 0xFFFFFFFFu));
    }
    if ((info.capabilities & TabletCapTilt) != 0) {
        zwp_tablet_tool_v2_send_capability(toolRes, ZWP_TABLET_TOOL_V2_CAPABILITY_TILT);
    }
    if ((info.capabilities & TabletCapPressure) != 0) {
        zwp_tablet_tool_v2_send_capability(toolRes, ZWP_TABLET_TOOL_V2_CAPABILITY_PRESSURE);
    }
    if ((info.capabilities & TabletCapDistance) != 0) {
        zwp_tablet_tool_v2_send_capability(toolRes, ZWP_TABLET_TOOL_V2_CAPABILITY_DISTANCE);
    }
    if ((info.capabilities & TabletCapRotation) != 0) {
        zwp_tablet_tool_v2_send_capability(toolRes, ZWP_TABLET_TOOL_V2_CAPABILITY_ROTATION);
    }
    if ((info.capabilities & TabletCapSlider) != 0) {
        zwp_tablet_tool_v2_send_capability(toolRes, ZWP_TABLET_TOOL_V2_CAPABILITY_SLIDER);
    }
    if ((info.capabilities & TabletCapWheel) != 0) {
        zwp_tablet_tool_v2_send_capability(toolRes, ZWP_TABLET_TOOL_V2_CAPABILITY_WHEEL);
    }
    zwp_tablet_tool_v2_send_done(toolRes);
}

void WlTabletV2Global::announcePadToSeat(wl_resource* seatRes, wl_client* client, const TabletPadInfo& info)
{
    if (!seatRes || !client) {
        return;
    }
    const int ver = wl_resource_get_version(seatRes);
    wl_resource* const padRes = wl_resource_create(client, &zwp_tablet_pad_v2_interface, ver, 0);
    if (!padRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto pb = std::make_unique<PadResourceBinding>(PadResourceBinding{this, client, padRes, info.id, false});
    PadResourceBinding* const pbRaw = pb.get();
    m_padBindings.emplace(padRes, std::move(pb));

    static constexpr struct zwp_tablet_pad_v2_interface kPadIface = {
        .set_feedback = &WlTabletV2Global::padSetFeedback,
        .destroy = &WlTabletV2Global::padDestroy,
    };
    wl_resource_set_implementation(padRes, &kPadIface, pbRaw, [](wl_resource* r) {
        auto* bind = static_cast<PadResourceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_padBindings.erase(r);
        }
    });

    zwp_tablet_seat_v2_send_pad_added(seatRes, padRes);
    if (!info.path.empty()) {
        zwp_tablet_pad_v2_send_path(padRes, info.path.c_str());
    }
    if (info.buttonCount > 0) {
        zwp_tablet_pad_v2_send_buttons(padRes, info.buttonCount);
    }

    for (std::uint32_t gIdx = 0; gIdx < static_cast<std::uint32_t>(info.groups.size()); ++gIdx) {
        const TabletPadGroupInfo& gInfo = info.groups[gIdx];
        wl_resource* const grpRes = wl_resource_create(client, &zwp_tablet_pad_group_v2_interface, ver, 0);
        if (!grpRes) {
            wl_client_post_no_memory(client);
            return;
        }
        auto gb = std::make_unique<PadGroupResourceBinding>(
            PadGroupResourceBinding{this, client, grpRes, info.id, gIdx, false, 0});
        PadGroupResourceBinding* const gbRaw = gb.get();
        m_groupBindings.emplace(grpRes, std::move(gb));

        static constexpr struct zwp_tablet_pad_group_v2_interface kGroupIface = {
            .destroy = &WlTabletV2Global::padGroupDestroy,
        };
        wl_resource_set_implementation(grpRes, &kGroupIface, gbRaw, [](wl_resource* r) {
            auto* bind = static_cast<PadGroupResourceBinding*>(wl_resource_get_user_data(r));
            if (bind && bind->owner) {
                bind->owner->m_groupBindings.erase(r);
            }
        });

        zwp_tablet_pad_v2_send_group(padRes, grpRes);

        wl_array btnArr;
        wl_array_init(&btnArr);
        for (const std::uint32_t btn : gInfo.buttons) {
            if (void* p = wl_array_add(&btnArr, sizeof(std::uint32_t))) {
                std::memcpy(p, &btn, sizeof(std::uint32_t));
            }
        }
        zwp_tablet_pad_group_v2_send_buttons(grpRes, &btnArr);
        wl_array_release(&btnArr);

        for (std::uint32_t rIdx = 0; rIdx < gInfo.ringCount; ++rIdx) {
            wl_resource* const ringRes = wl_resource_create(client, &zwp_tablet_pad_ring_v2_interface, ver, 0);
            if (!ringRes) {
                wl_client_post_no_memory(client);
                return;
            }
            auto rb = std::make_unique<PadRingResourceBinding>(
                PadRingResourceBinding{this, client, ringRes, info.id, gIdx, rIdx, {}});
            PadRingResourceBinding* const rbRaw = rb.get();
            m_ringBindings.emplace(ringRes, std::move(rb));

            static constexpr struct zwp_tablet_pad_ring_v2_interface kRingIface = {
                .set_feedback = &WlTabletV2Global::padRingSetFeedback,
                .destroy = &WlTabletV2Global::padRingDestroy,
            };
            wl_resource_set_implementation(ringRes, &kRingIface, rbRaw, [](wl_resource* r) {
                auto* bind = static_cast<PadRingResourceBinding*>(wl_resource_get_user_data(r));
                if (bind && bind->owner) {
                    bind->owner->m_ringBindings.erase(r);
                }
            });
            zwp_tablet_pad_group_v2_send_ring(grpRes, ringRes);
        }

        for (std::uint32_t sIdx = 0; sIdx < gInfo.stripCount; ++sIdx) {
            wl_resource* const stripRes = wl_resource_create(client, &zwp_tablet_pad_strip_v2_interface, ver, 0);
            if (!stripRes) {
                wl_client_post_no_memory(client);
                return;
            }
            auto sb = std::make_unique<PadStripResourceBinding>(
                PadStripResourceBinding{this, client, stripRes, info.id, gIdx, sIdx, {}});
            PadStripResourceBinding* const sbRaw = sb.get();
            m_stripBindings.emplace(stripRes, std::move(sb));

            static constexpr struct zwp_tablet_pad_strip_v2_interface kStripIface = {
                .set_feedback = &WlTabletV2Global::padStripSetFeedback,
                .destroy = &WlTabletV2Global::padStripDestroy,
            };
            wl_resource_set_implementation(stripRes, &kStripIface, sbRaw, [](wl_resource* r) {
                auto* bind = static_cast<PadStripResourceBinding*>(wl_resource_get_user_data(r));
                if (bind && bind->owner) {
                    bind->owner->m_stripBindings.erase(r);
                }
            });
            zwp_tablet_pad_group_v2_send_strip(grpRes, stripRes);
        }

        if (gInfo.modeCount > 1) {
            zwp_tablet_pad_group_v2_send_modes(grpRes, gInfo.modeCount);
        }
        zwp_tablet_pad_group_v2_send_done(grpRes);
    }

    zwp_tablet_pad_v2_send_done(padRes);
}

void WlTabletV2Global::addTablet(const TabletDeviceInfo& info)
{
    if (info.id == 0 || m_tablets.contains(info.id)) {
        return;
    }
    m_tablets.emplace(info.id, info);
    for (const auto& [seatRes, b] : m_seatBindings) {
        if (b && b->client) {
            announceTabletToSeat(seatRes, b->client, info);
        }
    }
}

void WlTabletV2Global::removeTablet(std::uint32_t tabletId)
{
    if (!m_tablets.contains(tabletId)) {
        return;
    }
    // Any tools currently in proximity on this tablet must leave proximity first.
    for (auto& [toolId, tool] : m_tools) {
        if (tool.inProximity && tool.focusedTabletId == tabletId) {
            sendToolProximityOut(toolId, 0);
        }
    }
    m_tablets.erase(tabletId);
    for (auto& [res, b] : m_tabletBindings) {
        if (b && !b->removed && b->tabletId == tabletId) {
            b->removed = true;
            zwp_tablet_v2_send_removed(res);
        }
    }
}

void WlTabletV2Global::addTool(const TabletToolInfo& info)
{
    if (info.id == 0 || m_tools.contains(info.id)) {
        return;
    }
    ToolRuntimeState st;
    st.info = info;
    m_tools.emplace(info.id, std::move(st));
    for (const auto& [seatRes, b] : m_seatBindings) {
        if (b && b->client) {
            announceToolToSeat(seatRes, b->client, info);
        }
    }
}

void WlTabletV2Global::removeTool(std::uint32_t toolId)
{
    if (!m_tools.contains(toolId)) {
        return;
    }
    sendToolProximityOut(toolId, 0);
    m_tools.erase(toolId);
    for (auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->toolId == toolId) {
            b->removed = true;
            zwp_tablet_tool_v2_send_removed(res);
        }
    }
}

void WlTabletV2Global::addPad(const TabletPadInfo& info)
{
    if (info.id == 0 || m_pads.contains(info.id)) {
        return;
    }
    PadRuntimeState st;
    st.info = info;
    m_pads.emplace(info.id, std::move(st));
    for (const auto& [seatRes, b] : m_seatBindings) {
        if (b && b->client) {
            announcePadToSeat(seatRes, b->client, info);
        }
    }
}

void WlTabletV2Global::removePad(std::uint32_t padId)
{
    if (!m_pads.contains(padId)) {
        return;
    }
    setPadFocus(padId, SurfaceId{});
    m_pads.erase(padId);
    for (auto& [res, b] : m_padBindings) {
        if (b && !b->removed && b->padId == padId) {
            b->removed = true;
            zwp_tablet_pad_v2_send_removed(res);
        }
    }
}

void WlTabletV2Global::sendToolProximityIn(std::uint32_t toolId, std::uint32_t tabletId, SurfaceId surfaceId,
                                           double localX, double localY)
{
    if (!m_display) {
        return;
    }
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end()) {
        return;
    }
    ToolRuntimeState& tool = it->second;

    wl_client* client = nullptr;
    wl_resource* const surfRes = surfaceResource(surfaceId, client);
    if (!surfRes || !client) {
        if (tool.inProximity) {
            sendToolProximityOut(toolId, 0);
        }
        return;
    }

    if (tool.inProximity && tool.focusedSurface == surfaceId && tool.focusedTabletId == tabletId) {
        sendToolMotion(toolId, localX, localY);
        return;
    }
    if (tool.inProximity) {
        sendToolProximityOut(toolId, 0);
    }

    wl_resource* const tabRes = findClientTabletResource(client, tabletId);
    if (!tabRes) {
        return;
    }

    const std::uint32_t serial = wl_display_next_serial(m_display);
    const wl_fixed_t fx = wl_fixed_from_double(localX);
    const wl_fixed_t fy = wl_fixed_from_double(localY);
    bool sentAny = false;
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->toolId == toolId && b->client == client) {
            b->inProximity = true;
            sentAny = true;
            zwp_tablet_tool_v2_send_proximity_in(res, serial, tabRes, surfRes);
            zwp_tablet_tool_v2_send_motion(res, fx, fy);
        }
    }
    if (!sentAny) {
        return;
    }
    tool.focusedSurface = surfaceId;
    tool.focusedClient = client;
    tool.focusedTabletId = tabletId;
    tool.lastProximitySerial = serial;
    tool.inProximity = true;
}

void WlTabletV2Global::sendToolProximityOut(std::uint32_t toolId, std::uint32_t timeMs)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end()) {
        return;
    }
    ToolRuntimeState& tool = it->second;
    if (!tool.inProximity) {
        return;
    }
    if (tool.tipDown) {
        sendToolUp(toolId);
    }
    // Release any held tool buttons before proximity_out.
    std::vector<std::uint32_t> heldButtons;
    heldButtons.swap(tool.pressedButtons);
    for (const std::uint32_t btn : heldButtons) {
        if (m_display && tool.focusedClient) {
            const std::uint32_t serial = wl_display_next_serial(m_display);
            for (const auto& [res, b] : m_toolBindings) {
                if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == tool.focusedClient) {
                    zwp_tablet_tool_v2_send_button(res, serial, btn, ZWP_TABLET_TOOL_V2_BUTTON_STATE_RELEASED);
                }
            }
        }
    }

    wl_client* const client = tool.focusedClient;
    tool.inProximity = false;
    tool.focusedSurface = {};
    tool.focusedClient = nullptr;
    tool.focusedTabletId = 0;

    if (client) {
        for (const auto& [res, b] : m_toolBindings) {
            if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == client) {
                b->inProximity = false;
                zwp_tablet_tool_v2_send_proximity_out(res);
                zwp_tablet_tool_v2_send_frame(res, timeMs);
            }
        }
    }
}

void WlTabletV2Global::sendToolMotion(std::uint32_t toolId, double localX, double localY)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient) {
        return;
    }
    const wl_fixed_t fx = wl_fixed_from_double(localX);
    const wl_fixed_t fy = wl_fixed_from_double(localY);
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_motion(res, fx, fy);
        }
    }
}

void WlTabletV2Global::sendToolDown(std::uint32_t toolId)
{
    if (!m_display) {
        return;
    }
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient || it->second.tipDown) {
        return;
    }
    it->second.tipDown = true;
    const std::uint32_t serial = wl_display_next_serial(m_display);
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_down(res, serial);
        }
    }
}

void WlTabletV2Global::sendToolUp(std::uint32_t toolId)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.tipDown) {
        return;
    }
    it->second.tipDown = false;
    if (!it->second.focusedClient) {
        return;
    }
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_up(res);
        }
    }
}

void WlTabletV2Global::sendToolPressure(std::uint32_t toolId, double pressure)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient) {
        return;
    }
    const double clamped = std::clamp(pressure, 0.0, 1.0);
    const auto wire = static_cast<std::uint32_t>(std::lround(clamped * 65535.0));
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_pressure(res, wire);
        }
    }
}

void WlTabletV2Global::sendToolDistance(std::uint32_t toolId, double distance)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient) {
        return;
    }
    const double clamped = std::clamp(distance, 0.0, 1.0);
    const auto wire = static_cast<std::uint32_t>(std::lround(clamped * 65535.0));
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_distance(res, wire);
        }
    }
}

void WlTabletV2Global::sendToolTilt(std::uint32_t toolId, double tiltX, double tiltY)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient) {
        return;
    }
    const wl_fixed_t fx = wl_fixed_from_double(tiltX);
    const wl_fixed_t fy = wl_fixed_from_double(tiltY);
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_tilt(res, fx, fy);
        }
    }
}

void WlTabletV2Global::sendToolRotation(std::uint32_t toolId, double degrees)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient) {
        return;
    }
    const wl_fixed_t fdeg = wl_fixed_from_double(degrees);
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_rotation(res, fdeg);
        }
    }
}

void WlTabletV2Global::sendToolSlider(std::uint32_t toolId, double position)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient) {
        return;
    }
    const double clamped = std::clamp(position, -1.0, 1.0);
    const auto wire = static_cast<std::int32_t>(std::lround(clamped * 65535.0));
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_slider(res, wire);
        }
    }
}

void WlTabletV2Global::sendToolWheel(std::uint32_t toolId, double degrees, std::int32_t clicks)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient) {
        return;
    }
    const wl_fixed_t fdeg = wl_fixed_from_double(degrees);
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_wheel(res, fdeg, clicks);
        }
    }
}

void WlTabletV2Global::sendToolButton(std::uint32_t toolId, std::uint32_t button, bool pressed)
{
    if (!m_display) {
        return;
    }
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient) {
        return;
    }
    auto& held = it->second.pressedButtons;
    const auto pos = std::find(held.begin(), held.end(), button);
    if (pressed) {
        if (pos != held.end()) {
            return;
        }
        held.push_back(button);
    } else {
        if (pos == held.end()) {
            return;
        }
        held.erase(pos);
    }
    const std::uint32_t serial = wl_display_next_serial(m_display);
    const std::uint32_t state =
        pressed ? ZWP_TABLET_TOOL_V2_BUTTON_STATE_PRESSED : ZWP_TABLET_TOOL_V2_BUTTON_STATE_RELEASED;
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_button(res, serial, button, state);
        }
    }
}

void WlTabletV2Global::sendToolFrame(std::uint32_t toolId, std::uint32_t timeMs)
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity || !it->second.focusedClient) {
        return;
    }
    for (const auto& [res, b] : m_toolBindings) {
        if (b && !b->removed && b->inProximity && b->toolId == toolId && b->client == it->second.focusedClient) {
            zwp_tablet_tool_v2_send_frame(res, timeMs);
        }
    }
}

void WlTabletV2Global::setPadFocus(std::uint32_t padId, SurfaceId surfaceId)
{
    if (!m_display) {
        return;
    }
    const auto it = m_pads.find(padId);
    if (it == m_pads.end()) {
        return;
    }
    PadRuntimeState& pad = it->second;
    if (pad.focusedSurface == surfaceId) {
        return;
    }

    if (pad.focusedSurface.isValid() && pad.focusedClient) {
        // Release any held pad buttons before leave.
        std::vector<std::uint32_t> held;
        held.swap(pad.pressedButtons);
        for (const std::uint32_t btn : held) {
            for (const auto& [res, b] : m_padBindings) {
                if (b && !b->removed && b->padId == padId && b->client == pad.focusedClient) {
                    zwp_tablet_pad_v2_send_button(res, 0, btn, ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED);
                }
            }
        }
        wl_client* oldClient = nullptr;
        wl_resource* const oldSurfRes = surfaceResource(pad.focusedSurface, oldClient, /*requireMapped=*/false);
        if (oldSurfRes && oldClient == pad.focusedClient) {
            const std::uint32_t serial = wl_display_next_serial(m_display);
            for (const auto& [res, b] : m_padBindings) {
                if (b && !b->removed && b->padId == padId && b->client == pad.focusedClient) {
                    zwp_tablet_pad_v2_send_leave(res, serial, oldSurfRes);
                }
            }
        }
        pad.focusedSurface = {};
        pad.focusedClient = nullptr;
    }

    wl_client* newClient = nullptr;
    wl_resource* const newSurfRes = surfaceResource(surfaceId, newClient, /*requireMapped=*/true);
    if (!newSurfRes || !newClient) {
        return;
    }
    wl_resource* const tabRes = findClientTabletResource(newClient, pad.info.tabletId);
    if (!tabRes) {
        return;
    }

    pad.focusedSurface = surfaceId;
    pad.focusedClient = newClient;
    const std::uint32_t serial = wl_display_next_serial(m_display);
    for (const auto& [res, b] : m_padBindings) {
        if (b && !b->removed && b->padId == padId && b->client == newClient) {
            zwp_tablet_pad_v2_send_enter(res, serial, tabRes, newSurfRes);
        }
    }
    const std::uint32_t enterTimeMs =
        m_compositor ? static_cast<std::uint32_t>(m_compositor->currentMonotonicNs() / 1'000'000ULL) : 0u;
    for (std::uint32_t gIdx = 0; gIdx < static_cast<std::uint32_t>(pad.info.groups.size()); ++gIdx) {
        const std::uint32_t modeSerial = wl_display_next_serial(m_display);
        const std::uint32_t activeMode = pad.info.groups[gIdx].activeMode;
        for (const auto& [res, gb] : m_groupBindings) {
            if (gb && gb->padId == padId && gb->groupIndex == gIdx && gb->client == newClient) {
                gb->hasModeSwitchSerial = true;
                gb->lastModeSwitchSerial = modeSerial;
                zwp_tablet_pad_group_v2_send_mode_switch(res, enterTimeMs, modeSerial, activeMode);
            }
        }
    }
}

void WlTabletV2Global::sendPadButton(std::uint32_t padId, std::uint32_t timeMs, std::uint32_t button, bool pressed)
{
    const auto it = m_pads.find(padId);
    if (it == m_pads.end() || !it->second.focusedClient) {
        return;
    }
    auto& held = it->second.pressedButtons;
    const auto pos = std::find(held.begin(), held.end(), button);
    if (pressed) {
        if (pos != held.end()) {
            return;
        }
        held.push_back(button);
    } else {
        if (pos == held.end()) {
            return;
        }
        held.erase(pos);
    }
    const std::uint32_t state =
        pressed ? ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED : ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED;
    for (const auto& [res, b] : m_padBindings) {
        if (b && !b->removed && b->padId == padId && b->client == it->second.focusedClient) {
            zwp_tablet_pad_v2_send_button(res, timeMs, button, state);
        }
    }
}

void WlTabletV2Global::sendPadRing(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t ringIndex,
                                   std::uint32_t source, double angleDegrees, bool stop, std::uint32_t timeMs)
{
    const auto it = m_pads.find(padId);
    if (it == m_pads.end() || !it->second.focusedClient) {
        return;
    }
    for (const auto& [res, b] : m_ringBindings) {
        if (b && b->padId == padId && b->groupIndex == groupIndex && b->ringIndex == ringIndex
            && b->client == it->second.focusedClient) {
            if (source != 0) {
                zwp_tablet_pad_ring_v2_send_source(res, source);
            }
            if (stop) {
                zwp_tablet_pad_ring_v2_send_stop(res);
            } else {
                zwp_tablet_pad_ring_v2_send_angle(res, wl_fixed_from_double(angleDegrees));
            }
            zwp_tablet_pad_ring_v2_send_frame(res, timeMs);
        }
    }
}

void WlTabletV2Global::sendPadStrip(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t stripIndex,
                                    std::uint32_t source, double position, bool stop, std::uint32_t timeMs)
{
    const auto it = m_pads.find(padId);
    if (it == m_pads.end() || !it->second.focusedClient) {
        return;
    }
    const auto wirePos = static_cast<std::uint32_t>(std::lround(std::clamp(position, 0.0, 1.0) * 65535.0));
    for (const auto& [res, b] : m_stripBindings) {
        if (b && b->padId == padId && b->groupIndex == groupIndex && b->stripIndex == stripIndex
            && b->client == it->second.focusedClient) {
            if (source != 0) {
                zwp_tablet_pad_strip_v2_send_source(res, source);
            }
            if (stop) {
                zwp_tablet_pad_strip_v2_send_stop(res);
            } else {
                zwp_tablet_pad_strip_v2_send_position(res, wirePos);
            }
            zwp_tablet_pad_strip_v2_send_frame(res, timeMs);
        }
    }
}

void WlTabletV2Global::sendPadModeSwitch(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t timeMs,
                                         std::uint32_t mode)
{
    if (!m_display) {
        return;
    }
    const auto it = m_pads.find(padId);
    if (it == m_pads.end() || groupIndex >= it->second.info.groups.size()) {
        return;
    }
    it->second.info.groups[groupIndex].activeMode = mode;
    if (!it->second.focusedClient) {
        return;
    }
    const std::uint32_t serial = wl_display_next_serial(m_display);
    for (const auto& [res, b] : m_groupBindings) {
        if (b && b->padId == padId && b->groupIndex == groupIndex && b->client == it->second.focusedClient) {
            b->hasModeSwitchSerial = true;
            b->lastModeSwitchSerial = serial;
            zwp_tablet_pad_group_v2_send_mode_switch(res, timeMs, serial, mode);
        }
    }
}

bool WlTabletV2Global::matchesToolProximitySerial(wl_resource* toolRes, wl_client* client,
                                                  std::uint32_t serial) const noexcept
{
    if (!toolRes || !client) {
        return false;
    }
    const auto bit = m_toolBindings.find(toolRes);
    if (bit == m_toolBindings.end() || !bit->second || bit->second->removed || bit->second->client != client) {
        return false;
    }
    const auto tit = m_tools.find(bit->second->toolId);
    if (tit == m_tools.end() || !tit->second.inProximity || tit->second.focusedClient != client) {
        return false;
    }
    return tit->second.lastProximitySerial == serial;
}

SurfaceId WlTabletV2Global::toolFocusSurface(std::uint32_t toolId) const noexcept
{
    const auto it = m_tools.find(toolId);
    if (it == m_tools.end() || !it->second.inProximity) {
        return {};
    }
    return it->second.focusedSurface;
}

void WlTabletV2Global::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!surfaceId.isValid()) {
        return;
    }
    for (auto& [toolId, tool] : m_tools) {
        if (tool.inProximity && tool.focusedSurface == surfaceId) {
            sendToolProximityOut(toolId, 0);
        }
    }
    for (auto& [padId, pad] : m_pads) {
        if (pad.focusedSurface == surfaceId) {
            setPadFocus(padId, SurfaceId{});
        }
    }
}

void WlTabletV2Global::onSurfaceUnmapped(SurfaceId surfaceId)
{
    onSurfaceDestroyed(surfaceId);
}

void WlTabletV2Global::releaseAllProximityAndPadFocus(std::uint32_t timeMs)
{
    for (auto& [toolId, tool] : m_tools) {
        if (tool.inProximity) {
            sendToolProximityOut(toolId, timeMs);
        }
    }
    for (auto& [padId, pad] : m_pads) {
        if (pad.focusedSurface.isValid()) {
            setPadFocus(padId, SurfaceId{});
        }
    }
}

// ── Wayland protocol handlers ────────────────────────────────────────────────

void WlTabletV2Global::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    const std::uint32_t ver = std::min<std::uint32_t>(
        version,
        std::min<std::uint32_t>(ProtocolVersion, static_cast<std::uint32_t>(zwp_tablet_manager_v2_interface.version)));
    wl_resource* const res = wl_resource_create(client, &zwp_tablet_manager_v2_interface, static_cast<int>(ver), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwp_tablet_manager_v2_interface kMgrIface = {
        .get_tablet_seat = &WlTabletV2Global::mgrGetTabletSeat,
        .destroy = &WlTabletV2Global::mgrDestroy,
    };
    wl_resource_set_implementation(res, &kMgrIface, data, nullptr);
}

void WlTabletV2Global::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlTabletV2Global::mgrGetTabletSeat(wl_client* client, wl_resource* resource, std::uint32_t id,
                                        wl_resource* /*seatRes*/)
{
    auto* const self = static_cast<WlTabletV2Global*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const seatRes =
        wl_resource_create(client, &zwp_tablet_seat_v2_interface, wl_resource_get_version(resource), id);
    if (!seatRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto sb = std::make_unique<SeatBinding>(SeatBinding{self, client, seatRes});
    SeatBinding* const raw = sb.get();
    self->m_seatBindings.emplace(seatRes, std::move(sb));

    static constexpr struct zwp_tablet_seat_v2_interface kSeatIface = {
        .destroy = &WlTabletV2Global::seatDestroy,
    };
    wl_resource_set_implementation(seatRes, &kSeatIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<SeatBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_seatBindings.erase(r);
        }
    });

    for (const auto& [_, tab] : self->m_tablets) {
        self->announceTabletToSeat(seatRes, client, tab);
    }
    for (const auto& [_, tool] : self->m_tools) {
        self->announceToolToSeat(seatRes, client, tool.info);
    }
    for (const auto& [_, pad] : self->m_pads) {
        self->announcePadToSeat(seatRes, client, pad.info);
    }
}

void WlTabletV2Global::seatDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlTabletV2Global::tabletDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlTabletV2Global::toolSetCursor(wl_client* client, wl_resource* resource, std::uint32_t serial,
                                     wl_resource* surfaceRes, std::int32_t hotspotX, std::int32_t hotspotY)
{
    auto* const bind = static_cast<ToolResourceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor || bind->removed) {
        return;
    }
    WlTabletV2Global* const self = bind->owner;
    if (!self->matchesToolProximitySerial(resource, client, serial)) {
        return;
    }

    PointerCursorState& cursor = self->m_compositor->input().cursorState();
    if (!surfaceRes) {
        cursor.surface = {};
        cursor.hotspotX = 0;
        cursor.hotspotY = 0;
        cursor.hasSurface = false;
        cursor.hidden = true;
        SoftwareCursorState sw = self->m_compositor->softwareCursor();
        sw.visible = false;
        self->m_compositor->setSoftwareCursor(sw);
        return;
    }

    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    SurfaceHot* const sh = self->m_compositor->surfaces().hot(surfId);
    if (!sh) {
        return;
    }
    const std::uint32_t toolOwnerTag = 0x80000000u | (bind->toolId & 0x7FFFFFFFu);
    if ((sh->role != SurfaceRole::None && sh->role != SurfaceRole::Cursor)
        || (sh->role == SurfaceRole::Cursor && sh->cursorRoleOwner != 0 && sh->cursorRoleOwner != toolOwnerTag)) {
        wl_resource_post_error(resource, ZWP_TABLET_TOOL_V2_ERROR_ROLE, "wl_surface already has a non-cursor role");
        return;
    }
    sh->role = SurfaceRole::Cursor;
    sh->cursorRoleOwner = toolOwnerTag;
    cursor.surface = surfId;
    cursor.hotspotX = hotspotX;
    cursor.hotspotY = hotspotY;
    cursor.hasSurface = true;
    cursor.hidden = false;

    SoftwareCursorState sw = self->m_compositor->softwareCursor();
    sw.visible = true;
    self->m_compositor->setSoftwareCursor(sw);
    self->m_compositor->syncSoftwareCursorPosition();
}

void WlTabletV2Global::toolDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlTabletV2Global::padSetFeedback(wl_client*, wl_resource*, std::uint32_t, const char*, std::uint32_t)
{
}

void WlTabletV2Global::padDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlTabletV2Global::padGroupDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlTabletV2Global::padRingSetFeedback(wl_client* client, wl_resource* resource, const char* description,
                                          std::uint32_t serial)
{
    auto* const bind = static_cast<PadRingResourceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !description) {
        return;
    }
    if (!bind->owner->matchesGroupModeSwitchSerial(client, bind->padId, bind->groupIndex, serial)) {
        return;
    }
    bind->lastFeedback = description;
}

void WlTabletV2Global::padRingDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlTabletV2Global::padStripSetFeedback(wl_client* client, wl_resource* resource, const char* description,
                                           std::uint32_t serial)
{
    auto* const bind = static_cast<PadStripResourceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !description) {
        return;
    }
    if (!bind->owner->matchesGroupModeSwitchSerial(client, bind->padId, bind->groupIndex, serial)) {
        return;
    }
    bind->lastFeedback = description;
}

void WlTabletV2Global::padStripDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace Phosphor
