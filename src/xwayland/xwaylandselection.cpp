// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <xwayland/XwaylandSelection.h>

#include <core/Compositor.h>

#include <wayland-server-protocol.h>
#include <xcb/xfixes.h>

#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>

namespace Phosphor {
namespace {

constexpr std::size_t kMaxSelectionTransferBytes = 64u * 1024u * 1024u; // 64 MiB safety cap
constexpr std::size_t kMaxOutgoingTransfers = 32u;
constexpr std::size_t kMaxMimeNameBytes = 256u;
constexpr std::size_t kMaxMimeAtomCacheEntries = 512u;
constexpr int kSelectionTransferTimeoutMs = 10'000;

void setNonBlocking(int fd) noexcept
{
    if (fd < 0) {
        return;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

[[nodiscard]] xcb_atom_t internAtom(xcb_connection_t* conn, std::string_view name)
{
    if (!conn || name.empty() || name.size() > kMaxMimeNameBytes) {
        return XCB_ATOM_NONE;
    }
    const xcb_intern_atom_cookie_t c = xcb_intern_atom(conn, 0, static_cast<std::uint16_t>(name.size()), name.data());
    xcb_intern_atom_reply_t* const r = xcb_intern_atom_reply(conn, c, nullptr);
    if (!r) {
        return XCB_ATOM_NONE;
    }
    const xcb_atom_t atom = r->atom;
    std::free(r);
    return atom;
}

[[nodiscard]] std::string queryAtomName(xcb_connection_t* conn, xcb_atom_t atom)
{
    if (!conn || atom == XCB_ATOM_NONE) {
        return {};
    }
    const xcb_get_atom_name_cookie_t c = xcb_get_atom_name(conn, atom);
    xcb_get_atom_name_reply_t* const r = xcb_get_atom_name_reply(conn, c, nullptr);
    if (!r) {
        return {};
    }
    const int len = xcb_get_atom_name_name_length(r);
    std::string name;
    if (len > 0) {
        name.assign(xcb_get_atom_name_name(r), static_cast<std::size_t>(len));
    }
    std::free(r);
    return name;
}

[[nodiscard]] bool isUtf8Mime(std::string_view mime) noexcept
{
    return mime == "text/plain;charset=utf-8" || mime == "UTF8_STRING";
}

[[nodiscard]] bool isPlainTextMime(std::string_view mime) noexcept
{
    return isUtf8Mime(mime) || mime == "text/plain" || mime == "STRING" || mime == "TEXT";
}

} // namespace

XwaylandSelection::~XwaylandSelection()
{
    shutdown();
}

bool XwaylandSelection::init(Compositor& compositor, XwaylandWm& wm, std::size_t incrChunkThresholdBytes)
{
    shutdown();
    if (!wm.connection() || !wm.screen()) {
        return false;
    }
    std::signal(SIGPIPE, SIG_IGN);

    m_compositor = &compositor;
    m_wm = &wm;
    xcb_connection_t* const conn = wm.connection();
    const std::size_t maxReqBytes = static_cast<std::size_t>(xcb_get_maximum_request_length(conn)) * 4u;
    const std::size_t maxSafeChunk =
        (maxReqBytes > 4096u) ? std::min<std::size_t>(262144u, maxReqBytes - 1024u) : 4096u;
    m_incrThreshold = std::clamp<std::size_t>(incrChunkThresholdBytes, 1024u, maxSafeChunk);

    m_selWindow = xcb_generate_id(conn);
    const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(conn, XCB_COPY_FROM_PARENT, m_selWindow, wm.screen()->root, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &mask);

    // Advertise XdndAware v5 on our selection/proxy window so X11 drags can target it if needed.
    const std::uint32_t xdndVer = 5;
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, m_selWindow, wm.atoms().xdndAware, XCB_ATOM_ATOM, 32, 1, &xdndVer);

    m_clipboardTargetsProp = internAtom(conn, "_PHOSPHOR_CLIPBOARD_TARGETS");
    m_primaryTargetsProp = internAtom(conn, "_PHOSPHOR_PRIMARY_TARGETS");

    // Subscribe to XFixes selection ownership changes for CLIPBOARD, PRIMARY, and XdndSelection.
    const std::uint32_t xfixesMask = XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER
        | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY
        | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE;
    xcb_xfixes_select_selection_input(conn, m_selWindow, wm.atoms().clipboard, xfixesMask);
    xcb_xfixes_select_selection_input(conn, m_selWindow, wm.atoms().primary, xfixesMask);
    xcb_xfixes_select_selection_input(conn, m_selWindow, wm.atoms().xdndSelection, xfixesMask);

    xcb_flush(conn);
    return true;
}

void XwaylandSelection::shutdown()
{
    for (auto& [prop, tr] : m_incomingByProp) {
        if (tr) {
            cleanupIncomingTransfer(*tr);
        }
    }
    m_incomingByProp.clear();
    m_slotInUse.fill(false);

    for (auto& tr : m_outgoingTransfers) {
        if (tr) {
            cleanupOutgoingTransfer(*tr);
        }
    }
    m_outgoingTransfers.clear();

    if (m_compositor) {
        m_compositor->dataDevice().clearExternalSelection(/*isPrimary=*/false);
        m_compositor->dataDevice().clearExternalSelection(/*isPrimary=*/true);
        m_compositor->dataDevice().cancelExternalDrag();
    }

    if (m_wm && m_wm->connection() && m_selWindow != XCB_WINDOW_NONE) {
        xcb_destroy_window(m_wm->connection(), m_selWindow);
        xcb_flush(m_wm->connection());
    }
    m_selWindow = XCB_WINDOW_NONE;
    m_wlClipboardMimes.clear();
    m_wlPrimaryMimes.clear();
    m_x11ClipboardTargets.clear();
    m_x11PrimaryTargets.clear();
    m_x11DragTargets.clear();
    m_ownsX11Clipboard = false;
    m_ownsX11Primary = false;
    m_ownsX11Xdnd = false;
    m_mimeToAtomCache.clear();
    m_atomToMimeCache.clear();
    m_wlToX11Drag = WaylandToX11DragState{};
    m_x11ToWlDrag = X11ToWaylandDragState{};
    m_wm = nullptr;
    m_compositor = nullptr;
}

std::string XwaylandSelection::atomToMime(xcb_atom_t atom)
{
    if (!m_wm || !m_wm->connection() || atom == XCB_ATOM_NONE) {
        return {};
    }
    const XwaylandAtoms& a = m_wm->atoms();
    if (atom == a.targets || atom == a.timestamp || atom == a.multiple || atom == a.incr) {
        return {};
    }
    if (atom == a.utf8String) {
        return "text/plain;charset=utf-8";
    }
    if (atom == a.stringAtom || atom == a.text || atom == a.compoundText) {
        return "text/plain";
    }
    if (const auto it = m_atomToMimeCache.find(atom); it != m_atomToMimeCache.end()) {
        return it->second;
    }
    const std::string name = queryAtomName(m_wm->connection(), atom);
    if (name.empty() || name.size() > kMaxMimeNameBytes || name.find('/') == std::string::npos) {
        return {};
    }
    if (m_atomToMimeCache.size() < kMaxMimeAtomCacheEntries) {
        m_atomToMimeCache[atom] = name;
        m_mimeToAtomCache[name] = atom;
    }
    return name;
}

xcb_atom_t XwaylandSelection::mimeToAtom(std::string_view mime)
{
    if (!m_wm || !m_wm->connection() || mime.empty() || mime.size() > kMaxMimeNameBytes) {
        return XCB_ATOM_NONE;
    }
    const XwaylandAtoms& a = m_wm->atoms();
    if (mime == "UTF8_STRING") {
        return a.utf8String;
    }
    if (mime == "STRING") {
        return a.stringAtom;
    }
    if (mime == "TEXT") {
        return a.text;
    }
    const std::string key(mime);
    if (const auto it = m_mimeToAtomCache.find(key); it != m_mimeToAtomCache.end()) {
        return it->second;
    }
    const xcb_atom_t atom = internAtom(m_wm->connection(), mime);
    if (atom != XCB_ATOM_NONE && m_mimeToAtomCache.size() < kMaxMimeAtomCacheEntries) {
        m_mimeToAtomCache[key] = atom;
        m_atomToMimeCache[atom] = key;
    }
    return atom;
}

std::vector<xcb_atom_t> XwaylandSelection::mimesToTargetAtoms(std::span<const std::string> mimes)
{
    std::vector<xcb_atom_t> out;
    if (!m_wm) {
        return out;
    }
    const XwaylandAtoms& a = m_wm->atoms();
    auto pushUnique = [&out](xcb_atom_t atom) {
        if (atom != XCB_ATOM_NONE && std::find(out.begin(), out.end(), atom) == out.end()) {
            out.push_back(atom);
        }
    };
    pushUnique(a.targets);
    pushUnique(a.timestamp);
    for (const std::string& m : mimes) {
        if (isUtf8Mime(m)) {
            pushUnique(a.utf8String);
            pushUnique(mimeToAtom("text/plain;charset=utf-8"));
            pushUnique(a.stringAtom);
            pushUnique(a.text);
        } else if (m == "text/plain") {
            pushUnique(mimeToAtom("text/plain"));
            pushUnique(a.utf8String);
            pushUnique(a.stringAtom);
            pushUnique(a.text);
        } else {
            pushUnique(mimeToAtom(m));
        }
    }
    return out;
}

bool XwaylandSelection::handleXcbEvent(const xcb_generic_event_t* event, bool hasXfixes, std::uint8_t xfixesFirstEvent)
{
    if (!event || !m_wm) {
        return false;
    }
    const std::uint8_t type = event->response_type & ~0x80u;
    if (hasXfixes && type == static_cast<std::uint8_t>(xfixesFirstEvent + XCB_XFIXES_SELECTION_NOTIFY)) {
        const auto* sev = reinterpret_cast<const xcb_xfixes_selection_notify_event_t*>(event);
        handleXfixesSelectionNotify(sev->selection, sev->owner);
        return true;
    }
    switch (type) {
    case XCB_SELECTION_REQUEST:
        handleSelectionRequest(*reinterpret_cast<const xcb_selection_request_event_t*>(event));
        return true;
    case XCB_SELECTION_NOTIFY:
        handleSelectionNotify(*reinterpret_cast<const xcb_selection_notify_event_t*>(event));
        return true;
    case XCB_SELECTION_CLEAR:
        handleSelectionClear(*reinterpret_cast<const xcb_selection_clear_event_t*>(event));
        return true;
    case XCB_PROPERTY_NOTIFY: {
        const auto* pev = reinterpret_cast<const xcb_property_notify_event_t*>(event);
        const bool ours = (pev->window == m_selWindow);
        bool matchesOutgoing = false;
        for (const auto& tr : m_outgoingTransfers) {
            if (tr && tr->isIncr && tr->requestor == pev->window && tr->property == pev->atom) {
                matchesOutgoing = true;
                break;
            }
        }
        if (ours || matchesOutgoing) {
            handlePropertyNotify(*pev);
            return true;
        }
        return false;
    }
    case XCB_CLIENT_MESSAGE:
        return handleXdndClientMessage(*reinterpret_cast<const xcb_client_message_event_t*>(event));
    default:
        return false;
    }
}

void XwaylandSelection::onWaylandClipboardChanged(std::span<const std::string> mimeTypes)
{
    if (!m_wm || !m_wm->connection() || m_selWindow == XCB_WINDOW_NONE) {
        return;
    }
    m_wlClipboardMimes.assign(mimeTypes.begin(), mimeTypes.end());
    if (m_wlClipboardMimes.empty()) {
        if (m_ownsX11Clipboard) {
            m_ownsX11Clipboard = false;
            xcb_set_selection_owner(m_wm->connection(), XCB_WINDOW_NONE, m_wm->atoms().clipboard, XCB_CURRENT_TIME);
            xcb_flush(m_wm->connection());
        }
        return;
    }
    m_ownsX11Clipboard = true;
    xcb_set_selection_owner(m_wm->connection(), m_selWindow, m_wm->atoms().clipboard, XCB_CURRENT_TIME);
    xcb_flush(m_wm->connection());
}

void XwaylandSelection::onWaylandPrimaryChanged(std::span<const std::string> mimeTypes)
{
    if (!m_wm || !m_wm->connection() || m_selWindow == XCB_WINDOW_NONE) {
        return;
    }
    m_wlPrimaryMimes.assign(mimeTypes.begin(), mimeTypes.end());
    if (m_wlPrimaryMimes.empty()) {
        if (m_ownsX11Primary) {
            m_ownsX11Primary = false;
            xcb_set_selection_owner(m_wm->connection(), XCB_WINDOW_NONE, m_wm->atoms().primary, XCB_CURRENT_TIME);
            xcb_flush(m_wm->connection());
        }
        return;
    }
    m_ownsX11Primary = true;
    xcb_set_selection_owner(m_wm->connection(), m_selWindow, m_wm->atoms().primary, XCB_CURRENT_TIME);
    xcb_flush(m_wm->connection());
}

void XwaylandSelection::onReceiveExternalSelection(bool isPrimary, std::string_view mimeType, int writeFd)
{
    if (!m_wm || !m_wm->connection() || writeFd < 0) {
        if (writeFd >= 0) {
            ::close(writeFd);
        }
        return;
    }
    const xcb_atom_t selection = isPrimary ? m_wm->atoms().primary : m_wm->atoms().clipboard;
    startIncomingTransfer(selection, mimeType, writeFd);
}

void XwaylandSelection::handleXfixesSelectionNotify(xcb_atom_t selection, xcb_window_t newOwner)
{
    if (!m_wm || !m_compositor) {
        return;
    }
    const XwaylandAtoms& a = m_wm->atoms();
    if (newOwner == m_selWindow) {
        return;
    }
    if (selection == a.clipboard) {
        m_ownsX11Clipboard = false;
        if (newOwner == XCB_WINDOW_NONE) {
            m_compositor->dataDevice().clearExternalSelection(/*isPrimary=*/false);
        } else {
            requestX11Targets(a.clipboard);
        }
    } else if (selection == a.primary) {
        m_ownsX11Primary = false;
        if (newOwner == XCB_WINDOW_NONE) {
            m_compositor->dataDevice().clearExternalSelection(/*isPrimary=*/true);
        } else {
            requestX11Targets(a.primary);
        }
    } else if (selection == a.xdndSelection) {
        m_ownsX11Xdnd = false;
        if (newOwner == XCB_WINDOW_NONE && m_x11ToWlDrag.active) {
            m_x11ToWlDrag = X11ToWaylandDragState{};
            m_compositor->dataDevice().cancelExternalDrag();
        }
    }
}

void XwaylandSelection::handleSelectionClear(const xcb_selection_clear_event_t& ev)
{
    if (!m_wm) {
        return;
    }
    if (ev.selection == m_wm->atoms().clipboard) {
        m_ownsX11Clipboard = false;
    } else if (ev.selection == m_wm->atoms().primary) {
        m_ownsX11Primary = false;
    } else if (ev.selection == m_wm->atoms().xdndSelection) {
        m_ownsX11Xdnd = false;
    }
}

void XwaylandSelection::requestX11Targets(xcb_atom_t selection)
{
    if (!m_wm || !m_wm->connection() || m_selWindow == XCB_WINDOW_NONE) {
        return;
    }
    const xcb_atom_t prop = (selection == m_wm->atoms().primary) ? m_primaryTargetsProp : m_clipboardTargetsProp;
    xcb_convert_selection(m_wm->connection(), m_selWindow, selection, m_wm->atoms().targets, prop, XCB_CURRENT_TIME);
    xcb_flush(m_wm->connection());
}

void XwaylandSelection::sendSelectionNotify(xcb_window_t requestor, xcb_atom_t selection, xcb_atom_t target,
                                            xcb_atom_t property, xcb_timestamp_t time)
{
    if (!m_wm || !m_wm->connection()) {
        return;
    }
    xcb_selection_notify_event_t notify{};
    notify.response_type = XCB_SELECTION_NOTIFY;
    notify.time = time;
    notify.requestor = requestor;
    notify.selection = selection;
    notify.target = target;
    notify.property = property;
    xcb_send_event(m_wm->connection(), 0, requestor, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&notify));
    xcb_flush(m_wm->connection());
}

void XwaylandSelection::handleSelectionRequest(const xcb_selection_request_event_t& ev)
{
    if (!m_wm || !m_wm->connection() || !m_compositor) {
        return;
    }
    if (ev.requestor == XCB_WINDOW_NONE || ev.requestor == m_wm->rootWindow() || ev.requestor == m_wm->wmWindow()
        || ev.requestor == m_selWindow) {
        return;
    }
    const XwaylandAtoms& a = m_wm->atoms();
    const xcb_atom_t prop = (ev.property != XCB_ATOM_NONE) ? ev.property : ev.target;

    const bool isClipboard = (ev.selection == a.clipboard);
    const bool isPrimary = (ev.selection == a.primary);
    const bool isXdnd = (ev.selection == a.xdndSelection);

    if ((!isClipboard || !m_ownsX11Clipboard) && (!isPrimary || !m_ownsX11Primary) && (!isXdnd || !m_ownsX11Xdnd)) {
        sendSelectionNotify(ev.requestor, ev.selection, ev.target, XCB_ATOM_NONE, ev.time);
        return;
    }

    const std::vector<std::string>& mimes =
        isXdnd ? m_wlToX11Drag.mimeTypes : (isPrimary ? m_wlPrimaryMimes : m_wlClipboardMimes);

    if (ev.target == a.targets) {
        const std::vector<xcb_atom_t> targets = mimesToTargetAtoms(mimes);
        xcb_change_property(m_wm->connection(), XCB_PROP_MODE_REPLACE, ev.requestor, prop, XCB_ATOM_ATOM, 32,
                            static_cast<std::uint32_t>(targets.size()), targets.empty() ? nullptr : targets.data());
        sendSelectionNotify(ev.requestor, ev.selection, ev.target, prop, ev.time);
        return;
    }

    if (ev.target == a.timestamp) {
        const std::uint32_t ts = XCB_CURRENT_TIME;
        xcb_change_property(m_wm->connection(), XCB_PROP_MODE_REPLACE, ev.requestor, prop, XCB_ATOM_INTEGER, 32, 1,
                            &ts);
        sendSelectionNotify(ev.requestor, ev.selection, ev.target, prop, ev.time);
        return;
    }

    // Resolve the requested X11 target atom to one of the offered Wayland MIME types.
    std::string chosenMime;
    const std::string mappedMime = atomToMime(ev.target);
    for (const std::string& m : mimes) {
        if (m == mappedMime) {
            chosenMime = m;
            break;
        }
    }
    if (chosenMime.empty() && (ev.target == a.utf8String || ev.target == a.stringAtom || ev.target == a.text)) {
        for (const std::string& m : mimes) {
            if (isUtf8Mime(m)) {
                chosenMime = m;
                break;
            }
        }
        if (chosenMime.empty()) {
            for (const std::string& m : mimes) {
                if (isPlainTextMime(m)) {
                    chosenMime = m;
                    break;
                }
            }
        }
    }
    if (chosenMime.empty()) {
        sendSelectionNotify(ev.requestor, ev.selection, ev.target, XCB_ATOM_NONE, ev.time);
        return;
    }

    if (m_outgoingTransfers.size() >= kMaxOutgoingTransfers) {
        sendSelectionNotify(ev.requestor, ev.selection, ev.target, XCB_ATOM_NONE, ev.time);
        return;
    }

    int pipeFds[2] = {-1, -1};
    // Keep pipeFds[1] blocking for Wayland clients; only the compositor read end is non-blocking.
    if (::pipe2(pipeFds, O_CLOEXEC) != 0) {
        sendSelectionNotify(ev.requestor, ev.selection, ev.target, XCB_ATOM_NONE, ev.time);
        return;
    }
    setNonBlocking(pipeFds[0]);

    const bool requested = isXdnd
        ? m_compositor->dataDevice().requestWaylandDragData(chosenMime, pipeFds[1])
        : m_compositor->dataDevice().requestWaylandSelectionData(isPrimary, chosenMime, pipeFds[1]);
    if (!requested) {
        ::close(pipeFds[0]);
        sendSelectionNotify(ev.requestor, ev.selection, ev.target, XCB_ATOM_NONE, ev.time);
        return;
    }

    auto tr = std::make_unique<OutgoingTransfer>();
    tr->owner = this;
    tr->requestor = ev.requestor;
    tr->selection = ev.selection;
    tr->target = ev.target;
    tr->property = prop;
    tr->time = ev.time;
    tr->readFd = pipeFds[0];

    wl_event_loop* const loop = m_compositor->display().eventLoop();
    if (!loop) {
        cleanupOutgoingTransfer(*tr);
        sendSelectionNotify(ev.requestor, ev.selection, ev.target, XCB_ATOM_NONE, ev.time);
        return;
    }
    OutgoingTransfer* const raw = tr.get();
    tr->fdSource =
        wl_event_loop_add_fd(loop, raw->readFd, WL_EVENT_READABLE, &XwaylandSelection::onOutgoingPipeReadable, raw);
    if (!tr->fdSource) {
        cleanupOutgoingTransfer(*tr);
        sendSelectionNotify(ev.requestor, ev.selection, ev.target, XCB_ATOM_NONE, ev.time);
        return;
    }
    tr->timeoutSource = wl_event_loop_add_timer(loop, &XwaylandSelection::onOutgoingTimeout, raw);
    if (tr->timeoutSource) {
        wl_event_source_timer_update(tr->timeoutSource, kSelectionTransferTimeoutMs);
    }
    m_outgoingTransfers.push_back(std::move(tr));
}

int XwaylandSelection::onOutgoingTimeout(void* data)
{
    auto* tr = static_cast<OutgoingTransfer*>(data);
    if (!tr || !tr->owner || tr->finished) {
        return 0;
    }
    XwaylandSelection* const self = tr->owner;
    if (!tr->isIncr) {
        self->sendSelectionNotify(tr->requestor, tr->selection, tr->target, XCB_ATOM_NONE, tr->time);
    } else if (self->m_wm && self->m_wm->connection()) {
        xcb_change_property(self->m_wm->connection(), XCB_PROP_MODE_REPLACE, tr->requestor, tr->property, tr->target, 8,
                            0, nullptr);
        xcb_flush(self->m_wm->connection());
    }
    self->finishOutgoingTransfer(tr);
    return 0;
}

void XwaylandSelection::onWindowDestroyed(xcb_window_t window)
{
    if (window == XCB_WINDOW_NONE) {
        return;
    }
    std::vector<OutgoingTransfer*> toRemove;
    for (const auto& tr : m_outgoingTransfers) {
        if (tr && tr->requestor == window) {
            toRemove.push_back(tr.get());
        }
    }
    for (OutgoingTransfer* tr : toRemove) {
        finishOutgoingTransfer(tr);
    }
}

int XwaylandSelection::onOutgoingPipeReadable(int /*fd*/, std::uint32_t mask, void* data)
{
    auto* tr = static_cast<OutgoingTransfer*>(data);
    if (!tr || !tr->owner || tr->finished) {
        return 0;
    }
    std::uint8_t chunk[16384];
    bool hitEof = false;
    bool exceededLimit = false;
    while (true) {
        const ssize_t n = ::read(tr->readFd, chunk, sizeof(chunk));
        if (n > 0) {
            const auto count = static_cast<std::size_t>(n);
            if (tr->totalBytesRead + count > kMaxSelectionTransferBytes) {
                exceededLimit = true;
                break;
            }
            tr->totalBytesRead += count;
            tr->buffer.insert(tr->buffer.end(), chunk, chunk + count);
        } else if (n == 0) {
            hitEof = true;
            break;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            hitEof = true;
            break;
        }
    }
    if (exceededLimit) {
        XwaylandSelection* const self = tr->owner;
        if (!tr->isIncr) {
            self->sendSelectionNotify(tr->requestor, tr->selection, tr->target, XCB_ATOM_NONE, tr->time);
        } else if (self->m_wm && self->m_wm->connection()) {
            xcb_change_property(self->m_wm->connection(), XCB_PROP_MODE_REPLACE, tr->requestor, tr->property,
                                tr->target, 8, 0, nullptr);
            xcb_flush(self->m_wm->connection());
        }
        self->finishOutgoingTransfer(tr);
        return 0;
    }
    if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) != 0) {
        hitEof = true;
    }
    if (tr->timeoutSource) {
        wl_event_source_timer_update(tr->timeoutSource, kSelectionTransferTimeoutMs);
    }
    if (hitEof) {
        tr->pipeEof = true;
        if (tr->fdSource) {
            wl_event_source_remove(tr->fdSource);
            tr->fdSource = nullptr;
        }
        if (tr->readFd >= 0) {
            ::close(tr->readFd);
            tr->readFd = -1;
        }
    }
    tr->owner->stepOutgoingTransfer(*tr);
    return 0;
}

void XwaylandSelection::stepOutgoingTransfer(OutgoingTransfer& tr)
{
    if (!m_wm || !m_wm->connection() || tr.finished) {
        return;
    }
    xcb_connection_t* const conn = m_wm->connection();

    if (!tr.isIncr) {
        if (tr.buffer.size() > m_incrThreshold) {
            // Switch to ICCCM INCR chunked transfer while preserving existing event mask bits.
            tr.isIncr = true;
            tr.waitingForDelete = true;
            ++m_outgoingIncrCount;
            std::uint32_t evMask = XCB_EVENT_MASK_PROPERTY_CHANGE;
            if (xcb_get_window_attributes_reply_t* const attrs =
                    xcb_get_window_attributes_reply(conn, xcb_get_window_attributes(conn, tr.requestor), nullptr)) {
                evMask |= attrs->your_event_mask;
                std::free(attrs);
            }
            xcb_change_window_attributes(conn, tr.requestor, XCB_CW_EVENT_MASK, &evMask);
            const std::uint32_t sizeHint = static_cast<std::uint32_t>(
                std::min<std::size_t>(tr.buffer.size(), static_cast<std::size_t>(0x7FFFFFFFu)));
            xcb_change_property(conn, XCB_PROP_MODE_REPLACE, tr.requestor, tr.property, m_wm->atoms().incr, 32, 1,
                                &sizeHint);
            sendSelectionNotify(tr.requestor, tr.selection, tr.target, tr.property, tr.time);
            return;
        }
        if (tr.pipeEof) {
            xcb_change_property(conn, XCB_PROP_MODE_REPLACE, tr.requestor, tr.property, tr.target, 8,
                                static_cast<std::uint32_t>(tr.buffer.size()),
                                tr.buffer.empty() ? nullptr : tr.buffer.data());
            sendSelectionNotify(tr.requestor, tr.selection, tr.target, tr.property, tr.time);
            finishOutgoingTransfer(&tr);
        }
        return;
    }

    // Already in INCR mode: write the next chunk only when requestor deleted the previous property.
    if (tr.waitingForDelete) {
        return;
    }
    const std::size_t remaining = tr.buffer.size() - tr.offset;
    if (remaining > 0) {
        const std::size_t toWrite = std::min(remaining, m_incrThreshold);
        xcb_change_property(conn, XCB_PROP_MODE_REPLACE, tr.requestor, tr.property, tr.target, 8,
                            static_cast<std::uint32_t>(toWrite), tr.buffer.data() + tr.offset);
        xcb_flush(conn);
        tr.offset += toWrite;
        tr.waitingForDelete = true;
        if (tr.offset >= tr.buffer.size()) {
            tr.buffer.clear();
            tr.offset = 0;
        }
    } else if (tr.pipeEof) {
        // Send zero-length property to terminate INCR sequence.
        xcb_change_property(conn, XCB_PROP_MODE_REPLACE, tr.requestor, tr.property, tr.target, 8, 0, nullptr);
        xcb_flush(conn);
        finishOutgoingTransfer(&tr);
    }
}

void XwaylandSelection::cleanupOutgoingTransfer(OutgoingTransfer& tr)
{
    tr.finished = true;
    if (tr.timeoutSource) {
        wl_event_source_remove(tr.timeoutSource);
        tr.timeoutSource = nullptr;
    }
    if (tr.fdSource) {
        wl_event_source_remove(tr.fdSource);
        tr.fdSource = nullptr;
    }
    if (tr.readFd >= 0) {
        ::close(tr.readFd);
        tr.readFd = -1;
    }
}

void XwaylandSelection::finishOutgoingTransfer(OutgoingTransfer* tr)
{
    if (!tr) {
        return;
    }
    cleanupOutgoingTransfer(*tr);
    m_outgoingTransfers.erase(std::remove_if(m_outgoingTransfers.begin(), m_outgoingTransfers.end(),
                                             [tr](const std::unique_ptr<OutgoingTransfer>& p) {
                                                 return p.get() == tr;
                                             }),
                              m_outgoingTransfers.end());
}

std::size_t XwaylandSelection::allocateTransferSlot()
{
    for (std::size_t i = 0; i < m_slotInUse.size(); ++i) {
        if (!m_slotInUse[i]) {
            m_slotInUse[i] = true;
            return i;
        }
    }
    return m_slotInUse.size();
}

void XwaylandSelection::releaseTransferSlot(std::size_t slot)
{
    if (slot < m_slotInUse.size()) {
        m_slotInUse[slot] = false;
    }
}

void XwaylandSelection::startIncomingTransfer(xcb_atom_t selection, std::string_view mimeType, int writeFd)
{
    if (!m_wm || !m_wm->connection() || m_selWindow == XCB_WINDOW_NONE || writeFd < 0) {
        if (writeFd >= 0) {
            ::close(writeFd);
        }
        return;
    }
    const std::size_t slot = allocateTransferSlot();
    if (slot >= m_slotInUse.size()) {
        ::close(writeFd);
        return;
    }
    const xcb_atom_t prop = m_wm->atoms().transferProps[slot];
    const XwaylandAtoms& a = m_wm->atoms();
    const std::vector<xcb_atom_t>& advertised = (selection == a.primary)
        ? m_x11PrimaryTargets
        : ((selection == a.xdndSelection) ? m_x11DragTargets : m_x11ClipboardTargets);
    auto hasAdvertised = [&advertised](xcb_atom_t atom) {
        return atom != XCB_ATOM_NONE && std::find(advertised.begin(), advertised.end(), atom) != advertised.end();
    };
    xcb_atom_t target = XCB_ATOM_NONE;
    if (isUtf8Mime(mimeType)) {
        const xcb_atom_t utf8MimeAtom = mimeToAtom("text/plain;charset=utf-8");
        if (hasAdvertised(a.utf8String)) {
            target = a.utf8String;
        } else if (hasAdvertised(utf8MimeAtom)) {
            target = utf8MimeAtom;
        } else {
            target = a.utf8String;
        }
    } else if (mimeType == "text/plain") {
        const xcb_atom_t plainMimeAtom = mimeToAtom("text/plain");
        if (hasAdvertised(plainMimeAtom)) {
            target = plainMimeAtom;
        } else if (hasAdvertised(a.utf8String)) {
            target = a.utf8String;
        } else if (hasAdvertised(a.stringAtom)) {
            target = a.stringAtom;
        } else if (hasAdvertised(a.text)) {
            target = a.text;
        } else if (hasAdvertised(a.compoundText)) {
            target = a.compoundText;
        } else {
            target = a.utf8String;
        }
    } else {
        target = mimeToAtom(mimeType);
    }
    if (prop == XCB_ATOM_NONE || target == XCB_ATOM_NONE) {
        releaseTransferSlot(slot);
        ::close(writeFd);
        return;
    }

    setNonBlocking(writeFd);
    auto tr = std::make_unique<IncomingTransfer>();
    tr->owner = this;
    tr->selection = selection;
    tr->target = target;
    tr->property = prop;
    tr->slotIndex = slot;
    tr->writeFd = writeFd;
    if (m_compositor && m_compositor->display().eventLoop()) {
        tr->timeoutSource = wl_event_loop_add_timer(m_compositor->display().eventLoop(),
                                                    &XwaylandSelection::onIncomingTimeout, tr.get());
        if (tr->timeoutSource) {
            wl_event_source_timer_update(tr->timeoutSource, kSelectionTransferTimeoutMs);
        }
    }
    m_incomingByProp[prop] = std::move(tr);

    xcb_delete_property(m_wm->connection(), m_selWindow, prop);
    xcb_convert_selection(m_wm->connection(), m_selWindow, selection, target, prop, XCB_CURRENT_TIME);
    xcb_flush(m_wm->connection());
}

int XwaylandSelection::onIncomingTimeout(void* data)
{
    auto* tr = static_cast<IncomingTransfer*>(data);
    if (!tr || !tr->owner || tr->finished) {
        return 0;
    }
    tr->owner->finishIncomingTransfer(tr->property);
    return 0;
}

void XwaylandSelection::handleSelectionNotify(const xcb_selection_notify_event_t& ev)
{
    if (!m_wm || !m_wm->connection() || !m_compositor) {
        return;
    }
    xcb_connection_t* const conn = m_wm->connection();

    // Handle TARGETS response for CLIPBOARD / PRIMARY.
    if (ev.target == m_wm->atoms().targets
        && (ev.property == m_clipboardTargetsProp || ev.property == m_primaryTargetsProp
            || ev.property == XCB_ATOM_NONE)) {
        const bool isPrimary = (ev.selection == m_wm->atoms().primary);
        std::vector<xcb_atom_t>& targetCache = isPrimary ? m_x11PrimaryTargets : m_x11ClipboardTargets;
        if (ev.property == XCB_ATOM_NONE) {
            targetCache.clear();
            m_compositor->dataDevice().clearExternalSelection(isPrimary);
            return;
        }
        const xcb_get_property_cookie_t c = xcb_get_property(conn, 1, m_selWindow, ev.property, XCB_ATOM_ATOM, 0, 1024);
        xcb_get_property_reply_t* const r = xcb_get_property_reply(conn, c, nullptr);
        if (!r) {
            targetCache.clear();
            m_compositor->dataDevice().clearExternalSelection(isPrimary);
            return;
        }
        std::vector<std::string> mimes;
        targetCache.clear();
        const std::size_t n = static_cast<std::size_t>(xcb_get_property_value_length(r)) / sizeof(xcb_atom_t);
        const auto* atoms = static_cast<const xcb_atom_t*>(xcb_get_property_value(r));
        for (std::size_t i = 0; i < n; ++i) {
            targetCache.push_back(atoms[i]);
            const std::string mime = atomToMime(atoms[i]);
            if (!mime.empty() && std::find(mimes.begin(), mimes.end(), mime) == mimes.end()) {
                mimes.push_back(mime);
            }
        }
        std::free(r);
        if (!mimes.empty()) {
            m_compositor->dataDevice().setExternalSelection(isPrimary, std::move(mimes));
        } else {
            m_compositor->dataDevice().clearExternalSelection(isPrimary);
        }
        return;
    }

    // Handle incoming data transfer response.
    if (ev.property == XCB_ATOM_NONE) {
        // Selection owner rejected the conversion request.
        for (auto it = m_incomingByProp.begin(); it != m_incomingByProp.end(); ++it) {
            if (it->second && it->second->selection == ev.selection && it->second->target == ev.target) {
                const xcb_atom_t prop = it->first;
                finishIncomingTransfer(prop);
                break;
            }
        }
        return;
    }

    const auto it = m_incomingByProp.find(ev.property);
    if (it == m_incomingByProp.end() || !it->second) {
        return;
    }
    IncomingTransfer& tr = *it->second;

    const xcb_get_property_cookie_t c =
        xcb_get_property(conn, 1, m_selWindow, ev.property, XCB_GET_PROPERTY_TYPE_ANY, 0, 0x1FFFFFFFu);
    xcb_get_property_reply_t* const r = xcb_get_property_reply(conn, c, nullptr);
    if (!r) {
        finishIncomingTransfer(ev.property);
        return;
    }

    if (r->type == m_wm->atoms().incr) {
        tr.isIncr = true;
        ++m_incomingIncrCount;
        std::free(r);
        xcb_flush(conn);
        return;
    }

    const int len = xcb_get_property_value_length(r);
    if (len > 0) {
        const auto count = static_cast<std::size_t>(len);
        if (tr.totalBytesReceived + count > kMaxSelectionTransferBytes) {
            std::free(r);
            finishIncomingTransfer(ev.property);
            return;
        }
        tr.totalBytesReceived += count;
        const auto* bytes = static_cast<const std::uint8_t*>(xcb_get_property_value(r));
        tr.writeQueue.insert(tr.writeQueue.end(), bytes, bytes + count);
    }
    std::free(r);

    tr.x11Eof = true;
    drainIncomingWriteQueue(tr);
}

void XwaylandSelection::handlePropertyNotify(const xcb_property_notify_event_t& ev)
{
    if (!m_wm || !m_wm->connection()) {
        return;
    }

    // 1. Outgoing Wayland -> X11 INCR: requestor deleted property to request next chunk.
    if (ev.state == XCB_PROPERTY_DELETE) {
        for (auto& tr : m_outgoingTransfers) {
            if (tr && tr->isIncr && tr->requestor == ev.window && tr->property == ev.atom) {
                if (tr->timeoutSource) {
                    wl_event_source_timer_update(tr->timeoutSource, kSelectionTransferTimeoutMs);
                }
                tr->waitingForDelete = false;
                stepOutgoingTransfer(*tr);
                return;
            }
        }
    }

    // 2. Incoming X11 -> Wayland INCR: X11 owner wrote next chunk to our selection window.
    if (ev.window == m_selWindow && ev.state == XCB_PROPERTY_NEW_VALUE) {
        const auto it = m_incomingByProp.find(ev.atom);
        if (it == m_incomingByProp.end() || !it->second || !it->second->isIncr) {
            return;
        }
        IncomingTransfer& tr = *it->second;
        if (tr.timeoutSource) {
            wl_event_source_timer_update(tr.timeoutSource, kSelectionTransferTimeoutMs);
        }
        const xcb_get_property_cookie_t c =
            xcb_get_property(m_wm->connection(), 1, m_selWindow, ev.atom, XCB_GET_PROPERTY_TYPE_ANY, 0, 0x1FFFFFFFu);
        xcb_get_property_reply_t* const r = xcb_get_property_reply(m_wm->connection(), c, nullptr);
        if (!r) {
            finishIncomingTransfer(ev.atom);
            return;
        }
        const int len = xcb_get_property_value_length(r);
        if (len <= 0) {
            tr.x11Eof = true;
        } else {
            const auto count = static_cast<std::size_t>(len);
            if (tr.totalBytesReceived + count > kMaxSelectionTransferBytes) {
                std::free(r);
                xcb_flush(m_wm->connection());
                finishIncomingTransfer(ev.atom);
                return;
            }
            tr.totalBytesReceived += count;
            const auto* bytes = static_cast<const std::uint8_t*>(xcb_get_property_value(r));
            tr.writeQueue.insert(tr.writeQueue.end(), bytes, bytes + count);
        }
        std::free(r);
        xcb_flush(m_wm->connection());
        drainIncomingWriteQueue(tr);
    }
}

void XwaylandSelection::drainIncomingWriteQueue(IncomingTransfer& tr)
{
    if (tr.finished || tr.writeFd < 0) {
        return;
    }
    const xcb_atom_t prop = tr.property;

    while (tr.writeOffset < tr.writeQueue.size()) {
        const ssize_t n =
            ::write(tr.writeFd, tr.writeQueue.data() + tr.writeOffset, tr.writeQueue.size() - tr.writeOffset);
        if (n > 0) {
            tr.writeOffset += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!tr.fdSource && m_compositor && m_compositor->display().eventLoop()) {
                tr.fdSource = wl_event_loop_add_fd(m_compositor->display().eventLoop(), tr.writeFd, WL_EVENT_WRITABLE,
                                                   &XwaylandSelection::onIncomingPipeWritable, &tr);
            }
            return;
        } else {
            // Broken pipe or write error: abort transfer cleanly.
            finishIncomingTransfer(prop);
            return;
        }
    }

    tr.writeQueue.clear();
    tr.writeOffset = 0;

    if (tr.x11Eof) {
        finishIncomingTransfer(prop);
        return;
    }

    if (tr.fdSource) {
        wl_event_source_remove(tr.fdSource);
        tr.fdSource = nullptr;
    }
}

int XwaylandSelection::onIncomingPipeWritable(int /*fd*/, std::uint32_t mask, void* data)
{
    auto* tr = static_cast<IncomingTransfer*>(data);
    if (!tr || !tr->owner || tr->finished) {
        return 0;
    }
    if ((mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) != 0) {
        tr->owner->finishIncomingTransfer(tr->property);
        return 0;
    }
    tr->owner->drainIncomingWriteQueue(*tr);
    return 0;
}

void XwaylandSelection::cleanupIncomingTransfer(IncomingTransfer& tr)
{
    tr.finished = true;
    if (tr.timeoutSource) {
        wl_event_source_remove(tr.timeoutSource);
        tr.timeoutSource = nullptr;
    }
    if (tr.fdSource) {
        wl_event_source_remove(tr.fdSource);
        tr.fdSource = nullptr;
    }
    if (tr.writeFd >= 0) {
        ::close(tr.writeFd);
        tr.writeFd = -1;
    }
    releaseTransferSlot(tr.slotIndex);
}

void XwaylandSelection::finishIncomingTransfer(xcb_atom_t property)
{
    const auto it = m_incomingByProp.find(property);
    if (it == m_incomingByProp.end()) {
        return;
    }
    if (it->second) {
        cleanupIncomingTransfer(*it->second);
    }
    m_incomingByProp.erase(it);
}

// ── XDND v5 Drag-and-Drop Bridge ────────────────────────────────────────────

xcb_atom_t XwaylandSelection::wlActionToXdndAtom(std::uint32_t wlAction) const noexcept
{
    if (!m_wm) {
        return XCB_ATOM_NONE;
    }
    if ((wlAction & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) != 0) {
        return m_wm->atoms().xdndActionCopy;
    }
    if ((wlAction & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) != 0) {
        return m_wm->atoms().xdndActionMove;
    }
    if ((wlAction & WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) != 0) {
        return m_wm->atoms().xdndActionAsk;
    }
    return XCB_ATOM_NONE;
}

std::uint32_t XwaylandSelection::xdndAtomToWlAction(xcb_atom_t atom) const noexcept
{
    if (!m_wm || atom == XCB_ATOM_NONE) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    }
    if (atom == m_wm->atoms().xdndActionCopy || atom == m_wm->atoms().xdndActionLink
        || atom == m_wm->atoms().xdndActionPrivate) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    }
    if (atom == m_wm->atoms().xdndActionMove) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    }
    if (atom == m_wm->atoms().xdndActionAsk) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
    }
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
}

std::uint32_t XwaylandSelection::queryXdndAwareVersion(xcb_window_t win) const
{
    if (!m_wm || !m_wm->connection() || win == XCB_WINDOW_NONE) {
        return 0;
    }
    const xcb_get_property_cookie_t c =
        xcb_get_property(m_wm->connection(), 0, win, m_wm->atoms().xdndAware, XCB_ATOM_ATOM, 0, 1);
    xcb_get_property_reply_t* const r = xcb_get_property_reply(m_wm->connection(), c, nullptr);
    if (!r) {
        return 0;
    }
    std::uint32_t ver = 0;
    if (xcb_get_property_value_length(r) >= static_cast<int>(sizeof(std::uint32_t))) {
        std::memcpy(&ver, xcb_get_property_value(r), sizeof(std::uint32_t));
    }
    std::free(r);
    return std::min<std::uint32_t>(ver, 5u);
}

void XwaylandSelection::sendXdndClientMessage(xcb_window_t target, xcb_atom_t type, std::uint32_t d0, std::uint32_t d1,
                                              std::uint32_t d2, std::uint32_t d3, std::uint32_t d4)
{
    if (!m_wm || !m_wm->connection() || target == XCB_WINDOW_NONE) {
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
    xcb_send_event(m_wm->connection(), 0, target, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&ev));
    xcb_flush(m_wm->connection());
}

void XwaylandSelection::onWaylandDragEnter(SurfaceId targetSurface, std::uint32_t /*serial*/, double localX,
                                           double localY, std::span<const std::string> mimeTypes,
                                           std::uint32_t sourceActions)
{
    if (!m_wm || !m_wm->connection() || !m_compositor) {
        return;
    }
    const xcb_window_t targetWin = m_wm->windowForSurface(targetSurface);
    if (targetWin == XCB_WINDOW_NONE) {
        return;
    }
    const std::uint32_t ver = queryXdndAwareVersion(targetWin);
    if (ver == 0) {
        return;
    }

    if (m_wlToX11Drag.active) {
        onWaylandDragLeave();
    }
    m_wlToX11Drag = WaylandToX11DragState{};
    m_wlToX11Drag.active = true;
    m_wlToX11Drag.targetSurface = targetSurface;
    m_wlToX11Drag.targetWindow = targetWin;
    m_wlToX11Drag.xdndVersion = ver;
    m_wlToX11Drag.mimeTypes.assign(mimeTypes.begin(), mimeTypes.end());
    m_wlToX11Drag.sourceActions = sourceActions;

    // Claim XdndSelection so the target X11 window can request drop data via SelectionRequest.
    m_ownsX11Xdnd = true;
    xcb_set_selection_owner(m_wm->connection(), m_selWindow, m_wm->atoms().xdndSelection, XCB_CURRENT_TIME);

    std::vector<xcb_atom_t> typeAtoms;
    for (const std::string& m : m_wlToX11Drag.mimeTypes) {
        const xcb_atom_t atom = mimeToAtom(m);
        if (atom != XCB_ATOM_NONE && std::find(typeAtoms.begin(), typeAtoms.end(), atom) == typeAtoms.end()) {
            typeAtoms.push_back(atom);
        }
    }
    if (typeAtoms.size() > 3) {
        xcb_change_property(m_wm->connection(), XCB_PROP_MODE_REPLACE, m_selWindow, m_wm->atoms().xdndTypeList,
                            XCB_ATOM_ATOM, 32, static_cast<std::uint32_t>(typeAtoms.size()), typeAtoms.data());
    }

    const std::uint32_t flags = (ver << 24) | (typeAtoms.size() > 3 ? 1u : 0u);
    const std::uint32_t t0 = typeAtoms.size() > 0 ? typeAtoms[0] : static_cast<std::uint32_t>(XCB_ATOM_NONE);
    const std::uint32_t t1 = typeAtoms.size() > 1 ? typeAtoms[1] : static_cast<std::uint32_t>(XCB_ATOM_NONE);
    const std::uint32_t t2 = typeAtoms.size() > 2 ? typeAtoms[2] : static_cast<std::uint32_t>(XCB_ATOM_NONE);
    sendXdndClientMessage(targetWin, m_wm->atoms().xdndEnter, m_selWindow, flags, t0, t1, t2);

    onWaylandDragMotion(0, localX, localY, sourceActions);
}

void XwaylandSelection::onWaylandDragMotion(std::uint32_t timeMs, double localX, double localY,
                                            std::uint32_t sourceActions)
{
    if (!m_wlToX11Drag.active || !m_wm || !m_compositor) {
        return;
    }
    m_wlToX11Drag.sourceActions = sourceActions;
    const SurfaceHot* const sh = m_compositor->surfaces().hot(m_wlToX11Drag.targetSurface);
    RectI surfRect;
    if (sh && sh->contentNode.isValid()) {
        surfRect = m_compositor->scene().globalGeometry(sh->contentNode);
    }
    const double scale = m_wm->xwaylandScale();
    const std::int32_t x11X =
        static_cast<std::int32_t>(std::lround((static_cast<double>(surfRect.x) + localX) * scale));
    const std::int32_t x11Y =
        static_cast<std::int32_t>(std::lround((static_cast<double>(surfRect.y) + localY) * scale));
    const std::uint32_t packedPos = ((static_cast<std::uint32_t>(static_cast<std::uint16_t>(x11X))) << 16)
        | static_cast<std::uint32_t>(static_cast<std::uint16_t>(x11Y));
    const xcb_atom_t actionAtom = wlActionToXdndAtom(sourceActions);
    sendXdndClientMessage(m_wlToX11Drag.targetWindow, m_wm->atoms().xdndPosition, m_selWindow, 0u, packedPos, timeMs,
                          actionAtom);
}

void XwaylandSelection::onWaylandDragLeave()
{
    if (!m_wlToX11Drag.active || !m_wm) {
        return;
    }
    sendXdndClientMessage(m_wlToX11Drag.targetWindow, m_wm->atoms().xdndLeave, m_selWindow, 0u, 0u, 0u, 0u);
    if (m_ownsX11Xdnd && m_wm->connection()) {
        m_ownsX11Xdnd = false;
        xcb_set_selection_owner(m_wm->connection(), XCB_WINDOW_NONE, m_wm->atoms().xdndSelection, XCB_CURRENT_TIME);
        xcb_flush(m_wm->connection());
    }
    m_wlToX11Drag.active = false;
    m_wlToX11Drag.targetWindow = XCB_WINDOW_NONE;
    m_wlToX11Drag.targetSurface = {};
}

void XwaylandSelection::onWaylandDragDrop()
{
    if (!m_wlToX11Drag.active || !m_wm) {
        return;
    }
    m_wlToX11Drag.dropped = true;
    sendXdndClientMessage(m_wlToX11Drag.targetWindow, m_wm->atoms().xdndDrop, m_selWindow, 0u, XCB_CURRENT_TIME, 0u,
                          0u);
}

bool XwaylandSelection::handleXdndClientMessage(const xcb_client_message_event_t& ev)
{
    if (!m_wm || !m_compositor) {
        return false;
    }
    const XwaylandAtoms& a = m_wm->atoms();

    // Target X11 window replies to our Wayland -> X11 drag with XdndStatus.
    if (ev.type == a.xdndStatus && ev.window == m_selWindow) {
        if (!m_wlToX11Drag.active || ev.data.data32[0] != m_wlToX11Drag.targetWindow) {
            return true;
        }
        const bool accepted = (ev.data.data32[1] & 1u) != 0;
        const std::uint32_t chosenAction =
            accepted ? xdndAtomToWlAction(static_cast<xcb_atom_t>(ev.data.data32[4])) : 0u;
        m_wlToX11Drag.accepted = accepted;
        m_wlToX11Drag.chosenAction = chosenAction;
        m_compositor->dataDevice().notifyWaylandDragStatus(accepted, chosenAction);
        return true;
    }

    // Target X11 window finished consuming drop data -> notify Wayland drag source.
    if (ev.type == a.xdndFinished && ev.window == m_selWindow) {
        if (!m_wlToX11Drag.active || ev.data.data32[0] != m_wlToX11Drag.targetWindow) {
            return true;
        }
        const bool performed = (m_wlToX11Drag.xdndVersion < 5) || ((ev.data.data32[1] & 1u) != 0);
        m_wlToX11Drag = WaylandToX11DragState{};
        m_ownsX11Xdnd = false;
        m_compositor->dataDevice().notifyWaylandDragFinished(performed);
        return true;
    }

    // X11 -> Wayland drag directed at our proxy window.
    if (ev.type == a.xdndEnter && ev.window == m_selWindow) {
        const xcb_window_t srcWin = ev.data.data32[0];
        const bool hasTypeList = (ev.data.data32[1] & 1u) != 0;
        std::vector<std::string> mimes;
        m_x11DragTargets.clear();
        if (hasTypeList && m_wm->connection()) {
            const xcb_get_property_cookie_t c =
                xcb_get_property(m_wm->connection(), 0, srcWin, a.xdndTypeList, XCB_ATOM_ATOM, 0, 256);
            if (xcb_get_property_reply_t* const r = xcb_get_property_reply(m_wm->connection(), c, nullptr)) {
                const std::size_t n = static_cast<std::size_t>(xcb_get_property_value_length(r)) / sizeof(xcb_atom_t);
                const auto* atoms = static_cast<const xcb_atom_t*>(xcb_get_property_value(r));
                for (std::size_t i = 0; i < n; ++i) {
                    m_x11DragTargets.push_back(atoms[i]);
                    const std::string m = atomToMime(atoms[i]);
                    if (!m.empty()) {
                        mimes.push_back(m);
                    }
                }
                std::free(r);
            }
        } else {
            for (int i = 2; i <= 4; ++i) {
                if (ev.data.data32[i] != XCB_ATOM_NONE) {
                    m_x11DragTargets.push_back(ev.data.data32[i]);
                }
                const std::string m = atomToMime(ev.data.data32[i]);
                if (!m.empty()) {
                    mimes.push_back(m);
                }
            }
        }
        beginX11ToWaylandDrag(srcWin, std::move(mimes), WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        return true;
    }

    if (ev.type == a.xdndPosition && ev.window == m_selWindow && m_x11ToWlDrag.active) {
        const std::uint32_t packed = ev.data.data32[2];
        const auto x11X = static_cast<std::int16_t>((packed >> 16) & 0xFFFFu);
        const auto x11Y = static_cast<std::int16_t>(packed & 0xFFFFu);
        const std::uint32_t timeMs = ev.data.data32[3];
        const double inv = 1.0 / m_wm->xwaylandScale();
        const double gx = static_cast<double>(x11X) * inv;
        const double gy = static_cast<double>(x11Y) * inv;
        m_x11ToWlDrag.sourceActions = xdndAtomToWlAction(ev.data.data32[4]);
        m_compositor->dataDevice().updateExternalDragActions(m_x11ToWlDrag.sourceActions);
        m_compositor->dataDevice().updateExternalDragMotion(timeMs, gx, gy);
        return true;
    }

    if (ev.type == a.xdndLeave && ev.window == m_selWindow && m_x11ToWlDrag.active) {
        m_x11ToWlDrag = X11ToWaylandDragState{};
        m_compositor->dataDevice().cancelExternalDrag();
        return true;
    }

    if (ev.type == a.xdndDrop && ev.window == m_selWindow && m_x11ToWlDrag.active) {
        m_compositor->dataDevice().dropExternalDrag();
        return true;
    }

    return false;
}

void XwaylandSelection::beginX11ToWaylandDrag(xcb_window_t sourceWindow, std::vector<std::string> mimeTypes,
                                              std::uint32_t sourceActions)
{
    if (!m_compositor) {
        return;
    }
    m_x11ToWlDrag = X11ToWaylandDragState{};
    m_x11ToWlDrag.active = true;
    m_x11ToWlDrag.sourceWindow = sourceWindow;
    m_x11ToWlDrag.mimeTypes = mimeTypes;
    m_x11ToWlDrag.sourceActions = sourceActions;
    m_compositor->dataDevice().startExternalDrag(std::move(mimeTypes), sourceActions);
}

void XwaylandSelection::onExternalDragReceive(std::string_view mimeType, int writeFd)
{
    if (!m_wm || writeFd < 0) {
        if (writeFd >= 0) {
            ::close(writeFd);
        }
        return;
    }
    startIncomingTransfer(m_wm->atoms().xdndSelection, mimeType, writeFd);
}

void XwaylandSelection::onExternalDragStatus(bool accepted, std::uint32_t chosenAction)
{
    if (!m_x11ToWlDrag.active || !m_wm || m_x11ToWlDrag.sourceWindow == XCB_WINDOW_NONE) {
        return;
    }
    m_x11ToWlDrag.accepted = accepted;
    m_x11ToWlDrag.chosenAction = chosenAction;
    const std::uint32_t flags = accepted ? 1u : 0u;
    const xcb_atom_t actionAtom = accepted ? wlActionToXdndAtom(chosenAction) : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
    sendXdndClientMessage(m_x11ToWlDrag.sourceWindow, m_wm->atoms().xdndStatus, m_selWindow, flags, 0u, 0u, actionAtom);
}

void XwaylandSelection::onExternalDragFinished(bool performed)
{
    if (!m_wm) {
        return;
    }
    const xcb_window_t srcWin = m_x11ToWlDrag.sourceWindow;
    const std::uint32_t action = m_x11ToWlDrag.chosenAction;
    m_x11ToWlDrag = X11ToWaylandDragState{};
    if (srcWin != XCB_WINDOW_NONE) {
        const std::uint32_t flags = performed ? 1u : 0u;
        const xcb_atom_t actionAtom = performed ? wlActionToXdndAtom(action) : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
        sendXdndClientMessage(srcWin, m_wm->atoms().xdndFinished, m_selWindow, flags, actionAtom, 0u, 0u);
    }
}

} // namespace Phosphor
