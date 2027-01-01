// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <xwayland/XwaylandManager.h>

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xwayland-shell-v1-client-protocol.h"

#include <QDeadlineTimer>
#include <QFile>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xcb/sync.h>
#include <xcb/xcb.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xcbext.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Phosphor;

namespace {

// ── Isolated XDG_RUNTIME_DIR guard ───────────────────────────────────────────

struct ScopedTestEnv
{
    QTemporaryDir tempDir;
    QByteArray prevRuntime;
    bool hadRuntime = false;

    ScopedTestEnv()
    {
        hadRuntime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        prevRuntime = qgetenv("XDG_RUNTIME_DIR");
        if (tempDir.isValid()) {
            (void)::chmod(tempDir.path().toUtf8().constData(), 0700);
            qputenv("XDG_RUNTIME_DIR", tempDir.path().toUtf8());
        }
    }

    ~ScopedTestEnv()
    {
        if (hadRuntime) {
            qputenv("XDG_RUNTIME_DIR", prevRuntime);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }
};

void pumpOnce(Compositor& comp, wl_display* clientDisp, int timeoutMs = 5)
{
    if (clientDisp) {
        (void)wl_display_flush(clientDisp);
        (void)wl_display_dispatch_pending(clientDisp);
    }
    wl_event_loop_dispatch(comp.display().eventLoop(), timeoutMs);
    comp.applyCommits();
    comp.display().flushClients();
    if (clientDisp) {
        if (wl_display_prepare_read(clientDisp) == 0) {
            (void)wl_display_flush(clientDisp);
            struct pollfd pfd{};
            pfd.fd = wl_display_get_fd(clientDisp);
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 2) > 0 && (pfd.revents & POLLIN) != 0) {
                (void)wl_display_read_events(clientDisp);
            } else {
                wl_display_cancel_read(clientDisp);
            }
            (void)wl_display_dispatch_pending(clientDisp);
        } else {
            (void)wl_display_dispatch_pending(clientDisp);
        }
    }
}

template<typename Pred>
bool pumpUntil(Compositor& comp, wl_display* clientDisp, Pred&& pred, int maxMs = 4000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        pumpOnce(comp, clientDisp, 5);
    }
    return pred();
}

struct ScopedXauthEnv
{
    QByteArray prev;
    bool hadPrev = false;

    explicit ScopedXauthEnv(const std::string& authPath)
    {
        hadPrev = qEnvironmentVariableIsSet("XAUTHORITY");
        prev = qgetenv("XAUTHORITY");
        if (!authPath.empty()) {
            qputenv("XAUTHORITY", QByteArray(authPath.data(), static_cast<qsizetype>(authPath.size())));
        }
    }

    ~ScopedXauthEnv()
    {
        if (hadPrev) {
            qputenv("XAUTHORITY", prev);
        } else {
            qunsetenv("XAUTHORITY");
        }
    }
};

[[nodiscard]] bool hasXwaylandBinary()
{
    return !QStandardPaths::findExecutable(QStringLiteral("Xwayland")).isEmpty();
}

[[nodiscard]] int createMemFd(std::size_t bytes)
{
    const int fd = ::memfd_create("phosphor-p10-test", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (::ftruncate(fd, static_cast<off_t>(bytes)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

[[nodiscard]] wl_buffer* createShmBuffer(wl_shm* shm, std::int32_t w, std::int32_t h)
{
    const std::int32_t stride = w * 4;
    const std::size_t bytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
    const int fd = createMemFd(bytes);
    if (fd < 0) {
        return nullptr;
    }
    wl_shm_pool* pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(bytes));
    wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    ::close(fd);
    return buf;
}

[[nodiscard]] xcb_connection_t* connectXcbWhilePumping(Compositor& comp, wl_display* wlDisp,
                                                       const std::string& displayName)
{
    // Xwayland may issue a wl_display_roundtrip during initial X11 client/XKB setup.
    // Running xcb_connect on a short worker thread while pumping the compositor avoids
    // any single-threaded AB-BA deadlock between the in-process compositor and Xwayland.
    std::atomic<bool> done{false};
    xcb_connection_t* conn = nullptr;
    std::thread connector([&]() {
        int screenNum = 0;
        conn = xcb_connect(displayName.c_str(), &screenNum);
        done.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        pumpOnce(comp, wlDisp, 5);
    }
    connector.join();
    return conn;
}

template<typename ReplyT>
[[nodiscard]] ReplyT* pollXcbReply(Compositor& comp, wl_display* wlDisp, xcb_connection_t* conn, unsigned int sequence,
                                   int maxMs = 4000)
{
    xcb_flush(conn);
    void* rawReply = nullptr;
    xcb_generic_error_t* err = nullptr;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (xcb_poll_for_reply(conn, sequence, &rawReply, &err) != 0) {
            if (err) {
                std::free(err);
                return nullptr;
            }
            return static_cast<ReplyT*>(rawReply);
        }
        if (xcb_connection_has_error(conn) != 0) {
            return nullptr;
        }
        pumpOnce(comp, wlDisp, 5);
    }
    return nullptr;
}

[[nodiscard]] xcb_atom_t internXAtom(Compositor& comp, wl_display* wlDisp, xcb_connection_t* conn, const char* name)
{
    const xcb_intern_atom_cookie_t c = xcb_intern_atom(conn, 0, static_cast<std::uint16_t>(std::strlen(name)), name);
    xcb_intern_atom_reply_t* const r = pollXcbReply<xcb_intern_atom_reply_t>(comp, wlDisp, conn, c.sequence);
    if (!r) {
        return XCB_ATOM_NONE;
    }
    const xcb_atom_t a = r->atom;
    std::free(r);
    return a;
}

[[nodiscard]] std::string readXStringProp(Compositor& comp, wl_display* wlDisp, xcb_connection_t* conn,
                                          xcb_window_t win, xcb_atom_t prop)
{
    const xcb_get_property_cookie_t c = xcb_get_property(conn, 0, win, prop, XCB_GET_PROPERTY_TYPE_ANY, 0, 4096);
    xcb_get_property_reply_t* const r = pollXcbReply<xcb_get_property_reply_t>(comp, wlDisp, conn, c.sequence);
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
}

[[nodiscard]] std::vector<std::uint32_t> readXU32ListProp(Compositor& comp, wl_display* wlDisp, xcb_connection_t* conn,
                                                          xcb_window_t win, xcb_atom_t prop)
{
    const xcb_get_property_cookie_t c = xcb_get_property(conn, 0, win, prop, XCB_GET_PROPERTY_TYPE_ANY, 0, 256);
    xcb_get_property_reply_t* const r = pollXcbReply<xcb_get_property_reply_t>(comp, wlDisp, conn, c.sequence);
    if (!r) {
        return {};
    }
    std::vector<std::uint32_t> out;
    const std::size_t n = static_cast<std::size_t>(xcb_get_property_value_length(r)) / sizeof(std::uint32_t);
    const auto* ptr = static_cast<const std::uint32_t*>(xcb_get_property_value(r));
    out.assign(ptr, ptr + n);
    std::free(r);
    return out;
}

// ── Wayland Client Fixture for Shell, Clipboard, Primary & DnD ───────────────

struct Phase10WlClient
{
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;
    xdg_wm_base* xdgWmBase = nullptr;
    xwayland_shell_v1* xwShell = nullptr;
    wl_data_device_manager* dataMgr = nullptr;
    wl_data_device* dataDev = nullptr;
    zwp_primary_selection_device_manager_v1* primaryMgr = nullptr;
    zwp_primary_selection_device_v1* primaryDev = nullptr;
    ext_foreign_toplevel_list_v1* foreignList = nullptr;
    std::vector<ext_foreign_toplevel_handle_v1*> foreignHandles;
    std::vector<std::string> foreignTitles;
    std::vector<std::string> foreignAppIds;

    // Selection & DnD tracking
    wl_data_offer* currentClipboardOffer = nullptr;
    std::vector<std::string> clipboardOfferMimes;
    zwp_primary_selection_offer_v1* currentPrimaryOffer = nullptr;
    std::vector<std::string> primaryOfferMimes;

    wl_data_offer* activeDndOffer = nullptr;
    std::vector<std::string> dndOfferMimes;
    int dndEnterCount = 0;
    int dndDropCount = 0;
    std::uint32_t lastDndEnterSerial = 0;
    std::uint32_t lastButtonSerial = 0;
    int xdgConfigureCount = 0;

    std::string outgoingPayload;
    int sourceTargetCount = 0;
    std::string lastSourceTarget;
    std::uint32_t lastSourceAction = 0;
    int sourceDropPerformedCount = 0;
    int sourceFinishedCount = 0;
    int sourceCancelledCount = 0;
    std::vector<std::thread> writerThreads;

    ~Phase10WlClient()
    {
        for (std::thread& t : writerThreads) {
            if (t.joinable()) {
                t.join();
            }
        }
    }
};

const xdg_wm_base_listener kXdgWmListener = {
    .ping =
        [](void*, xdg_wm_base* wm, uint32_t serial) {
            xdg_wm_base_pong(wm, serial);
        },
};

const xdg_surface_listener kXdgSurfaceListener = {
    .configure =
        [](void* data, xdg_surface* xs, uint32_t serial) {
            xdg_surface_ack_configure(xs, serial);
            if (auto* c = static_cast<Phase10WlClient*>(data)) {
                ++c->xdgConfigureCount;
            }
        },
};

const xdg_toplevel_listener kXdgToplevelListener = {
    .configure = [](void*, xdg_toplevel*, int32_t, int32_t, wl_array*) { },
    .close = [](void*, xdg_toplevel*) { },
    .configure_bounds = [](void*, xdg_toplevel*, int32_t, int32_t) { },
    .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
};

const wl_pointer_listener kPointerListener = {
    .enter = [](void*, wl_pointer*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) { },
    .leave = [](void*, wl_pointer*, uint32_t, wl_surface*) { },
    .motion = [](void*, wl_pointer*, uint32_t, wl_fixed_t, wl_fixed_t) { },
    .button =
        [](void* data, wl_pointer*, uint32_t serial, uint32_t, uint32_t, uint32_t state) {
            if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
                static_cast<Phase10WlClient*>(data)->lastButtonSerial = serial;
            }
        },
    .axis = [](void*, wl_pointer*, uint32_t, uint32_t, wl_fixed_t) { },
    .frame = [](void*, wl_pointer*) { },
    .axis_source = [](void*, wl_pointer*, uint32_t) { },
    .axis_stop = [](void*, wl_pointer*, uint32_t, uint32_t) { },
    .axis_discrete = [](void*, wl_pointer*, uint32_t, int32_t) { },
    .axis_value120 = [](void*, wl_pointer*, uint32_t, int32_t) { },
    .axis_relative_direction = [](void*, wl_pointer*, uint32_t, uint32_t) { },
#ifdef WL_POINTER_WARP_SINCE_VERSION
    .warp = [](void*, wl_pointer*, wl_fixed_t, wl_fixed_t) { },
#endif
};

struct OfferMimesCollector
{
    Phase10WlClient* client = nullptr;
    std::vector<std::string> mimes;
};

const wl_data_offer_listener kDataOfferListener = {
    .offer =
        [](void* data, wl_data_offer*, const char* mime) {
            if (auto* col = static_cast<OfferMimesCollector*>(data); col && mime) {
                col->mimes.emplace_back(mime);
            }
        },
    .source_actions = [](void*, wl_data_offer*, uint32_t) { },
    .action = [](void*, wl_data_offer*, uint32_t) { },
};

const wl_data_device_listener kDataDeviceListener = {
    .data_offer =
        [](void* data, wl_data_device*, wl_data_offer* offer) {
            auto* c = static_cast<Phase10WlClient*>(data);
            auto* col = new OfferMimesCollector{c, {}};
            wl_data_offer_add_listener(offer, &kDataOfferListener, col);
        },
    .enter =
        [](void* data, wl_data_device*, uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer* offer) {
            auto* c = static_cast<Phase10WlClient*>(data);
            if (c->activeDndOffer && c->activeDndOffer != offer) {
                delete static_cast<OfferMimesCollector*>(wl_data_offer_get_user_data(c->activeDndOffer));
                wl_data_offer_destroy(c->activeDndOffer);
            }
            c->activeDndOffer = offer;
            c->lastDndEnterSerial = serial;
            ++c->dndEnterCount;
            c->dndOfferMimes.clear();
            if (offer) {
                if (auto* col = static_cast<OfferMimesCollector*>(wl_data_offer_get_user_data(offer))) {
                    c->dndOfferMimes = col->mimes;
                }
            }
        },
    .leave = [](void*, wl_data_device*) { },
    .motion = [](void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) { },
    .drop =
        [](void* data, wl_data_device*) {
            ++static_cast<Phase10WlClient*>(data)->dndDropCount;
        },
    .selection =
        [](void* data, wl_data_device*, wl_data_offer* offer) {
            auto* c = static_cast<Phase10WlClient*>(data);
            if (c->currentClipboardOffer && c->currentClipboardOffer != offer) {
                delete static_cast<OfferMimesCollector*>(wl_data_offer_get_user_data(c->currentClipboardOffer));
                wl_data_offer_destroy(c->currentClipboardOffer);
            }
            c->currentClipboardOffer = offer;
            c->clipboardOfferMimes.clear();
            if (offer) {
                if (auto* col = static_cast<OfferMimesCollector*>(wl_data_offer_get_user_data(offer))) {
                    c->clipboardOfferMimes = col->mimes;
                }
            }
        },
};

const zwp_primary_selection_offer_v1_listener kPrimaryOfferListener = {
    .offer =
        [](void* data, zwp_primary_selection_offer_v1*, const char* mime) {
            if (auto* col = static_cast<OfferMimesCollector*>(data); col && mime) {
                col->mimes.emplace_back(mime);
            }
        },
};

const zwp_primary_selection_device_v1_listener kPrimaryDeviceListener = {
    .data_offer =
        [](void* data, zwp_primary_selection_device_v1*, zwp_primary_selection_offer_v1* offer) {
            auto* c = static_cast<Phase10WlClient*>(data);
            auto* col = new OfferMimesCollector{c, {}};
            zwp_primary_selection_offer_v1_add_listener(offer, &kPrimaryOfferListener, col);
        },
    .selection =
        [](void* data, zwp_primary_selection_device_v1*, zwp_primary_selection_offer_v1* offer) {
            auto* c = static_cast<Phase10WlClient*>(data);
            if (c->currentPrimaryOffer && c->currentPrimaryOffer != offer) {
                delete static_cast<OfferMimesCollector*>(
                    zwp_primary_selection_offer_v1_get_user_data(c->currentPrimaryOffer));
                zwp_primary_selection_offer_v1_destroy(c->currentPrimaryOffer);
            }
            c->currentPrimaryOffer = offer;
            c->primaryOfferMimes.clear();
            if (offer) {
                if (auto* col =
                        static_cast<OfferMimesCollector*>(zwp_primary_selection_offer_v1_get_user_data(offer))) {
                    c->primaryOfferMimes = col->mimes;
                }
            }
        },
};

const wl_data_source_listener kDataSourceListener = {
    .target =
        [](void* data, wl_data_source*, const char* mime) {
            auto* c = static_cast<Phase10WlClient*>(data);
            ++c->sourceTargetCount;
            c->lastSourceTarget = mime ? mime : "";
        },
    .send =
        [](void* data, wl_data_source*, const char*, int32_t fd) {
            auto* c = static_cast<Phase10WlClient*>(data);
            std::string payload = c->outgoingPayload;
            // Write on a bounded worker thread so an in-process Wayland client cannot
            // deadlock the single-threaded compositor when kernel pipe capacity is smaller
            // than the payload (for example 4 KiB pipes under pipe-user-pages-soft).
            c->writerThreads.emplace_back([fd, buf = std::move(payload)]() {
                const int flags = ::fcntl(fd, F_GETFL, 0);
                if (flags >= 0) {
                    (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
                }
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                std::size_t written = 0;
                while (written < buf.size()) {
                    const ssize_t n = ::write(fd, buf.data() + written, buf.size() - written);
                    if (n > 0) {
                        written += static_cast<std::size_t>(n);
                    } else if (n < 0 && errno == EINTR) {
                        continue;
                    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        const auto now = std::chrono::steady_clock::now();
                        if (now >= deadline) {
                            break;
                        }
                        const auto remMs =
                            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                        pollfd pfd{};
                        pfd.fd = fd;
                        pfd.events = POLLOUT;
                        if (::poll(&pfd, 1, static_cast<int>(std::min<long long>(remMs, 50))) < 0 && errno != EINTR) {
                            break;
                        }
                    } else {
                        break;
                    }
                }
                ::close(fd);
            });
        },
    .cancelled =
        [](void* data, wl_data_source*) {
            ++static_cast<Phase10WlClient*>(data)->sourceCancelledCount;
        },
    .dnd_drop_performed =
        [](void* data, wl_data_source*) {
            ++static_cast<Phase10WlClient*>(data)->sourceDropPerformedCount;
        },
    .dnd_finished =
        [](void* data, wl_data_source*) {
            ++static_cast<Phase10WlClient*>(data)->sourceFinishedCount;
        },
    .action =
        [](void* data, wl_data_source*, uint32_t action) {
            static_cast<Phase10WlClient*>(data)->lastSourceAction = action;
        },
};

const ext_foreign_toplevel_handle_v1_listener kForeignHandleListener = {
    .closed = [](void*, ext_foreign_toplevel_handle_v1*) { },
    .done = [](void*, ext_foreign_toplevel_handle_v1*) { },
    .title =
        [](void* data, ext_foreign_toplevel_handle_v1*, const char* title) {
            if (auto* c = static_cast<Phase10WlClient*>(data); c && title) {
                c->foreignTitles.emplace_back(title);
            }
        },
    .app_id =
        [](void* data, ext_foreign_toplevel_handle_v1*, const char* appId) {
            if (auto* c = static_cast<Phase10WlClient*>(data); c && appId) {
                c->foreignAppIds.emplace_back(appId);
            }
        },
    .identifier = [](void*, ext_foreign_toplevel_handle_v1*, const char*) { },
};

const ext_foreign_toplevel_list_v1_listener kForeignListListener = {
    .toplevel =
        [](void* data, ext_foreign_toplevel_list_v1*, ext_foreign_toplevel_handle_v1* handle) {
            auto* c = static_cast<Phase10WlClient*>(data);
            c->foreignHandles.push_back(handle);
            ext_foreign_toplevel_handle_v1_add_listener(handle, &kForeignHandleListener, c);
        },
    .finished = [](void*, ext_foreign_toplevel_list_v1*) { },
};

const wl_registry_listener kRegistryListener = {
    .global =
        [](void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver) {
            auto* c = static_cast<Phase10WlClient*>(data);
            if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                c->compositor = static_cast<wl_compositor*>(
                    wl_registry_bind(reg, name, &wl_compositor_interface, std::min<uint32_t>(ver, 6)));
            } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
            } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
                c->seat =
                    static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min<uint32_t>(ver, 8)));
            } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                c->xdgWmBase = static_cast<xdg_wm_base*>(
                    wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min<uint32_t>(ver, 5)));
                xdg_wm_base_add_listener(c->xdgWmBase, &kXdgWmListener, c);
            } else if (std::strcmp(iface, xwayland_shell_v1_interface.name) == 0) {
                c->xwShell =
                    static_cast<xwayland_shell_v1*>(wl_registry_bind(reg, name, &xwayland_shell_v1_interface, 1));
            } else if (std::strcmp(iface, wl_data_device_manager_interface.name) == 0) {
                c->dataMgr = static_cast<wl_data_device_manager*>(
                    wl_registry_bind(reg, name, &wl_data_device_manager_interface, std::min<uint32_t>(ver, 3)));
            } else if (std::strcmp(iface, zwp_primary_selection_device_manager_v1_interface.name) == 0) {
                c->primaryMgr = static_cast<zwp_primary_selection_device_manager_v1*>(
                    wl_registry_bind(reg, name, &zwp_primary_selection_device_manager_v1_interface, 1));
            } else if (std::strcmp(iface, ext_foreign_toplevel_list_v1_interface.name) == 0) {
                c->foreignList = static_cast<ext_foreign_toplevel_list_v1*>(
                    wl_registry_bind(reg, name, &ext_foreign_toplevel_list_v1_interface, 1));
                ext_foreign_toplevel_list_v1_add_listener(c->foreignList, &kForeignListListener, c);
            }
        },
    .global_remove = [](void*, wl_registry*, uint32_t) { },
};

void destroyWlClient(Phase10WlClient& c)
{
    for (ext_foreign_toplevel_handle_v1* h : c.foreignHandles) {
        ext_foreign_toplevel_handle_v1_destroy(h);
    }
    c.foreignHandles.clear();
    if (c.foreignList) {
        ext_foreign_toplevel_list_v1_destroy(c.foreignList);
        c.foreignList = nullptr;
    }
    if (c.currentClipboardOffer) {
        delete static_cast<OfferMimesCollector*>(wl_data_offer_get_user_data(c.currentClipboardOffer));
        wl_data_offer_destroy(c.currentClipboardOffer);
        c.currentClipboardOffer = nullptr;
    }
    if (c.activeDndOffer) {
        delete static_cast<OfferMimesCollector*>(wl_data_offer_get_user_data(c.activeDndOffer));
        wl_data_offer_destroy(c.activeDndOffer);
        c.activeDndOffer = nullptr;
    }
    if (c.currentPrimaryOffer) {
        delete static_cast<OfferMimesCollector*>(zwp_primary_selection_offer_v1_get_user_data(c.currentPrimaryOffer));
        zwp_primary_selection_offer_v1_destroy(c.currentPrimaryOffer);
        c.currentPrimaryOffer = nullptr;
    }
    if (c.primaryDev) {
        zwp_primary_selection_device_v1_destroy(c.primaryDev);
    }
    if (c.primaryMgr) {
        zwp_primary_selection_device_manager_v1_destroy(c.primaryMgr);
    }
    if (c.dataDev) {
        wl_data_device_release(c.dataDev);
    }
    if (c.dataMgr) {
        wl_data_device_manager_destroy(c.dataMgr);
    }
    if (c.xwShell) {
        xwayland_shell_v1_destroy(c.xwShell);
    }
    if (c.xdgWmBase) {
        xdg_wm_base_destroy(c.xdgWmBase);
    }
    if (c.keyboard) {
        wl_keyboard_release(c.keyboard);
    }
    if (c.pointer) {
        wl_pointer_release(c.pointer);
    }
    if (c.seat) {
        wl_seat_release(c.seat);
    }
    if (c.shm) {
        wl_shm_destroy(c.shm);
    }
    if (c.compositor) {
        wl_compositor_destroy(c.compositor);
    }
}

void drawSolidX11Window(xcb_connection_t* conn, xcb_window_t win, std::uint16_t w, std::uint16_t h, std::uint32_t pixel)
{
    const xcb_gcontext_t gc = xcb_generate_id(conn);
    const std::uint32_t vals[2] = {pixel, pixel};
    xcb_create_gc(conn, gc, win, XCB_GC_FOREGROUND | XCB_GC_BACKGROUND, vals);
    const xcb_rectangle_t rect{0, 0, w, h};
    xcb_poly_fill_rectangle(conn, win, gc, 1, &rect);
    xcb_free_gc(conn, gc);
    xcb_flush(conn);
}

// Maps an X11 window, waits for MapNotify so the window is viewable (after SubstructureRedirect
// MapRequest -> WM MapWindow), and then draws so XWayland receives real post-map damage.
[[nodiscard]] bool mapAndDrawX11Window(Compositor& comp, wl_display* wlDisp, xcb_connection_t* conn, xcb_window_t win,
                                       std::uint16_t w, std::uint16_t h, std::uint32_t pixel, int maxMs = 4000)
{
    xcb_map_window(conn, win);
    xcb_flush(conn);
    bool mapped = false;
    const bool ok = pumpUntil(
        comp, wlDisp,
        [&]() {
            while (xcb_generic_event_t* ev = xcb_poll_for_event(conn)) {
                if ((ev->response_type & ~0x80u) == XCB_MAP_NOTIFY) {
                    const auto* mn = reinterpret_cast<const xcb_map_notify_event_t*>(ev);
                    if (mn->window == win) {
                        mapped = true;
                    }
                }
                std::free(ev);
            }
            return mapped;
        },
        maxMs);
    if (!ok) {
        return false;
    }
    drawSolidX11Window(conn, win, w, h, pixel);
    return true;
}

} // namespace

class TestPhase10Xwayland : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void xwaylandShellProtocolAndErrors();
    void sizeHintsClampingAndBackoffPolicy();
    void realXwaylandWindowLifecycleEwmhAndOverrideRedirect();
    void netWmSyncRequestAndSizeHintsInLayoutTransaction();
    void normalHintsChangeAfterMapNotifiesPlacement();
    void layoutRetargetAndCancelOfSyncWindows();
    void tabGroupOfRealX11Windows();
    void stateOfRealX11WindowThatMapsAgain_data();
    void stateOfRealX11WindowThatMapsAgain();
    void x11WindowHasItsStatesBeforeItsFirstFrame();
    void statesAfterTheFirstFrameReachTheServerBeforeAnUnmap();
    void firstMapOfAMaximizedX11WindowKeepsItsMinimum();
    void firstMapOfAnX11WindowTakesItsStates_data();
    void firstMapOfAnX11WindowTakesItsStates();
    void layerOfARuleDoesNotStayWithAnX11Window_data();
    void layerOfARuleDoesNotStayWithAnX11Window();
    void anX11WindowStaysAboveWithItsDialog();
    void aModalX11DialogTakesTheFocusOfItsWindow();
    void anX11WindowHasItsProcessAndItsBorder();
    void statesOfAnX11WindowFollowTheUserAndTheClient_data();
    void statesOfAnX11WindowFollowTheUserAndTheClient();
    void configureEchoesAndScaleModeAtAnOutputChange();
    void clipboardAndPrimaryBridgeWithIncrBothDirections();
    void xdndV5DragAndDropBridgeBothDirections();
    void mixedScaleAppScaleAndCompositorScale();
    void xwaylandCrashRecoveryWithBackoff();
};

void TestPhase10Xwayland::xwaylandShellProtocolAndErrors()
{
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    Compositor comp;
    OutputSpec spec;
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-shell"));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });

    // 1. Regular non-XWayland client must NOT see xwayland_shell_v1 in wl_registry.
    {
        wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
        QVERIFY(cDisp != nullptr);
        Phase10WlClient c;
        wl_registry* reg = wl_display_get_registry(cDisp);
        auto cGuard = qScopeGuard([&]() {
            destroyWlClient(c);
            wl_registry_destroy(reg);
            wl_display_disconnect(cDisp);
        });
        wl_registry_add_listener(reg, &kRegistryListener, &c);
        QVERIFY(pumpUntil(
            comp, cDisp,
            [&]() {
                return c.compositor != nullptr;
            },
            2000));
        QVERIFY(c.compositor != nullptr);
        QVERIFY(c.xwShell == nullptr);
    }

    // 2. Enable testMode so unit test client can bind xwayland_shell_v1 and verify protocol errors.
    comp.setTestMode(true);

    // 2a. Zero serial posts INVALID_SERIAL.
    {
        wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
        QVERIFY(cDisp != nullptr);
        Phase10WlClient c;
        wl_registry* reg = wl_display_get_registry(cDisp);
        wl_surface* s = nullptr;
        xwayland_surface_v1* xws = nullptr;
        auto cGuard = qScopeGuard([&]() {
            if (xws) {
                xwayland_surface_v1_destroy(xws);
            }
            if (s) {
                wl_surface_destroy(s);
            }
            destroyWlClient(c);
            wl_registry_destroy(reg);
            wl_display_disconnect(cDisp);
        });
        wl_registry_add_listener(reg, &kRegistryListener, &c);
        QVERIFY(pumpUntil(
            comp, cDisp,
            [&]() {
                return c.compositor != nullptr && c.xwShell != nullptr;
            },
            2000));

        s = wl_compositor_create_surface(c.compositor);
        xws = xwayland_shell_v1_get_xwayland_surface(c.xwShell, s);
        xwayland_surface_v1_set_serial(xws, 0, 0);
        QVERIFY(pumpUntil(
            comp, cDisp,
            [&]() {
                return wl_display_get_error(cDisp) != 0;
            },
            2000));
        QCOMPARE(wl_display_get_error(cDisp), EPROTO);
        const wl_interface* errIface = nullptr;
        uint32_t errId = 0;
        const uint32_t errCode = wl_display_get_protocol_error(cDisp, &errIface, &errId);
        QVERIFY(errIface != nullptr);
        QCOMPARE(std::string(errIface->name), std::string(xwayland_surface_v1_interface.name));
        QCOMPARE(errCode, static_cast<uint32_t>(XWAYLAND_SURFACE_V1_ERROR_INVALID_SERIAL));
    }

    // 2b. Double committed serial posts ALREADY_ASSOCIATED.
    {
        wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
        QVERIFY(cDisp != nullptr);
        Phase10WlClient c;
        wl_registry* reg = wl_display_get_registry(cDisp);
        wl_surface* s = nullptr;
        xwayland_surface_v1* xws = nullptr;
        auto cGuard = qScopeGuard([&]() {
            if (xws) {
                xwayland_surface_v1_destroy(xws);
            }
            if (s) {
                wl_surface_destroy(s);
            }
            destroyWlClient(c);
            wl_registry_destroy(reg);
            wl_display_disconnect(cDisp);
        });
        wl_registry_add_listener(reg, &kRegistryListener, &c);
        QVERIFY(pumpUntil(
            comp, cDisp,
            [&]() {
                return c.compositor != nullptr && c.xwShell != nullptr;
            },
            2000));

        s = wl_compositor_create_surface(c.compositor);
        xws = xwayland_shell_v1_get_xwayland_surface(c.xwShell, s);
        xwayland_surface_v1_set_serial(xws, 42, 0);
        wl_surface_commit(s);
        for (int i = 0; i < 6; ++i) {
            pumpOnce(comp, cDisp, 2);
        }
        QCOMPARE(wl_display_get_error(cDisp), 0);

        xwayland_surface_v1_set_serial(xws, 43, 0);
        wl_surface_commit(s);
        QVERIFY(pumpUntil(
            comp, cDisp,
            [&]() {
                return wl_display_get_error(cDisp) != 0;
            },
            2000));
        QCOMPARE(wl_display_get_error(cDisp), EPROTO);
        const wl_interface* errIface = nullptr;
        uint32_t errId = 0;
        const uint32_t errCode = wl_display_get_protocol_error(cDisp, &errIface, &errId);
        QVERIFY(errIface != nullptr);
        QCOMPARE(std::string(errIface->name), std::string(xwayland_surface_v1_interface.name));
        QCOMPARE(errCode, static_cast<uint32_t>(XWAYLAND_SURFACE_V1_ERROR_ALREADY_ASSOCIATED));
    }

    // 2c. Attaching xwayland_surface_v1 to an xdg_surface posts ROLE error.
    {
        wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
        QVERIFY(cDisp != nullptr);
        Phase10WlClient c;
        wl_registry* reg = wl_display_get_registry(cDisp);
        wl_surface* s = nullptr;
        xdg_surface* xs = nullptr;
        xdg_toplevel* tl = nullptr;
        xwayland_surface_v1* xws = nullptr;
        auto cGuard = qScopeGuard([&]() {
            if (xws) {
                xwayland_surface_v1_destroy(xws);
            }
            if (tl) {
                xdg_toplevel_destroy(tl);
            }
            if (xs) {
                xdg_surface_destroy(xs);
            }
            if (s) {
                wl_surface_destroy(s);
            }
            destroyWlClient(c);
            wl_registry_destroy(reg);
            wl_display_disconnect(cDisp);
        });
        wl_registry_add_listener(reg, &kRegistryListener, &c);
        QVERIFY(pumpUntil(
            comp, cDisp,
            [&]() {
                return c.compositor != nullptr && c.xdgWmBase != nullptr && c.xwShell != nullptr;
            },
            2000));

        s = wl_compositor_create_surface(c.compositor);
        xs = xdg_wm_base_get_xdg_surface(c.xdgWmBase, s);
        tl = xdg_surface_get_toplevel(xs);
        xws = xwayland_shell_v1_get_xwayland_surface(c.xwShell, s);
        QVERIFY(pumpUntil(
            comp, cDisp,
            [&]() {
                return wl_display_get_error(cDisp) != 0;
            },
            2000));
        QCOMPARE(wl_display_get_error(cDisp), EPROTO);
        const wl_interface* errIface = nullptr;
        uint32_t errId = 0;
        const uint32_t errCode = wl_display_get_protocol_error(cDisp, &errIface, &errId);
        QVERIFY(errIface != nullptr);
        QCOMPARE(std::string(errIface->name), std::string(xwayland_shell_v1_interface.name));
        QCOMPARE(errCode, static_cast<uint32_t>(XWAYLAND_SHELL_V1_ERROR_ROLE));
    }
}

void TestPhase10Xwayland::sizeHintsClampingAndBackoffPolicy()
{
    ViewSizeHints hints{};
    hints.minWidth = 200;
    hints.minHeight = 150;
    hints.maxWidth = 600;
    hints.maxHeight = 450;
    hints.baseWidth = 200;
    hints.baseHeight = 150;
    hints.widthInc = 20;
    hints.heightInc = 10;

    QCOMPARE(clampRectToSizeHints(RectI{5, 10, 100, 80}, hints), (RectI{5, 10, 200, 150}));
    QCOMPARE(clampRectToSizeHints(RectI{5, 10, 900, 800}, hints), (RectI{5, 10, 600, 450}));
    QCOMPARE(clampRectToSizeHints(RectI{5, 10, 315, 227}, hints), (RectI{5, 10, 300, 220}));

    ViewSizeHints fixed{};
    fixed.minWidth = 320;
    fixed.minHeight = 240;
    fixed.maxWidth = 320;
    fixed.maxHeight = 240;
    fixed.fixedSize = true;
    QCOMPARE(clampRectToSizeHints(RectI{0, 0, 800, 600}, fixed), (RectI{0, 0, 320, 240}));

    XwaylandScaleMode parsed = XwaylandScaleMode::AppScale;
    QVERIFY(parseXwaylandScaleMode("compositor", parsed));
    QCOMPARE(parsed, XwaylandScaleMode::CompositorScale);
    QCOMPARE(std::string_view(xwaylandScaleModeName(parsed)), std::string_view("compositor"));
    QVERIFY(parseXwaylandScaleMode("app", parsed));
    QCOMPARE(parsed, XwaylandScaleMode::AppScale);
    QCOMPARE(std::string_view(xwaylandScaleModeName(parsed)), std::string_view("app"));
    QVERIFY(parseXwaylandScaleMode("unscaled", parsed));
    QCOMPARE(parsed, XwaylandScaleMode::Unscaled);
    QCOMPARE(std::string_view(xwaylandScaleModeName(parsed)), std::string_view("unscaled"));
    QVERIFY(parseXwaylandScaleMode("zero-scaling", parsed));
    QCOMPARE(parsed, XwaylandScaleMode::Unscaled);
    QVERIFY(!parseXwaylandScaleMode("invalid", parsed));

    QCOMPARE(computeXwaylandScaleFactor(XwaylandScaleMode::AppScale, 1.0), 1.0);
    QCOMPARE(computeXwaylandScaleFactor(XwaylandScaleMode::AppScale, 1.5), 2.0);
    QCOMPARE(computeXwaylandScaleFactor(XwaylandScaleMode::AppScale, 2.0), 2.0);
    QCOMPARE(computeXwaylandScaleFactor(XwaylandScaleMode::CompositorScale, 2.0), 1.0);
    QCOMPARE(computeXwaylandScaleFactor(XwaylandScaleMode::Unscaled, 1.0), 1.0);
    QCOMPARE(computeXwaylandScaleFactor(XwaylandScaleMode::Unscaled, 1.5), 1.5);
    QCOMPARE(computeXwaylandScaleFactor(XwaylandScaleMode::Unscaled, 2.25), 2.25);

    QCOMPARE(computeXwaylandBackoffMs(500, 1), 500u);
    QCOMPARE(computeXwaylandBackoffMs(500, 2), 1000u);
    QCOMPARE(computeXwaylandBackoffMs(500, 3), 2000u);
}

void TestPhase10Xwayland::realXwaylandWindowLifecycleEwmhAndOverrideRedirect()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }

    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-ewmh"));

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 50;
    QVERIFY(xwMgr.start(comp, opts));

    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });

    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    QVERIFY(!xwMgr.displayName().empty());
    ScopedXauthEnv xauth(xwMgr.authFilePath());

    wl_display* obsDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(obsDisp != nullptr);
    Phase10WlClient obsClient;
    wl_registry* obsReg = wl_display_get_registry(obsDisp);
    auto obsGuard = qScopeGuard([&]() {
        destroyWlClient(obsClient);
        wl_registry_destroy(obsReg);
        wl_display_disconnect(obsDisp);
    });
    wl_registry_add_listener(obsReg, &kRegistryListener, &obsClient);
    QVERIFY(pumpUntil(
        comp, obsDisp,
        [&]() {
            return obsClient.foreignList != nullptr;
        },
        2000));

    xcb_connection_t* xconn = connectXcbWhilePumping(comp, obsDisp, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    QCOMPARE(xcb_connection_has_error(xconn), 0);

    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    QVERIFY(screen != nullptr);

    // Check EWMH root properties & RESOURCE_MANAGER Xft.dpi.
    const xcb_atom_t aCheck = internXAtom(comp, obsDisp, xconn, "_NET_SUPPORTING_WM_CHECK");
    const xcb_atom_t aSupported = internXAtom(comp, obsDisp, xconn, "_NET_SUPPORTED");
    const xcb_atom_t aResMgr = internXAtom(comp, obsDisp, xconn, "RESOURCE_MANAGER");
    const xcb_atom_t aNetWmName = internXAtom(comp, obsDisp, xconn, "_NET_WM_NAME");
    const xcb_atom_t aUtf8 = internXAtom(comp, obsDisp, xconn, "UTF8_STRING");
    const xcb_atom_t aWmProtocols = internXAtom(comp, obsDisp, xconn, "WM_PROTOCOLS");
    const xcb_atom_t aWmDelete = internXAtom(comp, obsDisp, xconn, "WM_DELETE_WINDOW");
    const xcb_atom_t aClientList = internXAtom(comp, obsDisp, xconn, "_NET_CLIENT_LIST");
    const xcb_atom_t aActiveWin = internXAtom(comp, obsDisp, xconn, "_NET_ACTIVE_WINDOW");
    const xcb_atom_t aNetWmState = internXAtom(comp, obsDisp, xconn, "_NET_WM_STATE");
    const xcb_atom_t aMaxHorz = internXAtom(comp, obsDisp, xconn, "_NET_WM_STATE_MAXIMIZED_HORZ");
    const xcb_atom_t aFullscreen = internXAtom(comp, obsDisp, xconn, "_NET_WM_STATE_FULLSCREEN");

    QVERIFY(!readXU32ListProp(comp, obsDisp, xconn, screen->root, aCheck).empty());
    QVERIFY(!readXU32ListProp(comp, obsDisp, xconn, screen->root, aSupported).empty());
    const std::string resMgr = readXStringProp(comp, obsDisp, xconn, screen->root, aResMgr);
    QVERIFY(resMgr.find("Xft.dpi:\t96") != std::string::npos);

    // Create and map a managed X11 window.
    const xcb_window_t win = xcb_generate_id(xconn);
    const std::uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, win, screen->root, 40, 50, 400, 300, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, mask, vals);

    const char title[] = "X11 Test App";
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, win, aNetWmName, aUtf8, 8, sizeof(title) - 1, title);
    const char wmClass[] = "xtest\0XTest";
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, sizeof(wmClass),
                        wmClass);
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, win, aWmProtocols, XCB_ATOM_ATOM, 32, 1, &aWmDelete);
    QVERIFY(mapAndDrawX11Window(comp, obsDisp, xconn, win, 400, 300, 0xFF336699u));

    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            if (comp.views().ids().empty()) {
                return false;
            }
            const ViewHot* vh = comp.views().hot(comp.views().ids().front());
            return vh && vh->mapped && vh->isXwayland;
        },
        4000));

    const ViewId vid = comp.views().ids().front();
    const ViewHot* vh = comp.views().hot(vid);
    const ViewCold* vc = comp.views().cold(vid);
    QVERIFY(vh != nullptr && vc != nullptr);
    QCOMPARE(vc->title, std::string("X11 Test App"));
    QCOMPARE(vc->appId, std::string("XTest"));
    QCOMPARE(vh->geometry.width, 400);
    QCOMPARE(vh->geometry.height, 300);

    // Hit-testing must resolve the XWayland ViewId on scene nodes, and foreign-toplevel must list it.
    double hitLx = 0.0;
    double hitLy = 0.0;
    ViewId hitVid;
    const SurfaceId hitSurf = comp.surfaceAt(static_cast<double>(vh->geometry.x + 20),
                                             static_cast<double>(vh->geometry.y + 20), hitLx, hitLy, &hitVid);
    QVERIFY(hitSurf.isValid());
    QCOMPARE(hitVid, vid);
    QVERIFY(pumpUntil(
        comp, obsDisp,
        [&]() {
            return std::find(obsClient.foreignTitles.begin(), obsClient.foreignTitles.end(),
                             std::string("X11 Test App"))
                != obsClient.foreignTitles.end()
                && std::find(obsClient.foreignAppIds.begin(), obsClient.foreignAppIds.end(), std::string("XTest"))
                != obsClient.foreignAppIds.end();
        },
        3000));

    // _NET_CLIENT_LIST contains our window and _NET_ACTIVE_WINDOW tracks focus.
    comp.focusView(vid);
    QVERIFY(pumpUntil(
        comp, obsDisp,
        [&]() {
            const auto clientList = readXU32ListProp(comp, obsDisp, xconn, screen->root, aClientList);
            const auto activeWins = readXU32ListProp(comp, obsDisp, xconn, screen->root, aActiveWin);
            return std::find(clientList.begin(), clientList.end(), win) != clientList.end() && !activeWins.empty()
                && activeWins[0] == win;
        },
        3000));

    // Maximize & fullscreen update _NET_WM_STATE on X11.
    QVERIFY(comp.setViewMaximized(vid, true));
    QVERIFY(comp.isViewMaximized(vid));
    QVERIFY(pumpUntil(
        comp, obsDisp,
        [&]() {
            const auto states = readXU32ListProp(comp, obsDisp, xconn, win, aNetWmState);
            return std::find(states.begin(), states.end(), aMaxHorz) != states.end();
        },
        3000));

    QVERIFY(comp.setViewFullscreen(vid, true));
    QVERIFY(comp.isViewFullscreen(vid));
    QVERIFY(pumpUntil(
        comp, obsDisp,
        [&]() {
            const auto states = readXU32ListProp(comp, obsDisp, xconn, win, aNetWmState);
            return std::find(states.begin(), states.end(), aFullscreen) != states.end();
        },
        3000));

    // Override-redirect popup window maps above views without creating a managed view or stealing focus.
    const xcb_window_t popup = xcb_generate_id(xconn);
    const std::uint32_t orMask = XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
    const std::uint32_t orVals[3] = {screen->black_pixel, 1, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, popup, screen->root, 60, 70, 120, 80, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, orMask, orVals);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, popup, 120, 80, 0xFFCC4422u));

    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            bool foundOr = false;
            comp.surfaces().forEach([&](SurfaceId, const SurfaceHot& sh, const SurfaceCold&) {
                if (sh.xwaylandOverrideRedirect && sh.committed.mapped) {
                    foundOr = true;
                }
            });
            return foundOr;
        },
        3000));
    QCOMPARE(comp.views().ids().size(), std::size_t{1});
    QCOMPARE(comp.activeView(), vid);

    // closeView sends WM_DELETE_WINDOW client message.
    comp.closeView(vid);
    bool gotDelete = false;
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
                if ((ev->response_type & ~0x80u) == XCB_CLIENT_MESSAGE) {
                    const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
                    if (cm->window == win && cm->type == aWmProtocols && cm->data.data32[0] == aWmDelete) {
                        gotDelete = true;
                    }
                }
                std::free(ev);
            }
            return gotDelete;
        },
        2000));
    QVERIFY(gotDelete);

    xcb_destroy_window(xconn, popup);
    xcb_destroy_window(xconn, win);
    xcb_flush(xconn);
}

// workspace#159: a WM_NORMAL_HINTS change after the window maps reaches the placement observer,
// so the tiling engines get the new minimum. A property change that leaves the hints as they
// were does not.
void TestPhase10Xwayland::normalHintsChangeAfterMapNotifiesPlacement()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }

    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    // A second output at scale 3 lets the test switch the XWayland scale from 1 to 3 below.
    OutputSpec spec;
    spec.name = "DP-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    spec.x = 0;
    spec.y = 0;
    spec.hasExplicitPosition = true;
    OutputSpec hiDpi;
    hiDpi.name = "DP-2";
    hiDpi.width = 3840;
    hiDpi.height = 2160;
    hiDpi.scale = 3.0;
    hiDpi.x = 1280;
    hiDpi.y = 0;
    hiDpi.hasExplicitPosition = true;
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec, hiDpi}), "phosphor-p10-hints"));

    // Each report records the minimum width of every watched view, as the report sees it.
    struct HintsSpy
    {
        Compositor* comp = nullptr;
        std::vector<ViewId> views;
        std::vector<ViewId> watched;
        std::vector<std::vector<std::int32_t>> seenMinWidths;
        std::function<void(ViewId)> onReport;
    } spy;
    spy.comp = &comp;
    comp.setPlacementObserver(PlacementObserver{
        .userData = &spy,
        .onViewSizeHintsChanged =
            [](void* userData, ViewId id) {
                auto* const self = static_cast<HintsSpy*>(userData);
                self->views.push_back(id);
                std::vector<std::int32_t> seen;
                for (const ViewId watched : self->watched) {
                    seen.push_back(self->comp->effectiveViewSizeHints(watched).minWidth);
                }
                self->seenMinWidths.push_back(std::move(seen));
                if (self->onReport) {
                    self->onReport(id);
                }
            },
    });

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::CompositorScale;
    opts.displayNumberStart = 80;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());

    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    QCOMPARE(xcb_connection_has_error(xconn), 0);
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    QVERIFY(screen != nullptr);

    // The first window answers _NET_WM_SYNC_REQUEST, so a layout of it stays open until the
    // client acks, as for a real toolkit.
    const xcb_atom_t aWmProtocols = internXAtom(comp, nullptr, xconn, "WM_PROTOCOLS");
    const xcb_atom_t aSyncReq = internXAtom(comp, nullptr, xconn, "_NET_WM_SYNC_REQUEST");
    const xcb_atom_t aSyncCounter = internXAtom(comp, nullptr, xconn, "_NET_WM_SYNC_REQUEST_COUNTER");
    const xcb_sync_initialize_cookie_t syncInit = xcb_sync_initialize(xconn, 3, 1);
    xcb_sync_initialize_reply_t* syncReply =
        pollXcbReply<xcb_sync_initialize_reply_t>(comp, nullptr, xconn, syncInit.sequence);
    QVERIFY(syncReply != nullptr);
    std::free(syncReply);
    const xcb_sync_counter_t counter = xcb_generate_id(xconn);
    xcb_sync_create_counter(xconn, counter, xcb_sync_int64_t{0, 0});

    const xcb_window_t win = xcb_generate_id(xconn);
    const std::uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, win, screen->root, 0, 0, 300, 200, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      screen->root_visual, mask, vals);
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, win, aWmProtocols, XCB_ATOM_ATOM, 32, 1, &aSyncReq);
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, win, aSyncCounter, XCB_ATOM_CARDINAL, 32, 1, &counter);
    xcb_size_hints_t sh{};
    xcb_icccm_size_hints_set_min_size(&sh, 200, 150);
    xcb_icccm_set_wm_normal_hints(xconn, win, &sh);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, win, 300, 200, 0xFF228844u));

    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            if (comp.views().ids().empty()) {
                return false;
            }
            const ViewHot* vh = comp.views().hot(comp.views().ids().front());
            return vh && vh->mapped;
        },
        4000));
    const ViewId vid = comp.views().ids().front();
    QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 200);
    spy.views.clear();

    // The client raises its minimum while mapped.
    xcb_icccm_size_hints_set_min_size(&sh, 640, 480);
    xcb_icccm_set_wm_normal_hints(xconn, win, &sh);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !spy.views.empty();
        },
        3000));
    QCOMPARE(spy.views.size(), std::size_t{1});
    QCOMPARE(spy.views.front(), vid);
    QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 640);
    QCOMPARE(comp.effectiveViewSizeHints(vid).minHeight, 480);
    // ICCCM 4.1.2.3: a minimum size without a base size is the base size.
    QCOMPARE(comp.effectiveViewSizeHints(vid).baseWidth, 640);
    QCOMPARE(comp.effectiveViewSizeHints(vid).baseHeight, 480);

    // The engines lay out the minimum with the tile insets. A change of the decoration mode moves
    // the tile insets of an X11 view, and each change reports the view once.
    const ExclusiveInsets serverTileInsets = comp.viewTileDecorationInsets(vid);
    QVERIFY(serverTileInsets.left + serverTileInsets.right > 0);
    spy.views.clear();
    comp.setDecorationMode(DecorationMode::ClientSide);
    QCOMPARE(comp.viewTileDecorationInsets(vid), ExclusiveInsets{});
    QCOMPARE(spy.views, std::vector<ViewId>{vid});
    spy.views.clear();
    comp.setDecorationMode(DecorationMode::ServerSide);
    QCOMPARE(comp.viewTileDecorationInsets(vid), serverTileInsets);
    QCOMPARE(spy.views, std::vector<ViewId>{vid});

    // The same hints again change nothing, so no notification.
    spy.views.clear();
    xcb_icccm_set_wm_normal_hints(xconn, win, &sh);
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 4, "done");
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            const ViewCold* vc = comp.views().cold(vid);
            return vc && vc->title == "done";
        },
        3000));
    QVERIFY(spy.views.empty());

    const auto waitForOneNotification = [&]() {
        return pumpUntil(
            comp, nullptr,
            [&]() {
                return !spy.views.empty();
            },
            3000);
    };

    // ICCCM 4.1.2.3: a base size without a minimum size is the minimum.
    spy.views.clear();
    xcb_size_hints_t baseOnly{};
    xcb_icccm_size_hints_set_base_size(&baseOnly, 320, 240);
    xcb_icccm_set_wm_normal_hints(xconn, win, &baseOnly);
    xcb_flush(xconn);
    QVERIFY(waitForOneNotification());
    QCOMPARE(spy.views.size(), std::size_t{1});
    QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 320);
    QCOMPARE(comp.effectiveViewSizeHints(vid).minHeight, 240);

    // A deleted WM_NORMAL_HINTS asks for no limits.
    spy.views.clear();
    xcb_delete_property(xconn, win, XCB_ATOM_WM_NORMAL_HINTS);
    xcb_flush(xconn);
    QVERIFY(waitForOneNotification());
    QCOMPARE(spy.views.size(), std::size_t{1});
    QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 0);
    QCOMPARE(comp.effectiveViewSizeHints(vid).minHeight, 0);

    // A second window with a minimum, for the scale change below.
    const xcb_window_t win2 = xcb_generate_id(xconn);
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, win2, screen->root, 400, 0, 700, 500, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, mask, vals);
    xcb_size_hints_t sh2{};
    xcb_icccm_size_hints_set_min_size(&sh2, 600, 450);
    xcb_icccm_set_wm_normal_hints(xconn, win2, &sh2);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, win2, 700, 500, 0xFF884422u));
    ViewId vid2;
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            for (const ViewId id : comp.views().ids()) {
                const ViewHot* vh = comp.views().hot(id);
                if (id != vid && vh && vh->mapped) {
                    vid2 = id;
                    return true;
                }
            }
            return false;
        },
        4000));
    QCOMPARE(comp.effectiveViewSizeHints(vid2).minWidth, 600);

    spy.views.clear();
    xcb_size_hints_t scaled{};
    xcb_icccm_size_hints_set_min_size(&scaled, 301, 301);
    xcb_icccm_size_hints_set_max_size(&scaled, 1202, 1202);
    xcb_icccm_size_hints_set_base_size(&scaled, 301, 301);
    xcb_icccm_size_hints_set_resize_inc(&scaled, 7, 7);
    xcb_icccm_set_wm_normal_hints(xconn, win, &scaled);
    xcb_flush(xconn);
    QVERIFY(waitForOneNotification());
    QCOMPARE(spy.views.size(), std::size_t{1});
    QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 301);

    // The client reads its events: the last ConfigureNotify of each window, in X11 pixels, and the
    // last _NET_WM_SYNC_REQUEST of the first window.
    std::map<xcb_window_t, QSize> lastConfigure;
    std::optional<xcb_sync_int64_t> syncRequest;
    const auto readEvents = [&]() {
        for (int round = 0; round < 20; ++round) {
            pumpOnce(comp, nullptr);
            xcb_flush(xconn);
            while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
                const std::uint8_t type = ev->response_type & ~0x80u;
                if (type == XCB_CONFIGURE_NOTIFY) {
                    const auto* cn = reinterpret_cast<const xcb_configure_notify_event_t*>(ev);
                    lastConfigure[cn->window] = QSize(cn->width, cn->height);
                } else if (type == XCB_CLIENT_MESSAGE) {
                    const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
                    if (cm->window == win && cm->type == aWmProtocols && cm->data.data32[0] == aSyncReq) {
                        syncRequest =
                            xcb_sync_int64_t{static_cast<std::int32_t>(cm->data.data32[3]), cm->data.data32[2]};
                    }
                }
                std::free(ev);
            }
        }
    };
    // The last ConfigureNotify of @p window that the client reads in this call.
    const auto lastConfigureOf = [&](xcb_window_t window) {
        lastConfigure.erase(window);
        readEvents();
        const auto it = lastConfigure.find(window);
        return it != lastConfigure.end() ? it->second : QSize();
    };
    const auto lastConfigureOfWin = [&]() {
        return lastConfigureOf(win);
    };
    (void)lastConfigureOfWin();

    // An XWayland scale change converts the hints of every window again, one report each. Each
    // report already sees the new hints of both windows. A minimum or base size rounds up, a
    // maximum rounds down and an increment rounds to the nearest, so the logical limits map
    // back inside the client's limits. A report that starts a layout of the first window
    // sends the last configure: the configures of the scale change go out before the reports.
    spy.views.clear();
    spy.seenMinWidths.clear();
    spy.watched = {vid, vid2};
    spy.onReport = [&](ViewId id) {
        if (id == vid) {
            const LayoutTransactionTarget target{vid, RectI{0, 0, 200, 150}, true};
            (void)comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
        }
    };
    xwMgr.setScaleMode(XwaylandScaleMode::AppScale);
    spy.onReport = {};
    QCOMPARE(xwMgr.effectiveScale(), 3.0);
    QCOMPARE(spy.views.size(), std::size_t{2});
    QVERIFY(std::find(spy.views.begin(), spy.views.end(), vid) != spy.views.end());
    QVERIFY(std::find(spy.views.begin(), spy.views.end(), vid2) != spy.views.end());
    for (const std::vector<std::int32_t>& seen : spy.seenMinWidths) {
        QCOMPARE(seen, (std::vector<std::int32_t>{101, 200}));
    }
    QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 101);
    QCOMPARE(comp.effectiveViewSizeHints(vid).minHeight, 101);
    QCOMPARE(comp.effectiveViewSizeHints(vid).maxWidth, 400);
    QCOMPARE(comp.effectiveViewSizeHints(vid).maxHeight, 400);
    QCOMPARE(comp.effectiveViewSizeHints(vid).baseWidth, 101);
    QCOMPARE(comp.effectiveViewSizeHints(vid).baseHeight, 101);
    QCOMPARE(comp.effectiveViewSizeHints(vid).widthInc, 2);
    QCOMPARE(comp.effectiveViewSizeHints(vid).heightInc, 2);
    QCOMPARE(comp.effectiveViewSizeHints(vid2).minWidth, 200);
    QCOMPARE(comp.effectiveViewSizeHints(vid2).minHeight, 150);
    spy.watched.clear();
    // The base size and the increments clamp the 200x150 target to 199x149.
    QVERIFY(comp.layoutTransactions().hasActiveTransaction());
    QCOMPARE(lastConfigureOfWin(), QSize(597, 447));
    // The client acks the last sync request, and the layout ends on the ack, not on its timeout.
    // The window then has the size of the last configure.
    const auto ackAndFinishLayout = [&]() {
        if (!syncRequest) {
            return false;
        }
        const std::uint64_t timedOut = comp.layoutTransactions().timedOutCount();
        xcb_sync_set_counter(xconn, counter, *syncRequest);
        xcb_flush(xconn);
        syncRequest.reset();
        const bool ended = pumpUntil(
            comp, nullptr,
            [&]() {
                return !comp.layoutTransactions().hasActiveTransaction();
            },
            3000);
        return ended && comp.layoutTransactions().timedOutCount() == timedOut;
    };
    QVERIFY(ackAndFinishLayout());
    QCOMPARE(comp.views().hot(vid)->geometry, (RectI{0, 0, 199, 149}));

    // Back to scale 1: the window, 199 logical pixels wide, is now below its 301 px minimum. The
    // configure of the scale change keeps to the new limits.
    xwMgr.setScaleMode(XwaylandScaleMode::CompositorScale);
    QCOMPARE(xwMgr.effectiveScale(), 1.0);
    QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 301);
    const QSize afterDrop = lastConfigureOfWin();
    QVERIFY2(afterDrop.width() >= 301 && afterDrop.height() >= 301,
             qPrintable(QStringLiteral("%1x%2").arg(afterDrop.width()).arg(afterDrop.height())));
    QCOMPARE(comp.views().hot(vid)->geometry.width, afterDrop.width());

    // A layout that waits for the client's sync ack holds its target. A scale change in that
    // time sends the target, at the new scale and in the new limits, and not the size from
    // before the layout. The layout takes that target and waits for the client again: the
    // window ends at the size that the client got last.
    const LayoutTransactionTarget openTarget{vid, RectI{0, 0, 400, 350}, true};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&openTarget, 1)) != 0);
    QCOMPARE(lastConfigureOfWin(), QSize(399, 350));
    QVERIFY(comp.layoutTransactions().hasActiveTransaction());
    xwMgr.setScaleMode(XwaylandScaleMode::AppScale);
    QCOMPARE(xwMgr.effectiveScale(), 3.0);
    QCOMPARE(lastConfigureOfWin(), QSize(1197, 1047));
    QVERIFY(ackAndFinishLayout());
    QCOMPARE(comp.views().hot(vid)->geometry, (RectI{0, 0, 399, 349}));

    // A fixed size that the scale does not divide has no logical size inside its limits. The
    // minimum wins: the size stays fixed, one logical pixel past the client's maximum.
    spy.views.clear();
    xcb_size_hints_t fixed{};
    xcb_icccm_size_hints_set_min_size(&fixed, 301, 301);
    xcb_icccm_size_hints_set_max_size(&fixed, 301, 301);
    xcb_icccm_set_wm_normal_hints(xconn, win, &fixed);
    xcb_flush(xconn);
    QVERIFY(waitForOneNotification());
    QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 101);
    QCOMPARE(comp.effectiveViewSizeHints(vid).maxWidth, 101);
    QCOMPARE(comp.effectiveViewSizeHints(vid).minHeight, 101);
    QCOMPARE(comp.effectiveViewSizeHints(vid).maxHeight, 101);
    QVERIFY(comp.effectiveViewSizeHints(vid).fixedSize);
    const LayoutTransactionTarget fixedTarget{vid, RectI{0, 0, 150, 150}, true};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&fixedTarget, 1)) != 0);
    QCOMPARE(lastConfigureOfWin(), QSize(303, 303));
    QVERIFY(ackAndFinishLayout());
    QCOMPARE(comp.views().hot(vid)->geometry, (RectI{0, 0, 101, 101}));

    // Limits that differ in X11 pixels can meet in logical pixels. The size is fixed then, as
    // for limits that meet in X11 pixels.
    spy.views.clear();
    xcb_size_hints_t nearlyFixed{};
    xcb_icccm_size_hints_set_min_size(&nearlyFixed, 301, 301);
    xcb_icccm_size_hints_set_max_size(&nearlyFixed, 302, 302);
    xcb_icccm_set_wm_normal_hints(xconn, win, &nearlyFixed);
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 5, "fixed");
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            const ViewCold* vc = comp.views().cold(vid);
            return vc && vc->title == "fixed";
        },
        3000));
    QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 101);
    QCOMPARE(comp.effectiveViewSizeHints(vid).maxWidth, 101);
    QVERIFY(comp.effectiveViewSizeHints(vid).fixedSize);

    // A disabled output shows no window, so its scale no longer counts.
    const OutputId hiDpiOutput = comp.outputByName("DP-2");
    QVERIFY(hiDpiOutput.isValid());
    // The work area leaves it out too. The desktop geometry stays the size of the X root
    // window, which Xwayland gives every output that keeps its wl_output.
    const xcb_atom_t desktopGeometry = internXAtom(comp, nullptr, xconn, "_NET_DESKTOP_GEOMETRY");
    QVERIFY(desktopGeometry != XCB_ATOM_NONE);
    const xcb_atom_t workArea = internXAtom(comp, nullptr, xconn, "_NET_WORKAREA");
    QVERIFY(workArea != XCB_ATOM_NONE);
    // The window manager writes the properties on its own X connection, so the X server can
    // answer a read of this connection before it runs that write. The read waits for the value,
    // and a second read after more events confirms that no later write changes it.
    const auto rootPropertyIs = [&](xcb_atom_t property, std::vector<std::uint32_t> expected) {
        const bool reached = pumpUntil(
            comp, nullptr,
            [&]() {
                return readXU32ListProp(comp, nullptr, xconn, screen->root, property) == expected;
            },
            3000);
        readEvents();
        return reached && readXU32ListProp(comp, nullptr, xconn, screen->root, property) == expected;
    };
    QVERIFY(comp.setOutputEnabled(hiDpiOutput, false));
    QCOMPARE(xwMgr.effectiveScale(), 1.0);
    QVERIFY(rootPropertyIs(workArea, {0, 0, 1280, 720}));
    QVERIFY(rootPropertyIs(desktopGeometry, {2560, 720}));
    QVERIFY(comp.setOutputEnabled(hiDpiOutput, true));
    QCOMPARE(xwMgr.effectiveScale(), 3.0);
    QVERIFY(rootPropertyIs(workArea, {0, 0, 7680, 2160}));
    QVERIFY(rootPropertyIs(desktopGeometry, {7680, 2160}));

    // With no output enabled, no scale is shown, so the XWayland scale and the work area keep
    // their last values. A floating window that a scale of 1 would grow to its minimum keeps its
    // size: 300 logical pixels are 900 X11 pixels at scale 3, above its 600 px minimum.
    const OutputId lowDpiOutput = comp.outputByName("DP-1");
    QVERIFY(lowDpiOutput.isValid());
    QVERIFY(comp.setViewGeometry(vid2, RectI{1400, 100, 300, 300}, /*interactive=*/false, /*forceConfigure=*/true));
    QCOMPARE(lastConfigureOf(win2), QSize(900, 900));
    const RectI floatingBefore = comp.views().hot(vid2)->geometry;
    QCOMPARE(floatingBefore.width, 300);
    QVERIFY(comp.setOutputEnabled(lowDpiOutput, false));
    QVERIFY(comp.setOutputEnabled(hiDpiOutput, false));
    QCOMPARE(xwMgr.effectiveScale(), 3.0);
    QVERIFY(rootPropertyIs(workArea, {3840, 0, 3840, 2160}));
    QVERIFY(rootPropertyIs(desktopGeometry, {7680, 2160}));
    QVERIFY(comp.setOutputEnabled(hiDpiOutput, true));
    QVERIFY(comp.setOutputEnabled(lowDpiOutput, true));
    QCOMPARE(xwMgr.effectiveScale(), 3.0);
    readEvents();
    QCOMPARE(comp.views().hot(vid2)->geometry.width, floatingBefore.width);
    QCOMPARE(comp.views().hot(vid2)->geometry.height, floatingBefore.height);

    // A fullscreen window keeps the size of its output when the scale changes, also past the
    // client's maximum, as setViewFullscreen() gives it.
    xcb_icccm_size_hints_set_max_size(&sh2, 900, 900);
    xcb_icccm_set_wm_normal_hints(xconn, win2, &sh2);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return comp.effectiveViewSizeHints(vid2).maxWidth == 300;
        },
        3000));
    QVERIFY(comp.setViewFullscreen(vid2, true, /*forceConfigure=*/false, lowDpiOutput));
    QCOMPARE(comp.views().hot(vid2)->geometry, (RectI{0, 0, 1280, 720}));
    readEvents();
    xwMgr.setScaleMode(XwaylandScaleMode::CompositorScale);
    QCOMPARE(xwMgr.effectiveScale(), 1.0);
    QCOMPARE(lastConfigureOf(win2), QSize(1280, 720));
    QCOMPARE(comp.views().hot(vid2)->geometry, (RectI{0, 0, 1280, 720}));
    xcb_destroy_window(xconn, win2);

    xcb_destroy_window(xconn, win);
    xcb_sync_destroy_counter(xconn, counter);
    xcb_flush(xconn);
}

void TestPhase10Xwayland::netWmSyncRequestAndSizeHintsInLayoutTransaction()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }

    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    Compositor comp;
    OutputSpec spec;
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-sync"));

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.displayNumberStart = 55;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());

    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    QCOMPARE(xcb_connection_has_error(xconn), 0);
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    QVERIFY(screen != nullptr);

    const xcb_atom_t aWmProtocols = internXAtom(comp, nullptr, xconn, "WM_PROTOCOLS");
    const xcb_atom_t aSyncReq = internXAtom(comp, nullptr, xconn, "_NET_WM_SYNC_REQUEST");
    const xcb_atom_t aSyncCounter = internXAtom(comp, nullptr, xconn, "_NET_WM_SYNC_REQUEST_COUNTER");

    // Initialize SYNC extension on client side and create counter.
    const xcb_sync_initialize_cookie_t sc = xcb_sync_initialize(xconn, 3, 1);
    xcb_sync_initialize_reply_t* sr = pollXcbReply<xcb_sync_initialize_reply_t>(comp, nullptr, xconn, sc.sequence);
    QVERIFY(sr != nullptr);
    std::free(sr);

    const xcb_sync_counter_t counter = xcb_generate_id(xconn);
    xcb_sync_create_counter(xconn, counter, xcb_sync_int64_t{0, 0});

    const xcb_window_t win = xcb_generate_id(xconn);
    const std::uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, win, screen->root, 0, 0, 300, 200, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      screen->root_visual, mask, vals);

    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, win, aWmProtocols, XCB_ATOM_ATOM, 32, 1, &aSyncReq);
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, win, aSyncCounter, XCB_ATOM_CARDINAL, 32, 1, &counter);

    xcb_size_hints_t sh{};
    xcb_icccm_size_hints_set_min_size(&sh, 200, 150);
    xcb_icccm_size_hints_set_max_size(&sh, 600, 450);
    xcb_icccm_size_hints_set_base_size(&sh, 200, 150);
    xcb_icccm_size_hints_set_resize_inc(&sh, 20, 10);
    xcb_icccm_set_wm_normal_hints(xconn, win, &sh);

    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, win, 300, 200, 0xFF228844u));

    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            if (comp.views().ids().empty()) {
                return false;
            }
            const ViewHot* vh = comp.views().hot(comp.views().ids().front());
            return vh && vh->mapped;
        },
        4000));

    const ViewId vid = comp.views().ids().front();

    // Begin an atomic layout transaction with an unaligned target (315x227).
    // WM_NORMAL_HINTS must clamp it to 300x220 and hold the transaction until _NET_WM_SYNC_REQUEST is acked.
    const LayoutTransactionTarget target{vid, RectI{10, 20, 315, 227}, true};
    const std::uint64_t txId = comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
    QVERIFY(txId != 0);
    QVERIFY(comp.layoutTransactions().hasActiveTransaction());
    QVERIFY(comp.layoutTransactions().entryFor(vid));
    QCOMPARE(comp.layoutTransactions().entryFor(vid)->targetGeometry, (RectI{10, 20, 300, 220}));

    // X11 client receives _NET_WM_SYNC_REQUEST and advances its XSyncCounter.
    bool gotSyncReq = false;
    xcb_sync_int64_t requestedVal{0, 0};
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
                if ((ev->response_type & ~0x80u) == XCB_CLIENT_MESSAGE) {
                    const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
                    if (cm->window == win && cm->type == aWmProtocols && cm->data.data32[0] == aSyncReq) {
                        requestedVal.lo = cm->data.data32[2];
                        requestedVal.hi = static_cast<std::int32_t>(cm->data.data32[3]);
                        gotSyncReq = true;
                    }
                }
                std::free(ev);
            }
            return gotSyncReq;
        },
        3000));
    QVERIFY(gotSyncReq);
    // ConfigureNotify arrives before the XSyncCounter ack; geometry must remain at the pre-transaction rect until ack.
    QCOMPARE(comp.views().hot(vid)->geometry, (RectI{0, 0, 300, 200}));

    drawSolidX11Window(xconn, win, 300, 220, 0xFF228844u);
    xcb_sync_set_counter(xconn, counter, requestedVal);
    xcb_flush(xconn);

    // Transaction must complete cleanly on the alarm notification without timing out.
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.layoutTransactions().hasActiveTransaction();
        },
        3000));
    QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{0});
    const ViewHot* vh = comp.views().hot(vid);
    QVERIFY(vh != nullptr);
    QCOMPARE(vh->geometry, (RectI{10, 20, 300, 220}));

    // A layout whose sync request the client never acks ends on its timeout. An observer of the
    // geometry that this applies starts a second layout of the same window, which sends a newer
    // sync request. The end of the first layout leaves that request waiting, so the second layout
    // ends on the client's ack and not on its own timeout.
    struct SecondLayout
    {
        Compositor* comp = nullptr;
        ViewId view;
        bool started = false;
    } second{&comp, vid};
    comp.setPlacementObserver(PlacementObserver{
        .userData = &second,
        .onViewGeometryChanged =
            [](void* d, ViewId id, const RectI&) {
                auto* const self = static_cast<SecondLayout*>(d);
                if (self->started || id != self->view) {
                    return;
                }
                self->started = true;
                const LayoutTransactionTarget next{self->view, RectI{10, 20, 320, 230}, false};
                (void)self->comp->beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&next, 1));
            },
    });
    auto clearObserver = qScopeGuard([&]() {
        comp.setPlacementObserver(PlacementObserver{});
    });
    const LayoutTransactionTarget unacked{vid, RectI{10, 20, 340, 250}, false};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&unacked, 1)) != 0);
    // Each sync request in the order the client gets them. One read can return both requests.
    std::vector<xcb_sync_int64_t> requests;
    const auto readSyncRequests = [&]() {
        while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
            if ((ev->response_type & ~0x80u) == XCB_CLIENT_MESSAGE) {
                const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
                if (cm->window == win && cm->type == aWmProtocols && cm->data.data32[0] == aSyncReq) {
                    requests.push_back(
                        xcb_sync_int64_t{static_cast<std::int32_t>(cm->data.data32[3]), cm->data.data32[2]});
                }
            }
            std::free(ev);
        }
    };
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return second.started;
        },
        3000));
    QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{1});
    QVERIFY(comp.layoutTransactions().hasActiveTransaction());
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return requests.size() >= 2;
        },
        3000));
    QCOMPARE(requests.size(), std::size_t{2});
    QVERIFY(requests.back().lo != requests.front().lo || requests.back().hi != requests.front().hi);
    xcb_sync_set_counter(xconn, counter, requests.back());
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.layoutTransactions().hasActiveTransaction();
        },
        3000));
    QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{1});
    QCOMPARE(comp.views().hot(vid)->geometry, (RectI{10, 20, 320, 230}));
    comp.setPlacementObserver(PlacementObserver{});

    // The client's own geometry counts again after the layouts: a resize that the client asks
    // for reaches the view.
    comp.views().hot(vid)->hasTileGeometry = true;
    const std::uint32_t resize[2] = {400, 300};
    xcb_configure_window(xconn, win, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, resize);
    xcb_flush(xconn);
    QVERIFY2(pumpUntil(
                 comp, nullptr,
                 [&]() {
                     const RectI g = comp.views().hot(vid)->geometry;
                     return g.width == 400 && g.height == 300;
                 },
                 3000),
             qPrintable(QStringLiteral("%1x%2")
                            .arg(comp.views().hot(vid)->geometry.width)
                            .arg(comp.views().hot(vid)->geometry.height)));
    // The size is the one of the client, no longer that of a tile that it had.
    QVERIFY(!comp.views().hot(vid)->hasTileGeometry);

    // A window that unmaps during a layout leaves it, and keeps no target of it as its pending
    // geometry: the placement snapshot of its next map reads that field.
    const LayoutTransactionTarget leaving{vid, RectI{10, 20, 360, 270}, false};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&leaving, 1)) != 0);
    QCOMPARE(comp.views().hot(vid)->pendingGeometry, (RectI{10, 20, 360, 270}));
    xcb_unmap_window(xconn, win);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.views().hot(vid)->mapped;
        },
        3000));
    QVERIFY(!comp.layoutTransactions().hasActiveTransaction());
    QCOMPARE(comp.views().hot(vid)->pendingGeometry, comp.views().hot(vid)->geometry);

    // That layout no longer waits for the client's ack, so the X server's report of the window
    // counts again. A window that maps again with a larger minimum grows to it: the map request
    // configures it, and only the ConfigureNotify of that configure reaches the view.
    xcb_icccm_size_hints_set_min_size(&sh, 500, 400);
    xcb_icccm_set_wm_normal_hints(xconn, win, &sh);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, win, 500, 400, 0xFF228844u));
    QVERIFY2(pumpUntil(
                 comp, nullptr,
                 [&]() {
                     const ViewHot* const remapped = comp.views().hot(vid);
                     return remapped->mapped && remapped->geometry.width == 500 && remapped->geometry.height == 400;
                 },
                 3000),
             qPrintable(QStringLiteral("%1x%2")
                            .arg(comp.views().hot(vid)->geometry.width)
                            .arg(comp.views().hot(vid)->geometry.height)));

    xcb_sync_destroy_counter(xconn, counter);
    xcb_destroy_window(xconn, win);
    xcb_flush(xconn);
}

/// Two real X11 windows share a tab group with chips. A minimum height stays in the X server too, and a client that
/// asks for its old size again gets its place back when the group ends.
void TestPhase10Xwayland::tabGroupOfRealX11Windows()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    OutputSpec second = spec;
    second.name = "HEADLESS-2";
    second.height = 1440;
    second.x = 1280;
    second.hasExplicitPosition = true;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec, second}), "phosphor-p10-tabs"));
    TabIndicatorConfig chips;
    chips.style = TabIndicatorStyle::Chips;
    chips.edge = TabIndicatorEdge::Top;
    comp.setTabIndicatorConfig(chips);

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 110;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    QVERIFY(screen != nullptr);

    std::array<xcb_window_t, 2> windows{};
    std::array<ViewId, 2> views;
    for (std::size_t i = 0; i < windows.size(); ++i) {
        windows[i] = xcb_generate_id(xconn);
        const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
        xcb_create_window(xconn, XCB_COPY_FROM_PARENT, windows[i], screen->root, 0, 0, 400, 400, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                          vals);
        if (i == 0) {
            xcb_size_hints_t hints{};
            xcb_icccm_size_hints_set_min_size(&hints, 200, 400);
            xcb_icccm_size_hints_set_base_size(&hints, 200, 20);
            xcb_icccm_size_hints_set_resize_inc(&hints, 1, 20);
            xcb_icccm_set_wm_normal_hints(xconn, windows[i], &hints);
        }
        QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, windows[i], 400, 400, 0xFF228844u));
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                for (const ViewId id : comp.views().ids()) {
                    if (comp.views().hot(id)->mapped && (i == 0 || id != views[0])) {
                        views[i] = id;
                        return true;
                    }
                }
                return false;
            },
            4000));
        comp.setViewServerDecorations(views[i], false);
        QVERIFY(comp.setViewGeometry(views[i], RectI{200, 100, 400, 400}));
    }
    // The compositor and the X server agree on the height.
    const auto hasHeight = [&](std::size_t i, int height) {
        return pumpUntil(
            comp, nullptr,
            [&]() {
                auto* const reply = pollXcbReply<xcb_get_geometry_reply_t>(
                    comp, nullptr, xconn, xcb_get_geometry(xconn, windows[i]).sequence);
                const int drawn = reply ? reply->height : 0;
                std::free(reply);
                return drawn == height && comp.views().hot(views[i])->geometry.height == height;
            },
            3000);
    };
    QVERIFY(hasHeight(0, 400));
    QVERIFY(hasHeight(1, 400));

    const TabGroupId group = comp.createTabGroup(views[0]);
    QVERIFY(comp.addViewToTabGroup(group, views[1]));
    QVERIFY(hasHeight(0, 400));
    QVERIFY(hasHeight(1, 365));
    QVERIFY(comp.setViewMaximized(views[0], true));
    QVERIFY(comp.activateTabInGroup(group, views[1]));
    QVERIFY(comp.activateTabInGroup(group, views[0]));
    QVERIFY(comp.setViewMaximized(views[0], false));
    QVERIFY(hasHeight(0, 400));

    // The output of the group goes away and comes back.
    const OutputId away = comp.outputs().ids()[1];
    QVERIFY(comp.moveViewToOutput(views[0], away));
    QVERIFY(hasHeight(0, 400));
    QVERIFY(comp.removeOutput(away));
    QVERIFY(hasHeight(0, 400));
    const OutputId back = comp.addOutput(second);
    QCOMPARE(comp.views().hot(views[0])->output, back);
    QVERIFY(hasHeight(0, 400));
    QCOMPARE(comp.ownFrame(views[0]).height, 400);

    // The second client does not want the size of the group.
    const std::uint32_t oldHeight = 400;
    xcb_configure_window(xconn, windows[1], XCB_CONFIG_WINDOW_HEIGHT, &oldHeight);
    xcb_flush(xconn);
    QVERIFY(hasHeight(1, 400));

    QVERIFY(comp.removeViewFromTabGroup(views[1]));
    QVERIFY(hasHeight(0, 400));
    QVERIFY(hasHeight(1, 400));

    QVERIFY(comp.addViewToTabGroup(comp.createTabGroup(views[0]), views[1]));
    QVERIFY(hasHeight(1, 365));
    // The place is higher than the other output, and its size is no step of the client. The place comes back whole.
    const auto placeGroup = [&](const RectI& frame, OutputId output) {
        const LayoutTransactionTarget target{.view = views[0],
                                             .targetGeometry = {frame.x, frame.y + 35, frame.width, frame.height - 35},
                                             .placeFrame = frame,
                                             .output = output};
        return comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0;
    };
    QVERIFY(placeGroup(RectI{1400, 100, 400, 1000}, back));
    QVERIFY(hasHeight(0, 960));
    QVERIFY(comp.removeOutput(back));
    QVERIFY(comp.views().hot(views[0])->geometry.height < 720);
    const OutputId again = comp.addOutput(second);
    QCOMPARE(comp.views().hot(views[0])->output, again);
    QVERIFY(hasHeight(0, 960));
    QCOMPARE(comp.ownFrame(views[0]).height, 1000);
    QVERIFY(placeGroup(RectI{200, 100, 400, 400}, comp.outputs().ids()[0]));
    QVERIFY(hasHeight(0, 400));
    for (const xcb_window_t window : windows) {
        xcb_destroy_window(xconn, window);
    }
    xcb_flush(xconn);
}

/// A size of the whole output, beside the XCB_CONFIG_WINDOW_* bits of a request.
constexpr int kWholeOutput = 1 << 16;
// The client sets no maximum size.
constexpr int kNoLimits = 1 << 17;
// The size is larger than the output, and the output gets no panel.
constexpr int kLargerThanOutput = 1 << 18;

void TestPhase10Xwayland::stateOfRealX11WindowThatMapsAgain_data()
{
    // What the client does while its window is not mapped.
    QTest::addColumn<QString>("before");
    QTest::addColumn<QString>("after");
    QTest::addColumn<int>("asked");
    QTest::addColumn<QString>("when");
    QTest::addColumn<RectI>("start");
    QTest::addColumn<RectI>("place");
    QTest::addColumn<bool>("decorated");
    QTest::addColumn<double>("scale");
    const QString maximized = QStringLiteral("maximized");
    const QString fullscreen = QStringLiteral("fullscreen");
    const QString half = QStringLiteral("half");
    const QString none;
    const QString early = QStringLiteral("before the map");
    const QString late = QStringLiteral("after the map");
    const QString message = QStringLiteral("a message removes the state");
    constexpr int position = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y;
    constexpr int size = XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT;
    constexpr int all = position | size;
    constexpr int raise = XCB_CONFIG_WINDOW_STACK_MODE;
    const RectI old{200, 100, 400, 300};
    const RectI edge{900, 100, 300, 300};
    const RectI chosen{1400, 200, 420, 320};
    // The old place, on the second output.
    const RectI moved{1480, 100, 400, 300};
    // The place is that of the window without a state. A state fills the output of the place.
    QTest::newRow("maximized stays") << maximized << maximized << 0 << early << old << old << false << 1.0;
    QTest::newRow("maximized stays, moves") << maximized << maximized << all << early << old << moved << false << 1.0;
    QTest::newRow("maximized stays, only a size")
        << maximized << maximized << size << early << old << old << false << 1.0;
    QTest::newRow("maximized stays, the size of the output")
        << maximized << maximized << (size | kWholeOutput) << early << edge << edge << false << 1.0;
    QTest::newRow("maximized goes") << maximized << none << 0 << early << old << old << false << 1.0;
    QTest::newRow("maximized goes, moves") << maximized << none << all << early << old << chosen << false << 1.0;
    QTest::newRow("maximized goes, only a position")
        << maximized << none << position << early << old << RectI{1400, 200, 400, 300} << false << 1.0;
    QTest::newRow("maximized goes, only a size")
        << maximized << none << size << early << old << RectI{200, 100, 420, 320} << false << 1.0;
    QTest::newRow("maximized goes, only a width") << maximized << none << int(XCB_CONFIG_WINDOW_WIDTH) << early << old
                                                  << RectI{200, 100, 420, 300} << false << 1.0;
    QTest::newRow("maximized goes, only a raise") << maximized << none << raise << early << old << old << false << 1.0;
    QTest::newRow("maximized goes, moves after the map")
        << maximized << none << all << late << old << chosen << false << 1.0;
    QTest::newRow("maximized goes by a message, moves")
        << maximized << none << all << message << old << chosen << false << 1.0;
    QTest::newRow("fullscreen goes by a message, moves")
        << fullscreen << none << all << message << old << chosen << false << 1.0;
    // The place is larger than the work area, so the window takes the size of that area.
    QTest::newRow("maximized goes, larger than the area") << maximized << none << (all | kWholeOutput | kNoLimits)
                                                          << early << old << RectI{1280, 40, 1000, 680} << false << 1.0;
    // The view has that area already, but the client gave its X11 window another size.
    QTest::newRow("maximized goes, larger than the area that it had")
        << maximized << none << (size | kLargerThanOutput | kNoLimits) << early << old << RectI{0, 0, 1280, 720}
        << false << 1.0;
    QTest::newRow("maximized goes, an icon first")
        << maximized << none << all << QStringLiteral("an icon first") << old << chosen << false << 1.0;
    QTest::newRow("an icon goes") << none << none << 0 << QStringLiteral("an icon first") << old << old << false << 1.0;
    QTest::newRow("an icon goes, the client writes its states")
        << none << none << 0 << QStringLiteral("an icon, then the states") << old << old << false << 1.0;
    QTest::newRow("an icon becomes maximized")
        << none << maximized << 0 << QStringLiteral("an icon, then the states") << old << old << false << 1.0;
    // The client writes its states while the window manager works on a message of the client.
    QTest::newRow("a window becomes maximized during a message for an icon")
        << none << maximized << 0 << QStringLiteral("during a message for an icon") << old << old << false << 1.0;
    QTest::newRow("a window becomes maximized during a message for another state")
        << none << maximized << 0 << QStringLiteral("during a message for another state") << old << old << false << 1.0;
    QTest::newRow("an icon becomes maximized during a message for the focus")
        << none << maximized << 0 << QStringLiteral("during a message for the focus") << old << old << false << 1.0;
    QTest::newRow("maximized goes during a message for another state")
        << maximized << none << 0 << QStringLiteral("during a message for another state") << old << old << false << 1.0;
    // The window manager reads the message after it wrote the property itself.
    QTest::newRow("a window becomes maximized by a message, then the user changes another state")
        << none << maximized << 0 << QStringLiteral("a message before a write of the window manager") << old << old
        << false << 1.0;
    // The client does not wait until the window manager knows of the unmap.
    const QString directly = QStringLiteral("directly after the unmap");
    QTest::newRow("a window becomes maximized directly after its unmap")
        << none << maximized << 0 << directly << old << old << false << 1.0;
    QTest::newRow("maximized goes directly after the unmap")
        << maximized << none << 0 << directly << old << old << false << 1.0;
    QTest::newRow("a window becomes maximized directly after its unmap, then the user changes another state")
        << none << maximized << 0 << QStringLiteral("directly after the unmap, before a write of the window manager")
        << old << old << false << 1.0;
    // The client writes its states while the window manager works on its map request.
    const QString duringMap = QStringLiteral("an icon first, then during the map request");
    QTest::newRow("a window becomes maximized during its map request")
        << none << maximized << 0 << duringMap << old << old << false << 1.0;
    QTest::newRow("maximized goes during the map request")
        << maximized << none << 0 << duringMap << old << old << false << 1.0;
    QTest::newRow("an icon becomes maximized during its map request")
        << none << maximized << 0 << QStringLiteral("an icon by its property, then during the map request") << old
        << old << false << 1.0;
    QTest::newRow("a window becomes maximized before the window manager knows of the map")
        << none << maximized << 0 << QStringLiteral("an icon first, then before the MapNotify") << old << old << false
        << 1.0;
    QTest::newRow("a window becomes maximized, then the user changes another state")
        << none << maximized << 0 << QStringLiteral("before a change of the user") << old << old << false << 1.0;
    QTest::newRow("an icon stays an icon")
        << none << none << 0 << QStringLiteral("an icon that stays") << old << old << false << 1.0;
    QTest::newRow("an icon stays an icon until it becomes active")
        << none << none << 0 << QStringLiteral("an icon that becomes active") << old << old << false << 1.0;
    QTest::newRow("an icon stays an icon after a message for another state")
        << none << none << 0 << QStringLiteral("an icon by its property, a message follows") << old << old << false
        << 1.0;
    QTest::newRow("maximized goes, a message adds another state")
        << maximized << none << all << QStringLiteral("a new state after the property") << old << chosen << false
        << 1.0;
    QTest::newRow("a window becomes maximized") << none << maximized << 0 << early << old << old << false << 1.0;
    QTest::newRow("a window becomes fullscreen") << none << fullscreen << 0 << early << old << old << false << 1.0;
    QTest::newRow("fullscreen on another output goes, moves there")
        << QStringLiteral("both") << none << all << early << old << chosen << false << 1.0;
    QTest::newRow("one half of maximized stays") << maximized << half << 0 << early << old << old << false << 1.0;
    QTest::newRow("fullscreen stays, moves")
        << fullscreen << fullscreen << all << early << old << moved << false << 1.0;
    QTest::newRow("fullscreen goes") << fullscreen << none << 0 << early << old << old << false << 1.0;
    QTest::newRow("fullscreen goes, moves") << fullscreen << none << all << early << old << chosen << false << 1.0;
    QTest::newRow("fullscreen becomes maximized")
        << fullscreen << maximized << 0 << early << old << old << false << 1.0;
    QTest::newRow("fullscreen becomes maximized, moves")
        << fullscreen << maximized << all << early << old << moved << false << 1.0;
    QTest::newRow("maximized becomes fullscreen, moves")
        << maximized << fullscreen << all << early << old << moved << false << 1.0;
    // The surface goes away at the unmap, and the client asks for its place after that.
    const QString gone = QStringLiteral("after the end of the surface");
    QTest::newRow("no state, moves") << none << none << all << gone << old << chosen << false << 1.0;
    QTest::newRow("a window becomes maximized, moves")
        << none << maximized << all << gone << old << chosen << false << 1.0;
    QTest::newRow("a window becomes fullscreen, moves")
        << none << fullscreen << all << gone << old << chosen << false << 1.0;
    QTest::newRow("maximized goes, an icon becomes active before the map")
        << maximized << none << 0 << QStringLiteral("an icon, active before the map") << old << old << false << 1.0;
    // The compositor draws a title bar, so the content of a maximized window is smaller than its frame.
    QTest::newRow("title bar, maximized stays, the size of the output")
        << maximized << maximized << (size | kWholeOutput) << early << edge << edge << true << 1.0;
    QTest::newRow("title bar, maximized stays, moves")
        << maximized << maximized << all << early << old << moved << true << 1.0;
    QTest::newRow("title bar, maximized goes") << maximized << none << 0 << early << old << old << true << 1.0;
    QTest::newRow("title bar, maximized goes, moves")
        << maximized << none << all << early << old << chosen << true << 1.0;
    QTest::newRow("title bar, fullscreen becomes maximized")
        << fullscreen << maximized << 0 << early << old << old << true << 1.0;
    // The client works in pixels of the X11 screen.
    for (const double scale : {1.25, 2.0}) {
        QTest::addRow("scale %g, maximized stays, moves", scale)
            << maximized << maximized << all << early << old << moved << false << scale;
        QTest::addRow("scale %g, maximized stays, the size of the output", scale)
            << maximized << maximized << (size | kWholeOutput) << early << edge << edge << false << scale;
        QTest::addRow("scale %g, maximized goes, moves", scale)
            << maximized << none << all << early << old << chosen << false << scale;
        QTest::addRow("scale %g, title bar, maximized goes, moves", scale)
            << maximized << none << all << early << old << chosen << true << scale;
        QTest::addRow("scale %g, fullscreen goes", scale)
            << fullscreen << none << 0 << early << old << old << false << scale;
    }
}

/// A window with a maximum size gets a state and unmaps. It maps again with the state and the place that its client
/// wants then.
void TestPhase10Xwayland::stateOfRealX11WindowThatMapsAgain()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    QFETCH(QString, before);
    QFETCH(QString, after);
    QFETCH(int, asked);
    QFETCH(QString, when);
    QFETCH(RectI, start);
    QFETCH(RectI, place);
    QFETCH(bool, decorated);
    QFETCH(double, scale);
    const auto pixels = [scale](int logical) {
        return static_cast<std::uint32_t>(std::lround(logical * scale));
    };
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = pixels(1280);
    spec.height = pixels(720);
    spec.scale = scale;
    OutputSpec second = spec;
    second.name = "HEADLESS-2";
    second.width = pixels(1000);
    second.x = 1280;
    second.hasExplicitPosition = true;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec, second}), "phosphor-p10-remap"));

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmState = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE");
    QVERIFY(netWmState != XCB_ATOM_NONE);
    const xcb_atom_t horz = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_MAXIMIZED_HORZ");
    const xcb_atom_t vert = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_MAXIMIZED_VERT");
    const xcb_atom_t fullscreenAtom = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_FULLSCREEN");

    const int factor = static_cast<int>(computeXwaylandScaleFactor(XwaylandScaleMode::AppScale, scale));
    const xcb_window_t window = xcb_generate_id(xconn);
    const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400 * factor, 300 * factor, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);
    xcb_size_hints_t hints{};
    if (!(asked & kNoLimits)) {
        xcb_icccm_size_hints_set_max_size(&hints, 500 * factor, 400 * factor);
    }
    xcb_icccm_set_wm_normal_hints(xconn, window, &hints);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400 * factor, 300 * factor, 0xFF228844u));
    ViewId view;
    const auto isMapped = [&](bool mapped) {
        return pumpUntil(
            comp, nullptr,
            [&]() {
                for (const ViewId id : comp.views().ids()) {
                    if (comp.views().hot(id)->mapped == mapped) {
                        view = id;
                        return true;
                    }
                }
                return false;
            },
            4000);
    };
    QVERIFY(isMapped(true));
    comp.setViewServerDecorations(view, decorated);
    QVERIFY(comp.setViewGeometry(view, start));
    const auto hasState = [&](const QString& state) {
        return comp.isViewMaximized(view) == (state == QStringLiteral("maximized"))
            && comp.isViewFullscreen(view) == (state == QStringLiteral("fullscreen"));
    };
    const auto hasGeometry = [&](const RectI& geometry) {
        return pumpUntil(
            comp, nullptr,
            [&]() {
                auto* const reply = pollXcbReply<xcb_get_geometry_reply_t>(comp, nullptr, xconn,
                                                                           xcb_get_geometry(xconn, window).sequence);
                const RectI drawn = reply ? RectI{reply->x, reply->y, reply->width, reply->height} : RectI{};
                std::free(reply);
                const RectI expectedX11{geometry.x * factor, geometry.y * factor, geometry.width * factor,
                                        geometry.height * factor};
                return drawn == expectedX11 && comp.views().hot(view)->geometry == geometry;
            },
            3000);
    };
    const bool both = before == QStringLiteral("both");
    if (both || before == QStringLiteral("maximized")) {
        QVERIFY(comp.setViewMaximized(view, true));
    }
    if (both || before == QStringLiteral("fullscreen")) {
        QVERIFY(
            comp.setViewFullscreen(view, true, /*forceConfigure=*/false, both ? comp.outputs().ids()[1] : OutputId{}));
    }
    const auto actual = [&] {
        auto* const reply =
            pollXcbReply<xcb_get_geometry_reply_t>(comp, nullptr, xconn, xcb_get_geometry(xconn, window).sequence);
        const RectI drawn = reply ? RectI{reply->x, reply->y, reply->width, reply->height} : RectI{};
        std::free(reply);
        const RectI is = comp.views().hot(view)->geometry;
        return QStringLiteral("view %1,%2 %3x%4, X11 %5,%6 %7x%8")
            .arg(is.x)
            .arg(is.y)
            .arg(is.width)
            .arg(is.height)
            .arg(drawn.x)
            .arg(drawn.y)
            .arg(drawn.width)
            .arg(drawn.height);
    };
    const auto contentOf = [&](const QString& state, const RectI& area) {
        return state == QStringLiteral("maximized") ? comp.frameToContentGeometry(view, area) : area;
    };
    const RectI whole = both ? RectI{1280, 0, 1000, 720} : RectI{0, 0, 1280, 720};
    const RectI firstArea = before.isEmpty() ? start : contentOf(before, whole);
    QVERIFY(before.isEmpty() || (firstArea != whole) == (decorated && before == QStringLiteral("maximized")));
    QVERIFY(hasGeometry(firstArea));

    const auto sendToRoot = [&](xcb_atom_t type, std::uint32_t first, std::uint32_t second) {
        xcb_client_message_event_t message{};
        message.response_type = XCB_CLIENT_MESSAGE;
        message.format = 32;
        message.window = window;
        message.type = type;
        message.data.data32[0] = first;
        message.data.data32[1] = second;
        xcb_send_event(xconn, 0, screen->root,
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       reinterpret_cast<const char*>(&message));
        xcb_flush(xconn);
    };
    const auto writeStates = [&] {
        std::vector<xcb_atom_t> atoms;
        if (after == QStringLiteral("maximized")) {
            atoms = {horz, vert};
        } else if (after == QStringLiteral("half")) {
            atoms = {horz};
        } else if (after == QStringLiteral("fullscreen")) {
            atoms = {fullscreenAtom};
        }
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32,
                            static_cast<std::uint32_t>(atoms.size()), atoms.data());
    };
    // The window manager reads a new title from the server, so the server then has each earlier write of it.
    const auto windowManagerReads = [&](const std::string& title) {
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                            static_cast<std::uint32_t>(title.size()), title.data());
        xcb_flush(xconn);
        return pumpUntil(
            comp, nullptr,
            [&]() {
                return comp.views().cold(view)->title == title;
            },
            3000);
    };
    // A write on its way at the unmap could replace the states that the client writes after it.
    QVERIFY(windowManagerReads("before the unmap"));
    xcb_unmap_window(xconn, window);
    const bool isDirect = when.startsWith(QStringLiteral("directly after the unmap"));
    const bool isDirectBeforeOwnWrite = isDirect && when.endsWith(QStringLiteral("window manager"));
    if (isDirect) {
        writeStates();
    }
    if (isDirectBeforeOwnWrite) {
        // The client wrote its states for the next map without the sticky one, and they win.
        std::free(xcb_get_input_focus_reply(xconn, xcb_get_input_focus(xconn), nullptr));
        QVERIFY(comp.setViewSticky(view, true));
    }
    const bool beforeOwnWrite = when == QStringLiteral("a message before a write of the window manager");
    if (beforeOwnWrite) {
        sendToRoot(netWmState, 1, horz);
        sendToRoot(netWmState, 1, vert);
        // The server has the requests now, but the window manager does not read its events before it writes.
        std::free(xcb_get_input_focus_reply(xconn, xcb_get_input_focus(xconn), nullptr));
        QVERIFY(comp.setViewSticky(view, true));
    }
    xcb_flush(xconn);
    QVERIFY(isMapped(false));
    const bool byMessage = when == QStringLiteral("a message removes the state");
    const bool isIconBeforeStates = when == QStringLiteral("an icon, then the states");
    const bool becomesActive = when == QStringLiteral("an icon that becomes active");
    const bool byProperty = when == QStringLiteral("an icon by its property, a message follows");
    const bool duringMapRequest = when.endsWith(QStringLiteral("during the map request"));
    const bool beforeMapNotify = when.endsWith(QStringLiteral("before the MapNotify"));
    const bool isIconByProperty = byProperty || (duringMapRequest && when.contains(QStringLiteral("by its property")));
    const bool staysIcon = when == QStringLiteral("an icon that stays") || becomesActive || isIconByProperty;
    const auto iconifyWindow = [&] {
        sendToRoot(internXAtom(comp, nullptr, xconn, "WM_CHANGE_STATE"), XCB_ICCCM_WM_STATE_ICONIC, 0);
        return pumpUntil(
            comp, nullptr,
            [&]() {
                return comp.views().hot(view)->minimized;
            },
            3000);
    };
    if (when == QStringLiteral("after the end of the surface")) {
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return !comp.views().hot(view)->surface.isValid();
            },
            3000));
    }
    const bool activeBeforeMap = when == QStringLiteral("an icon, active before the map");
    if (isIconBeforeStates || activeBeforeMap || (staysIcon && !isIconByProperty)) {
        QVERIFY(iconifyWindow());
    }
    if (staysIcon) {
        xcb_icccm_wm_hints_t wmHints{};
        xcb_icccm_wm_hints_set_iconic(&wmHints);
        xcb_icccm_set_wm_hints(xconn, window, &wmHints);
    }
    const bool duringMessage = when.startsWith(QStringLiteral("during a message"));
    if ((after != before || isIconBeforeStates) && !byMessage && !duringMessage && !beforeOwnWrite && !isDirect
        && !duringMapRequest && !beforeMapNotify) {
        writeStates();
    }
    const bool beforeUser = when == QStringLiteral("before a change of the user");
    if (beforeUser) {
        // The window manager reads the title after the states.
        QVERIFY(windowManagerReads("states written"));
        QVERIFY(comp.setViewSticky(view, true));
        QVERIFY(comp.setViewKeepAbove(view, true));
    }
    if (duringMessage) {
        const bool forFocus = when == QStringLiteral("during a message for the focus");
        if (forFocus) {
            QVERIFY(iconifyWindow());
        }
        // The window manager calls the observer before the end of its work, so the server has the states of the client
        // before each later request of the window manager.
        std::function<void()> write = [&] {
            writeStates();
            std::free(xcb_get_input_focus_reply(xconn, xcb_get_input_focus(xconn), nullptr));
        };
        PlacementObserver atMessage;
        atMessage.userData = &write;
        atMessage.onViewStateChanged = [](void* userData, ViewId) {
            if (const auto once = std::exchange(*static_cast<std::function<void()>*>(userData), nullptr)) {
                once();
            }
        };
        comp.setPlacementObserver(atMessage);
        const auto noObserverNow = qScopeGuard([&comp] {
            comp.setPlacementObserver(PlacementObserver{});
        });
        if (forFocus) {
            sendToRoot(internXAtom(comp, nullptr, xconn, "_NET_ACTIVE_WINDOW"), 1, 0);
        } else if (when == QStringLiteral("during a message for an icon")) {
            sendToRoot(internXAtom(comp, nullptr, xconn, "WM_CHANGE_STATE"), XCB_ICCCM_WM_STATE_ICONIC, 0);
        } else {
            sendToRoot(netWmState, 1, internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_ABOVE"));
        }
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return !write;
            },
            3000));
    }
    const bool isLarger = (asked & kLargerThanOutput) != 0;
    const auto ask = [&] {
        const std::array<std::pair<int, std::uint32_t>, 5> values{
            {{XCB_CONFIG_WINDOW_X, 1400},
             {XCB_CONFIG_WINDOW_Y, 200},
             {XCB_CONFIG_WINDOW_WIDTH,
              isLarger                     ? 1400
                  : (asked & kWholeOutput) ? 1280
                                           : 420},
             {XCB_CONFIG_WINDOW_HEIGHT,
              isLarger                     ? 800
                  : (asked & kWholeOutput) ? 720
                                           : 320},
             {XCB_CONFIG_WINDOW_STACK_MODE, XCB_STACK_MODE_ABOVE}}};
        std::vector<std::uint32_t> sent;
        for (const auto& [bit, value] : values) {
            if (asked & bit) {
                sent.push_back(value * static_cast<std::uint32_t>(factor));
            }
        }
        xcb_configure_window(xconn, window, static_cast<std::uint16_t>(asked & 0xffff), sent.data());
        xcb_flush(xconn);
        // The reply comes after the window manager had the request.
        std::free(
            pollXcbReply<xcb_get_geometry_reply_t>(comp, nullptr, xconn, xcb_get_geometry(xconn, window).sequence));
    };
    if (isIconByProperty) {
        const xcb_atom_t hidden = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_HIDDEN");
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32, 1, &hidden);
    }
    if (byProperty || when == QStringLiteral("a new state after the property")) {
        sendToRoot(netWmState, 1, internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_ABOVE"));
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return comp.views().hot(view)->keepAbove;
            },
            3000));
    }
    if (activeBeforeMap) {
        sendToRoot(internXAtom(comp, nullptr, xconn, "_NET_ACTIVE_WINDOW"), 1, 0);
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return !comp.views().hot(view)->minimized;
            },
            3000));
    }
    if (when.startsWith(QStringLiteral("an icon first"))) {
        QVERIFY(iconifyWindow());
    }
    if (when == QStringLiteral("after the map")) {
        xcb_map_window(xconn, window);
        xcb_flush(xconn);
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                auto* const reply = pollXcbReply<xcb_get_window_attributes_reply_t>(
                    comp, nullptr, xconn, xcb_get_window_attributes(xconn, window).sequence);
                const bool viewable = reply && reply->map_state == XCB_MAP_STATE_VIEWABLE;
                std::free(reply);
                return viewable;
            },
            3000));
    }
    if (asked != 0) {
        ask();
    }
    if (byMessage) {
        xcb_client_message_event_t remove{};
        remove.response_type = XCB_CLIENT_MESSAGE;
        remove.format = 32;
        remove.window = window;
        remove.type = netWmState;
        remove.data.data32[1] = before == QStringLiteral("maximized") ? horz : fullscreenAtom;
        remove.data.data32[2] = before == QStringLiteral("maximized") ? vert : xcb_atom_t{XCB_ATOM_NONE};
        xcb_send_event(xconn, 0, screen->root,
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       reinterpret_cast<const char*>(&remove));
        xcb_flush(xconn);
    }
    // Placement never sees the window at its map without the state that it wants.
    struct AtMap
    {
        Compositor* comp;
        bool seen = false;
        bool maximized = false;
        bool fullscreen = false;
        OutputId output{};
        std::function<void()> write{};
    } atMap{.comp = &comp};
    if (duringMapRequest) {
        // The window manager decides about the icon after it read the states and before it can write them.
        atMap.write = [&] {
            writeStates();
            std::free(xcb_get_input_focus_reply(xconn, xcb_get_input_focus(xconn), nullptr));
        };
    }
    if (beforeMapNotify) {
        // The window manager reads a limited number of events in one round. These come before the one of the map, so it
        // does not know of the map when the rounds of this pump end. A grab of the server does not hold it back.
        const xcb_atom_t filler = internXAtom(comp, nullptr, xconn, "PHOSPHOR_TEST_FILLER");
        atMap.write = [&, filler] {
            for (int i = 0; i < 2048; ++i) {
                xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, filler, XCB_ATOM_CARDINAL, 32, 0, nullptr);
            }
            std::free(xcb_get_input_focus_reply(xconn, xcb_get_input_focus(xconn), nullptr));
        };
    }
    PlacementObserver observer;
    observer.userData = &atMap;
    observer.onViewMapped = [](void* userData, ViewId id) {
        auto* const at = static_cast<AtMap*>(userData);
        at->seen = true;
        at->maximized = at->comp->isViewMaximized(id);
        at->fullscreen = at->comp->isViewFullscreen(id);
        at->output = at->comp->views().hot(id)->output;
    };
    observer.onViewStateChanged = [](void* userData, ViewId) {
        if (const auto once = std::exchange(static_cast<AtMap*>(userData)->write, nullptr)) {
            once();
        }
    };
    comp.setPlacementObserver(observer);
    const auto noObserver = qScopeGuard([&comp] {
        comp.setPlacementObserver(PlacementObserver{});
    });
    const OutputId output = comp.outputForFrame(place);
    const RectI full = comp.outputs().hot(output)->logicalGeometry;
    // A panel is new on the output.
    const RectI area = isLarger ? full : RectI{full.x, full.y + 40, full.width, full.height - 40};
    comp.outputs().hot(output)->usableArea = area;
    if (beforeMapNotify) {
        xcb_map_window(xconn, window);
        xcb_flush(xconn);
        QVERIFY(pumpUntil(comp, nullptr, [&]() {
            return !atMap.write;
        }));
        // The window manager reads no event in this time.
        bool isViewable = false;
        for (int i = 0; i < 300 && !isViewable; ++i) {
            auto* const reply =
                xcb_get_window_attributes_reply(xconn, xcb_get_window_attributes(xconn, window), nullptr);
            isViewable = reply && reply->map_state == XCB_MAP_STATE_VIEWABLE;
            std::free(reply);
            if (!isViewable) {
                QTest::qSleep(10);
            }
        }
        QVERIFY(isViewable);
        writeStates();
        std::free(xcb_get_input_focus_reply(xconn, xcb_get_input_focus(xconn), nullptr));
    }
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400 * factor, 300 * factor, 0xFF884422u));
    QVERIFY(isMapped(true));
    QVERIFY(!atMap.write);
    const RectI expected = after == QStringLiteral("maximized") ? contentOf(after, area)
        : after == QStringLiteral("fullscreen")                 ? full
                                                                : place;
    QVERIFY2(hasGeometry(expected), qPrintable(actual()));
    QVERIFY(hasState(after));
    QCOMPARE(comp.isViewVisibleOnActiveWorkspace(view), !staysIcon);
    const auto hasHiddenState = [&] {
        const xcb_atom_t hidden = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_HIDDEN");
        auto* const reply = pollXcbReply<xcb_get_property_reply_t>(
            comp, nullptr, xconn, xcb_get_property(xconn, 0, window, netWmState, XCB_ATOM_ATOM, 0, 16).sequence);
        const auto freeReply = qScopeGuard([reply] {
            std::free(reply);
        });
        if (!reply) {
            return false;
        }
        const auto* const atoms = static_cast<const xcb_atom_t*>(xcb_get_property_value(reply));
        return std::find(atoms, atoms + reply->value_len, hidden) != atoms + reply->value_len;
    };
    QCOMPARE(hasHiddenState(), staysIcon);
    QCOMPARE(comp.views().hot(view)->sticky, beforeOwnWrite || beforeUser);
    // The states that the client wrote during its message are newer than the message.
    QCOMPARE(comp.views().hot(view)->keepAbove,
             beforeUser || byProperty || when == QStringLiteral("a new state after the property"));
    if (becomesActive) {
        sendToRoot(internXAtom(comp, nullptr, xconn, "_NET_ACTIVE_WINDOW"), 1, 0);
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return comp.isViewVisibleOnActiveWorkspace(view) && comp.input().activeView() == view;
            },
            3000));
    }
    if (atMap.seen) {
        // Xwayland can draw the window before the late request.
        QCOMPARE(atMap.maximized, after == QStringLiteral("maximized"));
        QCOMPARE(atMap.fullscreen, after == QStringLiteral("fullscreen"));
        QCOMPARE(atMap.output, output);
    } else {
        QCOMPARE(when, QStringLiteral("after the map"));
    }
    QCOMPARE(comp.views().hot(view)->output, output);
    if (after == QStringLiteral("half")) {
        auto* const reply = pollXcbReply<xcb_get_property_reply_t>(
            comp, nullptr, xconn, xcb_get_property(xconn, 0, window, netWmState, XCB_ATOM_ATOM, 0, 16).sequence);
        QVERIFY(reply);
        const auto freeReply = qScopeGuard([reply] {
            std::free(reply);
        });
        const auto* const atoms = static_cast<const xcb_atom_t*>(xcb_get_property_value(reply));
        const auto count = static_cast<std::ptrdiff_t>(reply->value_len);
        QVERIFY(std::find(atoms, atoms + count, horz) != atoms + count);
        QVERIFY(std::find(atoms, atoms + count, vert) == atoms + count);
    }
    // The state ends, and the window goes back to its place on that output.
    QVERIFY(comp.setViewFullscreen(view, false));
    QVERIFY(comp.setViewMaximized(view, false));
    QVERIFY2(hasGeometry(place), qPrintable(actual()));
    QCOMPARE(comp.views().hot(view)->output, output);
    xcb_destroy_window(xconn, window);
    xcb_flush(xconn);
}

/// A client can wait with its first frame until its window is not hidden. The property has the decision of the window
/// manager about the icon at the map.
void TestPhase10Xwayland::x11WindowHasItsStatesBeforeItsFirstFrame()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-frame"));
    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    const auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(comp, nullptr, [&]() {
        return xwMgr.isReady();
    }));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* const xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    const auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* const screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmState = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE");
    const auto createWindow = [&] {
        const xcb_window_t window = xcb_generate_id(xconn);
        const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
        xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400, 300, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                          vals);
        return window;
    };
    const auto mappedViews = [&] {
        int count = 0;
        for (const ViewId id : comp.views().ids()) {
            count += comp.views().hot(id)->mapped ? 1 : 0;
        }
        return count;
    };
    const xcb_atom_t hidden = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_HIDDEN");
    const xcb_window_t window = createWindow();
    // Without a background, Xwayland has nothing to show until the client draws.
    const std::uint32_t noBackground = XCB_BACK_PIXMAP_NONE;
    xcb_change_window_attributes(xconn, window, XCB_CW_BACK_PIXMAP, &noBackground);
    // The property has the hidden state from before, but the client asks for no icon.
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32, 1, &hidden);
    xcb_map_window(xconn, window);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(comp, nullptr, [&]() {
        auto* const reply = pollXcbReply<xcb_get_property_reply_t>(
            comp, nullptr, xconn, xcb_get_property(xconn, 0, window, netWmState, XCB_ATOM_ATOM, 0, 16).sequence);
        const bool isShown = reply && reply->value_len == 0;
        std::free(reply);
        return isShown;
    }));
    QCOMPARE(mappedViews(), 0);
    drawSolidX11Window(xconn, window, 400, 300, 0xFF884422u);
    QVERIFY(pumpUntil(comp, nullptr, [&]() {
        return mappedViews() == 1;
    }));
}

/// The window manager writes the states of a window at its first frame, while another window keeps the focus. The
/// client unmaps the window at once and writes the states for its next map.
void TestPhase10Xwayland::statesAfterTheFirstFrameReachTheServerBeforeAnUnmap()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-flush"));
    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    const auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(comp, nullptr, [&]() {
        return xwMgr.isReady();
    }));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* const xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    const auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* const screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmState = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE");
    const auto createWindow = [&] {
        const xcb_window_t window = xcb_generate_id(xconn);
        const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
        xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400, 300, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                          vals);
        return window;
    };
    const auto mappedViews = [&] {
        int count = 0;
        for (const ViewId id : comp.views().ids()) {
            count += comp.views().hot(id)->mapped ? 1 : 0;
        }
        return count;
    };
    const std::array<xcb_atom_t, 2> maximized{internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_MAXIMIZED_HORZ"),
                                              internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_MAXIMIZED_VERT")};
    const xcb_window_t active = createWindow();
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, active, 400, 300, 0xFF228844u));
    QVERIFY(pumpUntil(comp, nullptr, [&]() {
        return mappedViews() == 1 && comp.input().activeView().isValid();
    }));
    const xcb_window_t window = createWindow();
    struct AtMap
    {
        std::function<void()> unmap;
    } atMap;
    // The compositor tells of the map directly after the window manager wrote the states.
    atMap.unmap = [&] {
        // The server has no order between two clients that write at the same time. A write that was sent arrives in
        // this time, and a write that waits in the buffer does not.
        QTest::qSleep(200);
        xcb_unmap_window(xconn, window);
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32,
                            static_cast<std::uint32_t>(maximized.size()), maximized.data());
        std::free(xcb_get_input_focus_reply(xconn, xcb_get_input_focus(xconn), nullptr));
    };
    PlacementObserver observer;
    observer.userData = &atMap;
    observer.onViewMapped = [](void* userData, ViewId) {
        if (const auto once = std::exchange(static_cast<AtMap*>(userData)->unmap, nullptr)) {
            once();
        }
    };
    comp.setPlacementObserver(observer);
    const auto noObserver = qScopeGuard([&comp] {
        comp.setPlacementObserver(PlacementObserver{});
    });
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF884422u));
    QVERIFY(pumpUntil(comp, nullptr, [&]() {
        return !atMap.unmap && mappedViews() == 1;
    }));
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF884422u));
    QVERIFY(pumpUntil(comp, nullptr, [&]() {
        for (const ViewId id : comp.views().ids()) {
            if (comp.views().hot(id)->mapped && comp.isViewMaximized(id)) {
                return true;
            }
        }
        return false;
    }));
}

void TestPhase10Xwayland::firstMapOfAnX11WindowTakesItsStates_data()
{
    QTest::addColumn<QList<QByteArray>>("states");
    QTest::addColumn<bool>("startsIconic");
    QTest::addColumn<bool>("byMessage");
    using States = QList<QByteArray>;
    const States maximized{"_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_MAXIMIZED_VERT"};
    QTest::newRow("no state") << States{} << false << false;
    QTest::newRow("an icon") << States{} << true << false;
    QTest::newRow("an icon with the hidden state") << States{"_NET_WM_STATE_HIDDEN"} << true << false;
    QTest::newRow("an icon, maximized") << maximized << true << false;
    QTest::newRow("an icon, fullscreen") << States{"_NET_WM_STATE_FULLSCREEN"} << true << false;
    QTest::newRow("an icon, above") << States{"_NET_WM_STATE_ABOVE"} << true << false;
    QTest::newRow("above and below") << States{"_NET_WM_STATE_ABOVE", "_NET_WM_STATE_BELOW"} << false << false;
    QTest::newRow("only the hidden state") << States{"_NET_WM_STATE_HIDDEN"} << false << false;
    QTest::newRow("above") << States{"_NET_WM_STATE_ABOVE"} << false << false;
    QTest::newRow("below") << States{"_NET_WM_STATE_BELOW"} << false << false;
    QTest::newRow("on all workspaces") << States{"_NET_WM_STATE_STICKY"} << false << false;
    QTest::newRow("above, by a message") << States{"_NET_WM_STATE_ABOVE"} << false << true;
    QTest::newRow("maximized, by a message") << maximized << false << true;
    QTest::newRow("an icon, maximized by a message") << maximized << true << true;
}

/// The client writes its states before the first map or sends them in messages. The view has them, and only WM_HINTS
/// can ask for an icon.
void TestPhase10Xwayland::firstMapOfAnX11WindowTakesItsStates()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    QFETCH(QList<QByteArray>, states);
    QFETCH(bool, startsIconic);
    QFETCH(bool, byMessage);
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-firststate"));
    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmState = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE");
    const xcb_atom_t hidden = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_HIDDEN");
    const xcb_window_t window = xcb_generate_id(xconn);
    const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400, 300, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);
    if (startsIconic) {
        xcb_icccm_wm_hints_t wmHints{};
        xcb_icccm_wm_hints_set_iconic(&wmHints);
        xcb_icccm_set_wm_hints(xconn, window, &wmHints);
    }
    std::vector<xcb_atom_t> wanted;
    for (const QByteArray& state : states) {
        wanted.push_back(internXAtom(comp, nullptr, xconn, state.constData()));
    }
    if (byMessage) {
        for (const xcb_atom_t state : wanted) {
            xcb_client_message_event_t add{};
            add.response_type = XCB_CLIENT_MESSAGE;
            add.format = 32;
            add.window = window;
            add.type = netWmState;
            add.data.data32[0] = 1;
            add.data.data32[1] = state;
            xcb_send_event(xconn, 0, screen->root,
                           XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                           reinterpret_cast<const char*>(&add));
        }
    } else {
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32,
                            static_cast<std::uint32_t>(wanted.size()), wanted.data());
    }
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF228844u));
    ViewId view;
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            for (const ViewId id : comp.views().ids()) {
                view = comp.views().hot(id)->mapped ? id : view;
            }
            return view.isValid();
        },
        4000));
    const auto state = [&]() -> const ViewHot& {
        return *comp.views().hot(view);
    };
    QCOMPARE(state().minimized, startsIconic);
    QCOMPARE(comp.isViewVisibleOnActiveWorkspace(view), !startsIconic);
    const auto propertyHas = [&](xcb_atom_t atom) {
        auto* const reply = pollXcbReply<xcb_get_property_reply_t>(
            comp, nullptr, xconn, xcb_get_property(xconn, 0, window, netWmState, XCB_ATOM_ATOM, 0, 16).sequence);
        const auto freeReply = qScopeGuard([reply] {
            std::free(reply);
        });
        const auto* const atoms = reply ? static_cast<const xcb_atom_t*>(xcb_get_property_value(reply)) : nullptr;
        return atoms && std::find(atoms, atoms + reply->value_len, atom) != atoms + reply->value_len;
    };
    QCOMPARE(state().keepAbove, states.contains("_NET_WM_STATE_ABOVE"));
    // Only one of the two can count.
    const bool isBelow = states.contains("_NET_WM_STATE_BELOW") && !state().keepAbove;
    QCOMPARE(state().keepBelow, isBelow);
    QCOMPARE(propertyHas(internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_BELOW")), isBelow);
    QCOMPARE(state().sticky, states.contains("_NET_WM_STATE_STICKY"));
    QCOMPARE(comp.isViewMaximized(view), states.contains("_NET_WM_STATE_MAXIMIZED_HORZ"));
    QCOMPARE(comp.isViewFullscreen(view), states.contains("_NET_WM_STATE_FULLSCREEN"));
    QCOMPARE(propertyHas(hidden), startsIconic);
    QCOMPARE(propertyHas(wanted.empty() ? xcb_atom_t{XCB_ATOM_NONE} : wanted.front()),
             !wanted.empty() && (wanted.front() != hidden || startsIconic));
    if (startsIconic) {
        // The client deletes its hints, so nothing asks for an icon at the next map.
        xcb_unmap_window(xconn, window);
        xcb_delete_property(xconn, window, XCB_ATOM_WM_HINTS);
        xcb_flush(xconn);
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return !state().mapped;
            },
            4000));
        QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF228844u));
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return state().mapped;
            },
            4000));
        QVERIFY(!state().minimized);
        QVERIFY(comp.isViewVisibleOnActiveWorkspace(view));
    }
    xcb_destroy_window(xconn, window);
    xcb_flush(xconn);
}

void TestPhase10Xwayland::layerOfARuleDoesNotStayWithAnX11Window_data()
{
    QTest::addColumn<bool>("isBelow");
    QTest::addColumn<QString>("way");
    const QString plain;
    const QString surfaceFirst = QStringLiteral("the surface goes first");
    const QString newSurface = QStringLiteral("only the surface goes");
    const QString atOnce = QStringLiteral("the client writes a state and maps at once");
    const QString icon = QStringLiteral("an icon");
    const QString active = QStringLiteral("a request for the focus before the map");
    const QString late = QStringLiteral("a late write of the old states");
    const QString other = QStringLiteral("the client chooses the other layer");
    const QString userSame = QStringLiteral("the user chooses the layer after the unmap");
    const QString userOther = QStringLiteral("the user chooses the other layer after the unmap");
    const QString userLast = QStringLiteral("the user chooses the layer after the client wrote the other one");
    for (const bool isBelow : {false, true}) {
        const char* const layer = isBelow ? "below" : "above";
        for (const QString& way :
             {plain, surfaceFirst, newSurface, atOnce, icon, active, late, other, userSame, userOther, userLast}) {
            QTest::addRow("%s, %s", layer, way.isEmpty() ? "the window unmaps" : qPrintable(way)) << isBelow << way;
        }
    }
}

/// A rule gives an X11 window its layer at each map and ends at each unmap. The layer of the rule is never the own
/// layer of the window, in any order of the events.
void TestPhase10Xwayland::layerOfARuleDoesNotStayWithAnX11Window()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    QFETCH(bool, isBelow);
    QFETCH(QString, way);
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-rulelayer"));
    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    // This does what placement does for a rule.
    struct Rule
    {
        Compositor* comp;
        bool isBelow;
        int maps = 0;
        bool ownAbove = false;
        bool ownBelow = false;
        bool applies = false;
        int choices = 0;
        void apply(ViewId id)
        {
            applies = true;
            (void)comp->setViewKeepAbove(id, !isBelow);
            (void)comp->setViewKeepBelow(id, isBelow);
            applies = false;
        }
    } rule{.comp = &comp, .isBelow = isBelow};
    PlacementObserver observer;
    observer.userData = &rule;
    observer.onViewMapped = [](void* userData, ViewId id) {
        auto* const r = static_cast<Rule*>(userData);
        ++r->maps;
        r->ownAbove = r->comp->views().hot(id)->keepAbove;
        r->ownBelow = r->comp->views().hot(id)->keepBelow;
        r->apply(id);
    };
    observer.onViewStateChanged = [](void* userData, ViewId id) {
        auto* const r = static_cast<Rule*>(userData);
        const ViewHot* const vh = r->comp->views().hot(id);
        if (r->applies || !vh->mapped || (vh->keepAbove == !r->isBelow && vh->keepBelow == r->isBelow)) {
            return;
        }
        ++r->choices;
        r->ownAbove = vh->keepAbove;
        r->ownBelow = vh->keepBelow;
        r->apply(id);
    };
    observer.onViewUnmapped = [](void* userData, ViewId id) {
        auto* const r = static_cast<Rule*>(userData);
        (void)r->comp->setViewKeepAbove(id, r->ownAbove);
        (void)r->comp->setViewKeepBelow(id, r->ownBelow);
    };
    comp.setPlacementObserver(observer);
    const auto noObserver = qScopeGuard([&comp] {
        comp.setPlacementObserver(PlacementObserver{});
    });

    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmState = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE");
    const xcb_atom_t wmState = internXAtom(comp, nullptr, xconn, "WM_STATE");
    const xcb_atom_t sticky = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_STICKY");
    const xcb_atom_t layer = internXAtom(comp, nullptr, xconn, isBelow ? "_NET_WM_STATE_BELOW" : "_NET_WM_STATE_ABOVE");
    const xcb_window_t window = xcb_generate_id(xconn);
    const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400, 300, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF228844u));
    const auto hasMaps = [&](int maps) {
        return pumpUntil(
            comp, nullptr,
            [&]() {
                return rule.maps == maps;
            },
            4000);
    };
    QVERIFY(hasMaps(1));
    const ViewId view = comp.views().ids().front();
    const auto valuesOf = [&](xcb_atom_t property, xcb_atom_t type) {
        auto* const reply = pollXcbReply<xcb_get_property_reply_t>(
            comp, nullptr, xconn, xcb_get_property(xconn, 0, window, property, type, 0, 16).sequence);
        QList<std::uint32_t> values;
        for (std::uint32_t i = 0; reply && i < reply->value_len; ++i) {
            values.append(static_cast<const std::uint32_t*>(xcb_get_property_value(reply))[i]);
        }
        std::free(reply);
        return values;
    };
    // The window manager writes the property on its own connection.
    const auto hasLayer = [&] {
        return pumpUntil(
            comp, nullptr,
            [&]() {
                return valuesOf(netWmState, XCB_ATOM_ATOM).contains(layer);
            },
            4000);
    };
    QVERIFY(hasLayer());
    const auto send = [&](xcb_atom_t type, std::uint32_t first, std::uint32_t second) {
        xcb_client_message_event_t message{};
        message.response_type = XCB_CLIENT_MESSAGE;
        message.format = 32;
        message.window = window;
        message.type = type;
        message.data.data32[0] = first;
        message.data.data32[1] = second;
        xcb_send_event(xconn, 0, screen->root,
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       reinterpret_cast<const char*>(&message));
        xcb_flush(xconn);
    };
    const bool choosesOther = way == QStringLiteral("the client chooses the other layer");
    if (choosesOther) {
        send(netWmState, 1, internXAtom(comp, nullptr, xconn, isBelow ? "_NET_WM_STATE_ABOVE" : "_NET_WM_STATE_BELOW"));
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return rule.choices > 0;
            },
            4000));
        QCOMPARE(rule.ownAbove, isBelow);
        QCOMPARE(rule.ownBelow, !isBelow);
    }
    const auto isUnmapped = [&] {
        return pumpUntil(
            comp, nullptr,
            [&]() {
                return !comp.views().hot(view)->mapped;
            },
            4000);
    };
    const SurfaceId oldSurface = comp.views().hot(view)->surface;
    const bool keepsSurface = way == QStringLiteral("only the surface goes");
    const bool isIcon = way == QStringLiteral("an icon");
    const bool userChoosesLast =
        way == QStringLiteral("the user chooses the layer after the client wrote the other one");
    const bool userChoosesSame = userChoosesLast || way == QStringLiteral("the user chooses the layer after the unmap");
    const bool userChoosesOther = way == QStringLiteral("the user chooses the other layer after the unmap");

    if (way == QStringLiteral("only the surface goes")) {
        // Xwayland draws again only after the frame callback of its last frame.
        std::uint32_t frameMs = 0;
        int rounds = 0;
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                comp.tickFrame(frameMs += 16);
                return ++rounds > 40;
            },
            4000));
        // The compositor does this when it destroys the surface. The X11 window stays mapped, and a frame comes later.
        comp.setXwaylandViewMapped(view, false);
        QVERIFY(!comp.views().hot(view)->keepAbove && !comp.views().hot(view)->keepBelow);
        drawSolidX11Window(xconn, window, 400, 300, 0xFF884422u);
    } else if (way == QStringLiteral("the client writes a state and maps at once")) {
        const std::array<xcb_atom_t, 2> next{layer, sticky};
        xcb_unmap_window(xconn, window);
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32, 2, next.data());
        QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF884422u));
    } else {
        if (isIcon) {
            QVERIFY(comp.setViewMinimized(view, true));
        }
        if (way == QStringLiteral("the surface goes first")) {
            comp.setXwaylandViewMapped(view, false);
        }
        xcb_unmap_window(xconn, window);
        xcb_flush(xconn);
        QVERIFY(isUnmapped());
        const QList<std::uint32_t> withdrawn{XCB_ICCCM_WM_STATE_WITHDRAWN, XCB_WINDOW_NONE};
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return valuesOf(wmState, wmState) == withdrawn;
            },
            4000));
        QCOMPARE(comp.views().hot(view)->keepAbove, choosesOther && isBelow);
        QCOMPARE(comp.views().hot(view)->keepBelow, choosesOther && !isBelow);
        if (isIcon) {
            // A state of the client does not make an icon of a withdrawn window. Its property is the one of the client.
            send(netWmState, 1, sticky);
            QVERIFY(pumpUntil(
                comp, nullptr,
                [&]() {
                    return comp.views().hot(view)->sticky;
                },
                4000));
            QVERIFY(valuesOf(netWmState, XCB_ATOM_ATOM).contains(layer));
            QVERIFY(!valuesOf(netWmState, XCB_ATOM_ATOM).contains(sticky));
            QCOMPARE(valuesOf(wmState, wmState), withdrawn);
        }
        const auto setTitle = [&](const std::string& title) {
            xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                                static_cast<std::uint32_t>(title.size()), title.data());
            xcb_flush(xconn);
            // The window manager had the earlier requests of the client before the title.
            return pumpUntil(
                comp, nullptr,
                [&]() {
                    return comp.views().cold(view)->title == title;
                },
                4000);
        };
        if (userChoosesLast) {
            const xcb_atom_t otherLayer =
                internXAtom(comp, nullptr, xconn, isBelow ? "_NET_WM_STATE_ABOVE" : "_NET_WM_STATE_BELOW");
            xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32, 1, &otherLayer);
            QVERIFY(setTitle("states written"));
        }
        if (userChoosesSame || userChoosesOther) {
            QVERIFY(isBelow == userChoosesSame ? comp.setViewKeepBelow(view, true) : comp.setViewKeepAbove(view, true));
        }
        const bool isLate = way == QStringLiteral("a late write of the old states");
        if (isLate || way == QStringLiteral("a request for the focus before the map")) {
            send(internXAtom(comp, nullptr, xconn, "_NET_ACTIVE_WINDOW"), 1, 0);
            // The window manager does not change the property of the client.
            QVERIFY(setTitle("message sent"));
            QVERIFY(valuesOf(netWmState, XCB_ATOM_ATOM).contains(layer));
        }
        if (isLate) {
            // The client writes the states that it saw while the rule was in force.
            xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32, 1, &layer);
        }
        QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF884422u));
    }
    // The old surface can map the view one more time before its end.
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            const ViewHot* const vh = comp.views().hot(view);
            return rule.maps >= 2 && vh->mapped && (keepsSurface || vh->surface != oldSurface);
        },
        4000));
    const bool ownIsOther = choosesOther || userChoosesOther;
    QCOMPARE(rule.ownAbove, isBelow ? ownIsOther : userChoosesSame);
    QCOMPARE(rule.ownBelow, isBelow ? userChoosesSame : ownIsOther);
    QCOMPARE(comp.views().hot(view)->keepAbove, !isBelow);
    QCOMPARE(comp.views().hot(view)->keepBelow, isBelow);
    QCOMPARE(comp.views().hot(view)->sticky,
             isIcon || way == QStringLiteral("the client writes a state and maps at once"));
    QVERIFY(hasLayer());
    xcb_destroy_window(xconn, window);
    xcb_flush(xconn);
}

/// The client asks that its window stays above. The dialog of that window comes above it.
void TestPhase10Xwayland::anX11WindowStaysAboveWithItsDialog()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-above"));
    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmState = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE");
    const xcb_atom_t netWmStateAbove = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_ABOVE");
    const auto create = [&](bool above, xcb_window_t parent) {
        const xcb_window_t window = xcb_generate_id(xconn);
        const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
        xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400, 300, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                          vals);
        if (above) {
            xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32, 1,
                                &netWmStateAbove);
        }
        if (parent != XCB_WINDOW_NONE) {
            xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1,
                                &parent);
        }
        return window;
    };
    const auto show = [&](xcb_window_t window) {
        const std::size_t before = comp.views().size();
        return mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF884422u)
            && pumpUntil(
                   comp, nullptr,
                   [&]() {
                       return comp.views().size() > before && comp.views().hot(comp.views().ids().back())->mapped;
                   },
                   4000);
    };
    const auto open = [&](bool above, xcb_window_t parent) {
        const xcb_window_t window = create(above, parent);
        return show(window) ? window : xcb_window_t{XCB_WINDOW_NONE};
    };
    const xcb_window_t main = open(true, XCB_WINDOW_NONE);
    QVERIFY(main != XCB_WINDOW_NONE);
    const ViewId mainView = comp.views().ids().back();
    QVERIFY(comp.views().hot(mainView)->keepAbove);
    QVERIFY(open(false, main) != XCB_WINDOW_NONE);
    const ViewId dialog = comp.views().ids().back();
    QVERIFY(open(false, XCB_WINDOW_NONE) != XCB_WINDOW_NONE);
    const ViewId other = comp.views().ids().back();

    comp.raiseView(dialog);
    comp.raiseView(other);
    QCOMPARE(comp.stackingOrder(), (std::vector<ViewId>{other, mainView, dialog}));

    // A dialog that is on the screen before its parent.
    const xcb_window_t late = create(true, XCB_WINDOW_NONE);
    QVERIFY(open(false, late) != XCB_WINDOW_NONE);
    const ViewId early = comp.views().ids().back();
    QVERIFY(show(late));
    const ViewId lateView = comp.views().ids().back();
    QVERIFY(comp.views().hot(lateView)->keepAbove);
    comp.raiseView(mainView);
    comp.raiseView(dialog);
    comp.raiseView(lateView);
    comp.raiseView(early);
    comp.raiseView(other);
    QCOMPARE(comp.stackingOrder(), (std::vector<ViewId>{other, mainView, dialog, lateView, early}));
}

/// A modal state counts only for a dialog of a window that has a view.
void TestPhase10Xwayland::aModalX11DialogTakesTheFocusOfItsWindow()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-modal"));
    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmState = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE");
    const xcb_atom_t netWmStateModal = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_MODAL");
    const auto open = [&](bool modal, xcb_window_t parent) {
        const xcb_window_t window = xcb_generate_id(xconn);
        const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
        xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400, 300, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                          vals);
        if (modal) {
            xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32, 1,
                                &netWmStateModal);
        }
        if (parent != XCB_WINDOW_NONE) {
            xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1,
                                &parent);
        }
        const std::size_t before = comp.views().size();
        const bool isShown =
            mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF884422u)
            && pumpUntil(
                comp, nullptr,
                [&]() {
                    return comp.views().size() > before && comp.views().hot(comp.views().ids().back())->mapped;
                },
                4000);
        return isShown ? window : xcb_window_t{XCB_WINDOW_NONE};
    };
    const auto goTo = [&comp](ViewId view) {
        comp.raiseView(view);
        comp.focusView(view);
        return comp.activeView();
    };
    const auto sendModal = [&](xcb_window_t window, std::uint32_t action) {
        xcb_client_message_event_t message{};
        message.response_type = XCB_CLIENT_MESSAGE;
        message.format = 32;
        message.window = window;
        message.type = netWmState;
        message.data.data32[0] = action;
        message.data.data32[1] = netWmStateModal;
        xcb_send_event(xconn, 0, screen->root,
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       reinterpret_cast<const char*>(&message));
        xcb_flush(xconn);
    };

    const xcb_window_t main = open(false, XCB_WINDOW_NONE);
    QVERIFY(main != XCB_WINDOW_NONE);
    const ViewId mainView = comp.views().ids().back();
    QVERIFY(open(false, XCB_WINDOW_NONE) != XCB_WINDOW_NONE);
    const ViewId other = comp.views().ids().back();

    // Without a window that it belongs to, a modal window blocks nothing and keeps its tile.
    const xcb_window_t alone = open(true, XCB_WINDOW_NONE);
    QVERIFY(alone != XCB_WINDOW_NONE);
    const ViewId aloneView = comp.views().ids().back();
    QCOMPARE(goTo(mainView), mainView);
    QCOMPARE(goTo(other), other);
    QVERIFY(!comp.views().hot(aloneView)->floating);
    QVERIFY(!comp.views().hot(aloneView)->isSecondaryXwayland);

    // The root window as the parent means each window of the program.
    const xcb_window_t group = open(true, screen->root);
    QVERIFY(group != XCB_WINDOW_NONE);
    QCOMPARE(goTo(mainView), mainView);
    QCOMPARE(goTo(other), other);

    // The program sets and removes the state while the dialog is open.
    const xcb_window_t dialog = open(false, main);
    QVERIFY(dialog != XCB_WINDOW_NONE);
    const ViewId dialogView = comp.views().ids().back();
    QCOMPARE(goTo(mainView), mainView);
    const auto focusFromOther = [&]() {
        return goTo(other) == other ? goTo(mainView) : ViewId{};
    };
    for (int round = 0; round < 2; ++round) {
        sendModal(dialog, 1);
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return focusFromOther() == dialogView;
            },
            3000));
        sendModal(dialog, 0);
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return focusFromOther() == mainView;
            },
            3000));
    }

    // The user is at the window once its active dialog is modal.
    QCOMPARE(goTo(dialogView), dialogView);
    QVERIFY(comp.setViewUrgent(mainView, true));
    sendModal(dialog, 1);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.views().hot(mainView)->urgent;
        },
        3000));

    // The same when the active dialog gets its parent after its state.
    xcb_delete_property(xconn, dialog, XCB_ATOM_WM_TRANSIENT_FOR);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.views().cold(dialogView)->xwaylandParent.isValid();
        },
        3000));
    QCOMPARE(goTo(dialogView), dialogView);
    QVERIFY(comp.setViewUrgent(mainView, true));
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, dialog, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1, &main);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.views().hot(mainView)->urgent;
        },
        3000));

    // The state is there at the map, and the window gets the focus back at the end.
    const xcb_window_t nested = open(true, dialog);
    QVERIFY(nested != XCB_WINDOW_NONE);
    const ViewId nestedView = comp.views().ids().back();
    QCOMPARE(goTo(dialogView), nestedView);
    QCOMPARE(goTo(other), other);
    comp.focusView(nestedView);
    xcb_destroy_window(xconn, nested);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return comp.activeView() != nestedView;
        },
        3000));
    QCOMPARE(comp.activeView(), dialogView);
}

/// The process and the border are those that the client tells.
void TestPhase10Xwayland::anX11WindowHasItsProcessAndItsBorder()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-process"));
    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmPid = internXAtom(comp, nullptr, xconn, "_NET_WM_PID");
    const auto open = [&](std::uint32_t pid) {
        const xcb_window_t window = xcb_generate_id(xconn);
        const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
        xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400, 300, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                          vals);
        if (pid != 0) {
            xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmPid, XCB_ATOM_CARDINAL, 32, 1, &pid);
        }
        const std::size_t before = comp.views().size();
        return mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF884422u)
                && pumpUntil(
                    comp, nullptr,
                    [&]() {
                        return comp.views().size() > before && comp.views().hot(comp.views().ids().back())->mapped;
                    },
                    4000)
            ? window
            : xcb_window_t{XCB_WINDOW_NONE};
    };
    const xcb_window_t main = open(4711);
    QVERIFY(main != XCB_WINDOW_NONE);
    const ViewId mainView = comp.views().ids().back();
    QCOMPARE(comp.viewProcessId(mainView), 4711);
    QVERIFY(open(0) != XCB_WINDOW_NONE);
    QCOMPARE(comp.viewProcessId(comp.views().ids().back()), 0);

    const std::uint32_t later = 4712;
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, main, netWmPid, XCB_ATOM_CARDINAL, 32, 1, &later);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return comp.viewProcessId(mainView) == 4712;
        },
        4000));

    // The border goes and comes with the hint of the client. The same hint again does not end the choice of a rule.
    const xcb_atom_t motif = internXAtom(comp, nullptr, xconn, "_MOTIF_WM_HINTS");
    const auto writeHint = [&](std::uint32_t decorations) {
        const std::uint32_t hints[5] = {2, 0, decorations, 0, 0};
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, main, motif, motif, 32, 5, hints);
        xcb_flush(xconn);
    };
    const auto hasNoBorder = [&](bool expected) {
        return pumpUntil(
            comp, nullptr,
            [&]() {
                return comp.views().hot(mainView)->noBorder == expected;
            },
            4000);
    };
    writeHint(0);
    QVERIFY(hasNoBorder(true));
    writeHint(1);
    QVERIFY(hasNoBorder(false));
    QVERIFY(comp.setViewNoBorder(mainView, true));
    writeHint(1);
    const std::uint32_t last = 4713; // The compositor reads this one after the hint.
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, main, netWmPid, XCB_ATOM_CARDINAL, 32, 1, &last);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return comp.viewProcessId(mainView) == 4713;
        },
        4000));
    QVERIFY(comp.views().hot(mainView)->noBorder);
}

void TestPhase10Xwayland::statesOfAnX11WindowFollowTheUserAndTheClient_data()
{
    QTest::addColumn<QByteArray>("name");
    QTest::newRow("above") << QByteArray("_NET_WM_STATE_ABOVE");
    QTest::newRow("below") << QByteArray("_NET_WM_STATE_BELOW");
    QTest::newRow("on all workspaces") << QByteArray("_NET_WM_STATE_STICKY");
}

/// The user or the client takes a state away, and the window goes and comes back without it. A minimized window of
/// another workspace asks for attention and does not take the focus from the active window.
void TestPhase10Xwayland::statesOfAnX11WindowFollowTheUserAndTheClient()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    QFETCH(QByteArray, name);
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-userstate"));
    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmState = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE");
    const xcb_atom_t atom = internXAtom(comp, nullptr, xconn, name.constData());
    const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    const auto create = [&] {
        const xcb_window_t window = xcb_generate_id(xconn);
        xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400, 300, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                          vals);
        return window;
    };
    const xcb_window_t window1 = create();
    ViewId view;
    const auto isMapped = [&](bool mapped) {
        return pumpUntil(
            comp, nullptr,
            [&]() {
                if (!view.isValid() && !comp.views().ids().empty()) {
                    view = comp.views().ids().front();
                }
                return view.isValid() && comp.views().hot(view)->mapped == mapped;
            },
            4000);
    };
    const auto isSet = [&] {
        const ViewHot& vh = *comp.views().hot(view);
        return name == "_NET_WM_STATE_ABOVE" ? vh.keepAbove : name == "_NET_WM_STATE_BELOW" ? vh.keepBelow : vh.sticky;
    };
    const auto set = [&](bool on) {
        return name == "_NET_WM_STATE_ABOVE" ? comp.setViewKeepAbove(view, on)
            : name == "_NET_WM_STATE_BELOW"  ? comp.setViewKeepBelow(view, on)
                                             : comp.setViewSticky(view, on);
    };
    const auto mapAgain = [&] {
        return mapAndDrawX11Window(comp, nullptr, xconn, window1, 400, 300, 0xFF884422u) && isMapped(true);
    };
    int titles = 0;
    // The window manager reads the title after its earlier writes went out.
    const auto windowManagerReads = [&] {
        const std::string title = "title " + std::to_string(++titles);
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window1, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                            static_cast<std::uint32_t>(title.size()), title.data());
        xcb_flush(xconn);
        const auto isRead = [&] {
            return comp.views().cold(view)->title == title;
        };
        return pumpUntil(comp, nullptr, isRead, 4000);
    };
    const auto unmap = [&] {
        // A write of the window manager on its way could replace the states that the client writes after the unmap. The
        // end of the surface can come before the UnmapNotify, and then the window manager writes once more.
        if (!windowManagerReads()) {
            return false;
        }
        xcb_unmap_window(xconn, window1);
        xcb_flush(xconn);
        return isMapped(false) && windowManagerReads();
    };
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window1, netWmState, XCB_ATOM_ATOM, 32, 1, &atom);
    QVERIFY(mapAgain());
    QVERIFY(isSet());
    // The user takes the state away.
    QVERIFY(set(false));
    QVERIFY(unmap());
    QVERIFY(mapAgain());
    QVERIFY(!isSet());
    // The user gives it back, and it stays.
    QVERIFY(set(true));
    QVERIFY(unmap());
    QVERIFY(mapAgain());
    QVERIFY(isSet());
    // The client takes it away while its window is not mapped.
    QVERIFY(unmap());
    xcb_delete_property(xconn, window1, netWmState);
    QVERIFY(mapAgain());
    QVERIFY(!isSet());

    const WorkspaceId first = comp.activeWorkspace();
    QVERIFY(comp.setViewMinimized(view, true));
    QVERIFY(comp.activateWorkspace(comp.createWorkspace("second")));
    const WorkspaceId other = comp.activeWorkspace();
    QVERIFY(other != first);
    const xcb_window_t window2 = create();
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window2, 400, 300, 0xFF228844u));
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return comp.input().activeView().isValid();
        },
        4000));
    const ViewId active = comp.input().activeView();
    QVERIFY(active != view);
    xcb_client_message_event_t message{};
    message.response_type = XCB_CLIENT_MESSAGE;
    message.format = 32;
    message.window = window1;
    message.type = internXAtom(comp, nullptr, xconn, "_NET_ACTIVE_WINDOW");
    message.data.data32[0] = 1;
    xcb_send_event(xconn, 0, screen->root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&message));
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return comp.views().hot(view)->urgent;
        },
        3000));
    QVERIFY(!comp.views().hot(view)->minimized);
    QCOMPARE(comp.activeWorkspace(), other);
    QCOMPARE(comp.input().activeView(), active);

    // The message comes after the map and before the first frame. The active window keeps the focus then too.
    QVERIFY(unmap());
    QVERIFY(comp.setViewUrgent(view, false));
    xcb_map_window(xconn, window1);
    xcb_send_event(xconn, 0, screen->root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&message));
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            auto* const reply = pollXcbReply<xcb_get_window_attributes_reply_t>(
                comp, nullptr, xconn, xcb_get_window_attributes(xconn, window1).sequence);
            const bool viewable = reply && reply->map_state == XCB_MAP_STATE_VIEWABLE;
            std::free(reply);
            return viewable;
        },
        3000));
    QCOMPARE(comp.input().activeView(), active);
    drawSolidX11Window(xconn, window1, 400, 300, 0xFF884422u);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return comp.views().hot(view)->mapped && comp.views().hot(view)->urgent;
        },
        4000));
    QCOMPARE(comp.input().activeView(), active);
    QCOMPARE(comp.activeWorkspace(), other);

    // A new window wants to start as an icon, and its client asks for the focus before the first frame. The client maps
    // the window two times, as some toolkits do.
    const xcb_window_t window3 = create();
    xcb_icccm_wm_hints_t iconic{};
    xcb_icccm_wm_hints_set_iconic(&iconic);
    xcb_icccm_set_wm_hints(xconn, window3, &iconic);
    message.window = window3;
    xcb_map_window(xconn, window3);
    xcb_send_event(xconn, 0, screen->root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&message));
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window3, 400, 300, 0xFF228844u));
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            const ViewHot* const vh = comp.views().hot(comp.input().activeView());
            return comp.input().activeView() != active && vh && vh->mapped && !vh->minimized;
        },
        4000));

    // The window goes and comes back at once, and the client asks for the focus with the map or after it. The window
    // manager sees the new map before the compositor sees the end of the old surface.
    const ViewId shown = comp.input().activeView();
    xcb_delete_property(xconn, window3, XCB_ATOM_WM_HINTS);
    for (const bool asksAfterMap : {false, true}) {
        const SurfaceId oldSurface = comp.views().hot(shown)->surface;
        comp.focusView(active);
        QCOMPARE(comp.input().activeView(), active);
        const auto ask = [&] {
            xcb_send_event(xconn, 0, screen->root,
                           XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                           reinterpret_cast<const char*>(&message));
        };
        // Only the X11 events count here. The compositor reads nothing from the Wayland socket.
        const auto isViewable = [&] {
            auto* const reply =
                xcb_get_window_attributes_reply(xconn, xcb_get_window_attributes(xconn, window3), nullptr);
            const bool viewable = reply && reply->map_state == XCB_MAP_STATE_VIEWABLE;
            std::free(reply);
            xwMgr.wm().dispatchEvents();
            return viewable;
        };
        xcb_unmap_window(xconn, window3);
        xcb_map_window(xconn, window3);
        if (!asksAfterMap) {
            ask();
        }
        bool viewable = isViewable();
        // The X server can need some time under load.
        for (const QDeadlineTimer deadline(4000); !viewable && !deadline.hasExpired();) {
            QThread::msleep(1);
            viewable = isViewable();
        }
        QVERIFY(viewable);
        if (asksAfterMap) {
            ask();
            QVERIFY(isViewable());
        }
        QCOMPARE(comp.views().hot(shown)->surface, oldSurface);
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                drawSolidX11Window(xconn, window3, 400, 300, 0xFF884422u);
                const ViewHot* const vh = comp.views().hot(shown);
                return vh->mapped && vh->surface.isValid() && vh->surface != oldSurface;
            },
            4000));
        QCOMPARE(comp.input().activeView(), shown);
    }

    // The client asks for the focus and then for an icon. The later request counts, so the icon asks for no attention.
    // A client that maps its window again after that wants to see it.
    struct Request
    {
        xcb_atom_t type;
        std::array<std::uint32_t, 2> data;
        bool mapsAgain;
    };
    const xcb_atom_t changeState = internXAtom(comp, nullptr, xconn, "WM_CHANGE_STATE");
    const xcb_atom_t hidden = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_HIDDEN");
    const xcb_atom_t activeWindow = message.type;
    for (const Request& request :
         {Request{changeState, {XCB_ICCCM_WM_STATE_ICONIC, 0}, false}, Request{netWmState, {1, hidden}, false},
          Request{netWmState, {1, hidden}, true}, Request{changeState, {XCB_ICCCM_WM_STATE_ICONIC, 0}, true}}) {
        const std::vector<ViewId> before(comp.views().ids().begin(), comp.views().ids().end());
        const xcb_window_t window4 = create();
        message.window = window4;
        message.type = activeWindow;
        message.data.data32[0] = 1;
        message.data.data32[1] = 0;
        xcb_map_window(xconn, window4);
        xcb_send_event(xconn, 0, screen->root,
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       reinterpret_cast<const char*>(&message));
        message.type = request.type;
        message.data.data32[0] = request.data[0];
        message.data.data32[1] = request.data[1];
        xcb_send_event(xconn, 0, screen->root,
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       reinterpret_cast<const char*>(&message));
        if (request.mapsAgain) {
            xcb_map_window(xconn, window4);
        }
        xcb_flush(xconn);
        ViewId icon;
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                drawSolidX11Window(xconn, window4, 400, 300, 0xFF228844u);
                for (const ViewId id : comp.views().ids()) {
                    icon = std::find(before.begin(), before.end(), id) == before.end() ? id : icon;
                }
                return icon.isValid() && comp.views().hot(icon)->mapped;
            },
            4000));
        QCOMPARE(comp.views().hot(icon)->minimized, !request.mapsAgain);
        QVERIFY(!comp.views().hot(icon)->urgent);
        QCOMPARE(comp.input().activeView(), shown);
        xcb_destroy_window(xconn, window4);
        xcb_flush(xconn);
        QVERIFY(pumpUntil(
            comp, nullptr,
            [&]() {
                return comp.views().hot(icon) == nullptr;
            },
            4000));
    }
    xcb_destroy_window(xconn, window3);
    xcb_destroy_window(xconn, window1);
    xcb_destroy_window(xconn, window2);
    xcb_flush(xconn);
}

/// A window of 1 x 1 opens maximized. After the state it has the minimum size of its client.
void TestPhase10Xwayland::firstMapOfAMaximizedX11WindowKeepsItsMinimum()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-firstmax"));
    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 120;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    const xcb_atom_t netWmState = internXAtom(comp, nullptr, xconn, "_NET_WM_STATE");
    const std::array<xcb_atom_t, 2> atoms{internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_MAXIMIZED_HORZ"),
                                          internXAtom(comp, nullptr, xconn, "_NET_WM_STATE_MAXIMIZED_VERT")};
    const xcb_window_t window = xcb_generate_id(xconn);
    const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);
    xcb_size_hints_t hints{};
    xcb_icccm_size_hints_set_min_size(&hints, 400, 300);
    xcb_icccm_set_wm_normal_hints(xconn, window, &hints);
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, window, netWmState, XCB_ATOM_ATOM, 32, 2, atoms.data());
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, window, 400, 300, 0xFF228844u));
    ViewId view;
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            for (const ViewId id : comp.views().ids()) {
                view = comp.views().hot(id)->mapped && comp.isViewMaximized(id) ? id : view;
            }
            return view.isValid();
        },
        4000));
    QCOMPARE(comp.placeOfState(view).width, 400);
    QCOMPARE(comp.placeOfState(view).height, 300);
    QVERIFY(comp.setViewMaximized(view, false));
    QCOMPARE(comp.views().hot(view)->geometry.width, 400);
    QCOMPARE(comp.views().hot(view)->geometry.height, 300);
    xcb_destroy_window(xconn, window);
    xcb_flush(xconn);
}

void TestPhase10Xwayland::layoutRetargetAndCancelOfSyncWindows()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }

    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    Compositor comp;
    OutputSpec spec;
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-retarget"));

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.displayNumberStart = 85;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    ScopedXauthEnv xauth(xwMgr.authFilePath());

    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    QCOMPARE(xcb_connection_has_error(xconn), 0);
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    QVERIFY(screen != nullptr);

    const xcb_atom_t aWmProtocols = internXAtom(comp, nullptr, xconn, "WM_PROTOCOLS");
    const xcb_atom_t aSyncReq = internXAtom(comp, nullptr, xconn, "_NET_WM_SYNC_REQUEST");
    const xcb_atom_t aSyncCounter = internXAtom(comp, nullptr, xconn, "_NET_WM_SYNC_REQUEST_COUNTER");
    const xcb_sync_initialize_cookie_t sc = xcb_sync_initialize(xconn, 3, 1);
    xcb_sync_initialize_reply_t* sr = pollXcbReply<xcb_sync_initialize_reply_t>(comp, nullptr, xconn, sc.sequence);
    QVERIFY(sr != nullptr);
    std::free(sr);

    // Two windows that answer _NET_WM_SYNC_REQUEST only when the test says so.
    struct SyncWindow
    {
        xcb_window_t win = XCB_NONE;
        xcb_sync_counter_t counter = XCB_NONE;
        ViewId view;
        std::optional<xcb_sync_int64_t> request;
    };
    const auto createSyncWindow = [&](std::int16_t x) {
        SyncWindow w;
        w.counter = xcb_generate_id(xconn);
        xcb_sync_create_counter(xconn, w.counter, xcb_sync_int64_t{0, 0});
        w.win = xcb_generate_id(xconn);
        const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
        xcb_create_window(xconn, XCB_COPY_FROM_PARENT, w.win, screen->root, x, 0, 300, 200, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                          vals);
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, w.win, aWmProtocols, XCB_ATOM_ATOM, 32, 1, &aSyncReq);
        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, w.win, aSyncCounter, XCB_ATOM_CARDINAL, 32, 1, &w.counter);
        return w;
    };
    SyncWindow a = createSyncWindow(0);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, a.win, 300, 200, 0xFF228844u));
    SyncWindow b = createSyncWindow(400);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, b.win, 300, 200, 0xFF228844u));
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            int mapped = 0;
            for (const ViewId id : comp.views().ids()) {
                const ViewHot* const vh = comp.views().hot(id);
                mapped += (vh && vh->mapped) ? 1 : 0;
            }
            return mapped == 2;
        },
        4000));
    for (const ViewId id : comp.views().ids()) {
        (comp.views().hot(id)->geometry.x < 200 ? a : b).view = id;
    }
    QVERIFY(a.view.isValid() && b.view.isValid() && a.view != b.view);

    std::vector<RectI> configuresOfA; // Every ConfigureNotify (real and synthetic) that A got.
    std::vector<RectI> configuresOfB;
    const auto readSyncRequests = [&]() {
        while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
            if ((ev->response_type & ~0x80u) == XCB_CLIENT_MESSAGE) {
                const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
                if (cm->type == aWmProtocols && cm->data.data32[0] == aSyncReq) {
                    const xcb_sync_int64_t value{static_cast<std::int32_t>(cm->data.data32[3]), cm->data.data32[2]};
                    (cm->window == a.win ? a : b).request = value;
                }
            } else if ((ev->response_type & ~0x80u) == XCB_CONFIGURE_NOTIFY) {
                const auto* cn = reinterpret_cast<const xcb_configure_notify_event_t*>(ev);
                if (cn->window == a.win) {
                    configuresOfA.push_back(RectI{cn->x, cn->y, cn->width, cn->height});
                } else if (cn->window == b.win) {
                    configuresOfB.push_back(RectI{cn->x, cn->y, cn->width, cn->height});
                }
            }
            std::free(ev);
        }
    };
    const auto entryOf = [&](ViewId view) -> const LayoutTransactionEntry* {
        return comp.layoutTransactions().entryFor(view);
    };
    // The client acks, then draws: the layout holds the commit that follows the ack.
    const auto ack = [&](SyncWindow& w, std::uint16_t width, std::uint16_t height) {
        xcb_sync_set_counter(xconn, w.counter, *w.request);
        xcb_flush(xconn);
        (void)pumpUntil(
            comp, nullptr,
            [&]() {
                const LayoutTransactionEntry* const e = entryOf(w.view);
                return !e || e->xwaylandSyncAcked;
            },
            1000);
        drawSolidX11Window(xconn, w.win, width, height, 0xFF228844u);
    };

    // A acks a long layout and its commit is held. B does not ack, so the layout stays open.
    std::uint32_t frameMs = 1000;
    const std::uint64_t timeoutNs = 5'000'000'000ULL;
    const std::uint64_t beganNs = comp.currentMonotonicNs();
    const LayoutTransactionTarget first[2] = {{a.view, RectI{0, 0, 400, 300}, false},
                                              {b.view, RectI{400, 0, 400, 300}, false}};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(first, 2), timeoutNs) != 0);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return a.request.has_value() && b.request.has_value();
        },
        3000));
    ack(a, 400, 300);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            // Xwayland commits a new frame after a frame callback.
            comp.tickFrame(frameMs += 16);
            const LayoutTransactionEntry* const e = entryOf(a.view);
            return e && e->xwaylandSyncAcked && e->lockedCommit.isValid();
        },
        3000));
    const CommitId heldCommit = entryOf(a.view)->lockedCommit;
    const std::uint64_t ackedSerial = entryOf(a.view)->xwaylandSyncSerial;
    QVERIFY(comp.commitQueues().lockCount(heldCommit) >= 1);
    QCOMPARE(comp.views().hot(a.view)->geometry, (RectI{0, 0, 300, 200}));

    // A new target near the end of the timeout releases the held commit, sends a new sync request,
    // crops the old size and gives the client the full timeout again.
    const std::uint64_t lateNs = beganNs + timeoutNs - 10'000'000ULL;
    QVERIFY(comp.layoutTransactions().retarget(comp, a.view, RectI{0, 0, 420, 310}, lateNs));
    const LayoutTransactionEntry* const retargeted = entryOf(a.view);
    QVERIFY(retargeted != nullptr);
    QVERIFY(!retargeted->lockedCommit.isValid());
    QVERIFY(!retargeted->xwaylandSyncAcked);
    QVERIFY(!retargeted->committed);
    QVERIFY(retargeted->xwaylandSyncSerial > ackedSerial);
    QCOMPARE(retargeted->targetGeometry, (RectI{0, 0, 420, 310}));
    QCOMPARE(comp.commitQueues().lockCount(heldCommit), std::uint32_t{0});
    QVERIFY(comp.views().hot(a.view)->croppedLateClient);
    QVERIFY(!comp.layoutTransactions().tryComplete(comp, beganNs + timeoutNs + 40'000'000ULL));
    QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{0});
    // The released commit shows the old size cropped to the old geometry.
    a.request.reset();
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return a.request.has_value();
        },
        3000));
    QVERIFY(comp.views().hot(a.view)->croppedLateClient);
    QCOMPARE(comp.views().hot(a.view)->geometry, (RectI{0, 0, 300, 200}));

    // B has not acked when it gets a new target. Its late ack of the old request raises no sync
    // alarm, so nothing holds the commit at the old size: the crop keeps it inside the view.
    const xcb_sync_int64_t oldRequestB = *b.request;
    b.request.reset();
    QVERIFY(!entryOf(b.view)->xwaylandSyncAcked);
    QVERIFY(comp.layoutTransactions().retarget(comp, b.view, RectI{400, 0, 420, 310}, comp.currentMonotonicNs()));
    QVERIFY(comp.views().hot(b.view)->croppedLateClient);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return b.request.has_value();
        },
        3000));
    xcb_sync_set_counter(xconn, b.counter, oldRequestB);
    xcb_flush(xconn);
    drawSolidX11Window(xconn, b.win, 400, 300, 0xFF228844u);
    // The X window has the new size already, so Xwayland commits a buffer of that size. The
    // commit at the size of the first layout can come before or after the retarget, so the wait
    // is for the new size, which no ack holds.
    const SurfaceId surfaceB = comp.views().hot(b.view)->surface;
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            const SurfaceHot* const sh = comp.surfaces().hot(surfaceB);
            return sh && sh->committed.surfaceWidth == 420 && sh->committed.surfaceHeight == 310;
        },
        3000));
    QVERIFY(comp.views().hot(b.view)->croppedLateClient);
    QCOMPARE(comp.views().hot(b.view)->geometry, (RectI{400, 0, 300, 200}));

    ack(a, 420, 310);
    ack(b, 420, 310);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.layoutTransactions().hasActiveTransaction();
        },
        3000));
    QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{0});
    QCOMPARE(comp.views().hot(a.view)->geometry, (RectI{0, 0, 420, 310}));
    QVERIFY(!comp.views().hot(a.view)->croppedLateClient);
    QCOMPARE(comp.views().hot(b.view)->geometry, (RectI{400, 0, 420, 310}));
    QVERIFY(!comp.views().hot(b.view)->croppedLateClient);

    // A layout that leaves A out ends the layout that A has not acked. A takes its target at once,
    // and the late ack of the old request completes nothing.
    // A layout that A is part of again cancels its first layout without a configure at A's
    // geometry: the new target is A's next size.
    a.request.reset();
    b.request.reset();
    const LayoutTransactionTarget firstA{a.view, RectI{0, 0, 360, 270}, false};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&firstA, 1), timeoutNs) != 0);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return a.request.has_value();
        },
        3000));
    a.request.reset();
    configuresOfA.clear();
    const LayoutTransactionTarget onlyA{a.view, RectI{10, 20, 340, 250}, false};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&onlyA, 1), timeoutNs) != 0);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return a.request.has_value()
                && std::count(configuresOfA.cbegin(), configuresOfA.cend(), RectI{10, 20, 340, 250}) >= 2;
        },
        3000));
    QCOMPARE(std::count(configuresOfA.cbegin(), configuresOfA.cend(), RectI{0, 0, 420, 310}), std::ptrdiff_t{0});

    // A new target for A crops it. When a layout without A replaces this one, A takes its target
    // now, and the crop lasts until the client draws that size.
    QVERIFY(comp.layoutTransactions().retarget(comp, a.view, RectI{10, 20, 360, 260}, comp.currentMonotonicNs()));
    QVERIFY(comp.views().hot(a.view)->croppedLateClient);
    const LayoutTransactionTarget onlyB{b.view, RectI{400, 0, 380, 280}, false};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&onlyB, 1), timeoutNs) != 0);
    QVERIFY(entryOf(a.view) == nullptr);
    QCOMPARE(comp.views().hot(a.view)->pendingGeometry, comp.views().hot(a.view)->geometry);
    QVERIFY(comp.views().hot(a.view)->croppedLateClient);
    // The X window took that target already, so both agree.
    const auto xGeometryOf = [&](xcb_window_t win) {
        const xcb_get_geometry_cookie_t gc = xcb_get_geometry(xconn, win);
        xcb_get_geometry_reply_t* const reply =
            pollXcbReply<xcb_get_geometry_reply_t>(comp, nullptr, xconn, gc.sequence);
        RectI rect;
        if (reply) {
            rect = RectI{reply->x, reply->y, reply->width, reply->height};
            std::free(reply);
        }
        return rect;
    };
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xGeometryOf(a.win) == comp.views().hot(a.view)->geometry;
        },
        2000));
    QCOMPARE(xGeometryOf(a.win), (RectI{10, 20, 360, 260}));
    QCOMPARE(comp.views().hot(a.view)->geometry, (RectI{10, 20, 360, 260}));
    ack(a, 360, 260);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            return !comp.views().hot(a.view)->croppedLateClient;
        },
        3000));
    QCOMPARE(comp.views().hot(a.view)->geometry, (RectI{10, 20, 360, 260}));
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return b.request.has_value();
        },
        3000));
    QVERIFY(!pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.layoutTransactions().hasActiveTransaction();
        },
        300));

    // A maps again with a larger minimum. Only the X server's report of the map configure gives
    // the view that size.
    xcb_unmap_window(xconn, a.win);
    xcb_flush(xconn);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.views().hot(a.view)->mapped;
        },
        3000));
    xcb_size_hints_t sh{};
    xcb_icccm_size_hints_set_min_size(&sh, 450, 330);
    xcb_icccm_set_wm_normal_hints(xconn, a.win, &sh);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, a.win, 450, 330, 0xFF228844u));
    QVERIFY2(pumpUntil(
                 comp, nullptr,
                 [&]() {
                     const ViewHot* const vh = comp.views().hot(a.view);
                     return vh->mapped && vh->geometry.width == 450 && vh->geometry.height == 330;
                 },
                 3000),
             qPrintable(QStringLiteral("%1x%2")
                            .arg(comp.views().hot(a.view)->geometry.width)
                            .arg(comp.views().hot(a.view)->geometry.height)));

    ack(b, 380, 280);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return !comp.layoutTransactions().hasActiveTransaction();
        },
        3000));
    QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{0});

    // The cancel of a step of a resize releases B's held commit before the queue draws it. The crop
    // holds while that commit is larger than B.
    const RectI geomA = comp.views().hot(a.view)->geometry;
    const RectI geomB = comp.views().hot(b.view)->geometry;
    // B commits now, so Xwayland waits for the next frame callback. The X resize and B's drawing
    // after its ack then come in one commit, which the layout holds while B shows its old size.
    comp.tickFrame(frameMs += 16);
    drawSolidX11Window(xconn, b.win, static_cast<std::uint16_t>(geomB.width), static_cast<std::uint16_t>(geomB.height),
                       0xFF228844u);
    (void)pumpUntil(
        comp, nullptr,
        [&]() {
            return false;
        },
        150);
    a.request.reset();
    b.request.reset();
    const LayoutTransactionTarget both[2] = {
        {a.view, RectI{geomA.x, geomA.y, geomA.width + 10, geomA.height + 10}, true},
        {b.view, RectI{geomB.x, geomB.y, 450, 330}, true}};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(both, 2), timeoutNs) != 0);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return a.request.has_value() && b.request.has_value();
        },
        3000));
    ack(b, 450, 330);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            const LayoutTransactionEntry* const e = entryOf(b.view);
            return e && e->xwaylandSyncAcked && e->lockedCommit.isValid();
        },
        3000));
    QCOMPARE(comp.surfaces().hot(surfaceB)->committed.surfaceWidth, geomB.width);
    a.request.reset();
    const LayoutTransactionTarget aAgain{a.view, RectI{geomA.x, geomA.y, geomA.width + 20, geomA.height + 20}, true};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&aAgain, 1), timeoutNs) != 0);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            const SurfaceHot* const sh = comp.surfaces().hot(surfaceB);
            return sh && sh->committed.surfaceWidth == 450 && sh->committed.surfaceHeight == 330
                && comp.commitQueues().pendingCount(surfaceB) == 0;
        },
        3000));
    QVERIFY(comp.views().hot(b.view)->croppedLateClient);
    QCOMPARE(comp.views().hot(b.view)->geometry, geomB);

    // A target that beginTransaction() skips sends its view nothing, so the cancel of the resize
    // step gives that view its geometry again.
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return a.request.has_value();
        },
        3000));
    QVERIFY(comp.layoutTransactions().retarget(
        comp, a.view, RectI{geomA.x, geomA.y, geomA.width + 30, geomA.height + 30}, comp.currentMonotonicNs()));
    QVERIFY(comp.views().hot(a.view)->croppedLateClient);
    b.request.reset();
    const LayoutTransactionTarget emptyA[2] = {{a.view, RectI{0, 0, 0, 0}, false}, {b.view, geomB, false}};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(emptyA, 2), timeoutNs) != 0);
    QVERIFY(entryOf(a.view) == nullptr);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xGeometryOf(a.win) == geomA;
        },
        2000));
    // Xwayland commits the X window's new size, and that commit fits A, so the crop ends.
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            return !comp.views().hot(a.view)->croppedLateClient;
        },
        3000));
    QCOMPARE(comp.views().hot(a.view)->geometry, geomA);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return b.request.has_value();
        },
        3000));
    ack(b, static_cast<std::uint16_t>(geomB.width), static_cast<std::uint16_t>(geomB.height));
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            return !comp.layoutTransactions().hasActiveTransaction() && !comp.views().hot(b.view)->croppedLateClient;
        },
        3000));
    QCOMPARE(comp.views().hot(b.view)->geometry, geomB);

    // The release of a resize grab sends only its final size. The cancel of the motion's layout
    // sends no configure at the start geometry first.
    comp.injectPointerMotionAbsolute(frameMs += 16, geomB.x + geomB.width - 5, geomB.y + geomB.height - 5);
    constexpr std::uint32_t kBottomRightEdges = 2 | 8; // XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM | _RIGHT
    QVERIFY(comp.beginInteractiveResize(b.view, kBottomRightEdges));
    b.request.reset();
    comp.injectPointerMotionAbsolute(frameMs += 16, geomB.x + geomB.width + 25, geomB.y + geomB.height + 15);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return b.request.has_value();
        },
        3000));
    QVERIFY(entryOf(b.view) != nullptr);
    comp.injectPointerMotionAbsolute(frameMs += 16, geomB.x + geomB.width + 55, geomB.y + geomB.height + 35);
    readSyncRequests();
    configuresOfB.clear();
    comp.endInteractiveGrab(/*cancelled=*/false);
    const RectI finalB = comp.views().hot(b.view)->geometry;
    QVERIFY(finalB != geomB);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return std::count(configuresOfB.cbegin(), configuresOfB.cend(), finalB) >= 2;
        },
        3000));
    QCOMPARE(std::count(configuresOfB.cbegin(), configuresOfB.cend(), geomB), std::ptrdiff_t{0});

    // The client can draw the size of a resize before the compositor reads its ack. No commit
    // follows the release then, so the release ends the crop that the cancel set.
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            readSyncRequests();
            return !comp.views().hot(b.view)->croppedLateClient && comp.commitQueues().pendingCount(surfaceB) == 0;
        },
        3000));
    const RectI startB = comp.views().hot(b.view)->geometry;
    comp.injectPointerMotionAbsolute(frameMs += 16, startB.x + startB.width - 5, startB.y + startB.height - 5);
    QVERIFY(comp.beginInteractiveResize(b.view, kBottomRightEdges));
    b.request.reset();
    comp.injectPointerMotionAbsolute(frameMs += 16, startB.x + startB.width + 35, startB.y + startB.height + 25);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return b.request.has_value();
        },
        3000));
    QVERIFY(entryOf(b.view) != nullptr);
    const RectI grownB = entryOf(b.view)->targetGeometry;
    QVERIFY(grownB.width > startB.width);
    drawSolidX11Window(xconn, b.win, static_cast<std::uint16_t>(grownB.width),
                       static_cast<std::uint16_t>(grownB.height), 0xFF228844u);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            readSyncRequests();
            const SurfaceHot* const sh = comp.surfaces().hot(surfaceB);
            return sh && sh->committed.surfaceWidth == grownB.width && sh->committed.surfaceHeight == grownB.height;
        },
        3000));
    comp.endInteractiveGrab(/*cancelled=*/false);
    QCOMPARE(comp.views().hot(b.view)->geometry, grownB);
    QVERIFY(!comp.views().hot(b.view)->croppedLateClient);
    (void)pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return false;
        },
        200);
    QVERIFY(!comp.views().hot(b.view)->croppedLateClient);

    // When the client drew a larger size than the release keeps, the crop stays, and it clips to
    // the final geometry, not to the geometry before the release.
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            readSyncRequests();
            return comp.commitQueues().pendingCount(surfaceB) == 0;
        },
        3000));
    const RectI beforeShrink = comp.views().hot(b.view)->geometry;
    comp.injectPointerMotionAbsolute(frameMs += 16, beforeShrink.x + beforeShrink.width - 5,
                                     beforeShrink.y + beforeShrink.height - 5);
    QVERIFY(comp.beginInteractiveResize(b.view, kBottomRightEdges));
    b.request.reset();
    comp.injectPointerMotionAbsolute(frameMs += 16, beforeShrink.x + beforeShrink.width + 65,
                                     beforeShrink.y + beforeShrink.height + 45);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return b.request.has_value();
        },
        3000));
    QVERIFY(entryOf(b.view) != nullptr);
    const RectI largestB = entryOf(b.view)->targetGeometry;
    drawSolidX11Window(xconn, b.win, static_cast<std::uint16_t>(largestB.width),
                       static_cast<std::uint16_t>(largestB.height), 0xFF228844u);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            readSyncRequests();
            const SurfaceHot* const sh = comp.surfaces().hot(surfaceB);
            return sh && sh->committed.surfaceWidth == largestB.width;
        },
        3000));
    b.request.reset();
    comp.injectPointerMotionAbsolute(frameMs += 16, beforeShrink.x + beforeShrink.width + 30,
                                     beforeShrink.y + beforeShrink.height + 20);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return b.request.has_value();
        },
        3000));
    comp.endInteractiveGrab(/*cancelled=*/false);
    const RectI shrunkB = comp.views().hot(b.view)->geometry;
    QVERIFY(shrunkB.width > beforeShrink.width && shrunkB.width < largestB.width);
    QVERIFY(comp.views().hot(b.view)->croppedLateClient);
    const NodeId clipNode = comp.surfaces().hot(surfaceB)->containerNode;
    QCOMPARE(comp.scene().hot(clipNode)->localGeometry.width, shrunkB.width);
    QCOMPARE(comp.scene().hot(clipNode)->localGeometry.height, shrunkB.height);

    // The last target of a view counts, as in beginTransaction(). An empty last target sends the
    // view nothing, so the cancel of the resize step gives it its geometry again.
    b.request.reset();
    const LayoutTransactionTarget growB{b.view, RectI{shrunkB.x, shrunkB.y, shrunkB.width + 20, shrunkB.height + 20},
                                        true};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&growB, 1), timeoutNs) != 0);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return b.request.has_value();
        },
        3000));
    const LayoutTransactionTarget validThenEmpty[2] = {
        {b.view, RectI{shrunkB.x, shrunkB.y, shrunkB.width + 40, shrunkB.height + 40}, false},
        {b.view, RectI{0, 0, 0, 0}, false}};
    QCOMPARE(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(validThenEmpty, 2), timeoutNs),
             std::uint64_t{0});
    QVERIFY(!comp.layoutTransactions().hasActiveTransaction());
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xGeometryOf(b.win) == shrunkB;
        },
        2000));

    // A view that leaves an open layout (the engine floats it) releases the commit that the
    // layout held. That commit shows the layout's target, which can be larger than the rect the
    // view gets now, so the view crops its content to that rect until a commit fits.
    const SurfaceId surfaceA = comp.views().hot(a.view)->surface;
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            readSyncRequests();
            return comp.commitQueues().pendingCount(surfaceA) == 0;
        },
        3000));
    const RectI beforeRelease = comp.views().hot(a.view)->geometry;
    const RectI largeTarget{beforeRelease.x, beforeRelease.y, beforeRelease.width + 120, beforeRelease.height + 90};
    a.request.reset();
    b.request.reset();
    const LayoutTransactionTarget releaseTargets[2] = {
        {a.view, largeTarget, false},
        {b.view, RectI{shrunkB.x, shrunkB.y, shrunkB.width + 10, shrunkB.height + 10}, false}};
    QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(releaseTargets, 2), timeoutNs) != 0);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            readSyncRequests();
            return a.request.has_value();
        },
        3000));
    ack(a, static_cast<std::uint16_t>(largeTarget.width), static_cast<std::uint16_t>(largeTarget.height));
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            const LayoutTransactionEntry* const e = entryOf(a.view);
            return e && e->lockedCommit.isValid();
        },
        3000));
    const RectI floatRect{beforeRelease.x, beforeRelease.y, beforeRelease.width + 40, beforeRelease.height + 30};
    (void)comp.releaseViewFromLayoutTransaction(a.view, floatRect);
    QVERIFY(entryOf(a.view) == nullptr);
    QCOMPARE(comp.views().hot(a.view)->geometry, floatRect);
    QVERIFY(comp.views().hot(a.view)->croppedLateClient);
    const NodeId clipNodeA = comp.surfaces().hot(surfaceA)->containerNode;
    QCOMPARE(comp.scene().hot(clipNodeA)->localGeometry.width, floatRect.width);
    QCOMPARE(comp.scene().hot(clipNodeA)->localGeometry.height, floatRect.height);
    // The client draws the size it got, and that commit ends the crop.
    drawSolidX11Window(xconn, a.win, static_cast<std::uint16_t>(floatRect.width),
                       static_cast<std::uint16_t>(floatRect.height), 0xFF228844u);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            comp.tickFrame(frameMs += 16);
            readSyncRequests();
            return !comp.views().hot(a.view)->croppedLateClient;
        },
        3000));

    xcb_sync_destroy_counter(xconn, a.counter);
    xcb_sync_destroy_counter(xconn, b.counter);
}

// The X server reports each configure in a ConfigureNotify that the window manager reads later.
// A scale change between the two must not convert the old X11 pixels with the new scale. A
// configuration that changes an output scale and the scale mode gives XWayland one scale.
void TestPhase10Xwayland::configureEchoesAndScaleModeAtAnOutputChange()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }

    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    OutputSpec lowDpi;
    lowDpi.name = "DP-1";
    lowDpi.width = 1280;
    lowDpi.height = 720;
    lowDpi.scale = 1.0;
    lowDpi.x = 0;
    lowDpi.y = 0;
    lowDpi.hasExplicitPosition = true;
    OutputSpec hiDpi;
    hiDpi.name = "DP-2";
    hiDpi.width = 3840;
    hiDpi.height = 2160;
    hiDpi.scale = 2.0;
    hiDpi.x = 1280;
    hiDpi.y = 0;
    hiDpi.hasExplicitPosition = true;
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{lowDpi, hiDpi}), "phosphor-p10-echo"));

    // Records every geometry of one view and every minimum width of another, as placement hears
    // of them.
    struct Spy
    {
        Compositor* comp = nullptr;
        ViewId geometryView;
        std::vector<RectI> geometries;
        ViewId hintsView;
        std::vector<std::int32_t> minWidths;
    } spy;
    spy.comp = &comp;
    comp.setPlacementObserver(PlacementObserver{
        .userData = &spy,
        .onViewGeometryChanged =
            [](void* d, ViewId id, const RectI& geometry) {
                auto* const self = static_cast<Spy*>(d);
                if (id == self->geometryView) {
                    self->geometries.push_back(geometry);
                }
            },
        .onViewSizeHintsChanged =
            [](void* d, ViewId id) {
                auto* const self = static_cast<Spy*>(d);
                if (id == self->hintsView) {
                    self->minWidths.push_back(self->comp->effectiveViewSizeHints(id).minWidth);
                }
            },
    });

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 90;
    QVERIFY(xwMgr.start(comp, opts));
    auto cleanup = qScopeGuard([&]() {
        comp.setPlacementObserver(PlacementObserver{});
        xwMgr.stop();
        comp.shutdown();
    });
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    QCOMPARE(xwMgr.effectiveScale(), 2.0);
    ScopedXauthEnv xauth(xwMgr.authFilePath());

    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    QCOMPARE(xcb_connection_has_error(xconn), 0);
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    QVERIFY(screen != nullptr);

    struct Notify
    {
        xcb_window_t window;
        bool synthetic;
        std::uint16_t borderWidth;
    };
    std::vector<Notify> notifies;
    const auto readEvents = [&]() {
        while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
            if ((ev->response_type & ~0x80u) == XCB_CONFIGURE_NOTIFY) {
                const auto* cn = reinterpret_cast<const xcb_configure_notify_event_t*>(ev);
                notifies.push_back(Notify{cn->window, (ev->response_type & 0x80u) != 0, cn->border_width});
            }
            std::free(ev);
        }
    };
    const auto settle = [&]() {
        (void)pumpUntil(
            comp, nullptr,
            [&]() {
                readEvents();
                return false;
            },
            300);
    };
    const auto createWindow = [&](std::int16_t x, std::int16_t y, std::uint16_t border) {
        const xcb_window_t win = xcb_generate_id(xconn);
        const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
        xcb_create_window(xconn, XCB_COPY_FROM_PARENT, win, screen->root, x, y, 600, 400, border,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK,
                          vals);
        return win;
    };
    const auto viewOf = [&](std::size_t mappedCount) {
        (void)pumpUntil(
            comp, nullptr,
            [&]() {
                std::size_t mapped = 0;
                for (const ViewId id : comp.views().ids()) {
                    const ViewHot* const vh = comp.views().hot(id);
                    mapped += (vh && vh->mapped) ? 1 : 0;
                }
                return mapped == mappedCount;
            },
            4000);
        return comp.views().ids().back();
    };

    // A window without _NET_WM_SYNC_REQUEST, maximized on the scale-2 output.
    const xcb_window_t maximizedWin = createWindow(2800, 100, 0);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, maximizedWin, 600, 400, 0xFF228844u));
    const ViewId maximized = viewOf(1);
    QVERIFY(comp.views().hot(maximized)->mapped);
    QVERIFY(comp.setViewGeometry(maximized, RectI{1400, 100, 300, 200}, /*interactive=*/false,
                                 /*forceConfigure=*/true));
    QVERIFY(comp.setViewMaximized(maximized, true));
    settle();

    // A window with a 5 px X border and a 60 px minimum width.
    const xcb_window_t borderWin = createWindow(100, 100, 5);
    xcb_size_hints_t sh{};
    xcb_icccm_size_hints_set_min_size(&sh, 60, 60);
    xcb_icccm_set_wm_normal_hints(xconn, borderWin, &sh);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, borderWin, 600, 400, 0xFF884422u));
    const ViewId bordered = viewOf(2);
    QVERIFY(bordered != maximized && comp.views().hot(bordered)->mapped);
    QCOMPARE(comp.effectiveViewSizeHints(bordered).minWidth, 30);

    // The window manager sets the border to 0, so the synthetic ConfigureNotify (ICCCM 4.1.5)
    // and the X server agree.
    const xcb_get_geometry_cookie_t gc = xcb_get_geometry(xconn, borderWin);
    xcb_get_geometry_reply_t* const geometry =
        pollXcbReply<xcb_get_geometry_reply_t>(comp, nullptr, xconn, gc.sequence);
    QVERIFY(geometry != nullptr);
    const std::uint16_t serverBorder = geometry->border_width;
    std::free(geometry);
    QCOMPARE(serverBorder, std::uint16_t{0});
    notifies.clear();
    QVERIFY(comp.setViewGeometry(bordered, RectI{60, 60, 200, 150}, /*interactive=*/false, /*forceConfigure=*/true));
    settle();
    bool sawSynthetic = false;
    bool sawReal = false;
    for (const Notify& n : notifies) {
        if (n.window != borderWin) {
            continue;
        }
        (n.synthetic ? sawSynthetic : sawReal) = true;
        QCOMPARE(n.borderWidth, std::uint16_t{0});
    }
    QVERIFY(sawSynthetic && sawReal);

    // The output turns scale 3. The maximized window is fit to the smaller logical output at
    // scale 2 first, then sent its size at scale 3. Every geometry it takes stays on its output.
    const OutputId hiDpiOutput = comp.outputByName("DP-2");
    QVERIFY(hiDpiOutput.isValid());
    spy.geometryView = maximized;
    spy.geometries.clear();
    QVERIFY(comp.setOutputScale(hiDpiOutput, 3.0));
    QCOMPARE(xwMgr.effectiveScale(), 3.0);
    settle();
    const RectI hiDpiArea = comp.outputs().hot(hiDpiOutput)->logicalGeometry;
    QVERIFY(!spy.geometries.empty());
    for (const RectI& r : spy.geometries) {
        QVERIFY2(r.x >= hiDpiArea.x && r.x + r.width <= hiDpiArea.x + hiDpiArea.width,
                 qPrintable(QStringLiteral("%1,%2 %3x%4").arg(r.x).arg(r.y).arg(r.width).arg(r.height)));
    }
    QCOMPARE(comp.views().hot(maximized)->geometry, spy.geometries.back());

    // One configuration turns the output to scale 2 and the scale mode to the compositor scale.
    // XWayland goes from scale 3 to scale 1 at once. Scale 2 (an app scale with the new output
    // scale) would give the window a 30 px minimum on the way.
    QTemporaryDir cfgDir;
    QVERIFY(cfgDir.isValid());
    const QString cfgPath = cfgDir.filePath(QStringLiteral("config.json"));
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(R"({
            "outputs": [{"name": "DP-2", "scale": 2.0, "x": 1280, "y": 0}],
            "xwayland": {"scaleMode": "compositor"}
        })");
    }
    PhosphorConfigManager cfg(cfgPath);
    QVERIFY(cfg.reload());
    spy.hintsView = bordered;
    spy.minWidths.clear();
    cfg.applyTo(comp, &xwMgr);
    QCOMPARE(xwMgr.effectiveScale(), 1.0);
    QCOMPARE(spy.minWidths, (std::vector<std::int32_t>{60}));

    // And back: the output turns scale 3 and the mode the app scale. Scale 2 (the app scale with
    // the old output scale) would give a 30 px minimum on the way.
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"({
            "outputs": [{"name": "DP-2", "scale": 3.0, "x": 1280, "y": 0}],
            "xwayland": {"scaleMode": "app"}
        })");
    }
    QVERIFY(cfg.reload());
    spy.minWidths.clear();
    cfg.applyTo(comp, &xwMgr);
    QCOMPARE(xwMgr.effectiveScale(), 3.0);
    QCOMPARE(spy.minWidths, (std::vector<std::int32_t>{20}));

    xcb_destroy_window(xconn, borderWin);
    xcb_destroy_window(xconn, maximizedWin);
    xcb_flush(xconn);
}

void TestPhase10Xwayland::clipboardAndPrimaryBridgeWithIncrBothDirections()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }

    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    Compositor comp;
    OutputSpec spec;
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-clip"));

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.displayNumberStart = 60;
    opts.incrChunkThresholdBytes = 2048; // Low threshold so 10 KiB tests full INCR chunking
    QVERIFY(xwMgr.start(comp, opts));

    wl_display* wlDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(wlDisp != nullptr);
    Phase10WlClient wlC;
    wl_registry* reg = wl_display_get_registry(wlDisp);
    wl_registry_add_listener(reg, &kRegistryListener, &wlC);

    auto cleanup = qScopeGuard([&]() {
        destroyWlClient(wlC);
        wl_registry_destroy(reg);
        wl_display_disconnect(wlDisp);
        xwMgr.stop();
        comp.shutdown();
    });

    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            return xwMgr.isReady() && wlC.dataMgr && wlC.primaryMgr && wlC.seat;
        },
        5000));

    wlC.dataDev = wl_data_device_manager_get_data_device(wlC.dataMgr, wlC.seat);
    wl_data_device_add_listener(wlC.dataDev, &kDataDeviceListener, &wlC);
    wlC.primaryDev = zwp_primary_selection_device_manager_v1_get_device(wlC.primaryMgr, wlC.seat);
    zwp_primary_selection_device_v1_add_listener(wlC.primaryDev, &kPrimaryDeviceListener, &wlC);

    // Map a Wayland toplevel so the Wayland client has keyboard focus for selections.
    wl_surface* wlSurf = wl_compositor_create_surface(wlC.compositor);
    xdg_surface* xSurf = xdg_wm_base_get_xdg_surface(wlC.xdgWmBase, wlSurf);
    xdg_surface_add_listener(xSurf, &kXdgSurfaceListener, &wlC);
    xdg_toplevel* xTop = xdg_surface_get_toplevel(xSurf);
    xdg_toplevel_add_listener(xTop, &kXdgToplevelListener, &wlC);
    wl_buffer* shmBuf = nullptr;
    auto wlSurfGuard = qScopeGuard([&]() {
        xdg_toplevel_destroy(xTop);
        xdg_surface_destroy(xSurf);
        if (shmBuf) {
            wl_buffer_destroy(shmBuf);
        }
        wl_surface_destroy(wlSurf);
    });
    wl_surface_commit(wlSurf);
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            return wlC.xdgConfigureCount > 0;
        },
        2000));
    shmBuf = createShmBuffer(wlC.shm, 300, 200);
    QVERIFY(shmBuf != nullptr);
    wl_surface_attach(wlSurf, shmBuf, 0, 0);
    wl_surface_commit(wlSurf);
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            if (comp.views().ids().empty()) {
                return false;
            }
            const ViewHot* vh = comp.views().hot(comp.views().ids().front());
            return vh && vh->mapped;
        },
        2000));
    comp.focusView(comp.views().ids().front());
    for (int i = 0; i < 4; ++i) {
        pumpOnce(comp, wlDisp, 2);
    }

    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, wlDisp, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    QCOMPARE(xcb_connection_has_error(xconn), 0);
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    QVERIFY(screen != nullptr);

    const xcb_atom_t aClipboard = internXAtom(comp, wlDisp, xconn, "CLIPBOARD");
    const xcb_atom_t aPrimary = internXAtom(comp, wlDisp, xconn, "PRIMARY");
    const xcb_atom_t aUtf8 = internXAtom(comp, wlDisp, xconn, "UTF8_STRING");
    const xcb_atom_t aTargets = internXAtom(comp, wlDisp, xconn, "TARGETS");
    const xcb_atom_t aIncr = internXAtom(comp, wlDisp, xconn, "INCR");
    const xcb_atom_t aDestProp = internXAtom(comp, wlDisp, xconn, "_TEST_CLIP_DEST");

    const xcb_window_t xwin = xcb_generate_id(xconn);
    const std::uint32_t evMask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, xwin, screen->root, 0, 0, 10, 10, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
                      XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &evMask);
    xcb_flush(xconn);

    // 1. Wayland -> X11 large INCR clipboard (10 KiB).
    std::string largeWlData;
    largeWlData.reserve(10240);
    for (int i = 0; i < 1024; ++i) {
        largeWlData += "0123456789";
    }
    wlC.outgoingPayload = largeWlData;
    wl_data_source* wlSrc = wl_data_device_manager_create_data_source(wlC.dataMgr);
    auto wlSrcGuard = qScopeGuard([&]() {
        wl_data_source_destroy(wlSrc);
    });
    wl_data_source_add_listener(wlSrc, &kDataSourceListener, &wlC);
    wl_data_source_offer(wlSrc, "text/plain;charset=utf-8");
    wl_data_device_set_selection(wlC.dataDev, wlSrc, 1);
    for (int i = 0; i < 8; ++i) {
        pumpOnce(comp, wlDisp, 5);
    }

    xcb_convert_selection(xconn, xwin, aClipboard, aUtf8, aDestProp, XCB_CURRENT_TIME);
    xcb_flush(xconn);

    std::string receivedInX11;
    bool x11IncrMode = false;
    bool x11Done = false;
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
                const std::uint8_t t = ev->response_type & ~0x80u;
                if (t == XCB_SELECTION_NOTIFY) {
                    const auto* sn = reinterpret_cast<const xcb_selection_notify_event_t*>(ev);
                    if (sn->property == aDestProp) {
                        const xcb_get_property_cookie_t c =
                            xcb_get_property(xconn, 1, xwin, aDestProp, XCB_GET_PROPERTY_TYPE_ANY, 0, 0x1FFFFFFFu);
                        xcb_get_property_reply_t* r =
                            pollXcbReply<xcb_get_property_reply_t>(comp, wlDisp, xconn, c.sequence);
                        if (r) {
                            if (r->type == aIncr) {
                                x11IncrMode = true;
                            } else {
                                const int len = xcb_get_property_value_length(r);
                                if (len > 0) {
                                    receivedInX11.append(static_cast<const char*>(xcb_get_property_value(r)),
                                                         static_cast<std::size_t>(len));
                                }
                                x11Done = true;
                            }
                            std::free(r);
                            xcb_flush(xconn);
                        }
                    }
                } else if (t == XCB_PROPERTY_NOTIFY && x11IncrMode) {
                    const auto* pn = reinterpret_cast<const xcb_property_notify_event_t*>(ev);
                    if (pn->window == xwin && pn->atom == aDestProp && pn->state == XCB_PROPERTY_NEW_VALUE) {
                        const xcb_get_property_cookie_t c =
                            xcb_get_property(xconn, 1, xwin, aDestProp, XCB_GET_PROPERTY_TYPE_ANY, 0, 0x1FFFFFFFu);
                        xcb_get_property_reply_t* r =
                            pollXcbReply<xcb_get_property_reply_t>(comp, wlDisp, xconn, c.sequence);
                        if (r) {
                            const int len = xcb_get_property_value_length(r);
                            if (len <= 0) {
                                x11Done = true;
                            } else {
                                receivedInX11.append(static_cast<const char*>(xcb_get_property_value(r)),
                                                     static_cast<std::size_t>(len));
                            }
                            std::free(r);
                            xcb_flush(xconn);
                        }
                    }
                }
                std::free(ev);
            }
            return x11Done;
        },
        4000));

    QVERIFY(x11IncrMode);
    QCOMPARE(receivedInX11, largeWlData);
    QVERIFY(xwMgr.selection().outgoingIncrCount() >= 1);

    // 2. X11 -> Wayland PRIMARY (small) and CLIPBOARD (large 10 KiB INCR).
    std::string largeX11Data;
    largeX11Data.reserve(10240);
    for (int i = 0; i < 1024; ++i) {
        largeX11Data += "ABCDEFGHIJ";
    }
    const std::string smallPrimaryData = "primary-from-x11";

    xcb_set_selection_owner(xconn, xwin, aPrimary, XCB_CURRENT_TIME);
    xcb_set_selection_owner(xconn, xwin, aClipboard, XCB_CURRENT_TIME);
    xcb_flush(xconn);

    // State for X11 side responding to TARGETS and INCR SelectionRequests.
    xcb_window_t incrRequestor = XCB_WINDOW_NONE;
    xcb_atom_t incrProp = XCB_ATOM_NONE;
    std::size_t incrOffset = 0;
    bool incrActive = false;

    auto serveX11Events = [&]() {
        while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
            const std::uint8_t t = ev->response_type & ~0x80u;
            if (t == XCB_SELECTION_REQUEST) {
                const auto* sr = reinterpret_cast<const xcb_selection_request_event_t*>(ev);
                const xcb_atom_t prop = (sr->property != XCB_ATOM_NONE) ? sr->property : sr->target;
                if (sr->target == aTargets) {
                    const xcb_atom_t list[2] = {aTargets, aUtf8};
                    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, sr->requestor, prop, XCB_ATOM_ATOM, 32, 2, list);
                } else if (sr->selection == aPrimary) {
                    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, sr->requestor, prop, sr->target, 8,
                                        static_cast<std::uint32_t>(smallPrimaryData.size()), smallPrimaryData.data());
                } else {
                    // Send CLIPBOARD via INCR!
                    const std::uint32_t maskReq = XCB_EVENT_MASK_PROPERTY_CHANGE;
                    xcb_change_window_attributes(xconn, sr->requestor, XCB_CW_EVENT_MASK, &maskReq);
                    const std::uint32_t totalLen = static_cast<std::uint32_t>(largeX11Data.size());
                    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, sr->requestor, prop, aIncr, 32, 1, &totalLen);
                    incrRequestor = sr->requestor;
                    incrProp = prop;
                    incrOffset = 0;
                    incrActive = true;
                }
                xcb_selection_notify_event_t sn{};
                sn.response_type = XCB_SELECTION_NOTIFY;
                sn.time = sr->time;
                sn.requestor = sr->requestor;
                sn.selection = sr->selection;
                sn.target = sr->target;
                sn.property = prop;
                xcb_send_event(xconn, 0, sr->requestor, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&sn));
                xcb_flush(xconn);
            } else if (t == XCB_PROPERTY_NOTIFY && incrActive) {
                const auto* pn = reinterpret_cast<const xcb_property_notify_event_t*>(ev);
                if (pn->window == incrRequestor && pn->atom == incrProp && pn->state == XCB_PROPERTY_DELETE) {
                    if (incrOffset < largeX11Data.size()) {
                        const std::size_t chunk = std::min<std::size_t>(2048, largeX11Data.size() - incrOffset);
                        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, incrRequestor, incrProp, aUtf8, 8,
                                            static_cast<std::uint32_t>(chunk), largeX11Data.data() + incrOffset);
                        incrOffset += chunk;
                    } else {
                        xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, incrRequestor, incrProp, aUtf8, 8, 0,
                                            nullptr);
                        incrActive = false;
                    }
                    xcb_flush(xconn);
                }
            }
            std::free(ev);
        }
    };

    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            serveX11Events();
            return wlC.currentClipboardOffer != nullptr && wlC.currentPrimaryOffer != nullptr;
        },
        4000));

    // Read PRIMARY selection from X11 in Wayland client.
    int pFds[2] = {-1, -1};
    QCOMPARE(::pipe2(pFds, O_CLOEXEC | O_NONBLOCK), 0);
    auto pFdGuard = qScopeGuard([&]() {
        if (pFds[0] >= 0) {
            ::close(pFds[0]);
        }
    });
    zwp_primary_selection_offer_v1_receive(wlC.currentPrimaryOffer, "text/plain;charset=utf-8", pFds[1]);
    ::close(pFds[1]);

    std::string gotPrimary;
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            serveX11Events();
            char buf[512];
            while (true) {
                const ssize_t n = ::read(pFds[0], buf, sizeof(buf));
                if (n > 0) {
                    gotPrimary.append(buf, static_cast<std::size_t>(n));
                } else if (n == 0) {
                    return true;
                } else {
                    break;
                }
            }
            return false;
        },
        3000));
    ::close(pFds[0]);
    pFds[0] = -1;
    QCOMPARE(gotPrimary, smallPrimaryData);

    // Read large 10 KiB INCR CLIPBOARD from X11 in Wayland client.
    int cFds[2] = {-1, -1};
    QCOMPARE(::pipe2(cFds, O_CLOEXEC | O_NONBLOCK), 0);
    auto cFdGuard = qScopeGuard([&]() {
        if (cFds[0] >= 0) {
            ::close(cFds[0]);
        }
    });
    wl_data_offer_receive(wlC.currentClipboardOffer, "text/plain;charset=utf-8", cFds[1]);
    ::close(cFds[1]);

    std::string gotClip;
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            serveX11Events();
            char buf[2048];
            while (true) {
                const ssize_t n = ::read(cFds[0], buf, sizeof(buf));
                if (n > 0) {
                    gotClip.append(buf, static_cast<std::size_t>(n));
                } else if (n == 0) {
                    return true;
                } else {
                    break;
                }
            }
            return false;
        },
        4000));
    ::close(cFds[0]);
    cFds[0] = -1;
    QCOMPARE(gotClip, largeX11Data);
    QVERIFY(xwMgr.selection().incomingIncrCount() >= 1);

    xcb_destroy_window(xconn, xwin);
    xcb_flush(xconn);
}

void TestPhase10Xwayland::xdndV5DragAndDropBridgeBothDirections()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }

    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    Compositor comp;
    OutputSpec spec;
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-dnd"));

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.displayNumberStart = 65;
    QVERIFY(xwMgr.start(comp, opts));

    wl_display* wlDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(wlDisp != nullptr);
    Phase10WlClient wlC;
    wl_registry* reg = wl_display_get_registry(wlDisp);
    wl_registry_add_listener(reg, &kRegistryListener, &wlC);

    auto cleanup = qScopeGuard([&]() {
        destroyWlClient(wlC);
        wl_registry_destroy(reg);
        wl_display_disconnect(wlDisp);
        xwMgr.stop();
        comp.shutdown();
    });

    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            return xwMgr.isReady() && wlC.dataMgr && wlC.seat && wlC.xdgWmBase;
        },
        5000));

    wlC.pointer = wl_seat_get_pointer(wlC.seat);
    wl_pointer_add_listener(wlC.pointer, &kPointerListener, &wlC);
    wlC.dataDev = wl_data_device_manager_get_data_device(wlC.dataMgr, wlC.seat);
    wl_data_device_add_listener(wlC.dataDev, &kDataDeviceListener, &wlC);

    // Map a Wayland window at (0, 0, 300, 300).
    wl_surface* wlSurf = wl_compositor_create_surface(wlC.compositor);
    xdg_surface* xSurf = xdg_wm_base_get_xdg_surface(wlC.xdgWmBase, wlSurf);
    xdg_surface_add_listener(xSurf, &kXdgSurfaceListener, &wlC);
    xdg_toplevel* xTop = xdg_surface_get_toplevel(xSurf);
    xdg_toplevel_add_listener(xTop, &kXdgToplevelListener, &wlC);
    wl_buffer* shmBuf = nullptr;
    auto wlSurfGuard = qScopeGuard([&]() {
        xdg_toplevel_destroy(xTop);
        xdg_surface_destroy(xSurf);
        if (shmBuf) {
            wl_buffer_destroy(shmBuf);
        }
        wl_surface_destroy(wlSurf);
    });
    wl_surface_commit(wlSurf);
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            return wlC.xdgConfigureCount > 0;
        },
        2000));
    shmBuf = createShmBuffer(wlC.shm, 300, 300);
    QVERIFY(shmBuf != nullptr);
    wl_surface_attach(wlSurf, shmBuf, 0, 0);
    wl_surface_commit(wlSurf);
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            if (comp.views().ids().empty()) {
                return false;
            }
            const ViewHot* vh = comp.views().hot(comp.views().ids().front());
            return vh && vh->mapped;
        },
        2000));
    const ViewId wlView = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(wlView, RectI{0, 0, 300, 300}));

    // Connect X11 client and map an XdndAware window at (400, 0, 300, 300).
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, wlDisp, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    QCOMPARE(xcb_connection_has_error(xconn), 0);
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    QVERIFY(screen != nullptr);

    const xcb_atom_t aXdndAware = internXAtom(comp, wlDisp, xconn, "XdndAware");
    const xcb_atom_t aXdndEnter = internXAtom(comp, wlDisp, xconn, "XdndEnter");
    const xcb_atom_t aXdndPosition = internXAtom(comp, wlDisp, xconn, "XdndPosition");
    const xcb_atom_t aXdndStatus = internXAtom(comp, wlDisp, xconn, "XdndStatus");
    const xcb_atom_t aXdndDrop = internXAtom(comp, wlDisp, xconn, "XdndDrop");
    const xcb_atom_t aXdndFinished = internXAtom(comp, wlDisp, xconn, "XdndFinished");
    const xcb_atom_t aXdndSelection = internXAtom(comp, wlDisp, xconn, "XdndSelection");
    const xcb_atom_t aXdndActionCopy = internXAtom(comp, wlDisp, xconn, "XdndActionCopy");
    const xcb_atom_t aUtf8 = internXAtom(comp, wlDisp, xconn, "UTF8_STRING");
    const xcb_atom_t aDropProp = internXAtom(comp, wlDisp, xconn, "_TEST_DROP_PROP");

    const xcb_window_t xwin = xcb_generate_id(xconn);
    const std::uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    const std::uint32_t vals[2] = {screen->white_pixel,
                                   XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, xwin, screen->root, 400, 0, 300, 300, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, mask, vals);
    const std::uint32_t ver5 = 5;
    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, xwin, aXdndAware, XCB_ATOM_ATOM, 32, 1, &ver5);
    QVERIFY(mapAndDrawX11Window(comp, wlDisp, xconn, xwin, 300, 300, 0xFF5577AAu));

    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            if (comp.views().ids().size() < 2) {
                return false;
            }
            for (const ViewId vid : comp.views().ids()) {
                if (const ViewHot* vh = comp.views().hot(vid); vh && vh->isXwayland && vh->mapped) {
                    return true;
                }
            }
            return false;
        },
        4000));

    // 1. Wayland -> X11 DnD.
    comp.injectPointerMotionAbsolute(10, 50.0, 50.0);
    comp.injectPointerButton(15, 272 /*BTN_LEFT*/, true);
    comp.injectPointerFrame();
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            return wlC.lastButtonSerial != 0;
        },
        2000));

    wlC.outgoingPayload = "dropped-from-wl";
    wl_data_source* dragSrc = wl_data_device_manager_create_data_source(wlC.dataMgr);
    auto dragSrcGuard = qScopeGuard([&]() {
        if (dragSrc) {
            wl_data_source_destroy(dragSrc);
        }
    });
    wl_data_source_add_listener(dragSrc, &kDataSourceListener, &wlC);
    wl_data_source_offer(dragSrc, "text/plain;charset=utf-8");
    wl_data_source_set_actions(dragSrc, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl_data_device_start_drag(wlC.dataDev, dragSrc, wlSurf, nullptr, wlC.lastButtonSerial);
    for (int i = 0; i < 6; ++i) {
        pumpOnce(comp, wlDisp, 2);
    }

    // Move pointer over X11 window at (450, 50).
    comp.injectPointerMotionAbsolute(20, 450.0, 50.0);
    comp.injectPointerFrame();

    bool gotXdndEnter = false;
    bool gotXdndPos = false;
    xcb_window_t xdndSrcWin = XCB_WINDOW_NONE;
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
                if ((ev->response_type & ~0x80u) == XCB_CLIENT_MESSAGE) {
                    const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
                    if (cm->type == aXdndEnter) {
                        gotXdndEnter = true;
                        xdndSrcWin = cm->data.data32[0];
                    } else if (cm->type == aXdndPosition) {
                        gotXdndPos = true;
                        xdndSrcWin = cm->data.data32[0];
                        // Reply XdndStatus (accepted, COPY).
                        xcb_client_message_event_t st{};
                        st.response_type = XCB_CLIENT_MESSAGE;
                        st.format = 32;
                        st.window = xdndSrcWin;
                        st.type = aXdndStatus;
                        st.data.data32[0] = xwin;
                        st.data.data32[1] = 1u;
                        st.data.data32[4] = aXdndActionCopy;
                        xcb_send_event(xconn, 0, xdndSrcWin, XCB_EVENT_MASK_NO_EVENT,
                                       reinterpret_cast<const char*>(&st));
                        xcb_flush(xconn);
                    }
                }
                std::free(ev);
            }
            return gotXdndEnter && gotXdndPos && wlC.sourceTargetCount > 0;
        },
        3000));
    QCOMPARE(wlC.lastSourceAction, static_cast<std::uint32_t>(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY));

    // Release pointer button to drop.
    comp.injectPointerButton(30, 272 /*BTN_LEFT*/, false);
    comp.injectPointerFrame();

    std::string droppedInX11;
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
                const std::uint8_t t = ev->response_type & ~0x80u;
                if (t == XCB_CLIENT_MESSAGE) {
                    const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
                    if (cm->type == aXdndDrop) {
                        xcb_convert_selection(xconn, xwin, aXdndSelection, aUtf8, aDropProp, XCB_CURRENT_TIME);
                        xcb_flush(xconn);
                    }
                } else if (t == XCB_SELECTION_NOTIFY) {
                    const auto* sn = reinterpret_cast<const xcb_selection_notify_event_t*>(ev);
                    if (sn->property == aDropProp) {
                        droppedInX11 = readXStringProp(comp, wlDisp, xconn, xwin, aDropProp);
                        xcb_client_message_event_t fin{};
                        fin.response_type = XCB_CLIENT_MESSAGE;
                        fin.format = 32;
                        fin.window = xdndSrcWin;
                        fin.type = aXdndFinished;
                        fin.data.data32[0] = xwin;
                        fin.data.data32[1] = 1u;
                        fin.data.data32[2] = aXdndActionCopy;
                        xcb_send_event(xconn, 0, xdndSrcWin, XCB_EVENT_MASK_NO_EVENT,
                                       reinterpret_cast<const char*>(&fin));
                        xcb_flush(xconn);
                    }
                }
                std::free(ev);
            }
            return !droppedInX11.empty() && wlC.sourceFinishedCount > 0;
        },
        3000));
    QCOMPARE(droppedInX11, std::string("dropped-from-wl"));
    wl_data_source_destroy(dragSrc);
    dragSrc = nullptr;

    // 2. X11 -> Wayland DnD.
    if (wlC.activeDndOffer) {
        delete static_cast<OfferMimesCollector*>(wl_data_offer_get_user_data(wlC.activeDndOffer));
        wl_data_offer_destroy(wlC.activeDndOffer);
        wlC.activeDndOffer = nullptr;
    }
    wlC.dndEnterCount = 0;
    wlC.dndDropCount = 0;
    const xcb_window_t proxyWin = xwMgr.selection().selectionWindow();
    QVERIFY(proxyWin != XCB_WINDOW_NONE);
    xcb_set_selection_owner(xconn, xwin, aXdndSelection, XCB_CURRENT_TIME);
    const std::string x11DropPayload = "dropped-from-x11";

    auto sendToProxy = [&](xcb_atom_t type, std::uint32_t d0, std::uint32_t d1, std::uint32_t d2, std::uint32_t d3,
                           std::uint32_t d4) {
        xcb_client_message_event_t cm{};
        cm.response_type = XCB_CLIENT_MESSAGE;
        cm.format = 32;
        cm.window = proxyWin;
        cm.type = type;
        cm.data.data32[0] = d0;
        cm.data.data32[1] = d1;
        cm.data.data32[2] = d2;
        cm.data.data32[3] = d3;
        cm.data.data32[4] = d4;
        xcb_send_event(xconn, 0, proxyWin, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&cm));
        xcb_flush(xconn);
    };

    sendToProxy(aXdndEnter, xwin, 5u << 24, aUtf8, XCB_ATOM_NONE, XCB_ATOM_NONE);
    sendToProxy(aXdndPosition, xwin, 0u, (50u << 16) | 50u, 100u, aXdndActionCopy);

    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            return wlC.dndEnterCount > 0 && wlC.activeDndOffer != nullptr;
        },
        3000));

    wl_data_offer_accept(wlC.activeDndOffer, wlC.lastDndEnterSerial, "text/plain;charset=utf-8");
    wl_data_offer_set_actions(wlC.activeDndOffer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                              WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    for (int i = 0; i < 6; ++i) {
        pumpOnce(comp, wlDisp, 2);
    }

    sendToProxy(aXdndDrop, xwin, 0u, XCB_CURRENT_TIME, 0u, 0u);
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            return wlC.dndDropCount > 0;
        },
        3000));

    int dFds[2] = {-1, -1};
    QCOMPARE(::pipe2(dFds, O_CLOEXEC | O_NONBLOCK), 0);
    auto dFdGuard = qScopeGuard([&]() {
        if (dFds[0] >= 0) {
            ::close(dFds[0]);
        }
    });
    wl_data_offer_receive(wlC.activeDndOffer, "text/plain;charset=utf-8", dFds[1]);
    ::close(dFds[1]);

    std::string droppedInWl;
    bool gotX11Status = false;
    bool gotX11Finished = false;
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
                const std::uint8_t t = ev->response_type & ~0x80u;
                if (t == XCB_SELECTION_REQUEST) {
                    const auto* sr = reinterpret_cast<const xcb_selection_request_event_t*>(ev);
                    const xcb_atom_t prop = (sr->property != XCB_ATOM_NONE) ? sr->property : sr->target;
                    xcb_change_property(xconn, XCB_PROP_MODE_REPLACE, sr->requestor, prop, sr->target, 8,
                                        static_cast<std::uint32_t>(x11DropPayload.size()), x11DropPayload.data());
                    xcb_selection_notify_event_t sn{};
                    sn.response_type = XCB_SELECTION_NOTIFY;
                    sn.time = sr->time;
                    sn.requestor = sr->requestor;
                    sn.selection = sr->selection;
                    sn.target = sr->target;
                    sn.property = prop;
                    xcb_send_event(xconn, 0, sr->requestor, XCB_EVENT_MASK_NO_EVENT,
                                   reinterpret_cast<const char*>(&sn));
                    xcb_flush(xconn);
                } else if (t == XCB_CLIENT_MESSAGE) {
                    const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
                    if (cm->type == aXdndStatus && (cm->data.data32[1] & 1u) != 0) {
                        gotX11Status = true;
                    } else if (cm->type == aXdndFinished && (cm->data.data32[1] & 1u) != 0) {
                        gotX11Finished = true;
                    }
                }
                std::free(ev);
            }
            char buf[256];
            while (true) {
                const ssize_t n = ::read(dFds[0], buf, sizeof(buf));
                if (n > 0) {
                    droppedInWl.append(buf, static_cast<std::size_t>(n));
                } else {
                    break;
                }
            }
            return droppedInWl == x11DropPayload;
        },
        3000));
    ::close(dFds[0]);
    dFds[0] = -1;

    wl_data_offer_finish(wlC.activeDndOffer);
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            while (xcb_generic_event_t* ev = xcb_poll_for_event(xconn)) {
                if ((ev->response_type & ~0x80u) == XCB_CLIENT_MESSAGE) {
                    const auto* cm = reinterpret_cast<const xcb_client_message_event_t*>(ev);
                    if (cm->type == aXdndStatus && (cm->data.data32[1] & 1u) != 0) {
                        gotX11Status = true;
                    } else if (cm->type == aXdndFinished && (cm->data.data32[1] & 1u) != 0) {
                        gotX11Finished = true;
                    }
                }
                std::free(ev);
            }
            return gotX11Finished;
        },
        3000));

    QVERIFY(gotX11Status);
    QVERIFY(gotX11Finished);

    // Regression: start a second X11 -> Wayland drag while the first dropped wl_data_offer is still alive.
    const int prevEnterCount = wlC.dndEnterCount;
    sendToProxy(aXdndEnter, xwin, 5u << 24, aUtf8, XCB_ATOM_NONE, XCB_ATOM_NONE);
    sendToProxy(aXdndPosition, xwin, 0u, (60u << 16) | 60u, 200u, aXdndActionCopy);
    QVERIFY(pumpUntil(
        comp, wlDisp,
        [&]() {
            return wlC.dndEnterCount > prevEnterCount;
        },
        3000));
    const xcb_atom_t aXdndLeave = internXAtom(comp, wlDisp, xconn, "XdndLeave");
    sendToProxy(aXdndLeave, xwin, 0u, 0u, 0u, 0u);
    for (int i = 0; i < 6; ++i) {
        pumpOnce(comp, wlDisp, 2);
    }

    xcb_destroy_window(xconn, xwin);
    xcb_flush(xconn);
}

void TestPhase10Xwayland::mixedScaleAppScaleAndCompositorScale()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }

    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    OutputSpec out1;
    out1.name = "DP-1";
    out1.width = 1280;
    out1.height = 720;
    out1.scale = 1.0;
    out1.x = 0;
    out1.y = 0;
    out1.hasExplicitPosition = true;

    OutputSpec out2;
    out2.name = "DP-2";
    out2.width = 2560;
    out2.height = 1440;
    out2.scale = 2.0;
    out2.x = 1280;
    out2.y = 0;
    out2.hasExplicitPosition = true;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{out1, out2}), "phosphor-p10-mixed"));

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.scaleMode = XwaylandScaleMode::AppScale;
    opts.displayNumberStart = 70;
    QVERIFY(xwMgr.start(comp, opts));

    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });

    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    QCOMPARE(xwMgr.effectiveScale(), 2.0);
    ScopedXauthEnv xauth(xwMgr.authFilePath());

    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    QCOMPARE(xcb_connection_has_error(xconn), 0);
    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(xconn)).data;
    QVERIFY(screen != nullptr);

    const xcb_atom_t aResMgr = internXAtom(comp, nullptr, xconn, "RESOURCE_MANAGER");
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return readXStringProp(comp, nullptr, xconn, screen->root, aResMgr).find("Xft.dpi:\t192")
                != std::string::npos;
        },
        3000));

    // Map an X11 window positioned on DP-2 in 2x X11 coordinates: (2560, 0, 800, 600).
    // In Phosphor logical space this maps to (1280, 0, 400, 300) with native 800x600 buffer.
    const xcb_window_t win = xcb_generate_id(xconn);
    const std::uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    const std::uint32_t vals[2] = {screen->white_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(xconn, XCB_COPY_FROM_PARENT, win, screen->root, 2560, 0, 800, 600, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, mask, vals);
    QVERIFY(mapAndDrawX11Window(comp, nullptr, xconn, win, 800, 600, 0xFF4488CCu));

    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            if (comp.views().ids().empty()) {
                return false;
            }
            const ViewHot* vh = comp.views().hot(comp.views().ids().front());
            return vh && vh->mapped && vh->surface.isValid();
        },
        4000));

    const ViewId vid = comp.views().ids().front();
    const ViewHot* vh = comp.views().hot(vid);
    QVERIFY(vh != nullptr);
    const SurfaceHot* sh = comp.surfaces().hot(vh->surface);
    QVERIFY(sh != nullptr);

    QCOMPARE(vh->geometry, (RectI{1280, 0, 400, 300}));
    QCOMPARE(sh->committed.bufferWidth, 800);
    QCOMPARE(sh->committed.bufferHeight, 600);
    QCOMPARE(sh->committed.surfaceWidth, 400);
    QCOMPARE(sh->committed.surfaceHeight, 300);

    // Hit-test inside the 2x-scaled X11 window resolves ViewId in logical space.
    double hitLx = 0.0;
    double hitLy = 0.0;
    ViewId hitVid;
    QVERIFY(comp.surfaceAt(1280.0 + 100.0, 100.0, hitLx, hitLy, &hitVid).isValid());
    QCOMPARE(hitVid, vid);

    // Switch live to CompositorScale mode -> effectiveScale becomes 1.0 and Xft.dpi updates to 96.
    xwMgr.setScaleMode(XwaylandScaleMode::CompositorScale);
    QCOMPARE(xwMgr.effectiveScale(), 1.0);
    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return readXStringProp(comp, nullptr, xconn, screen->root, aResMgr).find("Xft.dpi:\t96")
                != std::string::npos;
        },
        3000));

    xcb_destroy_window(xconn, win);
    xcb_flush(xconn);
}

void TestPhase10Xwayland::xwaylandCrashRecoveryWithBackoff()
{
    if (!hasXwaylandBinary()) {
        QSKIP("Xwayland binary not installed");
    }

    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    Compositor comp;
    OutputSpec spec;
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p10-crash"));

    XwaylandManager xwMgr;
    XwaylandOptions opts;
    opts.displayNumberStart = 75;
    opts.initialBackoffMs = 50;
    opts.maxCrashRestarts = 3;
    QVERIFY(xwMgr.start(comp, opts));

    auto cleanup = qScopeGuard([&]() {
        xwMgr.stop();
        comp.shutdown();
    });

    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady();
        },
        5000));
    const pid_t firstPid = xwMgr.server().pid();
    const std::string firstDisplay = xwMgr.displayName();
    QVERIFY(firstPid > 0);

    // Force-kill Xwayland and verify automatic backoff restart onto the exact same DISPLAY.
    QCOMPARE(::kill(firstPid, SIGKILL), 0);

    QVERIFY(pumpUntil(
        comp, nullptr,
        [&]() {
            return xwMgr.isReady() && xwMgr.server().pid() > 0 && xwMgr.server().pid() != firstPid
                && xwMgr.server().restartCount() == 1;
        },
        5000));

    QCOMPARE(xwMgr.server().crashCount(), 1u);
    QCOMPARE(xwMgr.server().restartCount(), 1u);
    QCOMPARE(xwMgr.displayName(), firstDisplay);

    // Verify a fresh X11 client connects cleanly to the restarted XWayland instance.
    ScopedXauthEnv xauth(xwMgr.authFilePath());
    xcb_connection_t* xconn = connectXcbWhilePumping(comp, nullptr, xwMgr.displayName());
    QVERIFY(xconn != nullptr);
    auto closeX = qScopeGuard([&]() {
        xcb_disconnect(xconn);
    });
    QCOMPARE(xcb_connection_has_error(xconn), 0);
}

QTEST_GUILESS_MAIN(TestPhase10Xwayland)
#include "test_phase10_xwayland.moc"
