// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Compositor.h>
#include <xwayland/XwaylandTypes.h>

#include <wayland-server-core.h>
#include <xcb/sync.h>
#include <xcb/xcb.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class XwaylandSelection;

/// Pre-interned ICCCM, EWMH, XWayland, Motif, and XDND X11 atoms.
struct XwaylandAtoms
{
    // ICCCM & core
    xcb_atom_t wmProtocols = XCB_ATOM_NONE;
    xcb_atom_t wmDeleteWindow = XCB_ATOM_NONE;
    xcb_atom_t wmTakeFocus = XCB_ATOM_NONE;
    xcb_atom_t wmState = XCB_ATOM_NONE;
    xcb_atom_t wmChangeState = XCB_ATOM_NONE;
    xcb_atom_t wmS0 = XCB_ATOM_NONE;
    xcb_atom_t utf8String = XCB_ATOM_NONE;
    xcb_atom_t compoundText = XCB_ATOM_NONE;
    xcb_atom_t text = XCB_ATOM_NONE;
    xcb_atom_t stringAtom = XCB_ATOM_NONE;
    xcb_atom_t targets = XCB_ATOM_NONE;
    xcb_atom_t timestamp = XCB_ATOM_NONE;
    xcb_atom_t multiple = XCB_ATOM_NONE;
    xcb_atom_t incr = XCB_ATOM_NONE;
    xcb_atom_t clipboard = XCB_ATOM_NONE;
    xcb_atom_t primary = XCB_ATOM_NONE;
    xcb_atom_t clipboardManager = XCB_ATOM_NONE;
    xcb_atom_t resourceManager = XCB_ATOM_NONE;

    // XWayland
    xcb_atom_t wlSurfaceId = XCB_ATOM_NONE;
    xcb_atom_t wlSurfaceSerial = XCB_ATOM_NONE;

    // EWMH
    xcb_atom_t netSupported = XCB_ATOM_NONE;
    xcb_atom_t netSupportingWmCheck = XCB_ATOM_NONE;
    xcb_atom_t netWmName = XCB_ATOM_NONE;
    xcb_atom_t netWmState = XCB_ATOM_NONE;
    xcb_atom_t netWmStateMaximizedVert = XCB_ATOM_NONE;
    xcb_atom_t netWmStateMaximizedHorz = XCB_ATOM_NONE;
    xcb_atom_t netWmStateFullscreen = XCB_ATOM_NONE;
    xcb_atom_t netWmStateHidden = XCB_ATOM_NONE;
    xcb_atom_t netWmStateModal = XCB_ATOM_NONE;
    xcb_atom_t netWmStateAbove = XCB_ATOM_NONE;
    xcb_atom_t netWmStateBelow = XCB_ATOM_NONE;
    xcb_atom_t netWmStateDemandsAttention = XCB_ATOM_NONE;
    xcb_atom_t netWmStateSticky = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowType = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeNormal = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeDialog = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeUtility = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeToolbar = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeSplash = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeMenu = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeDropdownMenu = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypePopupMenu = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeTooltip = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeNotification = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeDnd = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeDock = XCB_ATOM_NONE;
    xcb_atom_t netWmWindowTypeDesktop = XCB_ATOM_NONE;
    xcb_atom_t netActiveWindow = XCB_ATOM_NONE;
    xcb_atom_t netClientList = XCB_ATOM_NONE;
    xcb_atom_t netClientListStacking = XCB_ATOM_NONE;
    xcb_atom_t netWorkarea = XCB_ATOM_NONE;
    xcb_atom_t netDesktopGeometry = XCB_ATOM_NONE;
    xcb_atom_t netNumberOfDesktops = XCB_ATOM_NONE;
    xcb_atom_t netCurrentDesktop = XCB_ATOM_NONE;
    xcb_atom_t netWmMoveResize = XCB_ATOM_NONE;
    xcb_atom_t netWmSyncRequest = XCB_ATOM_NONE;
    xcb_atom_t netWmSyncRequestCounter = XCB_ATOM_NONE;
    xcb_atom_t netWmPid = XCB_ATOM_NONE;
    xcb_atom_t motifWmHints = XCB_ATOM_NONE;

    // XDND v5
    xcb_atom_t xdndAware = XCB_ATOM_NONE;
    xcb_atom_t xdndSelection = XCB_ATOM_NONE;
    xcb_atom_t xdndEnter = XCB_ATOM_NONE;
    xcb_atom_t xdndPosition = XCB_ATOM_NONE;
    xcb_atom_t xdndStatus = XCB_ATOM_NONE;
    xcb_atom_t xdndLeave = XCB_ATOM_NONE;
    xcb_atom_t xdndDrop = XCB_ATOM_NONE;
    xcb_atom_t xdndFinished = XCB_ATOM_NONE;
    xcb_atom_t xdndTypeList = XCB_ATOM_NONE;
    xcb_atom_t xdndProxy = XCB_ATOM_NONE;
    xcb_atom_t xdndActionCopy = XCB_ATOM_NONE;
    xcb_atom_t xdndActionMove = XCB_ATOM_NONE;
    xcb_atom_t xdndActionLink = XCB_ATOM_NONE;
    xcb_atom_t xdndActionAsk = XCB_ATOM_NONE;
    xcb_atom_t xdndActionPrivate = XCB_ATOM_NONE;

    // Reusable incoming transfer property slots (prevents unbounded atom interning).
    static constexpr std::size_t kTransferSlotCount = 16;
    std::array<xcb_atom_t, kTransferSlotCount> transferProps{};
};

/// Tracked rootless X11 window state.
struct X11WindowRecord
{
    xcb_window_t window = XCB_WINDOW_NONE;
    xcb_window_t transientFor = XCB_WINDOW_NONE;
    bool isSpecialType = false; ///< _NET_WM_WINDOW_TYPE names a dialog or another type that is not a normal window
    bool overrideRedirect = false;
    bool mapped = false;
    bool startsIconic = false; ///< WM_HINTS asks for an icon at the map of a withdrawn window
    bool inputHint = true;
    bool supportsDeleteWindow = false;
    bool supportsTakeFocus = false;
    bool supportsSyncRequest = false;
    bool maximizedHorz = false;
    bool maximizedVert = false;
    bool fullscreen = false;
    bool minimized = false;
    bool modal = false;
    bool above = false;
    bool below = false;
    bool sticky = false;
    bool demandsAttention = false;
    bool noDecorations = false;
    std::uint32_t pid = 0;

    /// Geometry in X11 coordinate space.
    RectI x11Geometry{0, 0, 1, 1};
    bool hasViewMapped = false; ///< The view had the states of the client at a map before
    bool isMapPending = false; ///< The WM asked the server to map the window, and MapNotify did not come yet
    /// The layer of the window from before a rule. The property can still have the layer of the rule until the next
    /// map, also after a late write of the client.
    struct OwnLayer
    {
        bool above = false;
        bool below = false;
        bool ruleAbove = false;
        bool ruleBelow = false;
    };
    std::optional<OwnLayer> ownLayer;
    /// The record has states that _NET_WM_STATE does not have. See XwaylandWm::writeNetWmState().
    bool hasUnwrittenStates = false;
    /// The sequence number of the last request of the WM that wrote _NET_WM_STATE.
    std::uint16_t lastStateWriteSequence = 0;
    bool isStateWritePending = false; ///< The PropertyNotify of that request did not come yet
    /// The states that the view had at its last change. The record of a window without a mapped view can have others.
    struct ViewStates
    {
        bool maximized = false;
        bool fullscreen = false;
        bool minimized = false;
        bool above = false;
        bool below = false;
        bool sticky = false;
    };
    ViewStates viewStates;
    /// The surface that Xwayland destroys after the last unmap of the window. The compositor can see its end late.
    SurfaceId surfaceBeforeUnmap;
    bool activatesAtMap = false; ///< The client asked for the focus after the map of its window, before its first frame
    /// What the client asked for since its view unmapped, as XCB_CONFIG_WINDOW_* bits and logical values.
    std::uint16_t askedMask = 0;
    RectI askedGeometry;
    /// The sequence number of the last ConfigureWindow request that the WM sent for this window.
    /// A ConfigureNotify of an older request uses the X11 pixels of the scale it was sent at.
    std::uint16_t lastConfigureSequence = 0;
    bool hasConfigureSequence = false;
    /// Size hints converted to Phosphor logical space.
    ViewSizeHints logicalSizeHints{};
    /// Raw X11 size hints before scale conversion (re-converted when scale changes).
    ViewSizeHints rawX11SizeHints{};

    std::string title;
    std::string appId;
    std::string instanceName;

    std::uint64_t surfaceSerial = 0;
    std::uint32_t legacySurfaceId = 0;
    SurfaceId surface;
    ViewId view;

    xcb_sync_counter_t syncCounter = XCB_NONE;
    xcb_sync_alarm_t syncAlarm = XCB_NONE;
    std::uint64_t syncValue = 0;
    bool awaitingSyncAck = false;
};

/**
 * @brief Rootless X11 Window Manager over libxcb (Phase 10).
 *
 * Implements ICCCM, EWMH, xwayland_shell_v1 serial association,
 * _NET_WM_SYNC_REQUEST layout transactions, WM_NORMAL_HINTS size hints,
 * override-redirect popups, and HiDPI/mixed-scale coordinate mapping.
 *
 * Qt-free; dispatches XCB events from libwayland-server's wl_event_loop.
 */
class XwaylandWm
{
public:
    XwaylandWm() = default;
    ~XwaylandWm();

    XwaylandWm(const XwaylandWm&) = delete;
    XwaylandWm& operator=(const XwaylandWm&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, int wmFd, double xwaylandScale, XwaylandSelection* selectionBridge,
                            XwaylandScaleMode scaleMode = XwaylandScaleMode::AppScale);
    void shutdown();

    [[nodiscard]] bool isConnected() const noexcept
    {
        return m_conn != nullptr && xcb_connection_has_error(m_conn) == 0;
    }
    [[nodiscard]] xcb_connection_t* connection() const noexcept
    {
        return m_conn;
    }
    [[nodiscard]] xcb_screen_t* screen() const noexcept
    {
        return m_screen;
    }
    [[nodiscard]] xcb_window_t rootWindow() const noexcept
    {
        return m_screen ? m_screen->root : static_cast<xcb_window_t>(XCB_WINDOW_NONE);
    }
    [[nodiscard]] xcb_window_t wmWindow() const noexcept
    {
        return m_wmWindow;
    }
    [[nodiscard]] const XwaylandAtoms& atoms() const noexcept
    {
        return m_atoms;
    }
    [[nodiscard]] double xwaylandScale() const noexcept
    {
        return m_xwaylandScale;
    }

    void setXwaylandScale(double scale, XwaylandScaleMode scaleMode = XwaylandScaleMode::AppScale);
    void updateOutputsAndRootProperties();

    // ── Callbacks from Compositor::XwaylandHooks ─────────────────────────
    void onSurfaceSerialCommitted(SurfaceId surfaceId, std::uint64_t serial);
    void onSurfaceCommitted(SurfaceId surfaceId);
    void onSurfaceDestroyed(SurfaceId surfaceId);
    void onViewActivated(ViewId viewId, bool active);
    void onViewConfigure(ViewId viewId, const RectI& logicalGeom, bool interactive);
    [[nodiscard]] bool onBeginTransactionConfigure(ViewId viewId, const RectI& logicalGeom, bool resizing,
                                                   std::uint64_t& outSyncSerial);
    void onEndTransactionConfigure(ViewId viewId, std::uint64_t syncSerial);
    void onViewStateChanged(ViewId viewId, bool maximized, bool fullscreen, bool minimized);
    void onViewClose(ViewId viewId);

    // ── Lookup & Coordinate Conversion Helpers ───────────────────────────
    [[nodiscard]] xcb_window_t windowForSurface(SurfaceId surfaceId) const noexcept;
    [[nodiscard]] xcb_window_t windowForView(ViewId viewId) const noexcept;
    [[nodiscard]] RectI x11ToLogical(const RectI& r) const noexcept;
    [[nodiscard]] RectI logicalToX11(const RectI& r) const noexcept;
    [[nodiscard]] ViewSizeHints convertHintsToLogical(const ViewSizeHints& x11Hints) const noexcept;

    /// Pump any pending XCB events synchronously (also invoked by wl_event_loop fd watcher).
    void dispatchEvents();
    /// Flush outgoing XCB requests and schedule a wakeup dispatch in case libxcb read incoming
    /// events off the socket into its userspace queue while flushing.
    void flush();
    /// Wake wl_event_loop via eventfd to drain any events libxcb buffered during a synchronous
    /// reply or flush outside dispatchEvents().
    void scheduleDispatch();

private:
    void internAllAtoms();
    void initEwmhSupport();
    void updateRootResourceManager();
    void updateClientListProperties();
    void handleEvent(xcb_generic_event_t* event);
    /// The next event that readArrivedEvents() kept, or else the one that @p poll gives. The caller frees it.
    [[nodiscard]] xcb_generic_event_t* nextEvent(xcb_generic_event_t* (*poll)(xcb_connection_t*));
    /// True when an unmap of @p window has arrived, but dispatchEvents() has not handled it yet. It does not wait for
    /// the X server, because a client that holds the server would stop the compositor.
    [[nodiscard]] bool hasUnreadUnmap(xcb_window_t window);
    /// The same for a write of _NET_WM_STATE by the client of @p rec.
    [[nodiscard]] bool hasUnreadStateWrite(const X11WindowRecord& rec);
    /// Take the events that have arrived from the connection, and wake the event loop for them.
    void readArrivedEvents();

    void onCreateNotify(const xcb_create_notify_event_t& ev);
    void onDestroyNotify(const xcb_destroy_notify_event_t& ev);
    void onMapRequest(const xcb_map_request_event_t& ev);
    void onMapNotify(const xcb_map_notify_event_t& ev);
    void onUnmapNotify(const xcb_unmap_notify_event_t& ev);
    void onConfigureRequest(const xcb_configure_request_event_t& ev);
    void onConfigureNotify(const xcb_configure_notify_event_t& ev);
    void onPropertyNotify(const xcb_property_notify_event_t& ev);
    void onClientMessage(const xcb_client_message_event_t& ev);
    void onSyncAlarmNotify(const xcb_sync_alarm_notify_event_t& ev);

    void readAllWindowProperties(X11WindowRecord& rec);
    void readTitleProperty(X11WindowRecord& rec);
    void readClassProperty(X11WindowRecord& rec);
    void readNormalHintsProperty(X11WindowRecord& rec);
    void readWmHintsProperty(X11WindowRecord& rec);
    void readProtocolsProperty(X11WindowRecord& rec);
    void readSyncCounterProperty(X11WindowRecord& rec);
    void readNetWmStateProperty(X11WindowRecord& rec);
    /// Whether the client wrote the _NET_WM_STATE of a PropertyNotify, and not the WM. Each event counts one time.
    [[nodiscard]] bool isStateWriteOfClient(X11WindowRecord& rec, std::uint16_t sequence);
    /// Bring the states of @p rec up to date with what the client asked for last, by its property or by a message.
    void refreshNetWmStates(X11WindowRecord& rec);
    void readMotifHintsProperty(X11WindowRecord& rec);
    void readTransientForProperty(X11WindowRecord& rec);
    void readWindowTypeProperty(X11WindowRecord& rec);
    /// Tells the compositor if the window belongs to another one or is no normal window, and the same for its dialogs.
    void syncSecondaryView(const X11WindowRecord& rec);
    void readPidProperty(X11WindowRecord& rec);

    /// Write the states of @p rec to _NET_WM_STATE. From the unmap of the window to its MapNotify, the property is the
    /// one of the client, and a write here could replace a newer one of the client. The record then keeps the states
    /// for the map.
    void writeNetWmState(X11WindowRecord& rec);
    void writeWmState(xcb_window_t win, std::uint32_t state);
    void sendConfigureWindow(X11WindowRecord& rec, const RectI& x11Rect, bool sendSyntheticNotify);
    [[nodiscard]] bool sendSyncRequest(X11WindowRecord& rec, std::uint64_t& outSerial);
    void sendClientMessage32(xcb_window_t target, xcb_atom_t type, std::uint32_t d0, std::uint32_t d1 = 0,
                             std::uint32_t d2 = 0, std::uint32_t d3 = 0, std::uint32_t d4 = 0);

    void associateSurfaceWithWindow(X11WindowRecord& rec, SurfaceId surfaceId);
    /// Placement took the layer of a rule from the view at its unmap. The record takes that layer, unless the client
    /// wrote another one. Returns true when the record changed, and then the property still has the layer of the rule.
    static bool takeOwnLayer(X11WindowRecord& rec);
    void applyStatesBeforeMap(X11WindowRecord& rec);
    void activateView(const X11WindowRecord& rec);
    void syncMappedState(X11WindowRecord& rec);
    /// A client can move its maximized or fullscreen window and remove the state while the window is not mapped. The
    /// view follows before it maps.
    void applyRequestsWhileUnmapped(X11WindowRecord& rec);
    /// Minimizes or restores the view of @p rec. A view that is not mapped keeps the other states that its client asks
    /// for until the map.
    void setMinimized(X11WindowRecord& rec, bool minimized);
    [[nodiscard]] bool isViewMapped(const X11WindowRecord& rec) const;
    void handleOverrideRedirectChange(X11WindowRecord& rec, bool newOverrideRedirect);
    [[nodiscard]] X11WindowRecord* ensureWindowRecord(xcb_window_t win, bool overrideRedirect, bool queryGeometry);
    void destroyWindowRecord(xcb_window_t win);
    [[nodiscard]] X11WindowRecord* findByWindow(xcb_window_t win) noexcept;
    [[nodiscard]] X11WindowRecord* findByView(ViewId viewId) noexcept;

    void drainWakeupFd() noexcept;

    static int onXcbFdReadable(int fd, std::uint32_t mask, void* data);
    static int onWakeupFdReadable(int fd, std::uint32_t mask, void* data);

    Compositor* m_compositor = nullptr;
    XwaylandSelection* m_selectionBridge = nullptr;
    xcb_connection_t* m_conn = nullptr;
    xcb_screen_t* m_screen = nullptr;
    xcb_window_t m_wmWindow = XCB_WINDOW_NONE;
    wl_event_source* m_xcbEventSource = nullptr;
    wl_event_source* m_wakeSource = nullptr;
    int m_wakeFd = -1;
    bool m_wakePending = false;
    bool m_dispatching = false;
    struct FreeEvent
    {
        void operator()(xcb_generic_event_t* event) const noexcept
        {
            std::free(event);
        }
    };
    static constexpr std::size_t kMaxEventsPerDispatch = 256;
    /// Events that readArrivedEvents() took from the connection, in their order.
    std::deque<std::unique_ptr<xcb_generic_event_t, FreeEvent>> m_unreadEvents;
    double m_xwaylandScale = 1.0;
    XwaylandScaleMode m_scaleMode = XwaylandScaleMode::AppScale;

    bool m_hasSync = false;
    std::uint8_t m_syncFirstEvent = 0;
    bool m_hasXfixes = false;
    std::uint8_t m_xfixesFirstEvent = 0;

    XwaylandAtoms m_atoms{};
    std::unordered_map<xcb_window_t, X11WindowRecord> m_windows;
    std::unordered_map<ViewId, xcb_window_t> m_viewToWindow;
    std::unordered_map<SurfaceId, xcb_window_t> m_surfaceToWindow;
    std::unordered_map<std::uint64_t, SurfaceId> m_pendingSerialToSurface;
    std::unordered_map<std::uint64_t, xcb_window_t> m_pendingSerialToWindow;
    std::unordered_map<xcb_sync_alarm_t, xcb_window_t> m_alarmToWindow;
    xcb_window_t m_activeWindow = XCB_WINDOW_NONE;
};

} // namespace Phosphor
