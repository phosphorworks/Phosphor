// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <xwayland/XwaylandWm.h>

#include <xwayland/XwaylandSelection.h>

#include <xcb/composite.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xfixes.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace Phosphor {
namespace {

constexpr std::uint32_t kNetWmStateRemove = 0;
constexpr std::uint32_t kNetWmStateAdd = 1;
constexpr std::uint32_t kNetWmStateToggle = 2;

constexpr std::uint32_t kWmStateWithdrawn = 0;
constexpr std::uint32_t kWmStateNormal = 1;
constexpr std::uint32_t kWmStateIconic = 3;

constexpr std::uint32_t kMotifHintsDecorations = 1u << 1;

struct MotifWmHints
{
    std::uint32_t flags = 0;
    std::uint32_t functions = 0;
    std::uint32_t decorations = 0;
    std::int32_t inputMode = 0;
    std::uint32_t status = 0;
};

} // namespace

XwaylandWm::~XwaylandWm()
{
    shutdown();
}

bool XwaylandWm::init(Compositor& compositor, int wmFd, double xwaylandScale, XwaylandSelection* selectionBridge,
                      XwaylandScaleMode scaleMode)
{
    shutdown();
    if (wmFd < 0) {
        return false;
    }
    m_compositor = &compositor;
    m_selectionBridge = selectionBridge;
    m_scaleMode = scaleMode;
    m_xwaylandScale =
        (std::isfinite(xwaylandScale) && xwaylandScale >= 1.0) ? std::clamp(xwaylandScale, 1.0, 4.0) : 1.0;

    m_conn = xcb_connect_to_fd(wmFd, nullptr);
    if (!m_conn || xcb_connection_has_error(m_conn) != 0) {
        if (!m_conn) {
            ::close(wmFd);
        }
        shutdown();
        return false;
    }

    const xcb_setup_t* const setup = xcb_get_setup(m_conn);
    if (!setup) {
        shutdown();
        return false;
    }
    xcb_screen_iterator_t iter = xcb_setup_roots_iterator(setup);
    if (iter.rem <= 0) {
        shutdown();
        return false;
    }
    m_screen = iter.data;

    internAllAtoms();

    // Query XFixes and SYNC extensions.
    if (const xcb_query_extension_reply_t* const xfixesExt = xcb_get_extension_data(m_conn, &xcb_xfixes_id);
        xfixesExt && xfixesExt->present) {
        const xcb_xfixes_query_version_cookie_t c = xcb_xfixes_query_version(m_conn, 5, 0);
        if (xcb_xfixes_query_version_reply_t* const r = xcb_xfixes_query_version_reply(m_conn, c, nullptr)) {
            m_hasXfixes = true;
            m_xfixesFirstEvent = xfixesExt->first_event;
            std::free(r);
        }
    }
    if (const xcb_query_extension_reply_t* const syncExt = xcb_get_extension_data(m_conn, &xcb_sync_id);
        syncExt && syncExt->present) {
        const xcb_sync_initialize_cookie_t c = xcb_sync_initialize(m_conn, 3, 1);
        if (xcb_sync_initialize_reply_t* const r = xcb_sync_initialize_reply(m_conn, c, nullptr)) {
            m_hasSync = true;
            m_syncFirstEvent = syncExt->first_event;
            std::free(r);
        }
    }

    // Redirect root subwindows for rootless compositing and select WM events.
    xcb_composite_redirect_subwindows(m_conn, m_screen->root, XCB_COMPOSITE_REDIRECT_MANUAL);
    const std::uint32_t rootMask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT
        | XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_FOCUS_CHANGE;
    xcb_change_window_attributes(m_conn, m_screen->root, XCB_CW_EVENT_MASK, &rootMask);

    initEwmhSupport();
    updateOutputsAndRootProperties();

    // Register XCB fd and persistent eventfd wakeup source on libwayland's main event loop.
    m_wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_wakeFd < 0) {
        shutdown();
        return false;
    }
    wl_event_loop* const loop = compositor.display().eventLoop();
    const int xcbFd = xcb_get_file_descriptor(m_conn);
    if (loop) {
        if (xcbFd >= 0) {
            m_xcbEventSource = wl_event_loop_add_fd(loop, xcbFd, WL_EVENT_READABLE, &XwaylandWm::onXcbFdReadable, this);
            if (!m_xcbEventSource) {
                shutdown();
                return false;
            }
        }
        m_wakeSource = wl_event_loop_add_fd(loop, m_wakeFd, WL_EVENT_READABLE, &XwaylandWm::onWakeupFdReadable, this);
        if (!m_wakeSource) {
            shutdown();
            return false;
        }
    }

    xcb_flush(m_conn);
    dispatchEvents();
    return true;
}

void XwaylandWm::shutdown()
{
    if (m_wakeSource) {
        wl_event_source_remove(m_wakeSource);
        m_wakeSource = nullptr;
    }
    if (m_wakeFd >= 0) {
        ::close(m_wakeFd);
        m_wakeFd = -1;
    }
    m_wakePending = false;
    if (m_xcbEventSource) {
        wl_event_source_remove(m_xcbEventSource);
        m_xcbEventSource = nullptr;
    }

    auto windows = std::move(m_windows);
    m_windows.clear();
    m_viewToWindow.clear();
    m_surfaceToWindow.clear();
    m_pendingSerialToSurface.clear();
    m_pendingSerialToWindow.clear();
    m_alarmToWindow.clear();
    m_activeWindow = XCB_WINDOW_NONE;

    if (m_conn) {
        for (const auto& [win, rec] : windows) {
            (void)win;
            if (rec.syncAlarm != XCB_NONE) {
                xcb_sync_destroy_alarm(m_conn, rec.syncAlarm);
            }
        }
        if (m_wmWindow != XCB_WINDOW_NONE) {
            xcb_destroy_window(m_conn, m_wmWindow);
            m_wmWindow = XCB_WINDOW_NONE;
        }
        xcb_flush(m_conn);
        xcb_disconnect(m_conn);
        m_conn = nullptr;
        m_unreadEvents.clear();
    }
    m_screen = nullptr;
    Compositor* const comp = m_compositor;
    m_compositor = nullptr;
    m_selectionBridge = nullptr;
    m_hasSync = false;
    m_hasXfixes = false;

    // Tear down remaining X11 views and override-redirect surfaces in Compositor only after
    // disconnecting m_conn and clearing WM state so re-entrant hooks cannot touch XCB.
    if (comp) {
        for (const auto& [win, rec] : windows) {
            (void)win;
            if (rec.overrideRedirect && rec.surface.isValid()) {
                comp->unmapXwaylandOverrideRedirect(rec.surface);
            }
            if (rec.view.isValid()) {
                comp->destroyXwaylandView(rec.view);
            }
        }
    }
}

void XwaylandWm::internAllAtoms()
{
    struct AtomEntry
    {
        const char* name;
        xcb_atom_t* dest;
    };
    const AtomEntry entries[] = {
        {"WM_PROTOCOLS", &m_atoms.wmProtocols},
        {"WM_DELETE_WINDOW", &m_atoms.wmDeleteWindow},
        {"WM_TAKE_FOCUS", &m_atoms.wmTakeFocus},
        {"WM_STATE", &m_atoms.wmState},
        {"WM_CHANGE_STATE", &m_atoms.wmChangeState},
        {"WM_S0", &m_atoms.wmS0},
        {"UTF8_STRING", &m_atoms.utf8String},
        {"COMPOUND_TEXT", &m_atoms.compoundText},
        {"TEXT", &m_atoms.text},
        {"STRING", &m_atoms.stringAtom},
        {"TARGETS", &m_atoms.targets},
        {"TIMESTAMP", &m_atoms.timestamp},
        {"MULTIPLE", &m_atoms.multiple},
        {"INCR", &m_atoms.incr},
        {"CLIPBOARD", &m_atoms.clipboard},
        {"PRIMARY", &m_atoms.primary},
        {"CLIPBOARD_MANAGER", &m_atoms.clipboardManager},
        {"RESOURCE_MANAGER", &m_atoms.resourceManager},
        {"WL_SURFACE_ID", &m_atoms.wlSurfaceId},
        {"WL_SURFACE_SERIAL", &m_atoms.wlSurfaceSerial},
        {"_NET_SUPPORTED", &m_atoms.netSupported},
        {"_NET_SUPPORTING_WM_CHECK", &m_atoms.netSupportingWmCheck},
        {"_NET_WM_NAME", &m_atoms.netWmName},
        {"_NET_WM_STATE", &m_atoms.netWmState},
        {"_NET_WM_STATE_MAXIMIZED_VERT", &m_atoms.netWmStateMaximizedVert},
        {"_NET_WM_STATE_MAXIMIZED_HORZ", &m_atoms.netWmStateMaximizedHorz},
        {"_NET_WM_STATE_FULLSCREEN", &m_atoms.netWmStateFullscreen},
        {"_NET_WM_STATE_HIDDEN", &m_atoms.netWmStateHidden},
        {"_NET_WM_STATE_MODAL", &m_atoms.netWmStateModal},
        {"_NET_WM_STATE_ABOVE", &m_atoms.netWmStateAbove},
        {"_NET_WM_STATE_BELOW", &m_atoms.netWmStateBelow},
        {"_NET_WM_STATE_DEMANDS_ATTENTION", &m_atoms.netWmStateDemandsAttention},
        {"_NET_WM_STATE_STICKY", &m_atoms.netWmStateSticky},
        {"_NET_WM_WINDOW_TYPE", &m_atoms.netWmWindowType},
        {"_NET_WM_WINDOW_TYPE_NORMAL", &m_atoms.netWmWindowTypeNormal},
        {"_NET_WM_WINDOW_TYPE_DIALOG", &m_atoms.netWmWindowTypeDialog},
        {"_NET_WM_WINDOW_TYPE_UTILITY", &m_atoms.netWmWindowTypeUtility},
        {"_NET_WM_WINDOW_TYPE_TOOLBAR", &m_atoms.netWmWindowTypeToolbar},
        {"_NET_WM_WINDOW_TYPE_SPLASH", &m_atoms.netWmWindowTypeSplash},
        {"_NET_WM_WINDOW_TYPE_MENU", &m_atoms.netWmWindowTypeMenu},
        {"_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", &m_atoms.netWmWindowTypeDropdownMenu},
        {"_NET_WM_WINDOW_TYPE_POPUP_MENU", &m_atoms.netWmWindowTypePopupMenu},
        {"_NET_WM_WINDOW_TYPE_TOOLTIP", &m_atoms.netWmWindowTypeTooltip},
        {"_NET_WM_WINDOW_TYPE_NOTIFICATION", &m_atoms.netWmWindowTypeNotification},
        {"_NET_WM_WINDOW_TYPE_DND", &m_atoms.netWmWindowTypeDnd},
        {"_NET_WM_WINDOW_TYPE_DOCK", &m_atoms.netWmWindowTypeDock},
        {"_NET_WM_WINDOW_TYPE_DESKTOP", &m_atoms.netWmWindowTypeDesktop},
        {"_NET_ACTIVE_WINDOW", &m_atoms.netActiveWindow},
        {"_NET_CLIENT_LIST", &m_atoms.netClientList},
        {"_NET_CLIENT_LIST_STACKING", &m_atoms.netClientListStacking},
        {"_NET_WORKAREA", &m_atoms.netWorkarea},
        {"_NET_DESKTOP_GEOMETRY", &m_atoms.netDesktopGeometry},
        {"_NET_NUMBER_OF_DESKTOPS", &m_atoms.netNumberOfDesktops},
        {"_NET_CURRENT_DESKTOP", &m_atoms.netCurrentDesktop},
        {"_NET_WM_MOVERESIZE", &m_atoms.netWmMoveResize},
        {"_NET_WM_SYNC_REQUEST", &m_atoms.netWmSyncRequest},
        {"_NET_WM_SYNC_REQUEST_COUNTER", &m_atoms.netWmSyncRequestCounter},
        {"_NET_WM_PID", &m_atoms.netWmPid},
        {"_MOTIF_WM_HINTS", &m_atoms.motifWmHints},
        {"XdndAware", &m_atoms.xdndAware},
        {"XdndSelection", &m_atoms.xdndSelection},
        {"XdndEnter", &m_atoms.xdndEnter},
        {"XdndPosition", &m_atoms.xdndPosition},
        {"XdndStatus", &m_atoms.xdndStatus},
        {"XdndLeave", &m_atoms.xdndLeave},
        {"XdndDrop", &m_atoms.xdndDrop},
        {"XdndFinished", &m_atoms.xdndFinished},
        {"XdndTypeList", &m_atoms.xdndTypeList},
        {"XdndProxy", &m_atoms.xdndProxy},
        {"XdndActionCopy", &m_atoms.xdndActionCopy},
        {"XdndActionMove", &m_atoms.xdndActionMove},
        {"XdndActionLink", &m_atoms.xdndActionLink},
        {"XdndActionAsk", &m_atoms.xdndActionAsk},
        {"XdndActionPrivate", &m_atoms.xdndActionPrivate},
    };

    std::vector<xcb_intern_atom_cookie_t> cookies;
    cookies.reserve(std::size(entries) + XwaylandAtoms::kTransferSlotCount);
    for (const AtomEntry& e : entries) {
        cookies.push_back(xcb_intern_atom(m_conn, 0, static_cast<std::uint16_t>(std::strlen(e.name)), e.name));
    }
    std::array<std::string, XwaylandAtoms::kTransferSlotCount> slotNames;
    for (std::size_t i = 0; i < XwaylandAtoms::kTransferSlotCount; ++i) {
        slotNames[i] = "_PHOSPHOR_SEL_SLOT_" + std::to_string(i);
        cookies.push_back(
            xcb_intern_atom(m_conn, 0, static_cast<std::uint16_t>(slotNames[i].size()), slotNames[i].c_str()));
    }

    for (std::size_t i = 0; i < std::size(entries); ++i) {
        if (xcb_intern_atom_reply_t* const r = xcb_intern_atom_reply(m_conn, cookies[i], nullptr)) {
            *(entries[i].dest) = r->atom;
            std::free(r);
        }
    }
    for (std::size_t i = 0; i < XwaylandAtoms::kTransferSlotCount; ++i) {
        const std::size_t ci = std::size(entries) + i;
        if (xcb_intern_atom_reply_t* const r = xcb_intern_atom_reply(m_conn, cookies[ci], nullptr)) {
            m_atoms.transferProps[i] = r->atom;
            std::free(r);
        }
    }
}

void XwaylandWm::initEwmhSupport()
{
    m_wmWindow = xcb_generate_id(m_conn);
    const std::uint32_t values[] = {XCB_EVENT_MASK_PROPERTY_CHANGE};
    xcb_create_window(m_conn, XCB_COPY_FROM_PARENT, m_wmWindow, m_screen->root, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, values);

    // Claim WM_S0 selection ownership per ICCCM 2.8.
    xcb_set_selection_owner(m_conn, m_wmWindow, m_atoms.wmS0, XCB_CURRENT_TIME);

    // Publish _NET_SUPPORTING_WM_CHECK on both root and WM window.
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_wmWindow, m_atoms.netSupportingWmCheck, XCB_ATOM_WINDOW, 32, 1,
                        &m_wmWindow);
    static constexpr const char kWmName[] = "Phosphor";
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_wmWindow, m_atoms.netWmName, m_atoms.utf8String, 8,
                        static_cast<std::uint32_t>(sizeof(kWmName) - 1), kWmName);
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netSupportingWmCheck, XCB_ATOM_WINDOW,
                        32, 1, &m_wmWindow);

    const xcb_atom_t supported[] = {
        m_atoms.netSupported,
        m_atoms.netSupportingWmCheck,
        m_atoms.netWmName,
        m_atoms.netWmState,
        m_atoms.netWmStateMaximizedVert,
        m_atoms.netWmStateMaximizedHorz,
        m_atoms.netWmStateFullscreen,
        m_atoms.netWmStateHidden,
        m_atoms.netWmStateModal,
        m_atoms.netWmStateAbove,
        m_atoms.netWmStateBelow,
        m_atoms.netWmStateDemandsAttention,
        m_atoms.netWmStateSticky,
        m_atoms.netWmWindowType,
        m_atoms.netWmWindowTypeNormal,
        m_atoms.netWmWindowTypeDialog,
        m_atoms.netWmWindowTypeUtility,
        m_atoms.netWmWindowTypeMenu,
        m_atoms.netWmWindowTypePopupMenu,
        m_atoms.netWmWindowTypeTooltip,
        m_atoms.netActiveWindow,
        m_atoms.netClientList,
        m_atoms.netClientListStacking,
        m_atoms.netWorkarea,
        m_atoms.netDesktopGeometry,
        m_atoms.netNumberOfDesktops,
        m_atoms.netCurrentDesktop,
        m_atoms.netWmMoveResize,
        m_atoms.netWmSyncRequest,
        m_atoms.netWmSyncRequestCounter,
    };
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netSupported, XCB_ATOM_ATOM, 32,
                        static_cast<std::uint32_t>(std::size(supported)), supported);

    const std::uint32_t numDesktops = 1;
    const std::uint32_t curDesktop = 0;
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netNumberOfDesktops, XCB_ATOM_CARDINAL,
                        32, 1, &numDesktops);
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netCurrentDesktop, XCB_ATOM_CARDINAL, 32,
                        1, &curDesktop);

    const xcb_window_t noneWin = XCB_WINDOW_NONE;
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netActiveWindow, XCB_ATOM_WINDOW, 32, 1,
                        &noneWin);
    updateClientListProperties();
}

void XwaylandWm::updateRootResourceManager()
{
    if (!m_conn || !m_screen) {
        return;
    }
    const double dpiScale = (m_scaleMode == XwaylandScaleMode::Unscaled) ? 1.0 : m_xwaylandScale;
    const std::int32_t dpi = static_cast<std::int32_t>(std::lround(96.0 * dpiScale));
    const std::int32_t cursorSize = static_cast<std::int32_t>(std::lround(24.0 * dpiScale));
    const AppearanceConfig appCfg = m_compositor ? m_compositor->appearanceConfig() : AppearanceConfig{};
    const bool antialias = (appCfg.subpixelRendering != SubpixelRendering::Off);
    const bool hinting = (appCfg.fontHinting != FontHinting::None);
    const char* hintStyle = "hintslight";
    switch (appCfg.fontHinting) {
    case FontHinting::None:
        hintStyle = "hintnone";
        break;
    case FontHinting::Medium:
        hintStyle = "hintmedium";
        break;
    case FontHinting::Full:
        hintStyle = "hintfull";
        break;
    case FontHinting::Slight:
    default:
        hintStyle = "hintslight";
        break;
    }
    const char* rgba = "rgb";
    switch (appCfg.subpixelRendering) {
    case SubpixelRendering::Bgr:
        rgba = "bgr";
        break;
    case SubpixelRendering::Grayscale:
    case SubpixelRendering::Off:
        rgba = "none";
        break;
    case SubpixelRendering::Rgb:
    default:
        rgba = "rgb";
        break;
    }
    const std::string res = "Xft.dpi:\t" + std::to_string(dpi) + "\nXcursor.size:\t" + std::to_string(cursorSize)
        + "\nXft.antialias:\t" + (antialias ? "1" : "0") + "\nXft.hinting:\t" + (hinting ? "1" : "0")
        + "\nXft.hintstyle:\t" + hintStyle + "\nXft.rgba:\t" + rgba + "\n";
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.resourceManager, XCB_ATOM_STRING, 8,
                        static_cast<std::uint32_t>(res.size()), res.data());
}

void XwaylandWm::updateOutputsAndRootProperties()
{
    if (!m_conn || !m_screen || !m_compositor) {
        return;
    }
    updateRootResourceManager();

    // The desktop geometry is the size of the X root window, and Xwayland still has every output
    // that keeps its wl_output, a disabled one too. A disabled output shows nothing, so it is no
    // part of the work area.
    RectI totalBounds;
    RectI workBounds;
    m_compositor->outputs().forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (totalBounds.isEmpty()) {
            totalBounds = oh.logicalGeometry;
        } else {
            totalBounds = totalBounds.united(oh.logicalGeometry);
        }
        if (!oh.enabled) {
            return;
        }
        const RectI usable = oh.workArea();
        if (workBounds.isEmpty()) {
            workBounds = usable;
        } else {
            workBounds = workBounds.united(usable);
        }
    });

    // With no enabled output, the work area keeps its last bounds, as the XWayland scale keeps its
    // last value (XwaylandManager::computeMaxOutputScale()).
    if (!totalBounds.isEmpty()) {
        const RectI x11Desktop = logicalToX11(totalBounds);
        const std::uint32_t geom[2] = {static_cast<std::uint32_t>(std::max<std::int32_t>(1, x11Desktop.width)),
                                       static_cast<std::uint32_t>(std::max<std::int32_t>(1, x11Desktop.height))};
        xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netDesktopGeometry,
                            XCB_ATOM_CARDINAL, 32, 2, geom);
    }
    if (!workBounds.isEmpty()) {
        const RectI x11Work = logicalToX11(workBounds);
        const std::uint32_t wa[4] = {
            static_cast<std::uint32_t>(std::max<std::int32_t>(0, x11Work.x)),
            static_cast<std::uint32_t>(std::max<std::int32_t>(0, x11Work.y)),
            static_cast<std::uint32_t>(std::max<std::int32_t>(1, x11Work.width)),
            static_cast<std::uint32_t>(std::max<std::int32_t>(1, x11Work.height)),
        };
        xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netWorkarea, XCB_ATOM_CARDINAL, 32,
                            4, wa);
    }
    flush();
}

void XwaylandWm::setXwaylandScale(double scale, XwaylandScaleMode scaleMode)
{
    const double clamped = (std::isfinite(scale) && scale >= 1.0) ? std::clamp(scale, 1.0, 4.0) : 1.0;
    const bool scaleChanged = std::abs(clamped - m_xwaylandScale) >= 1e-6;
    const bool modeChanged = (m_scaleMode != scaleMode);
    if (!scaleChanged && !modeChanged) {
        return;
    }
    m_xwaylandScale = clamped;
    m_scaleMode = scaleMode;
    updateOutputsAndRootProperties();

    // Re-convert existing windows' raw X11 size hints to the new logical scale. Store the hints of
    // every window first, so each report below sees the new hints of all of them.
    std::vector<ViewId> hintsChanged;
    for (auto& [win, rec] : m_windows) {
        rec.logicalSizeHints = convertHintsToLogical(rec.rawX11SizeHints);
        if (m_compositor && rec.view.isValid()
            && m_compositor->setXwaylandViewSizeHints(rec.view, rec.logicalSizeHints)) {
            hintsChanged.push_back(rec.view);
        }
    }
    // Each window gets its size again in the new X11 pixels, before the reports. A report can
    // start a layout that configures a window, and that configure must be the last one it gets.
    //
    // The size keeps to the new limits: a lower scale can put a size below the minimum. The X
    // server applies the configure and reports it back (onConfigureNotify), so the compositor
    // takes the same size now. A fullscreen or maximized window keeps the size of its output, as
    // setViewFullscreen() and setViewMaximized() give it, so it gets no clamp.
    //
    // A layout that is still open gets the target at the new scale and waits for the client
    // again: its old target can be outside the new limits, and the window must end where the
    // client ends.
    for (auto& [win, rec] : m_windows) {
        if (!m_compositor || !rec.view.isValid()) {
            continue;
        }
        const ViewHot* const vh = m_compositor->views().hot(rec.view);
        if (!vh || vh->geometry.isEmpty()) {
            continue;
        }
        const bool keepsOutputSize =
            m_compositor->isViewFullscreen(rec.view) || m_compositor->isViewMaximized(rec.view);
        // The same limits as LayoutTransactionManager::beginTransaction() keeps to.
        const ViewSizeHints hints = m_compositor->effectiveViewSizeHints(rec.view);
        const auto keepToLimits = [&](const RectI& rect) {
            return keepsOutputSize ? rect : clampRectToSizeHints(rect, hints);
        };
        LayoutTransactionManager& layouts = m_compositor->layoutTransactions();
        if (const LayoutTransactionEntry* const open = layouts.entryFor(rec.view)) {
            (void)layouts.retarget(*m_compositor, rec.view, keepToLimits(open->targetGeometry),
                                   m_compositor->currentMonotonicNs());
            continue;
        }
        const RectI target = keepToLimits(vh->geometry);
        sendConfigureWindow(rec, logicalToX11(target), /*sendSyntheticNotify=*/true);
        if (target != vh->geometry) {
            m_compositor->updateXwaylandViewGeometryFromClient(rec.view, target);
        }
    }
    if (m_compositor) {
        for (const ViewId view : hintsChanged) {
            m_compositor->notifyViewSizeHintsChanged(view);
        }
    }
    flush();
}

void XwaylandWm::updateClientListProperties()
{
    if (!m_conn || !m_screen) {
        return;
    }
    std::vector<xcb_window_t> managed;
    managed.reserve(m_windows.size());
    for (const auto& [win, rec] : m_windows) {
        if (!rec.overrideRedirect && rec.mapped) {
            managed.push_back(win);
        }
    }
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netClientList, XCB_ATOM_WINDOW, 32,
                        static_cast<std::uint32_t>(managed.size()), managed.empty() ? nullptr : managed.data());
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netClientListStacking, XCB_ATOM_WINDOW,
                        32, static_cast<std::uint32_t>(managed.size()), managed.empty() ? nullptr : managed.data());
}

RectI XwaylandWm::x11ToLogical(const RectI& r) const noexcept
{
    if (m_xwaylandScale <= 1.0001) {
        return r;
    }
    const double inv = 1.0 / m_xwaylandScale;
    return RectI{
        static_cast<std::int32_t>(std::lround(static_cast<double>(r.x) * inv)),
        static_cast<std::int32_t>(std::lround(static_cast<double>(r.y) * inv)),
        std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(static_cast<double>(r.width) * inv))),
        std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(static_cast<double>(r.height) * inv))),
    };
}

RectI XwaylandWm::logicalToX11(const RectI& r) const noexcept
{
    if (m_xwaylandScale <= 1.0001) {
        return r;
    }
    return RectI{
        static_cast<std::int32_t>(std::lround(static_cast<double>(r.x) * m_xwaylandScale)),
        static_cast<std::int32_t>(std::lround(static_cast<double>(r.y) * m_xwaylandScale)),
        std::max<std::int32_t>(1,
                               static_cast<std::int32_t>(std::lround(static_cast<double>(r.width) * m_xwaylandScale))),
        std::max<std::int32_t>(1,
                               static_cast<std::int32_t>(std::lround(static_cast<double>(r.height) * m_xwaylandScale))),
    };
}

ViewSizeHints XwaylandWm::convertHintsToLogical(const ViewSizeHints& x11Hints) const noexcept
{
    ViewSizeHints out = x11Hints;
    if (m_xwaylandScale <= 1.0001) {
        return out;
    }
    const double scale = m_xwaylandScale;
    // A minimum or base size rounds up and a maximum rounds down, so the logical size maps back to
    // X11 pixels inside the client's limits. The slack absorbs the error of an exact quotient.
    // When the limits are less than one logical pixel apart, no logical size maps inside them.
    // The maximum then rises to the minimum, so the minimum wins, and a fixed size stays fixed.
    constexpr double kSlack = 1e-6;
    auto scaleDim = [](std::int32_t v, double rounded) -> std::int32_t {
        return (v > 0) ? std::max<std::int32_t>(1, static_cast<std::int32_t>(rounded)) : 0;
    };
    auto up = [&](std::int32_t v) {
        return scaleDim(v, std::ceil(static_cast<double>(v) / scale - kSlack));
    };
    auto down = [&](std::int32_t v) {
        return scaleDim(v, std::floor(static_cast<double>(v) / scale + kSlack));
    };
    auto nearest = [&](std::int32_t v) {
        return scaleDim(v, static_cast<double>(std::lround(static_cast<double>(v) / scale)));
    };
    out.minWidth = up(x11Hints.minWidth);
    out.minHeight = up(x11Hints.minHeight);
    out.maxWidth = down(x11Hints.maxWidth);
    out.maxHeight = down(x11Hints.maxHeight);
    out.baseWidth = up(x11Hints.baseWidth);
    out.baseHeight = up(x11Hints.baseHeight);
    out.widthInc = nearest(x11Hints.widthInc);
    out.heightInc = nearest(x11Hints.heightInc);
    if (out.maxWidth > 0 && out.minWidth > out.maxWidth) {
        out.maxWidth = out.minWidth;
    }
    if (out.maxHeight > 0 && out.minHeight > out.maxHeight) {
        out.maxHeight = out.minHeight;
    }
    // The rounding can make the limits meet, so the fixed size follows the logical limits, by
    // the same rule as for the X11 limits.
    out.fixedSize =
        (out.minWidth > 0 && out.minHeight > 0 && out.minWidth == out.maxWidth && out.minHeight == out.maxHeight);
    return out;
}

int XwaylandWm::onXcbFdReadable(int /*fd*/, std::uint32_t /*mask*/, void* data)
{
    if (auto* self = static_cast<XwaylandWm*>(data)) {
        self->dispatchEvents();
    }
    return 0;
}

int XwaylandWm::onWakeupFdReadable(int /*fd*/, std::uint32_t /*mask*/, void* data)
{
    if (auto* self = static_cast<XwaylandWm*>(data)) {
        self->drainWakeupFd();
        self->dispatchEvents();
    }
    return 0;
}

void XwaylandWm::drainWakeupFd() noexcept
{
    m_wakePending = false;
    if (m_wakeFd < 0) {
        return;
    }
    std::uint64_t val = 0;
    for (;;) {
        const ssize_t n = ::read(m_wakeFd, &val, sizeof(val));
        if (n > 0) {
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}

void XwaylandWm::flush()
{
    if (!m_conn || xcb_connection_has_error(m_conn) != 0) {
        return;
    }
    xcb_flush(m_conn);
    if (xcb_connection_has_error(m_conn) != 0) {
        return;
    }
    scheduleDispatch();
}

void XwaylandWm::scheduleDispatch()
{
    if (!m_conn || xcb_connection_has_error(m_conn) != 0 || m_dispatching || m_wakePending || m_wakeFd < 0
        || !m_wakeSource) {
        return;
    }
    const std::uint64_t one = 1;
    for (;;) {
        const ssize_t n = ::write(m_wakeFd, &one, sizeof(one));
        if (n == static_cast<ssize_t>(sizeof(one))) {
            m_wakePending = true;
            return;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && errno == EAGAIN) {
            m_wakePending = true;
        }
        return;
    }
}

void XwaylandWm::dispatchEvents()
{
    drainWakeupFd();
    if (!m_conn || m_dispatching) {
        return;
    }
    bool reschedule = false;
    {
        struct DispatchGuard
        {
            bool& flag;
            ~DispatchGuard()
            {
                flag = false;
            }
        };
        m_dispatching = true;
        const DispatchGuard guard{m_dispatching};

        auto detachOnError = [&]() {
            if (m_xcbEventSource) {
                wl_event_source_remove(m_xcbEventSource);
                m_xcbEventSource = nullptr;
            }
            if (m_wakeSource) {
                wl_event_source_remove(m_wakeSource);
                m_wakeSource = nullptr;
            }
            drainWakeupFd();
        };

        std::size_t dispatched = 0;
        while (dispatched < kMaxEventsPerDispatch) {
            if (xcb_connection_has_error(m_conn) != 0) {
                detachOnError();
                return;
            }
            while (dispatched < kMaxEventsPerDispatch) {
                xcb_generic_event_t* const ev = nextEvent(&xcb_poll_for_event);
                if (!ev) {
                    break;
                }
                ++dispatched;
                handleEvent(ev);
                std::free(ev);
                if (!m_conn) {
                    return;
                }
            }
            if (xcb_connection_has_error(m_conn) != 0) {
                detachOnError();
                return;
            }
            xcb_flush(m_conn);
            if (xcb_connection_has_error(m_conn) != 0) {
                detachOnError();
                return;
            }
            if (dispatched >= kMaxEventsPerDispatch) {
                reschedule = true;
                break;
            }
            // xcb_flush() polls POLLIN|POLLOUT and can read incoming X11 events off the socket
            // into libxcb's internal queue, leaving the fd unreadable to epoll. Drain any newly
            // queued event before returning to the event loop.
            xcb_generic_event_t* const queued = nextEvent(&xcb_poll_for_queued_event);
            if (!queued) {
                return;
            }
            ++dispatched;
            handleEvent(queued);
            std::free(queued);
            if (!m_conn) {
                return;
            }
            if (dispatched >= kMaxEventsPerDispatch) {
                if (xcb_connection_has_error(m_conn) != 0) {
                    detachOnError();
                    return;
                }
                xcb_flush(m_conn);
                if (xcb_connection_has_error(m_conn) != 0) {
                    detachOnError();
                    return;
                }
                reschedule = true;
                break;
            }
        }
    }
    if (reschedule) {
        scheduleDispatch();
    }
}

xcb_generic_event_t* XwaylandWm::nextEvent(xcb_generic_event_t* (*poll)(xcb_connection_t*))
{
    if (m_unreadEvents.empty()) {
        return poll(m_conn);
    }
    xcb_generic_event_t* const event = m_unreadEvents.front().release();
    m_unreadEvents.pop_front();
    return event;
}

void XwaylandWm::readArrivedEvents()
{
    while (m_unreadEvents.size() < kMaxEventsPerDispatch) {
        xcb_generic_event_t* const event = xcb_poll_for_event(m_conn);
        if (!event) {
            break;
        }
        m_unreadEvents.emplace_back(event);
    }
    if (!m_unreadEvents.empty()) {
        // The socket can be empty now, so nothing else wakes the event loop for these events.
        scheduleDispatch();
    }
}

bool XwaylandWm::hasUnreadUnmap(xcb_window_t window)
{
    readArrivedEvents();
    return std::any_of(m_unreadEvents.cbegin(), m_unreadEvents.cend(), [window](const auto& event) {
        return (event->response_type & ~0x80u) == XCB_UNMAP_NOTIFY
            && reinterpret_cast<const xcb_unmap_notify_event_t*>(event.get())->window == window;
    });
}

bool XwaylandWm::hasUnreadStateWrite(const X11WindowRecord& rec)
{
    readArrivedEvents();
    // The events stay unread, so only a copy of the record follows them.
    X11WindowRecord copy;
    copy.isStateWritePending = rec.isStateWritePending;
    copy.lastStateWriteSequence = rec.lastStateWriteSequence;
    return std::any_of(m_unreadEvents.cbegin(), m_unreadEvents.cend(), [&](const auto& event) {
        if ((event->response_type & ~0x80u) != XCB_PROPERTY_NOTIFY) {
            return false;
        }
        const auto* const ev = reinterpret_cast<const xcb_property_notify_event_t*>(event.get());
        return ev->window == rec.window && ev->atom == m_atoms.netWmState && isStateWriteOfClient(copy, ev->sequence);
    });
}

void XwaylandWm::handleEvent(xcb_generic_event_t* event)
{
    if (!event) {
        return;
    }
    if (m_selectionBridge && m_selectionBridge->handleXcbEvent(event, m_hasXfixes, m_xfixesFirstEvent)) {
        return;
    }

    const std::uint8_t type = event->response_type & ~0x80u;
    if (m_hasSync && type == static_cast<std::uint8_t>(m_syncFirstEvent + XCB_SYNC_ALARM_NOTIFY)) {
        onSyncAlarmNotify(*reinterpret_cast<const xcb_sync_alarm_notify_event_t*>(event));
        return;
    }

    switch (type) {
    case XCB_CREATE_NOTIFY:
        onCreateNotify(*reinterpret_cast<const xcb_create_notify_event_t*>(event));
        break;
    case XCB_DESTROY_NOTIFY:
        onDestroyNotify(*reinterpret_cast<const xcb_destroy_notify_event_t*>(event));
        break;
    case XCB_MAP_REQUEST:
        onMapRequest(*reinterpret_cast<const xcb_map_request_event_t*>(event));
        break;
    case XCB_MAP_NOTIFY:
        onMapNotify(*reinterpret_cast<const xcb_map_notify_event_t*>(event));
        break;
    case XCB_UNMAP_NOTIFY:
        onUnmapNotify(*reinterpret_cast<const xcb_unmap_notify_event_t*>(event));
        break;
    case XCB_CONFIGURE_REQUEST:
        onConfigureRequest(*reinterpret_cast<const xcb_configure_request_event_t*>(event));
        break;
    case XCB_CONFIGURE_NOTIFY:
        onConfigureNotify(*reinterpret_cast<const xcb_configure_notify_event_t*>(event));
        break;
    case XCB_PROPERTY_NOTIFY:
        onPropertyNotify(*reinterpret_cast<const xcb_property_notify_event_t*>(event));
        break;
    case XCB_CLIENT_MESSAGE:
        onClientMessage(*reinterpret_cast<const xcb_client_message_event_t*>(event));
        break;
    default:
        break;
    }
}

X11WindowRecord* XwaylandWm::ensureWindowRecord(xcb_window_t win, bool overrideRedirect, bool queryGeometry)
{
    if (win == XCB_WINDOW_NONE || win == m_wmWindow
        || (m_selectionBridge && win == m_selectionBridge->selectionWindow())) {
        return nullptr;
    }
    if (X11WindowRecord* const existing = findByWindow(win)) {
        return existing;
    }
    X11WindowRecord rec;
    rec.window = win;
    rec.overrideRedirect = overrideRedirect;
    if (queryGeometry && m_conn) {
        if (xcb_get_geometry_reply_t* const g =
                xcb_get_geometry_reply(m_conn, xcb_get_geometry(m_conn, win), nullptr)) {
            rec.x11Geometry =
                RectI{g->x, g->y, std::max<std::int32_t>(1, g->width), std::max<std::int32_t>(1, g->height)};
            std::free(g);
        }
    }
    auto [it, _] = m_windows.emplace(win, std::move(rec));
    if (m_conn) {
        const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_FOCUS_CHANGE;
        xcb_change_window_attributes(m_conn, win, XCB_CW_EVENT_MASK, &mask);
    }
    return &it->second;
}

void XwaylandWm::handleOverrideRedirectChange(X11WindowRecord& rec, bool newOverrideRedirect)
{
    if (rec.overrideRedirect == newOverrideRedirect) {
        return;
    }
    if (m_compositor) {
        if (!rec.overrideRedirect && newOverrideRedirect) {
            if (rec.view.isValid()) {
                m_viewToWindow.erase(rec.view);
                m_compositor->destroyXwaylandView(rec.view);
                rec.view = {};
                rec.viewStates = {};
            }
        } else if (rec.overrideRedirect && !newOverrideRedirect) {
            if (rec.surface.isValid()) {
                m_compositor->unmapXwaylandOverrideRedirect(rec.surface);
            }
        }
    }
    rec.overrideRedirect = newOverrideRedirect;
    rec.hasUnwrittenStates = false;
}

void XwaylandWm::onCreateNotify(const xcb_create_notify_event_t& ev)
{
    X11WindowRecord* const rec = ensureWindowRecord(ev.window, ev.override_redirect != 0, /*queryGeometry=*/false);
    if (!rec) {
        return;
    }
    rec->x11Geometry = RectI{ev.x, ev.y, std::max<std::int32_t>(1, ev.width), std::max<std::int32_t>(1, ev.height)};
}

void XwaylandWm::onDestroyNotify(const xcb_destroy_notify_event_t& ev)
{
    if (m_selectionBridge) {
        m_selectionBridge->onWindowDestroyed(ev.window);
    }
    destroyWindowRecord(ev.window);
}

void XwaylandWm::onMapRequest(const xcb_map_request_event_t& ev)
{
    X11WindowRecord* const rec = ensureWindowRecord(ev.window, /*overrideRedirect=*/false, /*queryGeometry=*/true);
    if (!rec) {
        return;
    }
    readAllWindowProperties(*rec);

    // Clamp initial geometry to size hints and configure cleanly before mapping.
    // A window that is maximized or fullscreen since its last map has the size of its area.
    const bool inState = m_compositor && rec->view.isValid()
        && (m_compositor->isViewMaximized(rec->view) || m_compositor->isViewFullscreen(rec->view));
    const RectI asked = x11ToLogical(rec->x11Geometry);
    const RectI logicalGeom = inState ? asked : clampRectToSizeHints(asked, rec->logicalSizeHints);
    sendConfigureWindow(*rec, logicalToX11(logicalGeom), /*sendSyntheticNotify=*/false);
    const ViewHot* const vh = m_compositor && rec->view.isValid() ? m_compositor->views().hot(rec->view) : nullptr;
    if (rec->isMapPending && rec->startsIconic) {
        // The client maps its window two times. It can have asked for the focus after the first one, so the wish to
        // start as an icon does not count again.
    } else if (vh && (rec->minimized || vh->minimized)) {
        // A client that maps its window wants to see it, unless it asks for an icon (ICCCM 4.1.4). It can have written
        // its states without the hidden one.
        setMinimized(*rec, rec->startsIconic);
    } else if (!vh) {
        rec->minimized = rec->startsIconic;
    }
    rec->isMapPending = true;
    writeWmState(rec->window, rec->minimized ? kWmStateIconic : kWmStateNormal);
    writeNetWmState(*rec);
    xcb_map_window(m_conn, rec->window);
    flush();
}

void XwaylandWm::onMapNotify(const xcb_map_notify_event_t& ev)
{
    X11WindowRecord* const rec = ensureWindowRecord(ev.window, ev.override_redirect != 0, /*queryGeometry=*/true);
    if (!rec) {
        return;
    }
    handleOverrideRedirectChange(*rec, ev.override_redirect != 0);
    rec->mapped = true;
    rec->isMapPending = false;
    readAllWindowProperties(*rec);
    if (rec->hasUnwrittenStates && !rec->overrideRedirect) {
        // The client can have written its states before it knew of the map, and the event of that still waits.
        if (hasUnreadStateWrite(*rec)) {
            const bool minimized = rec->minimized;
            readNetWmStateProperty(*rec);
            rec->minimized = minimized;
        }
        // From now on the property has the states of the record. The client can wait for them before it draws.
        writeNetWmState(*rec);
    }
    if (!rec->overrideRedirect && rec->view.isValid() && m_compositor) {
        m_compositor->updateXwaylandViewMetadata(rec->view, rec->title, rec->appId, rec->logicalSizeHints);
        (void)m_compositor->setViewClientNoBorder(rec->view, rec->noDecorations);
    }
    syncMappedState(*rec);
    updateClientListProperties();
}

void XwaylandWm::onUnmapNotify(const xcb_unmap_notify_event_t& ev)
{
    X11WindowRecord* const rec = findByWindow(ev.window);
    if (!rec) {
        return;
    }
    rec->mapped = false;
    rec->isMapPending = false;
    rec->activatesAtMap = false;
    rec->surfaceBeforeUnmap = rec->surface;
    rec->askedMask = 0;
    writeWmState(rec->window, kWmStateWithdrawn);
    if (m_compositor) {
        if (rec->overrideRedirect) {
            if (rec->surface.isValid()) {
                m_compositor->unmapXwaylandOverrideRedirect(rec->surface);
            }
        } else if (rec->view.isValid()) {
            m_compositor->setXwaylandViewMapped(rec->view, false);
        }
    }
    updateClientListProperties();
}

void XwaylandWm::onConfigureRequest(const xcb_configure_request_event_t& ev)
{
    X11WindowRecord* const rec = findByWindow(ev.window);
    if (!rec) {
        // Forward untouched configure for unmanaged windows.
        std::uint32_t vals[7]{};
        std::uint16_t mask = 0;
        int n = 0;
        if (ev.value_mask & XCB_CONFIG_WINDOW_X) {
            vals[n++] = static_cast<std::uint32_t>(static_cast<std::int32_t>(ev.x));
            mask |= XCB_CONFIG_WINDOW_X;
        }
        if (ev.value_mask & XCB_CONFIG_WINDOW_Y) {
            vals[n++] = static_cast<std::uint32_t>(static_cast<std::int32_t>(ev.y));
            mask |= XCB_CONFIG_WINDOW_Y;
        }
        if (ev.value_mask & XCB_CONFIG_WINDOW_WIDTH) {
            vals[n++] = std::max<std::uint32_t>(1, ev.width);
            mask |= XCB_CONFIG_WINDOW_WIDTH;
        }
        if (ev.value_mask & XCB_CONFIG_WINDOW_HEIGHT) {
            vals[n++] = std::max<std::uint32_t>(1, ev.height);
            mask |= XCB_CONFIG_WINDOW_HEIGHT;
        }
        if (mask != 0) {
            xcb_configure_window(m_conn, ev.window, mask, vals);
        }
        return;
    }

    RectI target = rec->x11Geometry;
    if (ev.value_mask & XCB_CONFIG_WINDOW_X) {
        target.x = ev.x;
    }
    if (ev.value_mask & XCB_CONFIG_WINDOW_Y) {
        target.y = ev.y;
    }
    if (ev.value_mask & XCB_CONFIG_WINDOW_WIDTH) {
        target.width = std::max<std::int32_t>(1, ev.width);
    }
    if (ev.value_mask & XCB_CONFIG_WINDOW_HEIGHT) {
        target.height = std::max<std::int32_t>(1, ev.height);
    }

    const RectI clampedLogical = clampRectToSizeHints(x11ToLogical(target), rec->logicalSizeHints);
    const RectI clampedX11 = logicalToX11(clampedLogical);
    sendConfigureWindow(*rec, clampedX11, /*sendSyntheticNotify=*/true);
    if (!isViewMapped(*rec)) {
        const auto take = [&](std::uint16_t bit, std::int32_t& value, std::int32_t next) {
            if (ev.value_mask & bit) {
                rec->askedMask |= bit;
                value = next;
            }
        };
        // The limits apply to the whole place later. The other parts of this geometry can be those of a state.
        const RectI logical = x11ToLogical(target);
        take(XCB_CONFIG_WINDOW_X, rec->askedGeometry.x, logical.x);
        take(XCB_CONFIG_WINDOW_Y, rec->askedGeometry.y, logical.y);
        take(XCB_CONFIG_WINDOW_WIDTH, rec->askedGeometry.width, logical.width);
        take(XCB_CONFIG_WINDOW_HEIGHT, rec->askedGeometry.height, logical.height);
    }
    if (m_compositor && rec->view.isValid()) {
        m_compositor->noteChosenGeometry(rec->view, /*fromUser=*/false);
        m_compositor->updateXwaylandViewGeometryFromClient(rec->view, clampedLogical);
    }
}

void XwaylandWm::onConfigureNotify(const xcb_configure_notify_event_t& ev)
{
    X11WindowRecord* const rec = findByWindow(ev.window);
    if (!rec) {
        return;
    }
    handleOverrideRedirectChange(*rec, ev.override_redirect != 0);
    // Only the WM configures a managed window, and each ConfigureNotify carries the sequence of
    // the request that caused it. An older one than the last configure sent may be at the X11
    // pixels of a scale that changed since then: the last configure already set the geometry.
    if (!rec->overrideRedirect && rec->hasConfigureSequence
        && static_cast<std::int16_t>(static_cast<std::uint16_t>(ev.sequence - rec->lastConfigureSequence)) < 0) {
        return;
    }
    rec->x11Geometry = RectI{ev.x, ev.y, std::max<std::int32_t>(1, ev.width), std::max<std::int32_t>(1, ev.height)};
    const RectI logical = x11ToLogical(rec->x11Geometry);
    if (m_compositor) {
        if (rec->overrideRedirect && rec->surface.isValid() && rec->mapped) {
            m_compositor->updateXwaylandOverrideRedirect(rec->surface, logical);
        } else if (!rec->overrideRedirect && rec->view.isValid() && !rec->awaitingSyncAck) {
            m_compositor->updateXwaylandViewGeometryFromClient(rec->view, logical);
        }
    }
}

void XwaylandWm::onPropertyNotify(const xcb_property_notify_event_t& ev)
{
    X11WindowRecord* const rec = findByWindow(ev.window);
    if (!rec) {
        return;
    }
    bool metaChanged = false;
    if (ev.atom == m_atoms.netWmName || ev.atom == XCB_ATOM_WM_NAME) {
        readTitleProperty(*rec);
        metaChanged = true;
    } else if (ev.atom == XCB_ATOM_WM_CLASS) {
        readClassProperty(*rec);
        metaChanged = true;
    } else if (ev.atom == XCB_ATOM_WM_NORMAL_HINTS) {
        readNormalHintsProperty(*rec);
        metaChanged = true;
    } else if (ev.atom == XCB_ATOM_WM_HINTS) {
        readWmHintsProperty(*rec);
    } else if (ev.atom == m_atoms.wmProtocols) {
        readProtocolsProperty(*rec);
    } else if (ev.atom == m_atoms.netWmSyncRequestCounter) {
        readSyncCounterProperty(*rec);
    } else if (ev.atom == m_atoms.motifWmHints) {
        readMotifHintsProperty(*rec);
        if (m_compositor && rec->view.isValid()) {
            (void)m_compositor->setViewClientNoBorder(rec->view, rec->noDecorations);
        }
    } else if (ev.atom == XCB_ATOM_WM_TRANSIENT_FOR) {
        readTransientForProperty(*rec);
        syncSecondaryView(*rec);
    } else if (ev.atom == m_atoms.netWmWindowType) {
        readWindowTypeProperty(*rec);
        syncSecondaryView(*rec);
    } else if (ev.atom == m_atoms.netWmPid) {
        readPidProperty(*rec);
    } else if (ev.atom == m_atoms.netWmState) {
        if (isStateWriteOfClient(*rec, ev.sequence) && !rec->mapped) {
            // The client writes the states for its next map. They replace those of its messages before.
            const bool minimized = rec->minimized;
            rec->hasUnwrittenStates = false;
            readNetWmStateProperty(*rec);
            if (rec->isMapPending) {
                // The map request decided about the icon, and only the record has that decision until the map.
                rec->minimized = minimized;
                rec->hasUnwrittenStates = true;
            }
        }
    }

    if (metaChanged && m_compositor && rec->view.isValid()) {
        m_compositor->updateXwaylandViewMetadata(rec->view, rec->title, rec->appId, rec->logicalSizeHints);
    }
}

void XwaylandWm::onClientMessage(const xcb_client_message_event_t& ev)
{
    if (ev.type == m_atoms.wlSurfaceSerial) {
        const std::uint64_t serial =
            (static_cast<std::uint64_t>(ev.data.data32[1]) << 32) | static_cast<std::uint64_t>(ev.data.data32[0]);
        if (serial == 0) {
            return;
        }
        X11WindowRecord* const rec = ensureWindowRecord(ev.window, /*overrideRedirect=*/false, /*queryGeometry=*/true);
        if (!rec) {
            return;
        }
        if (rec->surfaceSerial != 0 && rec->surfaceSerial != serial) {
            if (const auto oldIt = m_pendingSerialToWindow.find(rec->surfaceSerial);
                oldIt != m_pendingSerialToWindow.end() && oldIt->second == ev.window) {
                m_pendingSerialToWindow.erase(oldIt);
            }
        }
        rec->surfaceSerial = serial;
        if (const auto surfIt = m_pendingSerialToSurface.find(serial); surfIt != m_pendingSerialToSurface.end()) {
            const SurfaceId sid = surfIt->second;
            m_pendingSerialToSurface.erase(surfIt);
            associateSurfaceWithWindow(*rec, sid);
        } else {
            m_pendingSerialToWindow[serial] = ev.window;
        }
        return;
    }

    if (ev.type == m_atoms.wlSurfaceId) {
        const std::uint32_t resId = ev.data.data32[0];
        if (resId == 0 || !m_compositor) {
            return;
        }
        X11WindowRecord* const rec = findByWindow(ev.window);
        if (!rec) {
            return;
        }
        rec->legacySurfaceId = resId;
        wl_client* const xwClient = m_compositor->xwaylandShell().allowedClient();
        if (xwClient) {
            if (wl_resource* const surfRes = wl_client_get_object(xwClient, resId)) {
                const SurfaceId sid = m_compositor->surfaceIdFromResource(surfRes);
                if (sid.isValid()) {
                    associateSurfaceWithWindow(*rec, sid);
                }
            }
        }
        return;
    }

    X11WindowRecord* const rec = findByWindow(ev.window);
    if (!rec || !m_compositor) {
        return;
    }

    if ((ev.type == m_atoms.netWmState || ev.type == m_atoms.wmChangeState || ev.type == m_atoms.netActiveWindow)
        && !isViewMapped(*rec)) {
        // The client can have written other states since its window went away.
        refreshNetWmStates(*rec);
    }

    if (ev.type == m_atoms.netWmState) {
        const std::uint32_t action = ev.data.data32[0];
        const xcb_atom_t prop1 = ev.data.data32[1];
        const xcb_atom_t prop2 = ev.data.data32[2];
        auto applyAction = [action](bool current) -> bool {
            if (action == kNetWmStateAdd) {
                return true;
            }
            if (action == kNetWmStateRemove) {
                return false;
            }
            if (action == kNetWmStateToggle) {
                return !current;
            }
            return current;
        };
        bool nextMaxH = rec->maximizedHorz;
        bool nextMaxV = rec->maximizedVert;
        bool nextFs = rec->fullscreen;
        bool nextMin = rec->minimized;
        bool nextAbove = rec->above;
        bool nextBelow = rec->below;
        bool nextSticky = rec->sticky;
        bool nextUrgent = rec->demandsAttention;
        auto handleAtom = [&](xcb_atom_t atom) {
            if (atom == XCB_ATOM_NONE) {
                return;
            }
            if (atom == m_atoms.netWmStateMaximizedHorz) {
                nextMaxH = applyAction(nextMaxH);
            } else if (atom == m_atoms.netWmStateMaximizedVert) {
                nextMaxV = applyAction(nextMaxV);
            } else if (atom == m_atoms.netWmStateFullscreen) {
                nextFs = applyAction(nextFs);
            } else if (atom == m_atoms.netWmStateHidden) {
                nextMin = applyAction(nextMin);
            } else if (atom == m_atoms.netWmStateAbove) {
                nextAbove = applyAction(nextAbove);
            } else if (atom == m_atoms.netWmStateBelow) {
                nextBelow = applyAction(nextBelow);
            } else if (atom == m_atoms.netWmStateSticky) {
                nextSticky = applyAction(nextSticky);
            } else if (atom == m_atoms.netWmStateDemandsAttention) {
                nextUrgent = applyAction(nextUrgent);
            } else if (atom == m_atoms.netWmStateModal) {
                rec->modal = applyAction(rec->modal);
            }
        };
        const bool wasMax = rec->maximizedHorz && rec->maximizedVert;
        const bool wasFs = rec->fullscreen;
        const bool wasMin = rec->minimized;
        const bool wasAbove = rec->above;
        const bool wasBelow = rec->below;
        const bool wasSticky = rec->sticky;

        handleAtom(prop1);
        handleAtom(prop2);
        if (nextAbove && nextBelow) {
            // The newer one counts, and below when both are new.
            if (wasBelow && !wasAbove) {
                nextBelow = false;
            } else {
                nextAbove = false;
            }
        }

        rec->maximizedHorz = nextMaxH;
        rec->maximizedVert = nextMaxV;
        rec->fullscreen = nextFs;
        rec->minimized = nextMin;
        rec->above = nextAbove;
        rec->below = nextBelow;
        rec->sticky = nextSticky;
        rec->demandsAttention = nextUrgent;

        if (wasAbove != nextAbove || wasBelow != nextBelow) {
            // This is a new choice, also when it is the layer that a rule gave.
            rec->ownLayer.reset();
        }
        if (nextMin && !wasMin) {
            // The later request counts.
            rec->activatesAtMap = false;
        }

        const bool nowMax = nextMaxH && nextMaxV;
        if (rec->view.isValid()) {
            m_compositor->setXwaylandViewModal(rec->view, rec->modal);
            // A view that is not mapped takes its new state at the map, together with the place that the client asked
            // for. See applyRequestsWhileUnmapped().
            const bool viewMapped = isViewMapped(*rec);
            if (viewMapped && wasMax != nowMax) {
                (void)m_compositor->setViewMaximized(rec->view, nowMax);
            }
            if (viewMapped && wasFs != nextFs) {
                (void)m_compositor->setViewFullscreen(rec->view, nextFs);
            }
            if (wasMin != nextMin) {
                (void)m_compositor->setViewMinimized(rec->view, nextMin);
            }
            if (wasAbove != nextAbove) {
                (void)m_compositor->setViewKeepAbove(rec->view, nextAbove);
            }
            // The other layer ends with the call above. A second call would end the layer that the client chose now.
            if (wasBelow != nextBelow && !nextAbove) {
                (void)m_compositor->setViewKeepBelow(rec->view, nextBelow);
            }
            if (wasSticky != nextSticky) {
                (void)m_compositor->setViewSticky(rec->view, nextSticky);
            }
        }
        writeNetWmState(*rec);
        return;
    }

    // The request can come between the map and the MapNotify, and at the first map before there is a view.
    const bool willMap = rec->mapped || rec->isMapPending;
    if (ev.type == m_atoms.netActiveWindow && !rec->overrideRedirect && (rec->view.isValid() || willMap)) {
        const ViewHot* const vh = m_compositor->views().hot(rec->view);
        if (rec->minimized || (vh && vh->minimized)) {
            // A window that becomes active shows again.
            setMinimized(*rec, false);
            writeWmState(rec->window, willMap ? kWmStateNormal : kWmStateWithdrawn);
            writeNetWmState(*rec);
        }
        const bool viewMapped = isViewMapped(*rec);
        // The old surface can still show the view. Its end takes the focus away, so the request counts for the new
        // surface too.
        rec->activatesAtMap =
            willMap && (!viewMapped || (rec->surface.isValid() && rec->surface == rec->surfaceBeforeUnmap));
        if (viewMapped) {
            // A taskbar or a tool has the source 2 there, and the window itself has 1.
            const Compositor::UserAct userActs(*m_compositor, ev.data.data32[0] == 2);
            activateView(*rec);
        }
        return;
    }

    if (ev.type == m_atoms.wmChangeState && ev.data.data32[0] == kWmStateIconic && !rec->overrideRedirect) {
        rec->activatesAtMap = false;
        setMinimized(*rec, true);
        writeWmState(rec->window, willMap ? kWmStateIconic : kWmStateWithdrawn);
        writeNetWmState(*rec);
        return;
    }

    if (ev.type == m_atoms.netWmMoveResize && rec->view.isValid()) {
        const std::uint32_t direction = ev.data.data32[2];
        // _NET_WM_MOVERESIZE_MOVE == 8, _NET_WM_MOVERESIZE_CANCEL == 11
        if (direction == 8) {
            (void)m_compositor->beginInteractiveMove(rec->view);
        } else if (direction == 11) {
            m_compositor->endInteractiveGrab(/*cancelled=*/true);
        } else if (direction <= 7) {
            // Map EWMH direction 0..7 to XDG resize edges bitmask.
            static constexpr std::uint32_t kEdgeMap[8] = {
                5u, // TOPLEFT (top=1 | left=4)
                1u, // TOP
                9u, // TOPRIGHT (top=1 | right=8)
                8u, // RIGHT
                10u, // BOTTOMRIGHT (bottom=2 | right=8)
                2u, // BOTTOM
                6u, // BOTTOMLEFT (bottom=2 | left=4)
                4u, // LEFT
            };
            (void)m_compositor->beginInteractiveResize(rec->view, kEdgeMap[direction]);
        }
    }
}

void XwaylandWm::onSyncAlarmNotify(const xcb_sync_alarm_notify_event_t& ev)
{
    const auto it = m_alarmToWindow.find(ev.alarm);
    if (it == m_alarmToWindow.end()) {
        return;
    }
    X11WindowRecord* const rec = findByWindow(it->second);
    if (!rec || !m_compositor) {
        return;
    }
    if (ev.counter_value.hi < 0) {
        return;
    }
    const std::uint64_t val =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(ev.counter_value.hi)) << 32) | ev.counter_value.lo;
    if (rec->awaitingSyncAck && val >= rec->syncValue) {
        rec->awaitingSyncAck = false;
        if (rec->view.isValid()) {
            m_compositor->onXwaylandSyncAcked(rec->view, val);
        }
    }
}

void XwaylandWm::readAllWindowProperties(X11WindowRecord& rec)
{
    readTitleProperty(rec);
    readClassProperty(rec);
    readNormalHintsProperty(rec);
    readWmHintsProperty(rec);
    readProtocolsProperty(rec);
    readSyncCounterProperty(rec);
    refreshNetWmStates(rec);
    readMotifHintsProperty(rec);
    readTransientForProperty(rec);
    readWindowTypeProperty(rec);
    readPidProperty(rec);
}

void XwaylandWm::readTitleProperty(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    auto readStringProp = [&](xcb_atom_t prop, xcb_atom_t type) -> std::string {
        const xcb_get_property_cookie_t c = xcb_get_property(m_conn, 0, rec.window, prop, type, 0, 1024);
        xcb_get_property_reply_t* const r = xcb_get_property_reply(m_conn, c, nullptr);
        if (!r) {
            return {};
        }
        std::string out;
        const int len = xcb_get_property_value_length(r);
        if (len > 0) {
            out.assign(static_cast<const char*>(xcb_get_property_value(r)), static_cast<std::size_t>(len));
        }
        std::free(r);
        return out;
    };
    std::string name = readStringProp(m_atoms.netWmName, m_atoms.utf8String);
    if (name.empty()) {
        name = readStringProp(XCB_ATOM_WM_NAME, XCB_ATOM_ANY);
    }
    rec.title = std::move(name);
}

void XwaylandWm::readClassProperty(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    xcb_icccm_get_wm_class_reply_t reply{};
    if (xcb_icccm_get_wm_class_reply(m_conn, xcb_icccm_get_wm_class(m_conn, rec.window), &reply, nullptr) != 0) {
        rec.instanceName = reply.instance_name ? reply.instance_name : "";
        rec.appId = (reply.class_name && reply.class_name[0] != '\0') ? reply.class_name : rec.instanceName;
        xcb_icccm_get_wm_class_reply_wipe(&reply);
    }
}

void XwaylandWm::readNormalHintsProperty(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    xcb_size_hints_t sh{};
    if (xcb_icccm_get_wm_normal_hints_reply(m_conn, xcb_icccm_get_wm_normal_hints(m_conn, rec.window), &sh, nullptr)
        == 0) {
        // No WM_NORMAL_HINTS (never set, or deleted): the window asks for no size limits.
        rec.rawX11SizeHints = {};
        rec.logicalSizeHints = convertHintsToLogical(rec.rawX11SizeHints);
        return;
    }
    ViewSizeHints hints{};
    const bool hasMin = (sh.flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) != 0;
    const bool hasBase = (sh.flags & XCB_ICCCM_SIZE_HINT_BASE_SIZE) != 0;
    if (hasMin) {
        hints.minWidth = std::max<std::int32_t>(0, sh.min_width);
        hints.minHeight = std::max<std::int32_t>(0, sh.min_height);
    }
    if ((sh.flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) != 0) {
        hints.maxWidth = std::max<std::int32_t>(0, sh.max_width);
        hints.maxHeight = std::max<std::int32_t>(0, sh.max_height);
    }
    if (hasBase) {
        hints.baseWidth = std::max<std::int32_t>(0, sh.base_width);
        hints.baseHeight = std::max<std::int32_t>(0, sh.base_height);
    }
    // ICCCM 4.1.2.3: without a minimum size the base size takes its place, and the other way.
    if (hasBase && !hasMin) {
        hints.minWidth = hints.baseWidth;
        hints.minHeight = hints.baseHeight;
    } else if (hasMin && !hasBase) {
        hints.baseWidth = hints.minWidth;
        hints.baseHeight = hints.minHeight;
    }
    if ((sh.flags & XCB_ICCCM_SIZE_HINT_P_RESIZE_INC) != 0) {
        hints.widthInc = std::max<std::int32_t>(0, sh.width_inc);
        hints.heightInc = std::max<std::int32_t>(0, sh.height_inc);
    }
    if ((sh.flags & XCB_ICCCM_SIZE_HINT_P_ASPECT) != 0) {
        if (sh.min_aspect_num > 0 && sh.min_aspect_den > 0) {
            hints.minAspectNum = sh.min_aspect_num;
            hints.minAspectDen = sh.min_aspect_den;
        }
        if (sh.max_aspect_num > 0 && sh.max_aspect_den > 0) {
            hints.maxAspectNum = sh.max_aspect_num;
            hints.maxAspectDen = sh.max_aspect_den;
        }
    }
    hints.fixedSize = (hints.minWidth > 0 && hints.minHeight > 0 && hints.minWidth == hints.maxWidth
                       && hints.minHeight == hints.maxHeight);
    rec.rawX11SizeHints = hints;
    rec.logicalSizeHints = convertHintsToLogical(hints);
}

void XwaylandWm::readWmHintsProperty(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    // The client can delete its hints.
    rec.startsIconic = false;
    xcb_icccm_wm_hints_t hints{};
    if (xcb_icccm_get_wm_hints_reply(m_conn, xcb_icccm_get_wm_hints(m_conn, rec.window), &hints, nullptr) != 0) {
        if ((hints.flags & XCB_ICCCM_WM_HINT_INPUT) != 0) {
            rec.inputHint = (hints.input != 0);
        }
        rec.demandsAttention = ((hints.flags & XCB_ICCCM_WM_HINT_X_URGENCY) != 0);
        rec.startsIconic =
            (hints.flags & XCB_ICCCM_WM_HINT_STATE) != 0 && hints.initial_state == XCB_ICCCM_WM_STATE_ICONIC;
    }
}

void XwaylandWm::readProtocolsProperty(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    xcb_icccm_get_wm_protocols_reply_t protos{};
    if (xcb_icccm_get_wm_protocols_reply(m_conn, xcb_icccm_get_wm_protocols(m_conn, rec.window, m_atoms.wmProtocols),
                                         &protos, nullptr)
        == 0) {
        return;
    }
    rec.supportsDeleteWindow = false;
    rec.supportsTakeFocus = false;
    rec.supportsSyncRequest = false;
    for (std::uint32_t i = 0; i < protos.atoms_len; ++i) {
        if (protos.atoms[i] == m_atoms.wmDeleteWindow) {
            rec.supportsDeleteWindow = true;
        } else if (protos.atoms[i] == m_atoms.wmTakeFocus) {
            rec.supportsTakeFocus = true;
        } else if (protos.atoms[i] == m_atoms.netWmSyncRequest) {
            rec.supportsSyncRequest = true;
        }
    }
    xcb_icccm_get_wm_protocols_reply_wipe(&protos);
}

void XwaylandWm::readSyncCounterProperty(X11WindowRecord& rec)
{
    if (!m_conn || !m_hasSync) {
        return;
    }
    const xcb_get_property_cookie_t c =
        xcb_get_property(m_conn, 0, rec.window, m_atoms.netWmSyncRequestCounter, XCB_ATOM_CARDINAL, 0, 2);
    xcb_get_property_reply_t* const r = xcb_get_property_reply(m_conn, c, nullptr);
    if (!r) {
        return;
    }
    const int len = xcb_get_property_value_length(r);
    if (len >= static_cast<int>(sizeof(xcb_sync_counter_t))) {
        const auto* counters = static_cast<const xcb_sync_counter_t*>(xcb_get_property_value(r));
        const xcb_sync_counter_t nextCounter = counters[0];
        if (nextCounter != rec.syncCounter) {
            if (rec.syncAlarm != XCB_NONE) {
                m_alarmToWindow.erase(rec.syncAlarm);
                xcb_sync_destroy_alarm(m_conn, rec.syncAlarm);
                rec.syncAlarm = XCB_NONE;
            }
            rec.syncCounter = nextCounter;
        }
    }
    std::free(r);
}

bool XwaylandWm::isStateWriteOfClient(X11WindowRecord& rec, std::uint16_t sequence)
{
    if (!rec.isStateWritePending) {
        return true;
    }
    // An event has the sequence number of the last request of the WM that the server had. The first event with the
    // number of the write is the one of that write, and an older event is of a value that the write replaced.
    const auto age = static_cast<std::int16_t>(static_cast<std::uint16_t>(sequence - rec.lastStateWriteSequence));
    rec.isStateWritePending = age < 0;
    return age > 0;
}

void XwaylandWm::refreshNetWmStates(X11WindowRecord& rec)
{
    if (rec.hasUnwrittenStates) {
        // The property is older than the record. A later write of the client has its own event.
        (void)takeOwnLayer(rec);
    } else {
        readNetWmStateProperty(rec);
    }
}

void XwaylandWm::readNetWmStateProperty(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    const xcb_get_property_cookie_t c =
        xcb_get_property(m_conn, 0, rec.window, m_atoms.netWmState, XCB_ATOM_ATOM, 0, 32);
    xcb_get_property_reply_t* const r = xcb_get_property_reply(m_conn, c, nullptr);
    if (!r) {
        return;
    }
    const std::size_t n = static_cast<std::size_t>(xcb_get_property_value_length(r)) / sizeof(xcb_atom_t);
    const auto* atoms = static_cast<const xcb_atom_t*>(xcb_get_property_value(r));
    rec.maximizedHorz = false;
    rec.maximizedVert = false;
    rec.fullscreen = false;
    rec.minimized = false;
    rec.modal = false;
    rec.above = false;
    rec.below = false;
    rec.sticky = false;
    rec.demandsAttention = false;
    for (std::size_t i = 0; i < n; ++i) {
        if (atoms[i] == m_atoms.netWmStateMaximizedHorz) {
            rec.maximizedHorz = true;
        } else if (atoms[i] == m_atoms.netWmStateMaximizedVert) {
            rec.maximizedVert = true;
        } else if (atoms[i] == m_atoms.netWmStateFullscreen) {
            rec.fullscreen = true;
        } else if (atoms[i] == m_atoms.netWmStateHidden) {
            rec.minimized = true;
        } else if (atoms[i] == m_atoms.netWmStateModal) {
            rec.modal = true;
        } else if (atoms[i] == m_atoms.netWmStateAbove) {
            rec.above = true;
        } else if (atoms[i] == m_atoms.netWmStateBelow) {
            rec.below = true;
        } else if (atoms[i] == m_atoms.netWmStateSticky) {
            rec.sticky = true;
        } else if (atoms[i] == m_atoms.netWmStateDemandsAttention) {
            rec.demandsAttention = true;
        }
    }
    std::free(r);
    if (m_compositor) {
        m_compositor->setXwaylandViewModal(rec.view, rec.modal);
    }
    if (takeOwnLayer(rec)) {
        // The next read must not find the layer of the rule.
        writeNetWmState(rec);
    }
}

void XwaylandWm::readMotifHintsProperty(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    const xcb_get_property_cookie_t c =
        xcb_get_property(m_conn, 0, rec.window, m_atoms.motifWmHints, XCB_ATOM_ANY, 0, 5);
    xcb_get_property_reply_t* const r = xcb_get_property_reply(m_conn, c, nullptr);
    if (!r) {
        return;
    }
    if (xcb_get_property_value_length(r) >= static_cast<int>(sizeof(std::uint32_t) * 3)) {
        MotifWmHints hints{};
        std::memcpy(&hints, xcb_get_property_value(r),
                    std::min<std::size_t>(sizeof(hints), static_cast<std::size_t>(xcb_get_property_value_length(r))));
        if ((hints.flags & kMotifHintsDecorations) != 0) {
            rec.noDecorations = (hints.decorations == 0);
        }
    }
    std::free(r);
}

void XwaylandWm::readTransientForProperty(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    rec.transientFor = XCB_WINDOW_NONE;
    xcb_window_t parent = XCB_WINDOW_NONE;
    if (xcb_icccm_get_wm_transient_for_reply(m_conn, xcb_icccm_get_wm_transient_for(m_conn, rec.window), &parent,
                                             nullptr)
        != 0) {
        rec.transientFor = parent;
    }
}

void XwaylandWm::readWindowTypeProperty(X11WindowRecord& rec)
{
    rec.isSpecialType = false;
    if (!m_conn) {
        return;
    }
    const std::array<xcb_atom_t, 12> special{
        m_atoms.netWmWindowTypeDialog,    m_atoms.netWmWindowTypeUtility, m_atoms.netWmWindowTypeToolbar,
        m_atoms.netWmWindowTypeSplash,    m_atoms.netWmWindowTypeMenu,    m_atoms.netWmWindowTypeDropdownMenu,
        m_atoms.netWmWindowTypePopupMenu, m_atoms.netWmWindowTypeTooltip, m_atoms.netWmWindowTypeNotification,
        m_atoms.netWmWindowTypeDnd,       m_atoms.netWmWindowTypeDock,    m_atoms.netWmWindowTypeDesktop,
    };
    const xcb_get_property_cookie_t c =
        xcb_get_property(m_conn, 0, rec.window, m_atoms.netWmWindowType, XCB_ATOM_ATOM, 0, 32);
    xcb_get_property_reply_t* const r = xcb_get_property_reply(m_conn, c, nullptr);
    if (!r) {
        return;
    }
    if (r->format == 32) {
        const std::span<const xcb_atom_t> types(static_cast<const xcb_atom_t*>(xcb_get_property_value(r)),
                                                static_cast<std::size_t>(xcb_get_property_value_length(r))
                                                    / sizeof(xcb_atom_t));
        // The client lists its types in the order of preference, and it can name types that nobody else knows.
        for (const xcb_atom_t type : types) {
            if (type == m_atoms.netWmWindowTypeNormal) {
                break;
            }
            if (std::ranges::contains(special, type)) {
                rec.isSpecialType = true;
                break;
            }
        }
    }
    std::free(r);
}

void XwaylandWm::syncSecondaryView(const X11WindowRecord& rec)
{
    if (!m_compositor) {
        return;
    }
    const auto sync = [this](const X11WindowRecord& window) {
        if (window.view.isValid()) {
            const auto parent = m_windows.find(window.transientFor);
            m_compositor->setXwaylandViewSecondary(window.view,
                                                   window.isSpecialType || window.transientFor != XCB_WINDOW_NONE,
                                                   parent != m_windows.end() ? parent->second.view : ViewId{});
            m_compositor->setXwaylandViewModal(window.view, window.modal);
        }
    };
    sync(rec);
    // A dialog can have its view before its parent has one.
    for (const auto& [id, other] : m_windows) {
        if (other.transientFor == rec.window) {
            sync(other);
        }
    }
}

void XwaylandWm::readPidProperty(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    const xcb_get_property_cookie_t c =
        xcb_get_property(m_conn, 0, rec.window, m_atoms.netWmPid, XCB_ATOM_CARDINAL, 0, 1);
    xcb_get_property_reply_t* const r = xcb_get_property_reply(m_conn, c, nullptr);
    if (!r) {
        return;
    }
    if (xcb_get_property_value_length(r) >= static_cast<int>(sizeof(std::uint32_t))) {
        std::memcpy(&rec.pid, xcb_get_property_value(r), sizeof(std::uint32_t));
    }
    std::free(r);
    if (m_compositor && rec.view.isValid()) {
        m_compositor->setXwaylandProcessId(rec.view, static_cast<std::int32_t>(rec.pid));
    }
}

void XwaylandWm::writeNetWmState(X11WindowRecord& rec)
{
    if (!m_conn) {
        return;
    }
    rec.hasUnwrittenStates = !rec.mapped;
    if (rec.hasUnwrittenStates) {
        return;
    }
    // The client can have unmapped its window and written the states for the next map, and the events of that still
    // wait. A write now would replace those states.
    if (hasUnreadUnmap(rec.window)) {
        rec.hasUnwrittenStates = true;
        return;
    }
    std::vector<xcb_atom_t> states;
    if (rec.maximizedHorz) {
        states.push_back(m_atoms.netWmStateMaximizedHorz);
    }
    if (rec.maximizedVert) {
        states.push_back(m_atoms.netWmStateMaximizedVert);
    }
    if (rec.fullscreen) {
        states.push_back(m_atoms.netWmStateFullscreen);
    }
    if (rec.minimized) {
        states.push_back(m_atoms.netWmStateHidden);
    }
    if (rec.modal) {
        states.push_back(m_atoms.netWmStateModal);
    }
    if (rec.above) {
        states.push_back(m_atoms.netWmStateAbove);
    }
    if (rec.below) {
        states.push_back(m_atoms.netWmStateBelow);
    }
    if (rec.sticky) {
        states.push_back(m_atoms.netWmStateSticky);
    }
    if (rec.demandsAttention) {
        states.push_back(m_atoms.netWmStateDemandsAttention);
    }
    const xcb_void_cookie_t cookie =
        xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, rec.window, m_atoms.netWmState, XCB_ATOM_ATOM, 32,
                            static_cast<std::uint32_t>(states.size()), states.empty() ? nullptr : states.data());
    rec.lastStateWriteSequence = static_cast<std::uint16_t>(cookie.sequence);
    rec.isStateWritePending = true;
    // A write that waits in the buffer could still replace the states that the client writes after its next unmap.
    flush();
}

void XwaylandWm::writeWmState(xcb_window_t win, std::uint32_t state)
{
    if (!m_conn) {
        return;
    }
    const std::uint32_t data[2] = {state, XCB_WINDOW_NONE};
    xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, win, m_atoms.wmState, m_atoms.wmState, 32, 2, data);
}

void XwaylandWm::sendConfigureWindow(X11WindowRecord& rec, const RectI& x11Rect, bool sendSyntheticNotify)
{
    if (!m_conn) {
        return;
    }
    rec.x11Geometry = x11Rect;
    // A managed window has no X border (ICCCM 4.1.5: the synthetic ConfigureNotify below then
    // tells the truth), and the compositor draws no pixels outside the surface.
    const std::uint32_t vals[5] = {
        static_cast<std::uint32_t>(x11Rect.x),
        static_cast<std::uint32_t>(x11Rect.y),
        static_cast<std::uint32_t>(std::max<std::int32_t>(1, x11Rect.width)),
        static_cast<std::uint32_t>(std::max<std::int32_t>(1, x11Rect.height)),
        0,
    };
    const std::uint16_t mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH
        | XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_BORDER_WIDTH;
    const xcb_void_cookie_t cookie = xcb_configure_window(m_conn, rec.window, mask, vals);
    rec.lastConfigureSequence = static_cast<std::uint16_t>(cookie.sequence);
    rec.hasConfigureSequence = true;

    if (sendSyntheticNotify) {
        xcb_configure_notify_event_t notify{};
        notify.response_type = XCB_CONFIGURE_NOTIFY;
        notify.event = rec.window;
        notify.window = rec.window;
        notify.above_sibling = XCB_WINDOW_NONE;
        notify.x = static_cast<std::int16_t>(std::clamp<std::int32_t>(x11Rect.x, -32768, 32767));
        notify.y = static_cast<std::int16_t>(std::clamp<std::int32_t>(x11Rect.y, -32768, 32767));
        notify.width = static_cast<std::uint16_t>(std::clamp<std::int32_t>(x11Rect.width, 1, 65535));
        notify.height = static_cast<std::uint16_t>(std::clamp<std::int32_t>(x11Rect.height, 1, 65535));
        notify.border_width = 0;
        notify.override_redirect = rec.overrideRedirect ? 1 : 0;
        xcb_send_event(m_conn, 0, rec.window, XCB_EVENT_MASK_STRUCTURE_NOTIFY, reinterpret_cast<const char*>(&notify));
    }
}

bool XwaylandWm::sendSyncRequest(X11WindowRecord& rec, std::uint64_t& outSerial)
{
    outSerial = 0;
    if (!m_conn || !m_hasSync || !rec.supportsSyncRequest || rec.syncCounter == XCB_NONE) {
        return false;
    }
    ++rec.syncValue;
    if (rec.syncValue == 0) {
        rec.syncValue = 1;
    }
    const std::uint32_t lo = static_cast<std::uint32_t>(rec.syncValue & 0xFFFFFFFFULL);
    const std::int32_t hi = static_cast<std::int32_t>((rec.syncValue >> 32) & 0xFFFFFFFFULL);

    const std::uint32_t alarmMask = XCB_SYNC_CA_COUNTER | XCB_SYNC_CA_VALUE_TYPE | XCB_SYNC_CA_VALUE
        | XCB_SYNC_CA_TEST_TYPE | XCB_SYNC_CA_DELTA | XCB_SYNC_CA_EVENTS;
    const std::uint32_t alarmValues[] = {
        rec.syncCounter,
        XCB_SYNC_VALUETYPE_ABSOLUTE,
        static_cast<std::uint32_t>(hi),
        lo,
        XCB_SYNC_TESTTYPE_POSITIVE_COMPARISON,
        0u,
        0u,
        1u,
    };
    if (rec.syncAlarm == XCB_NONE) {
        rec.syncAlarm = xcb_generate_id(m_conn);
        xcb_sync_create_alarm(m_conn, rec.syncAlarm, alarmMask, alarmValues);
        m_alarmToWindow[rec.syncAlarm] = rec.window;
    } else {
        xcb_sync_change_alarm(m_conn, rec.syncAlarm, alarmMask, alarmValues);
    }

    sendClientMessage32(rec.window, m_atoms.wmProtocols, m_atoms.netWmSyncRequest, XCB_CURRENT_TIME, lo,
                        static_cast<std::uint32_t>(hi), 0u);
    rec.awaitingSyncAck = true;
    outSerial = rec.syncValue;
    return true;
}

void XwaylandWm::sendClientMessage32(xcb_window_t target, xcb_atom_t type, std::uint32_t d0, std::uint32_t d1,
                                     std::uint32_t d2, std::uint32_t d3, std::uint32_t d4)
{
    if (!m_conn) {
        return;
    }
    xcb_client_message_event_t ev{};
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = target;
    ev.type = type;
    ev.data.data32[0] = d0;
    ev.data.data32[1] = d1;
    ev.data.data32[2] = d2;
    ev.data.data32[3] = d3;
    ev.data.data32[4] = d4;
    xcb_send_event(m_conn, 0, target, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&ev));
}

void XwaylandWm::associateSurfaceWithWindow(X11WindowRecord& rec, SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    if (rec.surface.isValid() && rec.surface != surfaceId) {
        m_surfaceToWindow.erase(rec.surface);
    }
    rec.surface = surfaceId;
    m_surfaceToWindow[surfaceId] = rec.window;

    if (rec.overrideRedirect) {
        if (rec.mapped) {
            m_compositor->mapXwaylandOverrideRedirect(surfaceId, x11ToLogical(rec.x11Geometry));
        }
    } else {
        if (!rec.view.isValid()) {
            const RectI logical = x11ToLogical(rec.x11Geometry);
            rec.view = m_compositor->createXwaylandView(surfaceId, logical, rec.title, rec.appId, rec.logicalSizeHints);
            m_viewToWindow[rec.view] = rec.window;
            m_compositor->setXwaylandProcessId(rec.view, static_cast<std::int32_t>(rec.pid));
            syncSecondaryView(rec);
            if (rec.noDecorations) {
                (void)m_compositor->setViewClientNoBorder(rec.view, true);
            }
        } else {
            m_compositor->attachXwaylandViewSurface(rec.view, surfaceId);
        }
        syncMappedState(rec);
    }
}

bool XwaylandWm::isViewMapped(const X11WindowRecord& rec) const
{
    const ViewHot* const vh = m_compositor && rec.view.isValid() ? m_compositor->views().hot(rec.view) : nullptr;
    return vh && vh->mapped;
}

void XwaylandWm::setMinimized(X11WindowRecord& rec, bool minimized)
{
    rec.minimized = minimized;
    (void)m_compositor->setViewMinimized(rec.view, minimized);
}

void XwaylandWm::applyRequestsWhileUnmapped(X11WindowRecord& rec)
{
    const std::uint16_t asked = std::exchange(rec.askedMask, std::uint16_t{0});
    const bool inState = m_compositor->isViewMaximized(rec.view) || m_compositor->isViewFullscreen(rec.view);
    // Each change of a state writes the states of the view to the record, but the record has what the client asks for.
    const bool maximizedHorz = rec.maximizedHorz;
    const bool maximizedVert = rec.maximizedVert;
    const bool maximized = maximizedHorz && maximizedVert;
    const bool fullscreen = rec.fullscreen;
    const bool minimized = rec.minimized;
    const bool stateEnds = !fullscreen && !maximized;
    if (!inState && stateEnds) {
        return;
    }
    // A size without a position does not choose an output.
    if (stateEnds ? asked != 0 : inState && (asked & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y)) != 0) {
        RectI place = m_compositor->placeOfState(rec.view);
        const auto take = [asked](std::uint16_t bit, std::int32_t& value, std::int32_t next) {
            value = (asked & bit) ? next : value;
        };
        take(XCB_CONFIG_WINDOW_X, place.x, rec.askedGeometry.x);
        take(XCB_CONFIG_WINDOW_Y, place.y, rec.askedGeometry.y);
        take(XCB_CONFIG_WINDOW_WIDTH, place.width, rec.askedGeometry.width);
        take(XCB_CONFIG_WINDOW_HEIGHT, place.height, rec.askedGeometry.height);
        m_compositor->setPlaceOfUnmappedState(
            rec.view, stateEnds ? clampRectToSizeHints(place, rec.logicalSizeHints) : place, stateEnds);
    }

    if (!fullscreen) {
        (void)m_compositor->setViewFullscreen(rec.view, false);
    }
    if (!maximized) {
        (void)m_compositor->setViewMaximized(rec.view, false);
    }
    // A new state also begins before the map, so placement never sees the window without one.
    if (maximized) {
        (void)m_compositor->setViewMaximized(rec.view, true);
    }
    if (fullscreen) {
        (void)m_compositor->setViewFullscreen(rec.view, true);
    }
    rec.maximizedHorz = maximizedHorz;
    rec.maximizedVert = maximizedVert;
    rec.fullscreen = fullscreen;
    rec.minimized = minimized;
    writeNetWmState(rec);
    if (const ViewHot* const vh = m_compositor->views().hot(rec.view); vh && stateEnds) {
        // The place can be the same as the old area, and then the compositor sent nothing. The client can have another
        // size since its request.
        if (const RectI geometry = logicalToX11(vh->geometry); geometry != rec.x11Geometry) {
            sendConfigureWindow(rec, geometry, /*sendSyntheticNotify=*/true);
            flush();
        }
    }
}

bool XwaylandWm::takeOwnLayer(X11WindowRecord& rec)
{
    const auto& own = rec.ownLayer;
    if (!own || rec.above != own->ruleAbove || rec.below != own->ruleBelow
        || (own->above == own->ruleAbove && own->below == own->ruleBelow)) {
        return false;
    }
    rec.above = own->above;
    rec.below = own->below;
    return true;
}

void XwaylandWm::applyStatesBeforeMap(X11WindowRecord& rec)
{
    // A new surface can replace the old one while the window stays mapped, and then nothing read the property.
    (void)takeOwnLayer(rec);
    rec.ownLayer.reset();
    // Each change writes the states of the view to the record, but the record has what the client asks for.
    const bool sticky = rec.sticky;
    const bool above = rec.above;
    const bool below = rec.below && !above;
    rec.below = below;
    if (rec.minimized) {
        setMinimized(rec, true);
    }
    // The property of a window that was mapped has each of these states of the view, so the client removed a state that
    // is not there. The window rules apply again at the map.
    const bool isAgain = std::exchange(rec.hasViewMapped, true);
    if (sticky || isAgain) {
        (void)m_compositor->setViewSticky(rec.view, sticky);
    }
    if (above || isAgain) {
        (void)m_compositor->setViewKeepAbove(rec.view, above);
    }
    if (below || isAgain) {
        (void)m_compositor->setViewKeepBelow(rec.view, below);
    }
    writeNetWmState(rec);
}

void XwaylandWm::syncMappedState(X11WindowRecord& rec)
{
    if (!m_compositor) {
        return;
    }
    if (rec.overrideRedirect) {
        if (rec.surface.isValid()) {
            if (rec.mapped) {
                m_compositor->mapXwaylandOverrideRedirect(rec.surface, x11ToLogical(rec.x11Geometry));
            } else {
                m_compositor->unmapXwaylandOverrideRedirect(rec.surface);
            }
        }
        return;
    }

    if (rec.mapped && !rec.view.isValid() && rec.surface.isValid()) {
        const RectI logical = x11ToLogical(rec.x11Geometry);
        rec.view = m_compositor->createXwaylandView(rec.surface, logical, rec.title, rec.appId, rec.logicalSizeHints);
        m_viewToWindow[rec.view] = rec.window;
        m_compositor->setXwaylandProcessId(rec.view, static_cast<std::int32_t>(rec.pid));
        syncSecondaryView(rec);
        if (rec.noDecorations) {
            (void)m_compositor->setViewClientNoBorder(rec.view, true);
        }
    }
    if (rec.view.isValid()) {
        const SurfaceHot* const sh = rec.surface.isValid() ? m_compositor->surfaces().hot(rec.surface) : nullptr;
        const bool surfaceReady = (sh && sh->committed.mapped);
        const bool wasViewMapped = isViewMapped(rec);
        if (rec.mapped && surfaceReady && !wasViewMapped) {
            applyRequestsWhileUnmapped(rec);
            applyStatesBeforeMap(rec);
        }
        m_compositor->setXwaylandViewMapped(rec.view, rec.mapped && surfaceReady);
        if (rec.mapped && surfaceReady) {
            if (rec.maximizedHorz && rec.maximizedVert) {
                (void)m_compositor->setViewMaximized(rec.view, true);
            }
            if (rec.fullscreen) {
                (void)m_compositor->setViewFullscreen(rec.view, true);
            }
            if (rec.activatesAtMap && !wasViewMapped && isViewMapped(rec)) {
                // The end of the old surface unmaps the view again, and then the request counts for the new surface.
                rec.activatesAtMap = rec.surface == rec.surfaceBeforeUnmap;
                if (!rec.minimized) {
                    activateView(rec);
                }
            }
        }
    }
}

void XwaylandWm::activateView(const X11WindowRecord& rec)
{
    if (!m_compositor->isViewVisibleOnActiveWorkspace(rec.view)) {
        // A window of another workspace asks for attention, as in handleSurfaceActivationRequest(). The active window
        // keeps the focus.
        (void)m_compositor->setViewUrgent(rec.view, true);
        return;
    }
    m_compositor->raiseView(rec.view);
    m_compositor->focusView(rec.view);
}

void XwaylandWm::destroyWindowRecord(xcb_window_t win)
{
    const auto it = m_windows.find(win);
    if (it == m_windows.end()) {
        return;
    }
    X11WindowRecord rec = std::move(it->second);
    m_windows.erase(it);

    if (rec.surfaceSerial != 0) {
        if (const auto sit = m_pendingSerialToWindow.find(rec.surfaceSerial);
            sit != m_pendingSerialToWindow.end() && sit->second == win) {
            m_pendingSerialToWindow.erase(sit);
        }
    }
    if (rec.syncAlarm != XCB_NONE) {
        m_alarmToWindow.erase(rec.syncAlarm);
        if (m_conn) {
            xcb_sync_destroy_alarm(m_conn, rec.syncAlarm);
        }
    }
    if (rec.surface.isValid()) {
        m_surfaceToWindow.erase(rec.surface);
        if (rec.overrideRedirect && m_compositor) {
            m_compositor->unmapXwaylandOverrideRedirect(rec.surface);
        }
    }
    if (rec.view.isValid()) {
        m_viewToWindow.erase(rec.view);
        if (m_compositor) {
            m_compositor->destroyXwaylandView(rec.view);
        }
    }
    if (m_activeWindow == win) {
        m_activeWindow = XCB_WINDOW_NONE;
        if (m_conn && m_screen) {
            const xcb_window_t noneWin = XCB_WINDOW_NONE;
            xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netActiveWindow, XCB_ATOM_WINDOW,
                                32, 1, &noneWin);
        }
    }
    updateClientListProperties();
}

X11WindowRecord* XwaylandWm::findByWindow(xcb_window_t win) noexcept
{
    const auto it = m_windows.find(win);
    return it != m_windows.end() ? &it->second : nullptr;
}

X11WindowRecord* XwaylandWm::findByView(ViewId viewId) noexcept
{
    const auto it = m_viewToWindow.find(viewId);
    if (it == m_viewToWindow.end()) {
        return nullptr;
    }
    return findByWindow(it->second);
}

xcb_window_t XwaylandWm::windowForSurface(SurfaceId surfaceId) const noexcept
{
    const auto it = m_surfaceToWindow.find(surfaceId);
    return it != m_surfaceToWindow.end() ? it->second : static_cast<xcb_window_t>(XCB_WINDOW_NONE);
}

xcb_window_t XwaylandWm::windowForView(ViewId viewId) const noexcept
{
    const auto it = m_viewToWindow.find(viewId);
    return it != m_viewToWindow.end() ? it->second : static_cast<xcb_window_t>(XCB_WINDOW_NONE);
}

void XwaylandWm::onSurfaceSerialCommitted(SurfaceId surfaceId, std::uint64_t serial)
{
    if (!surfaceId.isValid() || serial == 0) {
        return;
    }
    if (const auto winIt = m_pendingSerialToWindow.find(serial); winIt != m_pendingSerialToWindow.end()) {
        const xcb_window_t win = winIt->second;
        m_pendingSerialToWindow.erase(winIt);
        if (X11WindowRecord* const rec = findByWindow(win)) {
            associateSurfaceWithWindow(*rec, surfaceId);
            return;
        }
    }
    m_pendingSerialToSurface[serial] = surfaceId;
}

void XwaylandWm::onSurfaceCommitted(SurfaceId surfaceId)
{
    const auto it = m_surfaceToWindow.find(surfaceId);
    if (it == m_surfaceToWindow.end()) {
        return;
    }
    if (X11WindowRecord* const rec = findByWindow(it->second)) {
        syncMappedState(*rec);
    }
}

void XwaylandWm::onSurfaceDestroyed(SurfaceId surfaceId)
{
    for (auto it = m_pendingSerialToSurface.begin(); it != m_pendingSerialToSurface.end();) {
        if (it->second == surfaceId) {
            it = m_pendingSerialToSurface.erase(it);
        } else {
            ++it;
        }
    }
    const auto it = m_surfaceToWindow.find(surfaceId);
    if (it == m_surfaceToWindow.end()) {
        return;
    }
    const xcb_window_t win = it->second;
    m_surfaceToWindow.erase(it);
    if (X11WindowRecord* const rec = findByWindow(win)) {
        rec->surface = {};
        if (!rec->overrideRedirect && rec->view.isValid() && m_compositor) {
            m_compositor->setXwaylandViewMapped(rec->view, false);
        }
    }
}

void XwaylandWm::onViewActivated(ViewId viewId, bool active)
{
    if (!m_conn || !m_screen) {
        return;
    }
    X11WindowRecord* const rec = findByView(viewId);
    if (!rec) {
        return;
    }
    if (active) {
        m_activeWindow = rec->window;
        if (rec->inputHint) {
            xcb_set_input_focus(m_conn, XCB_INPUT_FOCUS_POINTER_ROOT, rec->window, XCB_CURRENT_TIME);
        }
        if (rec->supportsTakeFocus) {
            sendClientMessage32(rec->window, m_atoms.wmProtocols, m_atoms.wmTakeFocus, XCB_CURRENT_TIME);
        }
        xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netActiveWindow, XCB_ATOM_WINDOW, 32,
                            1, &rec->window);
    } else if (m_activeWindow == rec->window) {
        m_activeWindow = XCB_WINDOW_NONE;
        const xcb_window_t noneWin = XCB_WINDOW_NONE;
        xcb_change_property(m_conn, XCB_PROP_MODE_REPLACE, m_screen->root, m_atoms.netActiveWindow, XCB_ATOM_WINDOW, 32,
                            1, &noneWin);
        xcb_set_input_focus(m_conn, XCB_INPUT_FOCUS_POINTER_ROOT, XCB_INPUT_FOCUS_NONE, XCB_CURRENT_TIME);
    }
    flush();
}

void XwaylandWm::onViewConfigure(ViewId viewId, const RectI& logicalGeom, bool /*interactive*/)
{
    X11WindowRecord* const rec = findByView(viewId);
    if (!rec || !m_conn) {
        return;
    }
    sendConfigureWindow(*rec, logicalToX11(logicalGeom), /*sendSyntheticNotify=*/true);
    flush();
}

bool XwaylandWm::onBeginTransactionConfigure(ViewId viewId, const RectI& logicalGeom, bool /*resizing*/,
                                             std::uint64_t& outSyncSerial)
{
    outSyncSerial = 0;
    X11WindowRecord* const rec = findByView(viewId);
    if (!rec || !m_conn) {
        return false;
    }
    const bool waitingSync = sendSyncRequest(*rec, outSyncSerial);
    sendConfigureWindow(*rec, logicalToX11(logicalGeom), /*sendSyntheticNotify=*/true);
    flush();
    return waitingSync;
}

void XwaylandWm::onEndTransactionConfigure(ViewId viewId, std::uint64_t syncSerial)
{
    // The layout no longer waits for the ack. A client that never acks would else keep its
    // ConfigureNotify ignored (onConfigureNotify) for good. A late ack finds nothing to wait for.
    // A newer layout can have sent a newer request already (an observer of the old layout's
    // geometry can start one), and that request still waits.
    X11WindowRecord* const rec = findByView(viewId);
    if (rec && rec->syncValue == syncSerial) {
        rec->awaitingSyncAck = false;
    }
}

void XwaylandWm::onViewStateChanged(ViewId viewId, bool maximized, bool fullscreen, bool minimized)
{
    X11WindowRecord* const rec = findByView(viewId);
    if (!rec || !m_conn) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(viewId);
    if (!vh) {
        return;
    }
    using States = X11WindowRecord::ViewStates;
    const States now{maximized, fullscreen, minimized, vh->keepAbove, vh->keepBelow, vh->sticky};
    const States last = std::exchange(rec->viewStates, now);
    // While the view is not mapped, the record has what the client asks for, and the view can still have its old
    // states. Then only a state that changes now is new.
    const auto isNew = [&](bool States::* state) {
        return vh->mapped || now.*state != last.*state;
    };
    const bool isUnmapping = m_compositor->isXwaylandViewUnmapping(viewId);
    if (isUnmapping) {
        // The rules end. The client can have written new states already, so the property does not change here.
        rec->ownLayer = X11WindowRecord::OwnLayer{vh->keepAbove, vh->keepBelow, rec->above, rec->below};
        if (!isNew(&States::maximized) && !isNew(&States::fullscreen) && !isNew(&States::minimized)) {
            return;
        }
    }
    if (isNew(&States::maximized) && (rec->maximizedHorz && rec->maximizedVert) != maximized) {
        rec->maximizedHorz = maximized;
        rec->maximizedVert = maximized;
    }
    if (isNew(&States::fullscreen)) {
        rec->fullscreen = fullscreen;
    }
    if (isNew(&States::minimized)) {
        rec->minimized = minimized;
    }
    if (!isUnmapping) {
        rec->sticky = isNew(&States::sticky) ? now.sticky : rec->sticky;
        const bool isNewAbove = isNew(&States::above);
        const bool isNewBelow = isNew(&States::below);
        if (!vh->mapped && (isNewAbove || isNewBelow)) {
            // This choice is newer than the layer from before the rule.
            (void)takeOwnLayer(*rec);
            rec->ownLayer.reset();
        }
        rec->above = isNewAbove ? now.above : rec->above && !(isNewBelow && now.below);
        rec->below = isNewBelow ? now.below : rec->below && !(isNewAbove && now.above);
    }
    writeNetWmState(*rec);
    const bool willMap = rec->mapped || rec->isMapPending;
    writeWmState(rec->window, !willMap ? kWmStateWithdrawn : (rec->minimized ? kWmStateIconic : kWmStateNormal));
    flush();
}

void XwaylandWm::onViewClose(ViewId viewId)
{
    X11WindowRecord* const rec = findByView(viewId);
    if (!rec || !m_conn) {
        return;
    }
    if (rec->supportsDeleteWindow) {
        sendClientMessage32(rec->window, m_atoms.wmProtocols, m_atoms.wmDeleteWindow, XCB_CURRENT_TIME);
    } else {
        xcb_kill_client(m_conn, rec->window);
    }
    flush();
}

} // namespace Phosphor
