// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;

/// Plain function-pointer bridge hooks connecting WlDataDeviceGlobal to a
/// nested host Wayland backend clipboard (orthogonal to XWayland's DataBridgeHooks).
struct HostClipboardHooks
{
    void* userData = nullptr;
    void (*onNestedClipboardChanged)(void* userData, std::span<const std::string> mimeTypes) = nullptr;
    void (*onReceiveHostClipboard)(void* userData, std::string_view mimeType, int fd) = nullptr;
};

/// Plain function-pointer bridge hooks connecting WlDataDeviceGlobal to XWayland
/// clipboard, primary selection, and XDND without pulling libxcb into phosphor_core.
struct DataBridgeHooks
{
    void* userData = nullptr;
    void (*onWaylandClipboardChanged)(void* userData, std::span<const std::string> mimeTypes) = nullptr;
    void (*onWaylandPrimaryChanged)(void* userData, std::span<const std::string> mimeTypes) = nullptr;
    void (*onReceiveExternalSelection)(void* userData, bool isPrimary, std::string_view mimeType, int fd) = nullptr;
    void (*onWaylandDragEnter)(void* userData, SurfaceId targetSurface, std::uint32_t serial, double localX,
                               double localY, std::span<const std::string> mimeTypes,
                               std::uint32_t sourceActions) = nullptr;
    void (*onWaylandDragMotion)(void* userData, std::uint32_t timeMs, double localX, double localY,
                                std::uint32_t sourceActions) = nullptr;
    void (*onWaylandDragLeave)(void* userData) = nullptr;
    void (*onWaylandDragDrop)(void* userData) = nullptr;
    void (*onExternalDragReceive)(void* userData, std::string_view mimeType, int fd) = nullptr;
    void (*onExternalDragStatus)(void* userData, bool accepted, std::uint32_t chosenAction) = nullptr;
    void (*onExternalDragFinished)(void* userData, bool performed) = nullptr;
};

/**
 * @brief Implements Wayland data transfer, clipboard, primary selection,
 *        data-control, and toplevel-drag protocols:
 *   - wl_data_device_manager (up to v4)
 *   - zwp_primary_selection_device_manager_v1 (v1)
 *   - ext_data_control_manager_v1 (v1, privileged, optional)
 *   - zwlr_data_control_manager_v1 (v2, privileged)
 *   - xdg_toplevel_drag_manager_v1 (v1)
 */
class WlDataDeviceGlobal
{
public:
    WlDataDeviceGlobal() = default;
    ~WlDataDeviceGlobal();

    WlDataDeviceGlobal(const WlDataDeviceGlobal&) = delete;
    WlDataDeviceGlobal& operator=(const WlDataDeviceGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept;

    /// Called when keyboard focus moves to @p surfaceId (or clears when invalid).
    void onKeyboardFocusChanged(SurfaceId surfaceId);

    /// Called when session lock state changes (clears regular client selections while locked).
    void onSessionLockChanged(bool locked);

    /// Called on surface unmap/destroy to cancel drags referencing the surface.
    void onSurfaceDestroyed(SurfaceId surfaceId);

    /// The number of the active drag when @p surfaceId is its picture, else 0.
    [[nodiscard]] std::uint64_t dragOfIcon(SurfaceId surfaceId) const noexcept
    {
        return m_drag.active && surfaceId.isValid() && m_drag.iconSurface == surfaceId ? m_dragCount : 0;
    }

    /// Moves the picture of the active drag by @p dx and @p dy (wl_surface.offset). It keeps that distance from the
    /// pointer.
    void moveDragIcon(std::int32_t dx, std::int32_t dy);

    /// Called when an xdg_toplevel unmaps or is destroyed to auto-detach any xdg_toplevel_drag_v1.
    void onToplevelUnmappedOrDestroyed(XdgToplevelId toplevelId);

    /// Drag-and-drop pointer hooks driven by Compositor::injectPointer*.
    [[nodiscard]] bool isDragActive() const noexcept
    {
        return m_drag.active;
    }
    [[nodiscard]] SurfaceId dragIconSurface() const noexcept
    {
        return m_drag.active ? m_drag.iconSurface : SurfaceId{};
    }
    [[nodiscard]] ViewId draggedToplevelView() const noexcept;
    void onPointerMotion(std::uint32_t timeMs, double globalX, double globalY);
    void onPointerButtonReleased();
    /// Called after the program with the keyboard heard of other modifiers.
    void onModifiersChanged();
    void cancelActiveDrag();

    void setPrimarySelectionEnabled(bool enabled);
    [[nodiscard]] bool isPrimarySelectionEnabled() const noexcept
    {
        return m_primarySelectionEnabled;
    }

    // ── External data bridge API (used by XWayland clipboard/primary/XDND) ──
    void setBridgeHooks(const DataBridgeHooks& hooks) noexcept
    {
        m_bridgeHooks = hooks;
    }
    void setXwaylandClient(wl_client* client) noexcept
    {
        m_xwaylandClient = client;
    }
    void setExternalSelection(bool isPrimary, std::vector<std::string> mimeTypes);
    void clearExternalSelection(bool isPrimary);
    /// Request data from the currently active Wayland clipboard/primary source.
    /// Always takes ownership of @p writeFd (closes it on return or failure).
    bool requestWaylandSelectionData(bool isPrimary, std::string_view mimeType, int writeFd);
    /// Request data from the active (or just-dropped) Wayland DnD source.
    /// Always takes ownership of @p writeFd.
    bool requestWaylandDragData(std::string_view mimeType, int writeFd);
    /// Report XDND target status back to the active Wayland DnD source.
    void notifyWaylandDragStatus(bool accepted, std::uint32_t chosenAction, const char* acceptedMime = nullptr);
    /// Complete or cancel the dropped Wayland DnD source after XdndFinished.
    void notifyWaylandDragFinished(bool success);
    /// Drive an X11-originated drag-and-drop over Wayland surfaces.
    void startExternalDrag(std::vector<std::string> mimeTypes, std::uint32_t sourceActions);
    void updateExternalDragActions(std::uint32_t sourceActions);
    void updateExternalDragMotion(std::uint32_t timeMs, double globalX, double globalY);
    void dropExternalDrag();
    void cancelExternalDrag();

    // ── Nested host clipboard bridge API (used by WaylandBackend) ────────
    void setHostClipboardHooks(const HostClipboardHooks& hooks) noexcept
    {
        m_hostClipboardHooks = hooks;
    }
    void setHostClipboardSelection(std::vector<std::string> mimeTypes);
    void clearHostClipboardSelection();
    /// Request data from the active nested clipboard source (Wayland or XWayland) for the host.
    /// Always takes ownership of @p writeFd (closes it on return or failure).
    bool requestNestedClipboardData(std::string_view mimeType, int writeFd);

    static constexpr std::uint32_t DataDeviceManagerVersion = 4;
    static constexpr std::uint32_t PrimarySelectionVersion = 1;
    static constexpr std::uint32_t ExtDataControlVersion = 1;
    static constexpr std::uint32_t WlrDataControlVersion = 2;
    static constexpr std::uint32_t ToplevelDragVersion = 1;

private:
    enum class SourceKind : std::uint8_t {
        None = 0,
        WlDataSource = 1,
        PrimarySelection = 2,
        ExtDataControl = 3,
        WlrDataControl = 4,
        External = 5,
        HostBackend = 6,
    };

    struct DataSourceBinding
    {
        WlDataDeviceGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_client* client = nullptr;
        SourceKind kind = SourceKind::None;
        std::vector<std::string> mimeTypes;
        std::uint32_t dndActions = 0;
        bool actionsSet = false;
        bool used = false;
        bool cancelled = false;
        bool isExternalPrimary = false;
        bool isExternalDrag = false;
        wl_resource* toplevelDragResource = nullptr;
    };

    struct DataOfferBinding
    {
        WlDataDeviceGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        SourceKind offerKind = SourceKind::None;
        DataSourceBinding* source = nullptr;
        bool isDnd = false;
        bool accepted = false;
        bool finished = false;
        bool dropPerformed = false;
        std::uint32_t dndActions = 0;
        std::uint32_t preferredAction = 0;
        std::uint32_t selectedAction = 0;
    };

    struct DeviceBinding
    {
        WlDataDeviceGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_client* client = nullptr;
        SourceKind kind = SourceKind::None;
    };

    struct ToplevelDragBinding
    {
        WlDataDeviceGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_resource* sourceResource = nullptr;
        XdgToplevelId attachedToplevel;
        std::int32_t xOffset = 0;
        std::int32_t yOffset = 0;
    };

    struct ActiveDragState
    {
        bool active = false;
        wl_client* originClient = nullptr;
        DataSourceBinding* source = nullptr;
        wl_resource* toplevelDragResource = nullptr;
        SurfaceId originSurface;
        SurfaceId iconSurface;
        std::int32_t iconOffsetX = 0; ///< from the pointer, the sum of the commits since the start
        std::int32_t iconOffsetY = 0;
        SurfaceId hoveredSurface;
        wl_client* hoveredClient = nullptr;
        wl_resource* hoveredDevice = nullptr;
        wl_resource* hoveredOffer = nullptr;
        wl_client* modifiersClient = nullptr; ///< heard of the modifiers without the keyboard focus, and needs a reset
        bool hoveredIsXwayland = false;
        bool xwaylandAccepted = false;
        std::uint32_t xwaylandChosenAction = 0;
        std::uint32_t serial = 0;
    };

    /// Puts the picture of the drag at the pointer, with its offset.
    void placeDragIcon(double globalX, double globalY);

    // Selection helpers
    void setClipboardSource(DataSourceBinding* src, bool notifyBridge = true, bool notifyHost = true);
    void setPrimarySource(DataSourceBinding* src, bool notifyBridge = true);
    void invalidateOffersForSource(DataSourceBinding* src, bool includeDnd = false);
    void invalidateClientSelectionOffers(wl_client* client);
    void sendSourceCancelled(DataSourceBinding& src);
    void sendSourceSend(DataSourceBinding& src, const char* mimeType, std::int32_t fd);
    void broadcastClipboardToFocused();
    void broadcastClipboardToControls();
    void broadcastPrimaryToFocused();
    void broadcastPrimaryToControls();
    void sendClipboardToDevice(DeviceBinding& dev, DataSourceBinding* src);
    void sendPrimaryToDevice(DeviceBinding& dev, DataSourceBinding* src);
    void sendControlSelectionToDevice(DeviceBinding& dev, DataSourceBinding* src, bool isPrimary);
    [[nodiscard]] DataSourceBinding* findSource(wl_resource* res) noexcept;
    [[nodiscard]] std::uint32_t chooseDndAction(const DataSourceBinding* src,
                                                const DataOfferBinding& offer) const noexcept;
    void updateDragOfferActions(DataOfferBinding& offer);
    void leaveDragTarget();
    void sendModifiersToDragTarget();
    void resetModifiersOfDragTarget();
    void onSourceDestroyed(wl_resource* sourceRes);

    // wl_data_device_manager
    static void bindDataManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void dmCreateDataSource(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void dmGetDataDevice(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* seatRes);
    static void wlSourceOffer(wl_client* client, wl_resource* resource, const char* mimeType);
    static void wlSourceDestroy(wl_client* client, wl_resource* resource);
    static void wlSourceSetActions(wl_client* client, wl_resource* resource, std::uint32_t dndActions);
    static void wlOfferAccept(wl_client* client, wl_resource* resource, std::uint32_t serial, const char* mimeType);
    static void wlOfferReceive(wl_client* client, wl_resource* resource, const char* mimeType, std::int32_t fd);
    static void wlOfferDestroy(wl_client* client, wl_resource* resource);
    static void wlOfferFinish(wl_client* client, wl_resource* resource);
    static void wlOfferSetActions(wl_client* client, wl_resource* resource, std::uint32_t dndActions,
                                  std::uint32_t preferredAction);
    static void wlDeviceStartDrag(wl_client* client, wl_resource* resource, wl_resource* sourceRes,
                                  wl_resource* originRes, wl_resource* iconRes, std::uint32_t serial);
    static void wlDeviceSetSelection(wl_client* client, wl_resource* resource, wl_resource* sourceRes,
                                     std::uint32_t serial);
    static void wlDeviceRelease(wl_client* client, wl_resource* resource);

    // zwp_primary_selection_device_manager_v1
    static void bindPrimaryManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void pmCreateSource(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void pmGetDevice(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* seatRes);
    static void pmDestroy(wl_client* client, wl_resource* resource);
    static void psSourceOffer(wl_client* client, wl_resource* resource, const char* mimeType);
    static void psSourceDestroy(wl_client* client, wl_resource* resource);
    static void psOfferReceive(wl_client* client, wl_resource* resource, const char* mimeType, std::int32_t fd);
    static void psOfferDestroy(wl_client* client, wl_resource* resource);
    static void psDeviceSetSelection(wl_client* client, wl_resource* resource, wl_resource* sourceRes,
                                     std::uint32_t serial);
    static void psDeviceDestroy(wl_client* client, wl_resource* resource);

    // zwlr_data_control_manager_v1
    static void bindWlrDataControl(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void wlrDcCreateSource(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void wlrDcGetDevice(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* seatRes);
    static void wlrDcDestroy(wl_client* client, wl_resource* resource);
    static void wlrDcSourceOffer(wl_client* client, wl_resource* resource, const char* mimeType);
    static void wlrDcSourceDestroy(wl_client* client, wl_resource* resource);
    static void wlrDcOfferReceive(wl_client* client, wl_resource* resource, const char* mimeType, std::int32_t fd);
    static void wlrDcOfferDestroy(wl_client* client, wl_resource* resource);
    static void wlrDcDeviceSetSelection(wl_client* client, wl_resource* resource, wl_resource* sourceRes);
    static void wlrDcDeviceDestroy(wl_client* client, wl_resource* resource);
    static void wlrDcDeviceSetPrimarySelection(wl_client* client, wl_resource* resource, wl_resource* sourceRes);

#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
    // ext_data_control_manager_v1
    static void bindExtDataControl(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void extDcCreateSource(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void extDcGetDevice(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* seatRes);
    static void extDcDestroy(wl_client* client, wl_resource* resource);
    static void extDcSourceOffer(wl_client* client, wl_resource* resource, const char* mimeType);
    static void extDcSourceDestroy(wl_client* client, wl_resource* resource);
    static void extDcOfferReceive(wl_client* client, wl_resource* resource, const char* mimeType, std::int32_t fd);
    static void extDcOfferDestroy(wl_client* client, wl_resource* resource);
    static void extDcDeviceSetSelection(wl_client* client, wl_resource* resource, wl_resource* sourceRes);
    static void extDcDeviceDestroy(wl_client* client, wl_resource* resource);
    static void extDcDeviceSetPrimarySelection(wl_client* client, wl_resource* resource, wl_resource* sourceRes);
#endif

    // xdg_toplevel_drag_manager_v1
    static void bindToplevelDrag(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void tdManagerDestroy(wl_client* client, wl_resource* resource);
    static void tdManagerGetDrag(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* sourceRes);
    static void tdDestroy(wl_client* client, wl_resource* resource);
    static void tdAttach(wl_client* client, wl_resource* resource, wl_resource* toplevelRes, std::int32_t xOffset,
                         std::int32_t yOffset);

    Compositor* m_compositor = nullptr;
    wl_global* m_dataManagerGlobal = nullptr;
    wl_global* m_primaryManagerGlobal = nullptr;
    wl_global* m_extDataControlGlobal = nullptr;
    wl_global* m_wlrDataControlGlobal = nullptr;
    wl_global* m_toplevelDragGlobal = nullptr;

    wl_client* m_focusedClient = nullptr;
    wl_client* m_xwaylandClient = nullptr;
    DataBridgeHooks m_bridgeHooks{};
    HostClipboardHooks m_hostClipboardHooks{};
    DataSourceBinding* m_clipboardSource = nullptr;
    DataSourceBinding* m_primarySource = nullptr;
    DataSourceBinding* m_droppedWaylandDragSource = nullptr;
    bool m_primarySelectionEnabled = true;
    std::unique_ptr<DataSourceBinding> m_externalClipboard;
    std::unique_ptr<DataSourceBinding> m_externalPrimary;
    std::unique_ptr<DataSourceBinding> m_externalDrag;
    std::unique_ptr<DataSourceBinding> m_hostClipboard;
    ActiveDragState m_drag;
    std::uint64_t m_dragCount = 0; ///< the drags so far, which is the number of the active one

    std::unordered_map<wl_resource*, std::unique_ptr<DataSourceBinding>> m_sources;
    std::unordered_map<wl_resource*, std::unique_ptr<DataOfferBinding>> m_offers;
    std::unordered_map<wl_resource*, std::unique_ptr<DeviceBinding>> m_devices;
    std::unordered_map<wl_resource*, std::unique_ptr<ToplevelDragBinding>> m_toplevelDrags;
};

} // namespace Phosphor
