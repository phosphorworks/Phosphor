// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <wayland/WlDataDevice.h>
#include <xwayland/XwaylandWm.h>

#include <wayland-server-core.h>
#include <xcb/xcb.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Phosphor {

/**
 * @brief Bidirectional X11 <-> Wayland CLIPBOARD, PRIMARY selection, and
 *        XDND v5 drag-and-drop bridge with asynchronous INCR support.
 *
 * Qt-free; all pipe I/O runs asynchronously on libwayland-server's wl_event_loop.
 */
class XwaylandSelection
{
public:
    XwaylandSelection() = default;
    ~XwaylandSelection();

    XwaylandSelection(const XwaylandSelection&) = delete;
    XwaylandSelection& operator=(const XwaylandSelection&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, XwaylandWm& wm, std::size_t incrChunkThresholdBytes);
    void shutdown();

    /// Handle XCB events relevant to selection / XFixes / XDND. Returns true if consumed.
    [[nodiscard]] bool handleXcbEvent(const xcb_generic_event_t* event, bool hasXfixes, std::uint8_t xfixesFirstEvent);

    /// Convert an X11 atom to a MIME string, or empty if non-data / unknown.
    [[nodiscard]] std::string atomToMime(xcb_atom_t atom);
    /// Convert a MIME string to its X11 atom (interning if needed).
    [[nodiscard]] xcb_atom_t mimeToAtom(std::string_view mime);
    /// Return all X11 target atoms matching @p mimes (including UTF8_STRING/STRING aliases).
    [[nodiscard]] std::vector<xcb_atom_t> mimesToTargetAtoms(std::span<const std::string> mimes);

    // ── Wayland -> X11 hooks (from WlDataDeviceGlobal::DataBridgeHooks) ──
    void onWaylandClipboardChanged(std::span<const std::string> mimeTypes);
    void onWaylandPrimaryChanged(std::span<const std::string> mimeTypes);
    void onReceiveExternalSelection(bool isPrimary, std::string_view mimeType, int writeFd);

    void onWaylandDragEnter(SurfaceId targetSurface, std::uint32_t serial, double localX, double localY,
                            std::span<const std::string> mimeTypes, std::uint32_t sourceActions);
    void onWaylandDragMotion(std::uint32_t timeMs, double localX, double localY, std::uint32_t sourceActions);
    void onWaylandDragLeave();
    void onWaylandDragDrop();

    void onExternalDragReceive(std::string_view mimeType, int writeFd);
    void onExternalDragStatus(bool accepted, std::uint32_t chosenAction);
    void onExternalDragFinished(bool performed);

    /// Start an X11 -> Wayland XDND drag (called when an X11 client takes XdndSelection or initiates XDND).
    void beginX11ToWaylandDrag(xcb_window_t sourceWindow, std::vector<std::string> mimeTypes,
                               std::uint32_t sourceActions);

    /// Clean up any outgoing transfers targeting a destroyed X11 window.
    void onWindowDestroyed(xcb_window_t window);

    [[nodiscard]] xcb_window_t selectionWindow() const noexcept
    {
        return m_selWindow;
    }
    [[nodiscard]] std::size_t incrThreshold() const noexcept
    {
        return m_incrThreshold;
    }
    [[nodiscard]] std::uint64_t outgoingIncrCount() const noexcept
    {
        return m_outgoingIncrCount;
    }
    [[nodiscard]] std::uint64_t incomingIncrCount() const noexcept
    {
        return m_incomingIncrCount;
    }

private:
    /// Wayland -> X11 outgoing transfer (reads from Wayland pipe, writes to X11 requestor property).
    struct OutgoingTransfer
    {
        XwaylandSelection* owner = nullptr;
        xcb_window_t requestor = XCB_WINDOW_NONE;
        xcb_atom_t selection = XCB_ATOM_NONE;
        xcb_atom_t target = XCB_ATOM_NONE;
        xcb_atom_t property = XCB_ATOM_NONE;
        xcb_timestamp_t time = XCB_CURRENT_TIME;
        int readFd = -1;
        wl_event_source* fdSource = nullptr;
        wl_event_source* timeoutSource = nullptr;
        std::vector<std::uint8_t> buffer;
        std::size_t offset = 0;
        std::size_t totalBytesRead = 0;
        bool pipeEof = false;
        bool isIncr = false;
        bool waitingForDelete = false;
        bool finished = false;
    };

    /// X11 -> Wayland incoming transfer (reads from X11 property, writes to Wayland pipe).
    struct IncomingTransfer
    {
        XwaylandSelection* owner = nullptr;
        xcb_atom_t selection = XCB_ATOM_NONE;
        xcb_atom_t target = XCB_ATOM_NONE;
        xcb_atom_t property = XCB_ATOM_NONE;
        std::size_t slotIndex = 0;
        int writeFd = -1;
        wl_event_source* fdSource = nullptr;
        wl_event_source* timeoutSource = nullptr;
        std::vector<std::uint8_t> writeQueue;
        std::size_t writeOffset = 0;
        std::size_t totalBytesReceived = 0;
        bool isIncr = false;
        bool x11Eof = false;
        bool finished = false;
    };

    struct WaylandToX11DragState
    {
        bool active = false;
        SurfaceId targetSurface;
        xcb_window_t targetWindow = XCB_WINDOW_NONE;
        std::uint32_t xdndVersion = 5;
        std::vector<std::string> mimeTypes;
        std::uint32_t sourceActions = 0;
        bool accepted = false;
        std::uint32_t chosenAction = 0;
        bool dropped = false;
    };

    struct X11ToWaylandDragState
    {
        bool active = false;
        xcb_window_t sourceWindow = XCB_WINDOW_NONE;
        std::vector<std::string> mimeTypes;
        std::uint32_t sourceActions = 0;
        bool accepted = false;
        std::uint32_t chosenAction = 0;
    };

    void handleSelectionRequest(const xcb_selection_request_event_t& ev);
    void handleSelectionNotify(const xcb_selection_notify_event_t& ev);
    void handleSelectionClear(const xcb_selection_clear_event_t& ev);
    void handlePropertyNotify(const xcb_property_notify_event_t& ev);
    void handleXfixesSelectionNotify(xcb_atom_t selection, xcb_window_t newOwner);
    bool handleXdndClientMessage(const xcb_client_message_event_t& ev);

    void requestX11Targets(xcb_atom_t selection);
    void startIncomingTransfer(xcb_atom_t selection, std::string_view mimeType, int writeFd);
    void drainIncomingWriteQueue(IncomingTransfer& tr);
    void finishIncomingTransfer(xcb_atom_t property);
    void cleanupIncomingTransfer(IncomingTransfer& tr);

    void stepOutgoingTransfer(OutgoingTransfer& tr);
    void finishOutgoingTransfer(OutgoingTransfer* tr);
    void cleanupOutgoingTransfer(OutgoingTransfer& tr);

    void sendSelectionNotify(xcb_window_t requestor, xcb_atom_t selection, xcb_atom_t target, xcb_atom_t property,
                             xcb_timestamp_t time);
    [[nodiscard]] std::size_t allocateTransferSlot();
    void releaseTransferSlot(std::size_t slot);

    [[nodiscard]] xcb_atom_t wlActionToXdndAtom(std::uint32_t wlAction) const noexcept;
    [[nodiscard]] std::uint32_t xdndAtomToWlAction(xcb_atom_t atom) const noexcept;
    [[nodiscard]] std::uint32_t queryXdndAwareVersion(xcb_window_t win) const;
    void sendXdndClientMessage(xcb_window_t target, xcb_atom_t type, std::uint32_t d0, std::uint32_t d1,
                               std::uint32_t d2, std::uint32_t d3, std::uint32_t d4);

    static int onOutgoingPipeReadable(int fd, std::uint32_t mask, void* data);
    static int onIncomingPipeWritable(int fd, std::uint32_t mask, void* data);
    static int onOutgoingTimeout(void* data);
    static int onIncomingTimeout(void* data);

    Compositor* m_compositor = nullptr;
    XwaylandWm* m_wm = nullptr;
    xcb_window_t m_selWindow = XCB_WINDOW_NONE;
    std::size_t m_incrThreshold = 65536;

    std::vector<std::string> m_wlClipboardMimes;
    std::vector<std::string> m_wlPrimaryMimes;
    std::vector<xcb_atom_t> m_x11ClipboardTargets;
    std::vector<xcb_atom_t> m_x11PrimaryTargets;
    std::vector<xcb_atom_t> m_x11DragTargets;
    bool m_ownsX11Clipboard = false;
    bool m_ownsX11Primary = false;
    bool m_ownsX11Xdnd = false;

    std::unordered_map<std::string, xcb_atom_t> m_mimeToAtomCache;
    std::unordered_map<xcb_atom_t, std::string> m_atomToMimeCache;

    std::array<bool, XwaylandAtoms::kTransferSlotCount> m_slotInUse{};
    std::unordered_map<xcb_atom_t, std::unique_ptr<IncomingTransfer>> m_incomingByProp;
    std::vector<std::unique_ptr<OutgoingTransfer>> m_outgoingTransfers;

    xcb_atom_t m_clipboardTargetsProp = XCB_ATOM_NONE;
    xcb_atom_t m_primaryTargetsProp = XCB_ATOM_NONE;

    WaylandToX11DragState m_wlToX11Drag;
    X11ToWaylandDragState m_x11ToWlDrag;

    std::uint64_t m_outgoingIncrCount = 0;
    std::uint64_t m_incomingIncrCount = 0;
};

} // namespace Phosphor
