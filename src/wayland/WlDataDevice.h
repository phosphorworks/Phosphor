// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements Wayland data transfer, clipboard, primary selection,
 *        data-control, and toplevel-drag protocols:
 *   - wl_data_device_manager (v3)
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
    void cancelActiveDrag();

    static constexpr std::uint32_t DataDeviceManagerVersion = 3;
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
        wl_resource* toplevelDragResource = nullptr;
    };

    struct DataOfferBinding
    {
        WlDataDeviceGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        SourceKind offerKind = SourceKind::None;
        wl_resource* sourceResource = nullptr;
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
        wl_resource* sourceResource = nullptr;
        wl_resource* toplevelDragResource = nullptr;
        SurfaceId originSurface;
        SurfaceId iconSurface;
        SurfaceId hoveredSurface;
        wl_client* hoveredClient = nullptr;
        wl_resource* hoveredDevice = nullptr;
        wl_resource* hoveredOffer = nullptr;
        std::uint32_t serial = 0;
    };

    // Selection helpers
    void setClipboardSource(wl_resource* sourceRes);
    void setPrimarySource(wl_resource* sourceRes);
    void invalidateOffersForSource(wl_resource* sourceRes, bool includeDnd = false);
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
    wl_resource* m_clipboardSource = nullptr;
    wl_resource* m_primarySource = nullptr;
    ActiveDragState m_drag;

    std::unordered_map<wl_resource*, std::unique_ptr<DataSourceBinding>> m_sources;
    std::unordered_map<wl_resource*, std::unique_ptr<DataOfferBinding>> m_offers;
    std::unordered_map<wl_resource*, std::unique_ptr<DeviceBinding>> m_devices;
    std::unordered_map<wl_resource*, std::unique_ptr<ToplevelDragBinding>> m_toplevelDrags;
};

} // namespace Phosphor
