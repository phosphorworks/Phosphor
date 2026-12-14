// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/Input.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of zwp_tablet_manager_v2 (version 1)
 *        (workspace#6 Phase 9).
 *
 * Manages drawing tablets, tools, and pads with groups, rings, and strips.
 * Tracks per-tool proximity focus, tip state, button state, cursor-role
 * validation on set_cursor, and per-pad focus with mode switching.
 */
class WlTabletV2Global
{
public:
    static constexpr std::uint32_t ProtocolVersion = 1;

    WlTabletV2Global() = default;
    ~WlTabletV2Global();

    WlTabletV2Global(const WlTabletV2Global&) = delete;
    WlTabletV2Global& operator=(const WlTabletV2Global&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    // ── Device / tool / pad registration ─────────────────────────────────
    void addTablet(const TabletDeviceInfo& info);
    void removeTablet(std::uint32_t tabletId);

    void addTool(const TabletToolInfo& info);
    void removeTool(std::uint32_t toolId);

    void addPad(const TabletPadInfo& info);
    void removePad(std::uint32_t padId);

    [[nodiscard]] bool hasTablet(std::uint32_t tabletId) const noexcept;
    [[nodiscard]] bool hasTool(std::uint32_t toolId) const noexcept;
    [[nodiscard]] bool hasPad(std::uint32_t padId) const noexcept;

    // ── Tool event delivery ──────────────────────────────────────────────
    void sendToolProximityIn(std::uint32_t toolId, std::uint32_t tabletId, SurfaceId surfaceId, double localX,
                             double localY);
    void sendToolProximityOut(std::uint32_t toolId, std::uint32_t timeMs = 0);
    void sendToolMotion(std::uint32_t toolId, double localX, double localY);
    void sendToolDown(std::uint32_t toolId);
    void sendToolUp(std::uint32_t toolId);
    void sendToolPressure(std::uint32_t toolId, double pressure);
    void sendToolDistance(std::uint32_t toolId, double distance);
    void sendToolTilt(std::uint32_t toolId, double tiltX, double tiltY);
    void sendToolRotation(std::uint32_t toolId, double degrees);
    void sendToolSlider(std::uint32_t toolId, double position);
    void sendToolWheel(std::uint32_t toolId, double degrees, std::int32_t clicks);
    void sendToolButton(std::uint32_t toolId, std::uint32_t button, bool pressed);
    void sendToolFrame(std::uint32_t toolId, std::uint32_t timeMs);

    // ── Pad event delivery ───────────────────────────────────────────────
    void setPadFocus(std::uint32_t padId, SurfaceId surfaceId);
    void sendPadButton(std::uint32_t padId, std::uint32_t timeMs, std::uint32_t button, bool pressed);
    void sendPadRing(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t ringIndex, std::uint32_t source,
                     double angleDegrees, bool stop, std::uint32_t timeMs);
    void sendPadStrip(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t stripIndex, std::uint32_t source,
                      double position, bool stop, std::uint32_t timeMs);
    void sendPadModeSwitch(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t timeMs, std::uint32_t mode);

    /// Validate whether @p serial matches the last proximity_in serial for @p toolRes.
    [[nodiscard]] bool matchesToolProximitySerial(wl_resource* toolRes, wl_client* client,
                                                  std::uint32_t serial) const noexcept;

    /// Query active proximity surface for a tool (invalid if out of proximity).
    [[nodiscard]] SurfaceId toolFocusSurface(std::uint32_t toolId) const noexcept;

    /// Clean up focus when a surface unmaps/destroys or session locks/pauses.
    void onSurfaceDestroyed(SurfaceId surfaceId);
    void onSurfaceUnmapped(SurfaceId surfaceId);
    void releaseAllProximityAndPadFocus(std::uint32_t timeMs = 0);

private:
    struct SeatBinding
    {
        WlTabletV2Global* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
    };

    struct TabletResourceBinding
    {
        WlTabletV2Global* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        std::uint32_t tabletId = 0;
        bool removed = false;
    };

    struct ToolResourceBinding
    {
        WlTabletV2Global* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        std::uint32_t toolId = 0;
        bool removed = false;
        bool inProximity = false;
    };

    struct PadResourceBinding
    {
        WlTabletV2Global* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        std::uint32_t padId = 0;
        bool removed = false;
    };

    struct PadGroupResourceBinding
    {
        WlTabletV2Global* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        std::uint32_t padId = 0;
        std::uint32_t groupIndex = 0;
        bool hasModeSwitchSerial = false;
        std::uint32_t lastModeSwitchSerial = 0;
    };

    struct PadRingResourceBinding
    {
        WlTabletV2Global* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        std::uint32_t padId = 0;
        std::uint32_t groupIndex = 0;
        std::uint32_t ringIndex = 0;
        std::string lastFeedback;
    };

    struct PadStripResourceBinding
    {
        WlTabletV2Global* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        std::uint32_t padId = 0;
        std::uint32_t groupIndex = 0;
        std::uint32_t stripIndex = 0;
        std::string lastFeedback;
    };

    struct ToolRuntimeState
    {
        TabletToolInfo info;
        SurfaceId focusedSurface;
        wl_client* focusedClient = nullptr;
        std::uint32_t focusedTabletId = 0;
        std::uint32_t lastProximitySerial = 0;
        bool inProximity = false;
        bool tipDown = false;
        std::vector<std::uint32_t> pressedButtons;
    };

    struct PadRuntimeState
    {
        TabletPadInfo info;
        SurfaceId focusedSurface;
        wl_client* focusedClient = nullptr;
        std::vector<std::uint32_t> pressedButtons;
    };

    void announceTabletToSeat(wl_resource* seatRes, wl_client* client, const TabletDeviceInfo& info);
    void announceToolToSeat(wl_resource* seatRes, wl_client* client, const TabletToolInfo& info);
    void announcePadToSeat(wl_resource* seatRes, wl_client* client, const TabletPadInfo& info);

    [[nodiscard]] wl_resource* findClientTabletResource(wl_client* client, std::uint32_t tabletId) const noexcept;
    [[nodiscard]] wl_resource* surfaceResource(SurfaceId surfaceId, wl_client*& outClient,
                                               bool requireMapped = true) const noexcept;
    [[nodiscard]] bool matchesGroupModeSwitchSerial(wl_client* client, std::uint32_t padId, std::uint32_t groupIndex,
                                                    std::uint32_t serial) const noexcept;

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrGetTabletSeat(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* seatRes);
    static void mgrDestroy(wl_client* client, wl_resource* resource);

    static void seatDestroy(wl_client* client, wl_resource* resource);
    static void tabletDestroy(wl_client* client, wl_resource* resource);
    static void toolSetCursor(wl_client* client, wl_resource* resource, std::uint32_t serial, wl_resource* surfaceRes,
                              std::int32_t hotspotX, std::int32_t hotspotY);
    static void toolDestroy(wl_client* client, wl_resource* resource);
    static void padSetFeedback(wl_client* client, wl_resource* resource, std::uint32_t button, const char* description,
                               std::uint32_t serial);
    static void padDestroy(wl_client* client, wl_resource* resource);
    static void padGroupDestroy(wl_client* client, wl_resource* resource);
    static void padRingSetFeedback(wl_client* client, wl_resource* resource, const char* description,
                                   std::uint32_t serial);
    static void padRingDestroy(wl_client* client, wl_resource* resource);
    static void padStripSetFeedback(wl_client* client, wl_resource* resource, const char* description,
                                    std::uint32_t serial);
    static void padStripDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_display* m_display = nullptr;
    wl_global* m_global = nullptr;

    std::unordered_map<std::uint32_t, TabletDeviceInfo> m_tablets;
    std::unordered_map<std::uint32_t, ToolRuntimeState> m_tools;
    std::unordered_map<std::uint32_t, PadRuntimeState> m_pads;

    std::unordered_map<wl_resource*, std::unique_ptr<SeatBinding>> m_seatBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<TabletResourceBinding>> m_tabletBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<ToolResourceBinding>> m_toolBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<PadResourceBinding>> m_padBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<PadGroupResourceBinding>> m_groupBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<PadRingResourceBinding>> m_ringBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<PadStripResourceBinding>> m_stripBindings;
};

} // namespace Phosphor
