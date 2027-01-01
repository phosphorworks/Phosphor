// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionLockClients.h"

#include <backend/HeadlessBackend.h>
#include <backend/WaylandBackend.h>
#include <config/ConfigKeys.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <core/Input.h>
#include <ipc/InputIpcTarget.h>
#include <ipc/TestIpcTarget.h>

#include <PhosphorIpc/IpcRouter.h>

#include "ext-idle-notify-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>
#include <wayland-server-protocol.h>

#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

using namespace Phosphor;

namespace {

struct TouchDownRecord
{
    std::uint32_t serial = 0;
    std::uint32_t time = 0;
    wl_surface* surface = nullptr;
    std::int32_t id = -1;
    double x = 0.0;
    double y = 0.0;
};

struct TouchMotionRecord
{
    std::uint32_t time = 0;
    std::int32_t id = -1;
    double x = 0.0;
    double y = 0.0;
};

struct TouchUpRecord
{
    std::uint32_t serial = 0;
    std::uint32_t time = 0;
    std::int32_t id = -1;
};

struct ShmBuf
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h)
    {
        reset();
        const std::size_t size = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        const int fd = ::memfd_create("phosphor-touch-test-shm", MFD_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            ::close(fd);
            return false;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        ::close(fd);
        if (!pool) {
            return false;
        }
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
        return buffer != nullptr;
    }

    void reset()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
        }
    }

    ~ShmBuf()
    {
        reset();
    }
};

void pumpSingle(wl_display* clientDisplay, Compositor& comp, int rounds = 6)
{
    for (int i = 0; i < rounds && clientDisplay; ++i) {
        wl_display_flush(clientDisplay);
        comp.display().dispatchPending(0);
        comp.display().flushClients();
        wl_display_dispatch_pending(clientDisplay);
        if (wl_display_prepare_read(clientDisplay) == 0) {
            pollfd pfd{.fd = wl_display_get_fd(clientDisplay), .events = POLLIN, .revents = 0};
            if (::poll(&pfd, 1, 0) > 0) {
                wl_display_read_events(clientDisplay);
            } else {
                wl_display_cancel_read(clientDisplay);
            }
            wl_display_dispatch_pending(clientDisplay);
        }
    }
}

struct TouchClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_subcompositor* subcompositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;
    zwlr_layer_shell_v1* layerShell = nullptr;
    wl_seat* seat = nullptr;
    wl_touch* touch = nullptr;
    ext_idle_notifier_v1* idleNotifier = nullptr;
    ext_idle_notification_v1* idleNotification = nullptr;

    std::uint32_t lastCaps = 0;
    int capsEvents = 0;
    bool autoBindTouch = true;

    std::vector<TouchDownRecord> downs;
    std::vector<TouchMotionRecord> motions;
    std::vector<TouchUpRecord> ups;
    int frameCount = 0;
    int cancelCount = 0;

    int idleCount = 0;
    int resumeCount = 0;

    struct Window
    {
        TouchClient* owner = nullptr;
        wl_surface* surface = nullptr;
        xdg_surface* xdgSurface = nullptr;
        xdg_toplevel* toplevel = nullptr;
        ShmBuf buf;
        bool configured = false;
        int closeCount = 0;
        std::int32_t width = 0;
        std::int32_t height = 0;

        ~Window()
        {
            destroy();
        }

        void destroy()
        {
            if (toplevel) {
                xdg_toplevel_destroy(toplevel);
                toplevel = nullptr;
            }
            if (xdgSurface) {
                xdg_surface_destroy(xdgSurface);
                xdgSurface = nullptr;
            }
            if (surface) {
                wl_surface_destroy(surface);
                surface = nullptr;
            }
            buf.reset();
        }
    };

    struct Subsurface
    {
        wl_surface* surface = nullptr;
        wl_subsurface* subsurface = nullptr;
        ShmBuf buf;

        ~Subsurface()
        {
            if (subsurface) {
                wl_subsurface_destroy(subsurface);
            }
            if (surface) {
                wl_surface_destroy(surface);
            }
            buf.reset();
        }
    };

    struct Popup
    {
        wl_surface* surface = nullptr;
        xdg_surface* xdgSurface = nullptr;
        xdg_popup* popup = nullptr;
        xdg_positioner* positioner = nullptr;
        ShmBuf buf;
        bool configured = false;
        int doneCount = 0;

        ~Popup()
        {
            if (popup) {
                xdg_popup_destroy(popup);
            }
            if (positioner) {
                xdg_positioner_destroy(positioner);
            }
            if (xdgSurface) {
                xdg_surface_destroy(xdgSurface);
            }
            if (surface) {
                wl_surface_destroy(surface);
            }
            buf.reset();
        }
    };

    struct LayerSurface
    {
        wl_surface* surface = nullptr;
        zwlr_layer_surface_v1* layerSurface = nullptr;
        ShmBuf buf;
        bool configured = false;

        ~LayerSurface()
        {
            if (layerSurface) {
                zwlr_layer_surface_v1_destroy(layerSurface);
            }
            if (surface) {
                wl_surface_destroy(surface);
            }
            buf.reset();
        }
    };

    void clearTouchEvents()
    {
        downs.clear();
        motions.clear();
        ups.clear();
        frameCount = 0;
        cancelCount = 0;
    }

    bool connect(Compositor& comp, bool bindTouchAutomatically = true)
    {
        autoBindTouch = bindTouchAutomatically;
        display = wl_display_connect(comp.display().socketName().c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static const wl_registry_listener kRegListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version) {
                    auto* c = static_cast<TouchClient*>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        c->compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 6u)));
                    } else if (std::strcmp(iface, wl_subcompositor_interface.name) == 0) {
                        c->subcompositor =
                            static_cast<wl_subcompositor*>(wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        c->wmBase = static_cast<xdg_wm_base*>(
                            wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 6u)));
                        static const xdg_wm_base_listener kWmListener = {
                            .ping =
                                [](void*, xdg_wm_base* base, std::uint32_t serial) {
                                    xdg_wm_base_pong(base, serial);
                                },
                        };
                        xdg_wm_base_add_listener(c->wmBase, &kWmListener, c);
                    } else if (std::strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
                        c->layerShell = static_cast<zwlr_layer_shell_v1*>(
                            wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, std::min(version, 4u)));
                    } else if (std::strcmp(iface, wl_seat_interface.name) == 0 && !c->seat) {
                        c->seat = static_cast<wl_seat*>(
                            wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 9u)));
                        static const wl_seat_listener kSeatListener = {
                            .capabilities =
                                [](void* d, wl_seat* s, std::uint32_t caps) {
                                    auto* cli = static_cast<TouchClient*>(d);
                                    cli->lastCaps = caps;
                                    ++cli->capsEvents;
                                    if (cli->autoBindTouch && (caps & WL_SEAT_CAPABILITY_TOUCH) != 0 && !cli->touch) {
                                        cli->bindTouch(s);
                                    }
                                },
                            .name = [](void*, wl_seat*, const char*) { },
                        };
                        wl_seat_add_listener(c->seat, &kSeatListener, c);
                    } else if (std::strcmp(iface, ext_idle_notifier_v1_interface.name) == 0) {
                        c->idleNotifier = static_cast<ext_idle_notifier_v1*>(
                            wl_registry_bind(reg, name, &ext_idle_notifier_v1_interface, 1));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegListener, this);
        pumpSingle(display, comp);
        return compositor && shm && wmBase && seat;
    }

    void bindTouch(wl_seat* s = nullptr)
    {
        wl_seat* target = s ? s : seat;
        if (!target || touch) {
            return;
        }
        touch = wl_seat_get_touch(target);
        static const wl_touch_listener kTouchListener = {
            .down =
                [](void* d, wl_touch*, std::uint32_t serial, std::uint32_t time, wl_surface* surf, std::int32_t id,
                   wl_fixed_t x, wl_fixed_t y) {
                    auto* cli = static_cast<TouchClient*>(d);
                    cli->downs.push_back(TouchDownRecord{
                        .serial = serial,
                        .time = time,
                        .surface = surf,
                        .id = id,
                        .x = wl_fixed_to_double(x),
                        .y = wl_fixed_to_double(y),
                    });
                },
            .up =
                [](void* d, wl_touch*, std::uint32_t serial, std::uint32_t time, std::int32_t id) {
                    auto* cli = static_cast<TouchClient*>(d);
                    cli->ups.push_back(TouchUpRecord{.serial = serial, .time = time, .id = id});
                },
            .motion =
                [](void* d, wl_touch*, std::uint32_t time, std::int32_t id, wl_fixed_t x, wl_fixed_t y) {
                    auto* cli = static_cast<TouchClient*>(d);
                    cli->motions.push_back(TouchMotionRecord{
                        .time = time,
                        .id = id,
                        .x = wl_fixed_to_double(x),
                        .y = wl_fixed_to_double(y),
                    });
                },
            .frame =
                [](void* d, wl_touch*) {
                    ++static_cast<TouchClient*>(d)->frameCount;
                },
            .cancel =
                [](void* d, wl_touch*) {
                    ++static_cast<TouchClient*>(d)->cancelCount;
                },
            .shape = [](void*, wl_touch*, std::int32_t, wl_fixed_t, wl_fixed_t) { },
            .orientation = [](void*, wl_touch*, std::int32_t, wl_fixed_t) { },
        };
        wl_touch_add_listener(touch, &kTouchListener, this);
    }

    bool watchIdle(Compositor& comp, std::uint32_t timeoutMs)
    {
        if (!idleNotifier || !seat) {
            return false;
        }
        idleNotification = ext_idle_notifier_v1_get_idle_notification(idleNotifier, timeoutMs, seat);
        if (!idleNotification) {
            return false;
        }
        static const ext_idle_notification_v1_listener kIdleListener = {
            .idled =
                [](void* d, ext_idle_notification_v1*) {
                    ++static_cast<TouchClient*>(d)->idleCount;
                },
            .resumed =
                [](void* d, ext_idle_notification_v1*) {
                    ++static_cast<TouchClient*>(d)->resumeCount;
                },
        };
        ext_idle_notification_v1_add_listener(idleNotification, &kIdleListener, this);
        pumpSingle(display, comp);
        return true;
    }

    std::unique_ptr<Window> createWindow(Compositor& comp, std::int32_t w, std::int32_t h, const char* title = "win")
    {
        auto win = std::make_unique<Window>();
        win->owner = this;
        win->width = w;
        win->height = h;
        win->surface = wl_compositor_create_surface(compositor);
        win->xdgSurface = xdg_wm_base_get_xdg_surface(wmBase, win->surface);
        static const xdg_surface_listener kXdgSurfListener = {
            .configure =
                [](void* d, xdg_surface* xs, std::uint32_t serial) {
                    auto* self = static_cast<Window*>(d);
                    xdg_surface_ack_configure(xs, serial);
                    self->configured = true;
                },
        };
        xdg_surface_add_listener(win->xdgSurface, &kXdgSurfListener, win.get());
        win->toplevel = xdg_surface_get_toplevel(win->xdgSurface);
        static const xdg_toplevel_listener kTlListener = {
            .configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
            .close =
                [](void* d, xdg_toplevel*) {
                    ++static_cast<Window*>(d)->closeCount;
                },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_toplevel_add_listener(win->toplevel, &kTlListener, win.get());
        xdg_toplevel_set_title(win->toplevel, title);
        wl_surface_commit(win->surface);
        pumpSingle(display, comp);
        if (!win->configured || !win->buf.create(shm, w, h)) {
            return nullptr;
        }
        wl_surface_attach(win->surface, win->buf.buffer, 0, 0);
        wl_surface_damage_buffer(win->surface, 0, 0, w, h);
        wl_surface_commit(win->surface);
        pumpSingle(display, comp);
        return win;
    }

    std::unique_ptr<Subsurface> createSubsurface(Compositor& comp, Window& parent, std::int32_t x, std::int32_t y,
                                                 std::int32_t w, std::int32_t h)
    {
        auto sub = std::make_unique<Subsurface>();
        sub->surface = wl_compositor_create_surface(compositor);
        sub->subsurface = wl_subcompositor_get_subsurface(subcompositor, sub->surface, parent.surface);
        wl_subsurface_set_desync(sub->subsurface);
        wl_subsurface_set_position(sub->subsurface, x, y);
        if (!sub->buf.create(shm, w, h)) {
            return nullptr;
        }
        wl_surface_attach(sub->surface, sub->buf.buffer, 0, 0);
        wl_surface_damage_buffer(sub->surface, 0, 0, w, h);
        wl_surface_commit(sub->surface);
        wl_surface_commit(parent.surface);
        pumpSingle(display, comp);
        return sub;
    }

    std::unique_ptr<Popup> createGrabbedPopup(Compositor& comp, Window& parent, std::uint32_t serial, std::int32_t x,
                                              std::int32_t y, std::int32_t w, std::int32_t h)
    {
        auto pop = std::make_unique<Popup>();
        pop->positioner = xdg_wm_base_create_positioner(wmBase);
        xdg_positioner_set_size(pop->positioner, w, h);
        xdg_positioner_set_anchor_rect(pop->positioner, x, y, 1, 1);
        xdg_positioner_set_anchor(pop->positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(pop->positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        pop->surface = wl_compositor_create_surface(compositor);
        pop->xdgSurface = xdg_wm_base_get_xdg_surface(wmBase, pop->surface);
        static const xdg_surface_listener kSurfL = {
            .configure =
                [](void* d, xdg_surface* xs, std::uint32_t ser) {
                    auto* p = static_cast<Popup*>(d);
                    xdg_surface_ack_configure(xs, ser);
                    p->configured = true;
                },
        };
        xdg_surface_add_listener(pop->xdgSurface, &kSurfL, pop.get());
        pop->popup = xdg_surface_get_popup(pop->xdgSurface, parent.xdgSurface, pop->positioner);
        static const xdg_popup_listener kPopL = {
            .configure = [](void*, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { },
            .popup_done =
                [](void* d, xdg_popup*) {
                    ++static_cast<Popup*>(d)->doneCount;
                },
            .repositioned = [](void*, xdg_popup*, std::uint32_t) { },
        };
        xdg_popup_add_listener(pop->popup, &kPopL, pop.get());
        xdg_popup_grab(pop->popup, seat, serial);
        wl_surface_commit(pop->surface);
        pumpSingle(display, comp);
        if (!pop->configured || !pop->buf.create(shm, w, h)) {
            return nullptr;
        }
        wl_surface_attach(pop->surface, pop->buf.buffer, 0, 0);
        wl_surface_damage_buffer(pop->surface, 0, 0, w, h);
        wl_surface_commit(pop->surface);
        pumpSingle(display, comp);
        return pop;
    }

    std::unique_ptr<LayerSurface> createLayerSurface(Compositor& comp, std::int32_t w, std::int32_t h,
                                                     std::uint32_t anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP,
                                                     std::uint32_t layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP)
    {
        if (!layerShell) {
            return nullptr;
        }
        auto ls = std::make_unique<LayerSurface>();
        ls->surface = wl_compositor_create_surface(compositor);
        ls->layerSurface = zwlr_layer_shell_v1_get_layer_surface(layerShell, ls->surface, nullptr, layer, "touch-test");
        static const zwlr_layer_surface_v1_listener kLayerL = {
            .configure =
                [](void* d, zwlr_layer_surface_v1* s, std::uint32_t ser, std::uint32_t, std::uint32_t) {
                    auto* self = static_cast<LayerSurface*>(d);
                    zwlr_layer_surface_v1_ack_configure(s, ser);
                    self->configured = true;
                },
            .closed = [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(ls->layerSurface, &kLayerL, ls.get());
        zwlr_layer_surface_v1_set_anchor(ls->layerSurface, anchor);
        zwlr_layer_surface_v1_set_size(ls->layerSurface, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
        wl_surface_commit(ls->surface);
        pumpSingle(display, comp);
        if (!ls->configured || !ls->buf.create(shm, w, h)) {
            return nullptr;
        }
        wl_surface_attach(ls->surface, ls->buf.buffer, 0, 0);
        wl_surface_damage_buffer(ls->surface, 0, 0, w, h);
        wl_surface_commit(ls->surface);
        pumpSingle(display, comp);
        return ls;
    }

    void disconnect()
    {
        if (idleNotification) {
            ext_idle_notification_v1_destroy(idleNotification);
            idleNotification = nullptr;
        }
        if (idleNotifier) {
            ext_idle_notifier_v1_destroy(idleNotifier);
            idleNotifier = nullptr;
        }
        if (touch) {
            wl_touch_release(touch);
            touch = nullptr;
        }
        if (seat) {
            wl_seat_release(seat);
            seat = nullptr;
        }
        if (layerShell) {
            zwlr_layer_shell_v1_destroy(layerShell);
            layerShell = nullptr;
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
            wmBase = nullptr;
        }
        if (shm) {
            wl_shm_destroy(shm);
            shm = nullptr;
        }
        if (subcompositor) {
            wl_subcompositor_destroy(subcompositor);
            subcompositor = nullptr;
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
            compositor = nullptr;
        }
        if (registry) {
            wl_registry_destroy(registry);
            registry = nullptr;
        }
        if (display) {
            wl_display_disconnect(display);
            display = nullptr;
        }
    }

    ~TouchClient()
    {
        disconnect();
    }
};

struct TestRuntimeDir
{
    QTemporaryDir dir;
    QByteArray prev;
    bool hadPrev = false;

    TestRuntimeDir()
        : dir(QStringLiteral("/tmp/phosphor-touch-XXXXXX"))
    {
        if (dir.isValid()) {
            ::chmod(dir.path().toUtf8().constData(), 0700);
            hadPrev = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
            prev = qgetenv("XDG_RUNTIME_DIR");
            qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        }
    }

    ~TestRuntimeDir()
    {
        if (!dir.isValid()) {
            return;
        }
        if (hadPrev) {
            qputenv("XDG_RUNTIME_DIR", prev);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }
};

bool initHeadless(Compositor& comp,
                  std::vector<OutputSpec> specs = {{.name = "HEADLESS-1", .width = 1280, .height = 720}})
{
    auto backend = std::make_unique<HeadlessBackend>(std::move(specs));
    if (!comp.init(std::move(backend))) {
        return false;
    }
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);
    return true;
}

} // namespace

class TestTouchInput : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testDynamicTouchCapability()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));

        // Client connects before any touch device exists -> no WL_SEAT_CAPABILITY_TOUCH.
        TouchClient client;
        QVERIFY(client.connect(comp, /*bindTouchAutomatically=*/false));
        QVERIFY(!comp.hasTouchCapability());
        QCOMPARE(comp.touchDeviceCount(), 0u);
        QVERIFY((client.lastCaps & WL_SEAT_CAPABILITY_TOUCH) == 0u);

        // Requesting wl_seat.get_touch on a seat that has never advertised touch triggers MISSING_CAPABILITY.
        {
            TouchClient badClient;
            QVERIFY(badClient.connect(comp, /*bindTouchAutomatically=*/false));
            wl_touch* bogus = wl_seat_get_touch(badClient.seat);
            QVERIFY(bogus != nullptr);
            const auto destroyBogus = qScopeGuard([bogus]() {
                wl_touch_destroy(bogus);
            });
            pumpSingle(badClient.display, comp);
            std::uint32_t errCode = 0;
            const wl_interface* errIface = nullptr;
            std::uint32_t errId = 0;
            QVERIFY(wl_display_get_error(badClient.display) == EPROTO);
            errCode = wl_display_get_protocol_error(badClient.display, &errIface, &errId);
            QCOMPARE(errCode, static_cast<std::uint32_t>(WL_SEAT_ERROR_MISSING_CAPABILITY));
        }

        // Connect virtual touch device -> seat dynamically advertises WL_SEAT_CAPABILITY_TOUCH.
        const int capsBefore = client.capsEvents;
        comp.setVirtualTouchConnected(true);
        pumpSingle(client.display, comp);
        QVERIFY(comp.hasTouchCapability());
        QCOMPARE(comp.touchDeviceCount(), 1u);
        QVERIFY(client.capsEvents > capsBefore);
        QVERIFY((client.lastCaps & WL_SEAT_CAPABILITY_TOUCH) != 0u);

        // Now binding wl_touch succeeds with no protocol error.
        client.bindTouch();
        pumpSingle(client.display, comp);
        QCOMPARE(wl_display_get_error(client.display), 0);

        // Disconnecting virtual touch removes WL_SEAT_CAPABILITY_TOUCH.
        const int capsWithTouch = client.capsEvents;
        comp.setVirtualTouchConnected(false);
        pumpSingle(client.display, comp);
        QVERIFY(!comp.hasTouchCapability());
        QCOMPARE(comp.touchDeviceCount(), 0u);
        QVERIFY(client.capsEvents > capsWithTouch);
        QVERIFY((client.lastCaps & WL_SEAT_CAPABILITY_TOUCH) == 0u);

        // Regression: wl_seat.get_touch after touch was advertised then removed returns an inert wl_touch.
        wl_touch* inertTouch = wl_seat_get_touch(client.seat);
        QVERIFY(inertTouch != nullptr);
        const auto releaseInertTouch = qScopeGuard([inertTouch]() {
            wl_touch_release(inertTouch);
        });
        pumpSingle(client.display, comp);
        QCOMPARE(wl_display_get_error(client.display), 0);

        comp.shutdown();
    }

    /// The seat announces a touch screen only when one is connected, and a client makes its wl_touch after that. So a
    /// virtual touch must not connect the screen itself: no client would get it, and the call would still succeed.
    void theFirstVirtualTouchReachesTheClient()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));
        TouchClient client;
        QVERIFY(client.connect(comp));
        auto win = client.createWindow(comp, 300, 200, "A");
        QVERIFY(win != nullptr);
        QCOMPARE(comp.views().ids().size(), std::size_t{1});
        QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{100, 100, 300, 200}));
        TestIpcTarget testIpc(&comp, nullptr, nullptr, []() {
            return 1000u;
        });

        QVERIFY(testIpc.touchDown(0, 250.0, 160.0).isEmpty());
        QVERIFY(!comp.hasTouchCapability());
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        QCOMPARE(testIpc.setTouchConnected(true).value(QStringLiteral("touchDeviceCount")).toInt(), 1);
        // The client did not see the touch screen yet, and the answer says so.
        QCOMPARE(testIpc.touchDown(0, 250.0, 160.0).value(QStringLiteral("target")).toString(), QStringLiteral("none"));
        (void)testIpc.touchUp(0);
        pumpSingle(client.display, comp);
        QVERIFY(client.touch != nullptr);
        QCOMPARE(client.downs.size(), std::size_t{0});
        QCOMPARE(testIpc.touchDown(0, 250.0, 160.0).value(QStringLiteral("target")).toString(),
                 QStringLiteral("client"));
        // A second touch with the same ID sends nothing, so it must not report a client.
        QVERIFY(testIpc.touchDown(0, 250.0, 160.0).isEmpty());
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});

        QCOMPARE(testIpc.setTouchConnected(false).value(QStringLiteral("touchDeviceCount")).toInt(), 0);
        QCOMPARE(comp.activeTouchPointCount(), 0u);
        pumpSingle(client.display, comp);
        QCOMPARE(client.cancelCount, 1);
        QVERIFY(testIpc.touchDown(0, 250.0, 160.0).isEmpty());
        win.reset();
        client.disconnect();
        comp.shutdown();
    }

    void testSingleMultiFingerAndSubsurface()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));
        comp.setVirtualTouchConnected(true);

        TouchClient clientA;
        TouchClient clientB;
        QVERIFY(clientA.connect(comp));
        QVERIFY(clientB.connect(comp));
        QVERIFY(clientA.touch != nullptr);
        QVERIFY(clientB.touch != nullptr);

        auto winA = clientA.createWindow(comp, 300, 200, "A");
        auto winB = clientB.createWindow(comp, 300, 200, "B");
        QVERIFY(winA != nullptr);
        QVERIFY(winB != nullptr);
        QCOMPARE(comp.views().ids().size(), std::size_t{2});

        ViewId viewA;
        ViewId viewB;
        for (const ViewId vid : comp.views().ids()) {
            const ViewCold* vc = comp.views().cold(vid);
            if (vc && vc->title == "A") {
                viewA = vid;
            } else if (vc && vc->title == "B") {
                viewB = vid;
            }
        }
        QVERIFY(viewA.isValid() && viewB.isValid());
        QVERIFY(comp.setViewGeometry(viewA, RectI{100, 100, 300, 200}));
        QVERIFY(comp.setViewGeometry(viewB, RectI{500, 100, 300, 200}));

        // Add a subsurface inside winA at (20, 30) size 80x60 -> global (120..200, 130..190).
        auto subA = clientA.createSubsurface(comp, *winA, 20, 30, 80, 60);
        QVERIFY(subA != nullptr);

        // Single-finger tap on winA at global (250, 160) -> local (150, 60).
        comp.focusView(viewB);
        clientA.clearTouchEvents();
        comp.injectTouchDownGlobal(100, 0, 250.0, 160.0);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        QCOMPARE(comp.activeView(), viewA);
        QCOMPARE(clientA.downs.size(), std::size_t{1});
        QCOMPARE(clientA.downs[0].surface, winA->surface);
        QCOMPARE(clientA.downs[0].id, 0);
        QVERIFY(std::abs(clientA.downs[0].x - 150.0) < 0.1);
        QVERIFY(std::abs(clientA.downs[0].y - 60.0) < 0.1);
        QCOMPARE(clientA.frameCount, 1);

        // Motion + up on finger 0.
        comp.injectTouchMotionGlobal(110, 0, 275.0, 190.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(120, 0);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        QCOMPARE(clientA.motions.size(), std::size_t{1});
        QVERIFY(std::abs(clientA.motions[0].x - 175.0) < 0.1);
        QVERIFY(std::abs(clientA.motions[0].y - 90.0) < 0.1);
        QCOMPARE(clientA.ups.size(), std::size_t{1});
        QCOMPARE(clientA.ups[0].id, 0);
        QCOMPARE(clientA.frameCount, 3);
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        // Multi-finger (2 simultaneous fingers on the SAME surface in one frame).
        clientA.clearTouchEvents();
        comp.injectTouchDownGlobal(200, 0, 210.0, 140.0);
        comp.injectTouchDownGlobal(200, 1, 310.0, 220.0);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        QCOMPARE(comp.activeTouchPointCount(), 2u);
        QCOMPARE(clientA.downs.size(), std::size_t{2});
        QCOMPARE(clientA.frameCount, 1);
        QCOMPARE(clientA.downs[0].id, 0);
        QCOMPARE(clientA.downs[1].id, 1);
        QVERIFY(std::abs(clientA.downs[1].x - 210.0) < 0.1);
        QVERIFY(std::abs(clientA.downs[1].y - 120.0) < 0.1);

        // Cancel cancels all active touch points on clientA.
        comp.injectTouchCancel();
        pumpSingle(clientA.display, comp);
        QCOMPARE(clientA.cancelCount, 1);
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        // Two simultaneous fingers across TWO DIFFERENT surfaces (clientA subsurface + clientB).
        clientA.clearTouchEvents();
        clientB.clearTouchEvents();
        // Global (150, 150) lands inside subA (global 120..200, 130..190) -> sub-local (30, 20).
        comp.injectTouchDownGlobal(300, 0, 150.0, 150.0);
        // Global (580, 140) lands inside winB (global 500..800, 100..300) -> local (80, 40).
        comp.injectTouchDownGlobal(300, 1, 580.0, 140.0);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        pumpSingle(clientB.display, comp);

        QCOMPARE(clientA.downs.size(), std::size_t{1});
        QCOMPARE(clientA.downs[0].surface, subA->surface);
        QVERIFY(std::abs(clientA.downs[0].x - 30.0) < 0.1);
        QVERIFY(std::abs(clientA.downs[0].y - 20.0) < 0.1);
        QCOMPARE(clientA.frameCount, 1);

        QCOMPARE(clientB.downs.size(), std::size_t{1});
        QCOMPARE(clientB.downs[0].surface, winB->surface);
        QCOMPARE(clientB.downs[0].id, 1);
        QVERIFY(std::abs(clientB.downs[0].x - 80.0) < 0.1);
        QVERIFY(std::abs(clientB.downs[0].y - 40.0) < 0.1);
        QCOMPARE(clientB.frameCount, 1);

        comp.injectTouchUp(310, 0);
        comp.injectTouchUp(310, 1);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        pumpSingle(clientB.display, comp);
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        subA.reset();
        winA.reset();
        winB.reset();
        comp.shutdown();
    }

    void testOutputMappingPriorityAndPerDeviceOverride()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp,
                             {
                                 {.name = "OUT-1", .width = 1000, .height = 600, .x = 0, .y = 0},
                                 {.name = "OUT-2", .width = 1000, .height = 600, .x = 1000, .y = 0},
                             }));

        TouchDeviceInfo dev;
        dev.id = 42;
        dev.sysname = "event9";
        dev.name = "ELAN Touchscreen";
        dev.udevOutputName = "OUT-2";
        dev.vendorId = 0x04f3;
        dev.productId = 0x2001;
        comp.addTouchDevice(dev);

        TouchClient client;
        QVERIFY(client.connect(comp));
        auto win1 = client.createWindow(comp, 1000, 600, "on1");
        auto win2 = client.createWindow(comp, 1000, 600, "on2");
        QVERIFY(win1 && win2);
        ViewId v1;
        ViewId v2;
        for (const ViewId vid : comp.views().ids()) {
            const ViewCold* vc = comp.views().cold(vid);
            if (vc && vc->title == "on1") {
                v1 = vid;
            } else if (vc && vc->title == "on2") {
                v2 = vid;
            }
        }
        QVERIFY(comp.setViewGeometry(v1, RectI{0, 0, 1000, 600}));
        QVERIFY(comp.setViewGeometry(v2, RectI{1000, 0, 1000, 600}));

        // Priority 3: libinput/udev output name ("OUT-2") wins over focused/primary ("OUT-1").
        comp.focusView(v1);
        const OutputCold* resolvedOut = comp.outputs().cold(comp.resolveTouchOutput(42));
        QVERIFY(resolvedOut != nullptr);
        QCOMPARE(resolvedOut->name, std::string("OUT-2"));
        client.clearTouchEvents();
        comp.injectTouchDown(10, 0, 0.25, 0.5, 42);
        comp.injectTouchFrame();
        comp.injectTouchUp(11, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QCOMPARE(client.downs[0].surface, win2->surface);
        QVERIFY(std::abs(client.downs[0].x - 250.0) < 0.1);
        QVERIFY(std::abs(client.downs[0].y - 300.0) < 0.1);

        // Priority 2: Global input.touch.outputName ("OUT-1") overrides udevOutputName ("OUT-2").
        InputDeviceConfigs cfgs = comp.input().inputDeviceConfigs();
        cfgs.touch.outputName = "OUT-1";
        comp.setInputDeviceConfigs(cfgs);
        resolvedOut = comp.outputs().cold(comp.resolveTouchOutput(42));
        QVERIFY(resolvedOut != nullptr);
        QCOMPARE(resolvedOut->name, std::string("OUT-1"));
        client.clearTouchEvents();
        comp.injectTouchDown(20, 0, 0.4, 0.2, 42);
        comp.injectTouchFrame();
        comp.injectTouchUp(21, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QCOMPARE(client.downs[0].surface, win1->surface);
        QVERIFY(std::abs(client.downs[0].x - 400.0) < 0.1);
        QVERIFY(std::abs(client.downs[0].y - 120.0) < 0.1);

        // Priority 1: Per-device input.devices[].outputName ("OUT-2") overrides global input.touch.outputName.
        InputDeviceOverride ov;
        ov.matchName = "ELAN";
        ov.outputName = "OUT-2";
        cfgs.overrides.push_back(ov);
        comp.setInputDeviceConfigs(cfgs);
        resolvedOut = comp.outputs().cold(comp.resolveTouchOutput(42));
        QVERIFY(resolvedOut != nullptr);
        QCOMPARE(resolvedOut->name, std::string("OUT-2"));
        client.clearTouchEvents();
        comp.injectTouchDown(30, 0, 0.75, 0.25, 42);
        comp.injectTouchFrame();
        comp.injectTouchUp(31, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QCOMPARE(client.downs[0].surface, win2->surface);
        QVERIFY(std::abs(client.downs[0].x - 750.0) < 0.1);
        QVERIFY(std::abs(client.downs[0].y - 150.0) < 0.1);

        // Per-device empty outputName ("") opts out of global input.touch.outputName ("OUT-1")
        // and falls through to dev->udevOutputName ("OUT-2").
        cfgs.overrides.back().outputName = std::string{};
        comp.setInputDeviceConfigs(cfgs);
        resolvedOut = comp.outputs().cold(comp.resolveTouchOutput(42));
        QVERIFY(resolvedOut != nullptr);
        QCOMPARE(resolvedOut->name, std::string("OUT-2"));

        win1.reset();
        win2.reset();
        comp.shutdown();
    }

    void testCalibrationMatrixAndOutputTransforms()
    {
        // Pure math verification across all 8 wl_output_transform values.
        const RectI bounds{100, 200, 800, 400};
        double gx = 0.0;
        double gy = 0.0;

        // Normal: (0.25, 0.1) -> (300, 240)
        mapTouchNormalizedToGlobal(std::nullopt, 0.25, 0.1, WL_OUTPUT_TRANSFORM_NORMAL, bounds, gx, gy);
        QVERIFY(std::abs(gx - 300.0) < 1e-6);
        QVERIFY(std::abs(gy - 240.0) < 1e-6);

        // 90 deg: (u, v) = (1 - y, x) -> (0.9, 0.25) -> (820, 300)
        mapTouchNormalizedToGlobal(std::nullopt, 0.25, 0.1, WL_OUTPUT_TRANSFORM_90, bounds, gx, gy);
        QVERIFY(std::abs(gx - 820.0) < 1e-6);
        QVERIFY(std::abs(gy - 300.0) < 1e-6);

        // 180 deg: (u, v) = (1 - x, 1 - y) -> (0.75, 0.9) -> (700, 560)
        mapTouchNormalizedToGlobal(std::nullopt, 0.25, 0.1, WL_OUTPUT_TRANSFORM_180, bounds, gx, gy);
        QVERIFY(std::abs(gx - 700.0) < 1e-6);
        QVERIFY(std::abs(gy - 560.0) < 1e-6);

        // 270 deg: (u, v) = (y, 1 - x) -> (0.1, 0.75) -> (180, 500)
        mapTouchNormalizedToGlobal(std::nullopt, 0.25, 0.1, WL_OUTPUT_TRANSFORM_270, bounds, gx, gy);
        QVERIFY(std::abs(gx - 180.0) < 1e-6);
        QVERIFY(std::abs(gy - 500.0) < 1e-6);

        // FLIPPED: (u, v) = (1 - x, y) -> (0.75, 0.1) -> (700, 240)
        mapTouchNormalizedToGlobal(std::nullopt, 0.25, 0.1, WL_OUTPUT_TRANSFORM_FLIPPED, bounds, gx, gy);
        QVERIFY(std::abs(gx - 700.0) < 1e-6);
        QVERIFY(std::abs(gy - 240.0) < 1e-6);

        // FLIPPED_90: (u, v) = (y, x) -> (0.1, 0.25) -> (180, 300)
        mapTouchNormalizedToGlobal(std::nullopt, 0.25, 0.1, WL_OUTPUT_TRANSFORM_FLIPPED_90, bounds, gx, gy);
        QVERIFY(std::abs(gx - 180.0) < 1e-6);
        QVERIFY(std::abs(gy - 300.0) < 1e-6);

        // FLIPPED_180: (u, v) = (x, 1 - y) -> (0.25, 0.9) -> (300, 560)
        mapTouchNormalizedToGlobal(std::nullopt, 0.25, 0.1, WL_OUTPUT_TRANSFORM_FLIPPED_180, bounds, gx, gy);
        QVERIFY(std::abs(gx - 300.0) < 1e-6);
        QVERIFY(std::abs(gy - 560.0) < 1e-6);

        // FLIPPED_270: (u, v) = (1 - y, 1 - x) -> (0.9, 0.75) -> (820, 500)
        mapTouchNormalizedToGlobal(std::nullopt, 0.25, 0.1, WL_OUTPUT_TRANSFORM_FLIPPED_270, bounds, gx, gy);
        QVERIFY(std::abs(gx - 820.0) < 1e-6);
        QVERIFY(std::abs(gy - 500.0) < 1e-6);

        // End-to-end compositor test: rotated output + global & per-device calibrationMatrix.
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp, {{.name = "ROT-1", .width = 800, .height = 600}}));

        TouchDeviceInfo dev;
        dev.id = 7;
        dev.sysname = "event7";
        dev.name = "Goodix Capacitive TouchScreen";
        dev.vendorId = 0x0416;
        dev.productId = 0x1001;
        comp.addTouchDevice(dev);

        TouchClient client;
        QVERIFY(client.connect(comp));
        // With WL_OUTPUT_TRANSFORM_90, logical size is 600x800.
        const OutputId outId = comp.outputByName("ROT-1");
        QVERIFY(outId.isValid());
        QVERIFY(comp.setOutputTransform(outId, WL_OUTPUT_TRANSFORM_90));
        const OutputHot* const rotHot = comp.outputs().hot(outId);
        QVERIFY(rotHot != nullptr);
        const RectI logGeom = rotHot->logicalGeometry;
        QCOMPARE(logGeom.width, 600);
        QCOMPARE(logGeom.height, 800);

        auto win = client.createWindow(comp, 600, 800, "rot");
        QVERIFY(win != nullptr);
        QVERIFY(!comp.views().ids().empty());
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{0, 0, 600, 800}));

        // Without calibration: physical (0.2, 0.25) with ROT_90 -> logical (u = 0.75, v = 0.2) -> (450, 160).
        client.clearTouchEvents();
        comp.injectTouchDown(10, 0, 0.2, 0.25, 7, /*alreadyCalibrated=*/false);
        comp.injectTouchFrame();
        comp.injectTouchUp(11, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QVERIFY(std::abs(client.downs[0].x - 450.0) < 0.2);
        QVERIFY(std::abs(client.downs[0].y - 160.0) < 0.2);

        // Global calibrationMatrix: invert X (mx = 1 - cx, my = cy).
        // Physical (0.2, 0.25) -> calibrated (0.8, 0.25) -> ROT_90 -> logical (0.75, 0.8) -> (450, 640).
        InputDeviceConfigs cfgs = comp.input().inputDeviceConfigs();
        cfgs.touch.hasCalibrationMatrix = true;
        cfgs.touch.calibrationMatrix = {-1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f};
        comp.setInputDeviceConfigs(cfgs);

        client.clearTouchEvents();
        comp.injectTouchDown(20, 0, 0.2, 0.25, 7, /*alreadyCalibrated=*/false);
        comp.injectTouchFrame();
        comp.injectTouchUp(21, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QVERIFY(std::abs(client.downs[0].x - 450.0) < 0.2);
        QVERIFY(std::abs(client.downs[0].y - 640.0) < 0.2);

        // alreadyCalibrated = true skips software calibration -> back to (450, 160).
        client.clearTouchEvents();
        comp.injectTouchDown(30, 0, 0.2, 0.25, 7, /*alreadyCalibrated=*/true);
        comp.injectTouchFrame();
        comp.injectTouchUp(31, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QVERIFY(std::abs(client.downs[0].x - 450.0) < 0.2);
        QVERIFY(std::abs(client.downs[0].y - 160.0) < 0.2);

        // Per-device calibrationMatrix override: invert Y (mx = cx, my = 1 - cy).
        // Physical (0.2, 0.25) -> calibrated (0.2, 0.75) -> ROT_90 -> logical (0.25, 0.2) -> (150, 160).
        InputDeviceOverride ov;
        ov.matchName = "Goodix";
        ov.calibrationMatrix = std::array<float, 6>{1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 1.0f};
        cfgs.overrides.push_back(ov);
        comp.setInputDeviceConfigs(cfgs);

        client.clearTouchEvents();
        comp.injectTouchDown(40, 0, 0.2, 0.25, 7, /*alreadyCalibrated=*/false);
        comp.injectTouchFrame();
        comp.injectTouchUp(41, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QVERIFY(std::abs(client.downs[0].x - 150.0) < 0.2);
        QVERIFY(std::abs(client.downs[0].y - 160.0) < 0.2);

        win.reset();
        comp.shutdown();
    }

    void testIdleActivityAndDpmsWake()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));
        comp.setVirtualTouchConnected(true);

        std::uint64_t nowNs = 10'000'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        comp.notifyUserActivity();

        TouchClient client;
        QVERIFY(client.connect(comp));
        QVERIFY(client.watchIdle(comp, 1000));

        QVERIFY(!comp.outputs().ids().empty());
        const OutputId outId = comp.outputs().ids().front();
        QVERIFY(comp.outputs().hot(outId) != nullptr);
        QVERIFY(comp.outputs().hot(outId)->powerOn);

        // Advance past idle timeout -> idled fires.
        nowNs += 2'000'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        comp.advanceIdleTimers(nowNs);
        pumpSingle(client.display, comp);
        QCOMPARE(client.idleCount, 1);
        QCOMPARE(client.resumeCount, 0);

        // Turn output off until user input (DPMS sleep).
        QVERIFY(comp.turnOutputOff(outId, /*wakesOnInput=*/true));
        QVERIFY(!comp.outputs().hot(outId)->powerOn);

        // Touch down wakes the DPMS-off output and resumes ext-idle-notify-v1.
        nowNs += 100'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        comp.injectTouchDownGlobal(500, 0, 200.0, 200.0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QVERIFY(comp.outputs().hot(outId)->powerOn);
        QCOMPARE(client.resumeCount, 1);

        // Touch motion and up also count as user activity and keep idle reset.
        nowNs += 600'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        comp.injectTouchMotionGlobal(1100, 0, 220.0, 210.0);
        comp.advanceIdleTimers(nowNs);
        pumpSingle(client.display, comp);
        QCOMPARE(client.idleCount, 1);

        nowNs += 600'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        comp.injectTouchUp(1700, 0);
        comp.injectTouchFrame();
        comp.advanceIdleTimers(nowNs);
        pumpSingle(client.display, comp);
        QCOMPARE(client.idleCount, 1);

        comp.shutdown();
    }

    void testSessionLockTouchIsolation()
    {
        LockTest::Session s;
        QVERIFY(s.init());
        s.comp.setVirtualTouchConnected(true);

        // Bind wl_touch on both an underlying desktop client and the lock screen client.
        TouchClient desktopClient;
        QVERIFY(desktopClient.connect(s.comp));
        auto win = desktopClient.createWindow(s.comp, 400, 300, "secret");
        QVERIFY(win != nullptr);
        ViewId secretView;
        for (const ViewId vid : s.comp.views().ids()) {
            if (const ViewCold* vc = s.comp.views().cold(vid); vc && vc->title == "secret") {
                secretView = vid;
                break;
            }
        }
        QVERIFY(secretView.isValid());
        QVERIFY(s.comp.setViewGeometry(secretView, RectI{100, 100, 400, 300}));

        // Start an active touch on desktopClient BEFORE locking.
        desktopClient.clearTouchEvents();
        s.comp.injectTouchDownGlobal(100, 0, 200.0, 200.0);
        s.comp.injectTouchFrame();
        pumpSingle(desktopClient.display, s.comp);
        QCOMPARE(desktopClient.downs.size(), std::size_t{1});
        QCOMPARE(s.comp.activeTouchPointCount(), 1u);

        // Lock the session -> active pre-lock touch MUST be cancelled.
        LockTest::LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.pump();
        pumpSingle(desktopClient.display, s.comp);
        QVERIFY(lock.confirmed);
        QCOMPARE(desktopClient.cancelCount, 1);
        QCOMPARE(s.comp.activeTouchPointCount(), 0u);

        // Bind wl_touch on the lock screen's client so we can verify delivery to the lock surface.
        TouchDownRecord lockDown{};
        int lockDowns = 0;
        int lockMotions = 0;
        int lockUps = 0;
        int lockFrames = 0;
        wl_touch* lockTouch = wl_seat_get_touch(lock.client.seat);
        QVERIFY(lockTouch != nullptr);
        const auto releaseLockTouch = qScopeGuard([lockTouch]() {
            wl_touch_release(lockTouch);
        });
        static const wl_touch_listener kLockTouchL = {
            .down =
                [](void* d, wl_touch*, std::uint32_t serial, std::uint32_t time, wl_surface* surf, std::int32_t id,
                   wl_fixed_t x, wl_fixed_t y) {
                    auto* tuple = static_cast<std::tuple<TouchDownRecord*, int*, int*, int*, int*>*>(d);
                    *std::get<0>(*tuple) =
                        TouchDownRecord{serial, time, surf, id, wl_fixed_to_double(x), wl_fixed_to_double(y)};
                    ++(*std::get<1>(*tuple));
                },
            .up =
                [](void* d, wl_touch*, std::uint32_t, std::uint32_t, std::int32_t) {
                    auto* tuple = static_cast<std::tuple<TouchDownRecord*, int*, int*, int*, int*>*>(d);
                    ++(*std::get<3>(*tuple));
                },
            .motion =
                [](void* d, wl_touch*, std::uint32_t, std::int32_t, wl_fixed_t, wl_fixed_t) {
                    auto* tuple = static_cast<std::tuple<TouchDownRecord*, int*, int*, int*, int*>*>(d);
                    ++(*std::get<2>(*tuple));
                },
            .frame =
                [](void* d, wl_touch*) {
                    auto* tuple = static_cast<std::tuple<TouchDownRecord*, int*, int*, int*, int*>*>(d);
                    ++(*std::get<4>(*tuple));
                },
            .cancel = [](void*, wl_touch*) { },
            .shape = [](void*, wl_touch*, std::int32_t, wl_fixed_t, wl_fixed_t) { },
            .orientation = [](void*, wl_touch*, std::int32_t, wl_fixed_t) { },
        };
        auto lockData = std::make_tuple(&lockDown, &lockDowns, &lockMotions, &lockUps, &lockFrames);
        wl_touch_add_listener(lockTouch, &kLockTouchL, &lockData);
        lock.client.pump(s.comp);

        // Touch while locked -> hits ONLY the lock surface, NEVER underlying desktopClient.
        desktopClient.clearTouchEvents();
        s.comp.injectTouchDownGlobal(200, 0, 220.0, 240.0);
        s.comp.injectTouchMotionGlobal(210, 0, 260.0, 280.0);
        s.comp.injectTouchFrame();
        s.comp.injectTouchUp(220, 0);
        s.comp.injectTouchFrame();
        lock.client.pump(s.comp);
        pumpSingle(desktopClient.display, s.comp);

        QCOMPARE(lockDowns, 1);
        QCOMPARE(lockMotions, 1);
        QCOMPARE(lockUps, 1);
        QCOMPARE(lockFrames, 2);
        QVERIFY(std::abs(lockDown.x - 220.0) < 0.1);
        QVERIFY(std::abs(lockDown.y - 240.0) < 0.1);
        QVERIFY(desktopClient.downs.empty());
        QVERIFY(desktopClient.motions.empty());
        QVERIFY(desktopClient.ups.empty());

        lock.unlock(s.comp);
        win.reset();
    }

    void testCompositorUiSsdOverviewAndPopupDismiss()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));
        comp.setDecorationMode(DecorationMode::ServerSide);
        comp.setVirtualTouchConnected(true);

        TouchClient client;
        QVERIFY(client.connect(comp));
        auto win1 = client.createWindow(comp, 400, 300, "win1");
        auto win2 = client.createWindow(comp, 400, 300, "win2");
        QVERIFY(win1 && win2);
        ViewId v1;
        ViewId v2;
        for (const ViewId vid : comp.views().ids()) {
            const ViewCold* vc = comp.views().cold(vid);
            if (vc && vc->title == "win1") {
                v1 = vid;
            } else if (vc && vc->title == "win2") {
                v2 = vid;
            }
        }
        QVERIFY(v1.isValid() && v2.isValid());
        QVERIFY(comp.setViewGeometry(v1, RectI{120, 120, 400, 300}));
        QVERIFY(comp.setViewGeometry(v2, RectI{620, 120, 400, 300}));
        (void)comp.setViewServerDecorations(v1, true);

        // 1. Touch down outside a grabbed XDG popup dismisses the popup.
        client.clearTouchEvents();
        comp.injectTouchDownGlobal(50, 0, 200.0, 200.0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        const std::uint32_t grabSerial = client.downs[0].serial;
        comp.injectTouchUp(55, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);

        auto popup = client.createGrabbedPopup(comp, *win1, grabSerial, 10, 10, 120, 80);
        QVERIFY(popup != nullptr);
        QCOMPARE(popup->doneCount, 0);
        // Touch outside the popup (on win2 at global 700, 200) -> popup_done fires.
        comp.injectTouchDownGlobal(60, 0, 700.0, 200.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(65, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(popup->doneCount, 1);
        popup.reset();

        // 2. SSD Title bar drag-move via touch.
        client.clearTouchEvents();
        const ViewHot* v1Hot = comp.views().hot(v1);
        QVERIFY(v1Hot != nullptr);
        QVERIFY(v1Hot->serverDecorations);
        const RectI startGeom = v1Hot->geometry;
        const RectI tbGeom = comp.scene().globalGeometry(v1Hot->ssdTitleBarNode);
        QVERIFY(!tbGeom.isEmpty());
        const double titleX = static_cast<double>(tbGeom.x + 80);
        const double titleY = static_cast<double>(tbGeom.y + tbGeom.height / 2);
        ViewId hitDec;
        QCOMPARE(comp.hitTestDecoration(titleX, titleY, hitDec), DecorationHitPart::TitleBar);
        QCOMPARE(hitDec, v1);

        comp.injectTouchDownGlobal(100, 0, titleX, titleY);
        comp.injectTouchFrame();
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        QVERIFY(comp.interactiveGrab().isTouchGrab);
        comp.injectTouchMotionGlobal(110, 0, titleX + 80.0, titleY + 50.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(120, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);

        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        const ViewHot* v1AfterMove = comp.views().hot(v1);
        QVERIFY(v1AfterMove != nullptr);
        QCOMPARE(v1AfterMove->geometry.x, startGeom.x + 80);
        QCOMPARE(v1AfterMove->geometry.y, startGeom.y + 50);
        QVERIFY(client.downs.empty());

        // 3. SSD Close button tap via touch sends xdg_toplevel.close without leaking touch.
        const NodeHot* closeNodeHot = comp.scene().hot(v1AfterMove->ssdBtnCloseNode);
        QVERIFY(closeNodeHot != nullptr);
        const RectI closeRect = closeNodeHot->localGeometry;
        const double closeX = static_cast<double>(v1AfterMove->geometry.x + closeRect.x + closeRect.width / 2);
        const double closeY = static_cast<double>(v1AfterMove->geometry.y + closeRect.y + closeRect.height / 2);
        QCOMPARE(comp.hitTestDecoration(closeX, closeY, hitDec), DecorationHitPart::ButtonClose);
        QCOMPARE(hitDec, v1);

        client.clearTouchEvents();
        comp.injectTouchDownGlobal(200, 0, closeX, closeY);
        comp.injectTouchFrame();
        comp.injectTouchUp(210, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(win1->closeCount, 1);
        QVERIFY(client.downs.empty());

        // 4. Overview: opening overview cancels active client touch, tapping a card activates it,
        //    and tapping empty space exits overview without leaking touch to underlying client.
        client.clearTouchEvents();
        comp.injectTouchDownGlobal(300, 0, 700.0, 200.0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});

        comp.setWorkspaceOverview(true);
        pumpSingle(client.display, comp);
        QVERIFY(comp.isWorkspaceOverview());
        QCOMPARE(client.cancelCount, 1);
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        // Find overview coordinates of v1's window preview inside the overview.
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId outId = comp.outputs().ids().front();
        const OverviewSections sections = comp.overviewSections(outId);
        const RectI picture = sections.layout.picture;
        const double zoom = static_cast<double>(picture.width) / sections.layout.area.width;
        double cardX = -1.0;
        double cardY = -1.0;
        for (const OverviewWindow& ow : sections.windows) {
            if (ow.view == v1) {
                const RectI frame = sections.shownFrame(ow);
                cardX = picture.x + (frame.x - sections.layout.area.x + frame.width * 0.5) * zoom;
                cardY = picture.y + (frame.y - sections.layout.area.y + frame.height * 0.5) * zoom;
                break;
            }
        }
        QVERIFY(cardX >= 0.0 && cardY >= 0.0);
        QCOMPARE(comp.overviewHitAt(cardX, cardY).view, v1);

        client.clearTouchEvents();
        comp.focusView(v2);
        comp.injectTouchDownGlobal(400, 0, cardX, cardY);
        comp.injectTouchFrame();
        comp.injectTouchUp(410, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);

        QVERIFY(!comp.isWorkspaceOverview());
        QCOMPARE(comp.activeView(), v1);
        QVERIFY(client.downs.empty());

        // Open overview again and tap empty space (top-left corner outside workspaces) to exit overview.
        comp.setWorkspaceOverview(true);
        QVERIFY(comp.isWorkspaceOverview());
        double emptyX = 2.0;
        double emptyY = 2.0;
        for (int y = 2; y < 720; y += 8) {
            const OverviewHit h = comp.overviewHitAt(2.0, static_cast<double>(y));
            if (!h.workspace.isValid() && h.tag.empty() && h.arrow == 0) {
                emptyX = 2.0;
                emptyY = static_cast<double>(y);
                break;
            }
        }
        QVERIFY(!comp.overviewHitAt(emptyX, emptyY).workspace.isValid());
        client.clearTouchEvents();
        comp.injectTouchDownGlobal(500, 0, emptyX, emptyY);
        comp.injectTouchFrame();
        comp.injectTouchUp(510, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QVERIFY(!comp.isWorkspaceOverview());
        QVERIFY(client.downs.empty());

        win1.reset();
        win2.reset();
        comp.shutdown();
    }

    void testSurfaceDestroyMidTouch()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));
        comp.setVirtualTouchConnected(true);

        TouchClient clientA;
        TouchClient clientB;
        QVERIFY(clientA.connect(comp));
        QVERIFY(clientB.connect(comp));

        auto winA = clientA.createWindow(comp, 300, 200, "A");
        auto winB = clientB.createWindow(comp, 300, 200, "B");
        QVERIFY(winA && winB);
        for (const ViewId vid : comp.views().ids()) {
            const ViewCold* vc = comp.views().cold(vid);
            if (vc && vc->title == "A") {
                QVERIFY(comp.setViewGeometry(vid, RectI{50, 50, 300, 200}));
            } else if (vc && vc->title == "B") {
                QVERIFY(comp.setViewGeometry(vid, RectI{450, 50, 300, 200}));
            }
        }

        // Finger 0 on winA, finger 1 on winB.
        comp.injectTouchDownGlobal(100, 0, 150.0, 120.0);
        comp.injectTouchDownGlobal(100, 1, 550.0, 120.0);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        pumpSingle(clientB.display, comp);
        QCOMPARE(comp.activeTouchPointCount(), 2u);

        // Destroying winA mid-touch cancels clientA and clears its touch point while clientB stays live.
        winA.reset();
        pumpSingle(clientA.display, comp);
        QCOMPARE(clientA.cancelCount, 1);
        QCOMPARE(comp.activeTouchPointCount(), 1u);

        // Motion and up for finger 0 are safely ignored while finger 1 still reaches clientB.
        clientA.clearTouchEvents();
        clientB.clearTouchEvents();
        comp.injectTouchMotionGlobal(110, 0, 180.0, 140.0);
        comp.injectTouchMotionGlobal(110, 1, 580.0, 140.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(120, 0);
        comp.injectTouchUp(120, 1);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        pumpSingle(clientB.display, comp);

        QVERIFY(clientA.motions.empty());
        QVERIFY(clientA.ups.empty());
        QCOMPARE(clientB.motions.size(), std::size_t{1});
        QCOMPARE(clientB.ups.size(), std::size_t{1});
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        winB.reset();
        comp.shutdown();
    }

    void testNestedWaylandBackendTouchForwarding()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());

        // Host compositor with virtual touch enabled.
        Compositor host;
        QVERIFY(initHeadless(host, {{.name = "HOST-1", .width = 1280, .height = 720}}));
        host.setVirtualTouchConnected(true);

        // Nested compositor backed by WaylandBackend connected to host.
        Compositor nested;
        auto wb = std::make_unique<WaylandBackend>(
            std::vector<OutputSpec>{{.name = "WL-1", .width = 640, .height = 480}}, host.display().socketName(),
            /*forceShmPresent=*/true);
        WaylandBackend* wbRaw = wb.get();

        // Pump host display on a helper thread while WaylandBackend::start() performs initial roundtrips.
        std::atomic<bool> stopHostPump{false};
        std::thread hostPump([&]() {
            while (!stopHostPump.load(std::memory_order_acquire)) {
                host.display().dispatchPending(2);
                host.display().flushClients();
            }
        });
        const bool attached = nested.init(std::move(wb), "wayland-nested-touch");
        stopHostPump.store(true, std::memory_order_release);
        hostPump.join();
        QVERIFY(attached);

        // Present one SHM frame on the nested output so its host wl_surface maps on host.
        QVERIFY(!nested.outputs().ids().empty());
        const OutputId nestedOutId = nested.outputs().ids().front();
        std::vector<std::uint8_t> pixels(640u * 480u * 4u, 0xFFu);
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        QVERIFY(wbRaw->presentShmFrame(nestedOutId, pixels.data(), 640, 480, 640 * 4, fullDmg));

        // Pump host <-> nested WaylandBackend until host window maps and seat capabilities arrive.
        for (int i = 0; i < 8; ++i) {
            host.display().dispatchPending(0);
            host.display().flushClients();
            (void)wbRaw->dispatchEvents();
            nested.display().dispatchPending(0);
            nested.display().flushClients();
        }
        QVERIFY(nested.hasTouchCapability());

        // Place host's nested output window at (100, 50) in host space.
        QCOMPARE(host.views().ids().size(), std::size_t{1});
        const ViewId hostWinView = host.views().ids().front();
        QVERIFY(host.setViewGeometry(hostWinView, RectI{100, 50, 640, 480}));

        // Connect a nested client with a 640x480 window at (0, 0) in nested space.
        TouchClient nestedClient;
        QVERIFY(nestedClient.connect(nested));
        QVERIFY(nestedClient.touch != nullptr);
        auto nwin = nestedClient.createWindow(nested, 640, 480, "nested-app");
        QVERIFY(nwin != nullptr);
        QCOMPARE(nested.views().ids().size(), std::size_t{1});
        QVERIFY(nested.setViewGeometry(nested.views().ids().front(), RectI{0, 0, 640, 480}));

        // Inject touch on host at (100 + 200, 50 + 150) -> nested local (200, 150).
        nestedClient.clearTouchEvents();
        host.injectTouchDownGlobal(100, 0, 300.0, 200.0);
        host.injectTouchMotionGlobal(110, 0, 340.0, 230.0);
        host.injectTouchFrame();
        host.injectTouchUp(120, 0);
        host.injectTouchFrame();

        for (int i = 0; i < 8; ++i) {
            host.display().dispatchPending(0);
            host.display().flushClients();
            (void)wbRaw->dispatchEvents();
            pumpSingle(nestedClient.display, nested, 2);
        }

        QCOMPARE(nestedClient.downs.size(), std::size_t{1});
        QVERIFY(std::abs(nestedClient.downs[0].x - 200.0) < 0.2);
        QVERIFY(std::abs(nestedClient.downs[0].y - 150.0) < 0.2);
        QCOMPARE(nestedClient.motions.size(), std::size_t{1});
        QVERIFY(std::abs(nestedClient.motions[0].x - 240.0) < 0.2);
        QVERIFY(std::abs(nestedClient.motions[0].y - 180.0) < 0.2);
        QCOMPARE(nestedClient.ups.size(), std::size_t{1});
        QVERIFY(nestedClient.frameCount >= 2);

        nwin.reset();
        nestedClient.disconnect();
        nested.shutdown();
        host.shutdown();
    }

    void testTouchIpcStatusDevicesAndTestMode()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        auto backend = std::make_unique<LockTest::PresentingMockBackend>(std::vector<OutputSpec>{
            {.name = "OUT-A", .width = 800, .height = 600, .x = 0, .y = 0},
            {.name = "OUT-B", .width = 800, .height = 600, .x = 800, .y = 0},
        });
        LockTest::PresentingMockBackend* backendRaw = backend.get();
        QVERIFY(comp.init(std::move(backend)));

        InputDeviceInfo touchDev;
        touchDev.sysname = "event12";
        touchDev.name = "Wacom Touch";
        touchDev.type = "touch";
        touchDev.vendorId = 0x056a;
        touchDev.productId = 0x5000;
        touchDev.hasTouch = true;
        backendRaw->inputDevices = {touchDev};

        InputDeviceConfigs cfgs = comp.input().inputDeviceConfigs();
        cfgs.touch.outputName = "OUT-A";
        cfgs.touch.hasCalibrationMatrix = true;
        cfgs.touch.calibrationMatrix = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
        InputDeviceOverride ov;
        ov.matchName = "Wacom Touch";
        ov.outputName = "OUT-B";
        ov.calibrationMatrix = std::array<float, 6>{-1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f};
        cfgs.overrides.push_back(ov);
        comp.setInputDeviceConfigs(cfgs);

        InputIpcTarget inputIpc(&comp, nullptr);
        const QVariantList devs = inputIpc.devices();
        QCOMPARE(devs.size(), 1);
        const QVariantMap devSettings = devs.first().toMap().value(QStringLiteral("settings")).toMap();
        QCOMPARE(devSettings.value(QStringLiteral("outputName")).toString(), QStringLiteral("OUT-B"));
        QCOMPARE(devSettings.value(QStringLiteral("hasCalibrationMatrix")).toBool(), true);
        const QVariantList devMat = devSettings.value(QStringLiteral("calibrationMatrix")).toList();
        QCOMPARE(devMat.size(), 6);
        QCOMPARE(devMat.at(0).toDouble(), -1.0);
        QCOMPARE(devMat.at(2).toDouble(), 1.0);

        // Status reflects touch settings + live counts.
        QVariantMap st = inputIpc.status();
        QCOMPARE(st.value(QStringLiteral("hasTouch")).toBool(), false);
        QCOMPARE(st.value(QStringLiteral("touchDeviceCount")).toInt(), 0);
        QCOMPARE(st.value(QStringLiteral("activeTouchPoints")).toInt(), 0);
        const QVariantMap touchSummary = st.value(QStringLiteral("touch")).toMap();
        QCOMPARE(touchSummary.value(QStringLiteral("outputName")).toString(), QStringLiteral("OUT-A"));
        QCOMPARE(touchSummary.value(QStringLiteral("hasCalibrationMatrix")).toBool(), true);
        QCOMPARE(touchSummary.value(QStringLiteral("calibrationMatrix")).toList().size(), 6);

        // TestIpcTarget touchDown/touchMotion/touchUp/touchFrame/touchCancel drive a real Wayland client.
        comp.setVirtualTouchConnected(true);
        TouchClient client;
        QVERIFY(client.connect(comp));
        auto winB = client.createWindow(comp, 800, 600, "winB");
        QVERIFY(winB != nullptr);
        QVERIFY(!comp.views().ids().empty());
        QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{800, 0, 800, 600}));

        std::uint32_t clockMs = 1000;
        TestIpcTarget testIpc(&comp, nullptr, nullptr, [&clockMs]() {
            return clockMs += 10;
        });

        // Batch two fingers on OUT-B with sendFrame=false, then flush with touchFrame().
        const QVariantMap d0 = testIpc.touchDown(0, 120.0, 80.0, QStringLiteral("OUT-B"), /*sendFrame=*/false);
        const QVariantMap d1 = testIpc.touchDown(1, 220.0, 180.0, QStringLiteral("OUT-B"), /*sendFrame=*/false);
        QVERIFY(d0.value(QStringLiteral("ok")).toBool());
        QVERIFY(d1.value(QStringLiteral("ok")).toBool());
        QCOMPARE(d1.value(QStringLiteral("activeTouchPoints")).toInt(), 2);
        QVERIFY(testIpc.touchFrame().value(QStringLiteral("ok")).toBool());
        pumpSingle(client.display, comp);

        QCOMPARE(client.downs.size(), std::size_t{2});
        QCOMPARE(client.frameCount, 1);
        QVERIFY(std::abs(client.downs[0].x - 120.0) < 0.1);
        QVERIFY(std::abs(client.downs[0].y - 80.0) < 0.1);
        QVERIFY(std::abs(client.downs[1].x - 220.0) < 0.1);
        QVERIFY(std::abs(client.downs[1].y - 180.0) < 0.1);

        // Live status reports hasTouch=true, touchDeviceCount=1, activeTouchPoints=2.
        st = inputIpc.status();
        QCOMPARE(st.value(QStringLiteral("hasTouch")).toBool(), true);
        QCOMPARE(st.value(QStringLiteral("touchDeviceCount")).toInt(), 1);
        QCOMPARE(st.value(QStringLiteral("activeTouchPoints")).toInt(), 2);

        // Motion & up with default sendFrame=true.
        QVERIFY(testIpc.touchMotion(0, 160.0, 110.0, QStringLiteral("OUT-B")).value(QStringLiteral("ok")).toBool());
        QVERIFY(testIpc.touchUp(0).value(QStringLiteral("ok")).toBool());
        pumpSingle(client.display, comp);
        QCOMPARE(client.motions.size(), std::size_t{1});
        QVERIFY(std::abs(client.motions[0].x - 160.0) < 0.1);
        QCOMPARE(client.ups.size(), std::size_t{1});
        QCOMPARE(client.ups[0].id, 0);
        QCOMPARE(comp.activeTouchPointCount(), 1u);

        // Cancel remaining finger 1.
        const QVariantMap cRes = testIpc.touchCancel();
        QVERIFY(cRes.value(QStringLiteral("ok")).toBool());
        QCOMPARE(cRes.value(QStringLiteral("activeTouchPoints")).toInt(), 0);
        pumpSingle(client.display, comp);
        QCOMPARE(client.cancelCount, 1);

        // Error paths on TestIpcTarget: NO_OUTPUT, negative touchId, non-finite coordinates.
        PhosphorIpc::IpcRouter router;
        QVERIFY(router.registerTarget(QStringLiteral("test"), &testIpc));
        using Outcome = PhosphorIpc::IpcRouter::InvokeOutcome;
        Outcome outcome = Outcome::Ok;
        (void)router.invoke(QStringLiteral("test"), QStringLiteral("touchDown"),
                            {0, 10.0, 20.0, QStringLiteral("NO-SUCH-OUT"), true}, &outcome);
        QCOMPARE(outcome, Outcome::CallFailed);
        (void)router.invoke(QStringLiteral("test"), QStringLiteral("touchMotion"),
                            {0, 10.0, 20.0, QStringLiteral("NO-SUCH-OUT"), true}, &outcome);
        QCOMPARE(outcome, Outcome::CallFailed);
        (void)router.invoke(QStringLiteral("test"), QStringLiteral("touchDown"), {-1, 10.0, 20.0, QString(), true},
                            &outcome);
        QCOMPARE(outcome, Outcome::CallFailed);
        (void)router.invoke(QStringLiteral("test"), QStringLiteral("touchMotion"), {-1, 10.0, 20.0, QString(), true},
                            &outcome);
        QCOMPARE(outcome, Outcome::CallFailed);
        (void)router.invoke(QStringLiteral("test"), QStringLiteral("touchUp"), {-1, true}, &outcome);
        QCOMPARE(outcome, Outcome::CallFailed);
        QVERIFY(testIpc.touchDown(0, std::numeric_limits<double>::quiet_NaN(), 10.0).isEmpty());
        QVERIFY(testIpc.touchDown(0, 10.0, std::numeric_limits<double>::infinity()).isEmpty());
        QVERIFY(testIpc.touchMotion(0, std::numeric_limits<double>::quiet_NaN(), 10.0).isEmpty());
        QVERIFY(testIpc.touchMotion(0, 10.0, -std::numeric_limits<double>::infinity()).isEmpty());
        router.unregisterTarget(QStringLiteral("test"), &testIpc);

        // InputIpcTarget::statusChanged fires on touch capability and touch config changes.
        QCoreApplication::processEvents();
        QSignalSpy statusSpy(&inputIpc, &InputIpcTarget::statusChanged);
        comp.setVirtualTouchConnected(false);
        QCoreApplication::processEvents();
        QCOMPARE(statusSpy.count(), 1);
        QCOMPARE(statusSpy.takeFirst().first().toMap().value(QStringLiteral("hasTouch")).toBool(), false);

        cfgs.touch.outputName = "OUT-B";
        comp.setInputDeviceConfigs(cfgs);
        QCoreApplication::processEvents();
        QCOMPARE(statusSpy.count(), 1);
        QCOMPARE(statusSpy.takeFirst()
                     .first()
                     .toMap()
                     .value(QStringLiteral("touch"))
                     .toMap()
                     .value(QStringLiteral("outputName"))
                     .toString(),
                 QStringLiteral("OUT-B"));

        winB.reset();
        comp.shutdown();
    }

    void testReleaseAllPressedInputAndSlotLimit()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));
        comp.setVirtualTouchConnected(true);

        TouchClient client;
        QVERIFY(client.connect(comp));
        auto win = client.createWindow(comp, 800, 600, "slots");
        QVERIFY(win != nullptr);
        QVERIFY(!comp.views().ids().empty());
        QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{0, 0, 800, 600}));

        // Fill all 32 active touch slots, then inject 4 extra contacts (>32) safely ignored.
        client.clearTouchEvents();
        for (std::int32_t i = 0; i < 36; ++i) {
            comp.injectTouchDownGlobal(100, i, 20.0 + static_cast<double>(i) * 10.0, 50.0);
        }
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(comp.activeTouchPointCount(), 32u);
        QCOMPARE(client.downs.size(), std::size_t{32});

        // VT switch / releaseAllPressedInput() cancels all active touches and frees slots for reuse.
        comp.releaseAllPressedInput(200);
        pumpSingle(client.display, comp);
        QCOMPARE(comp.activeTouchPointCount(), 0u);
        QCOMPARE(client.cancelCount, 1);

        // Slots can be reused cleanly after releaseAllPressedInput().
        client.clearTouchEvents();
        comp.injectTouchDownGlobal(300, 0, 100.0, 100.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(310, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QCOMPARE(client.ups.size(), std::size_t{1});
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        win.reset();
        comp.shutdown();
    }

    void testXwaylandScaleAndSubsurfaceParentUnmap()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));
        comp.setVirtualTouchConnected(true);

        TouchClient client;
        QVERIFY(client.connect(comp));
        auto win = client.createWindow(comp, 400, 300, "xwl");
        QVERIFY(win != nullptr);
        QVERIFY(!comp.views().ids().empty());
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{100, 100, 400, 300}));

        // 1. XWayland touch coordinate scaling (xwaylandScale > 1.0).
        const ViewHot* vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        SurfaceHot* sh = comp.surfaces().hot(vh->surface);
        QVERIFY(sh != nullptr);
        sh->committed.xwaylandScale = 2.0;

        client.clearTouchEvents();
        comp.injectTouchDownGlobal(100, 0, 150.0, 140.0);
        comp.injectTouchMotionGlobal(110, 0, 175.0, 160.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(120, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);

        QCOMPARE(client.downs.size(), std::size_t{1});
        QVERIFY(std::abs(client.downs[0].x - 100.0) < 0.1);
        QVERIFY(std::abs(client.downs[0].y - 80.0) < 0.1);
        QCOMPARE(client.motions.size(), std::size_t{1});
        QVERIFY(std::abs(client.motions[0].x - 150.0) < 0.1);
        QVERIFY(std::abs(client.motions[0].y - 120.0) < 0.1);
        sh->committed.xwaylandScale = 1.0;

        // 2. Parent surface unmap mid-touch cancels active touch on child subsurface.
        auto sub = client.createSubsurface(comp, *win, 20, 20, 100, 80);
        QVERIFY(sub != nullptr);
        client.clearTouchEvents();
        comp.injectTouchDownGlobal(200, 0, 140.0, 140.0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QCOMPARE(client.downs[0].surface, sub->surface);
        QCOMPARE(comp.activeTouchPointCount(), 1u);

        // Unmap the parent toplevel surface by attaching a null buffer and committing.
        wl_surface_attach(win->surface, nullptr, 0, 0);
        wl_surface_commit(win->surface);
        pumpSingle(client.display, comp);
        QCOMPARE(client.cancelCount, 1);
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        sub.reset();
        win.reset();
        comp.shutdown();
    }

    void testPopupDoubleDismissGrabIsolationAndCsdMove()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));
        comp.setDecorationMode(DecorationMode::ServerSide);
        comp.setVirtualTouchConnected(true);

        TouchClient clientA;
        TouchClient clientB;
        QVERIFY(clientA.connect(comp));
        QVERIFY(clientB.connect(comp));
        auto winA = clientA.createWindow(comp, 400, 300, "A");
        auto winB = clientB.createWindow(comp, 400, 300, "B");
        QVERIFY(winA && winB);
        ViewId vA;
        ViewId vB;
        for (const ViewId vid : comp.views().ids()) {
            const ViewCold* vc = comp.views().cold(vid);
            if (vc && vc->title == "A") {
                vA = vid;
            } else if (vc && vc->title == "B") {
                vB = vid;
            }
        }
        QVERIFY(vA.isValid() && vB.isValid());
        QVERIFY(comp.setViewGeometry(vA, RectI{100, 120, 400, 300}));
        QVERIFY(comp.setViewGeometry(vB, RectI{600, 120, 400, 300}));
        (void)comp.setViewServerDecorations(vA, true);

        // 1. Duplicate outside taps on a grabbed popup emit popup_done only once.
        clientA.clearTouchEvents();
        comp.injectTouchDownGlobal(50, 0, 200.0, 200.0);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        QCOMPARE(clientA.downs.size(), std::size_t{1});
        const std::uint32_t popSerial = clientA.downs[0].serial;
        comp.injectTouchUp(55, 0);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);

        auto popup = clientA.createGrabbedPopup(comp, *winA, popSerial, 10, 10, 120, 80);
        QVERIFY(popup != nullptr);
        comp.injectTouchDownGlobal(60, 0, 700.0, 200.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(65, 0);
        comp.injectTouchFrame();
        comp.injectTouchDownGlobal(70, 0, 720.0, 210.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(75, 0);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        QCOMPARE(popup->doneCount, 1);
        popup.reset();

        // 2. SSD button press followed by drag outside before release cancels the button click.
        const ViewHot* vAHot = comp.views().hot(vA);
        QVERIFY(vAHot != nullptr);
        const NodeHot* closeNode = comp.scene().hot(vAHot->ssdBtnCloseNode);
        QVERIFY(closeNode != nullptr);
        const double closeX =
            static_cast<double>(vAHot->geometry.x + closeNode->localGeometry.x + closeNode->localGeometry.width / 2);
        const double closeY =
            static_cast<double>(vAHot->geometry.y + closeNode->localGeometry.y + closeNode->localGeometry.height / 2);
        comp.injectTouchDownGlobal(100, 0, closeX, closeY);
        comp.injectTouchFrame();
        QCOMPARE(comp.views().hot(vA)->pressedSsdButton, SsdButton::Close);
        comp.injectTouchMotionGlobal(110, 0, closeX - 100.0, closeY + 80.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(120, 0);
        comp.injectTouchFrame();
        pumpSingle(clientA.display, comp);
        QCOMPARE(winA->closeCount, 0);
        QCOMPARE(comp.views().hot(vA)->pressedSsdButton, SsdButton::None);

        // 3. Touch SSD drag preserves pointer cursor shape (never stuck in grabbing) and blocks second-finger steal.
        comp.injectPointerMotionAbsolute(130, 700.0, 200.0);
        comp.injectPointerFrame();
        const std::uint32_t cursorShapeBefore = comp.effectiveCursorState().shape;
        const RectI tbGeom = comp.scene().globalGeometry(comp.views().hot(vA)->ssdTitleBarNode);
        QVERIFY(!tbGeom.isEmpty());
        const double titleX = static_cast<double>(tbGeom.x + 80);
        const double titleY = static_cast<double>(tbGeom.y + tbGeom.height / 2);

        pumpSingle(clientB.display, comp);
        clientB.clearTouchEvents();
        comp.injectTouchDownGlobal(140, 0, titleX, titleY);
        comp.injectTouchFrame();
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        QVERIFY(comp.interactiveGrab().isTouchGrab);
        QCOMPARE(comp.effectiveCursorState().shape, cursorShapeBefore);
        QCOMPARE(comp.activeView(), vA);

        // Second finger down on winB during active touch move must NOT steal focus or send wl_touch.down.
        comp.injectTouchDownGlobal(145, 1, 700.0, 200.0);
        comp.injectTouchFrame();
        pumpSingle(clientB.display, comp);
        QCOMPARE(comp.activeView(), vA);
        QVERIFY(clientB.downs.empty());

        comp.injectTouchMotionGlobal(150, 0, titleX + 40.0, titleY + 20.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(160, 0);
        comp.injectTouchUp(161, 1);
        comp.injectTouchFrame();
        pumpSingle(clientB.display, comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QCOMPARE(comp.effectiveCursorState().shape, cursorShapeBefore);

        // 4. CSD xdg_toplevel.move initiated with wl_touch.down serial promotes to touch grab and cancels client touch.
        clientB.clearTouchEvents();
        const RectI startB = comp.views().hot(vB)->geometry;
        comp.injectTouchDownGlobal(200, 0, static_cast<double>(startB.x + 60), static_cast<double>(startB.y + 40));
        comp.injectTouchFrame();
        pumpSingle(clientB.display, comp);
        QCOMPARE(clientB.downs.size(), std::size_t{1});
        const std::uint32_t touchDownSerial = clientB.downs[0].serial;
        QVERIFY(touchDownSerial != 0u);

        xdg_toplevel_move(winB->toplevel, clientB.seat, touchDownSerial);
        pumpSingle(clientB.display, comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        QVERIFY(comp.interactiveGrab().isTouchGrab);
        QCOMPARE(comp.interactiveGrab().view, vB);
        QCOMPARE(clientB.cancelCount, 1);

        comp.injectTouchMotionGlobal(210, 0, static_cast<double>(startB.x + 120), static_cast<double>(startB.y + 70));
        comp.injectTouchFrame();
        comp.injectTouchUp(220, 0);
        comp.injectTouchFrame();
        pumpSingle(clientB.display, comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        const ViewHot* vBAfter = comp.views().hot(vB);
        QVERIFY(vBAfter != nullptr);
        QCOMPARE(vBAfter->geometry.x, startB.x + 60);
        QCOMPARE(vBAfter->geometry.y, startB.y + 30);

        winA.reset();
        winB.reset();
        comp.shutdown();
    }

    void testNestedDynamicTouchRemovalAndMultiWindowClose()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());

        Compositor host;
        QVERIFY(initHeadless(host, {{.name = "HOST-1", .width = 1600, .height = 600}}));
        host.setVirtualTouchConnected(true);

        Compositor nested;
        auto wb = std::make_unique<WaylandBackend>(
            std::vector<OutputSpec>{
                {.name = "WL-1", .width = 640, .height = 480, .x = 0, .y = 0},
                {.name = "WL-2", .width = 640, .height = 480, .x = 640, .y = 0},
            },
            host.display().socketName(), /*forceShmPresent=*/true);
        WaylandBackend* wbRaw = wb.get();

        std::atomic<bool> stopHostPump{false};
        std::thread hostPump([&]() {
            while (!stopHostPump.load(std::memory_order_acquire)) {
                host.display().dispatchPending(2);
                host.display().flushClients();
            }
        });
        const bool attached = nested.init(std::move(wb), "wayland-nested-touch-multi");
        stopHostPump.store(true, std::memory_order_release);
        hostPump.join();
        QVERIFY(attached);

        const auto pumpBoth = [&]() {
            for (int i = 0; i < 8; ++i) {
                host.display().dispatchPending(0);
                host.display().flushClients();
                (void)wbRaw->dispatchEvents();
                nested.display().dispatchPending(0);
                nested.display().flushClients();
            }
        };

        // Present one SHM frame on both nested outputs so both host windows map.
        QCOMPARE(nested.outputs().ids().size(), std::size_t{2});
        std::vector<std::uint8_t> pixels(640u * 480u * 4u, 0xFFu);
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        for (const OutputId oid : nested.outputs().ids()) {
            QVERIFY(wbRaw->presentShmFrame(oid, pixels.data(), 640, 480, 640 * 4, fullDmg));
        }
        pumpBoth();
        QVERIFY(nested.hasTouchCapability());
        QCOMPARE(host.views().ids().size(), std::size_t{2});

        const ViewId hostWin1 = host.views().ids()[0];
        const ViewId hostWin2 = host.views().ids()[1];
        QVERIFY(host.setViewGeometry(hostWin1, RectI{0, 0, 640, 480}));
        QVERIFY(host.setViewGeometry(hostWin2, RectI{700, 0, 640, 480}));

        TouchClient nestedClient;
        QVERIFY(nestedClient.connect(nested));
        auto nwin1 = nestedClient.createWindow(nested, 640, 480, "n1");
        auto nwin2 = nestedClient.createWindow(nested, 640, 480, "n2");
        QVERIFY(nwin1 && nwin2);
        QCOMPARE(nested.views().ids().size(), std::size_t{2});
        QVERIFY(nested.setViewGeometry(nested.views().ids()[0], RectI{0, 0, 640, 480}));
        QVERIFY(nested.setViewGeometry(nested.views().ids()[1], RectI{640, 0, 640, 480}));

        // Start a touch on hostWin1 and close hostWin1 mid-touch -> nested cancels host touch cleanly.
        nestedClient.clearTouchEvents();
        host.injectTouchDownGlobal(100, 0, 200.0, 200.0);
        host.injectTouchFrame();
        for (int i = 0; i < 8; ++i) {
            host.display().dispatchPending(0);
            host.display().flushClients();
            (void)wbRaw->dispatchEvents();
            pumpSingle(nestedClient.display, nested, 2);
        }
        QCOMPARE(nested.activeTouchPointCount(), 1u);

        host.closeView(hostWin1);
        for (int i = 0; i < 10; ++i) {
            host.display().dispatchPending(0);
            host.display().flushClients();
            (void)wbRaw->dispatchEvents();
            pumpSingle(nestedClient.display, nested, 2);
        }
        QCOMPARE(nested.activeTouchPointCount(), 0u);
        QCOMPARE(nestedClient.cancelCount, 1);
        QCOMPARE(wbRaw->hostWindowCount(), std::size_t{1});

        // Dynamic host touch removal updates nested seat capability and flushes to clients.
        const int capsBeforeRemove = nestedClient.capsEvents;
        host.setVirtualTouchConnected(false);
        for (int i = 0; i < 10; ++i) {
            host.display().dispatchPending(0);
            host.display().flushClients();
            (void)wbRaw->dispatchEvents();
            pumpSingle(nestedClient.display, nested, 2);
        }
        QVERIFY(!nested.hasTouchCapability());
        QVERIFY(nestedClient.capsEvents > capsBeforeRemove);
        QVERIFY((nestedClient.lastCaps & WL_SEAT_CAPABILITY_TOUCH) == 0u);

        nwin1.reset();
        nwin2.reset();
        nestedClient.disconnect();
        nested.shutdown();
        host.shutdown();
    }

    void testTouchConfigJsonValidationAndReload()
    {
        // ConfigKeys validation for input.touch.calibrationMatrix (valid, wrong length, non-numeric, 1e40, NaN).
        const auto keyRes = findConfigKey(QStringLiteral("input.touch.calibrationMatrix"));
        QVERIFY(keyRes.has_value());
        const ConfigKey& calibKey = **keyRes;

        QVERIFY(wrongValueReason(calibKey, QJsonArray{1.0, 0.0, 0.0, 0.0, 1.0, 0.0}).isEmpty());
        QVERIFY(!wrongValueReason(calibKey, QJsonArray{1.0, 0.0, 0.0, 0.0, 1.0}).isEmpty());
        QVERIFY(!wrongValueReason(calibKey, QJsonArray{1.0, QStringLiteral("bad"), 0.0, 0.0, 1.0, 0.0}).isEmpty());
        QVERIFY(!wrongValueReason(calibKey, QJsonArray{1e40, 0.0, 0.0, 0.0, 1.0, 0.0}).isEmpty());
        QVERIFY(
            !wrongValueReason(calibKey, QJsonArray{std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0, 0.0, 1.0, 0.0})
                 .isEmpty());

        // PhosphorConfigManager JSON parse, serialize, and live reload for input.touch & input.devices[].
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        const QString cfgPath = rt.dir.path() + QStringLiteral("/config.json");
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(R"({
                "input": {
                    "touch": {
                        "outputName": "DP-1",
                        "calibrationMatrix": [0.0, -1.0, 1.0, 1.0, 0.0, 0.0]
                    },
                    "devices": [
                        {
                            "matchName": "ELAN",
                            "outputName": "",
                            "calibrationMatrix": [-1.0, 0.0, 1.0, 0.0, 1.0, 0.0]
                        },
                        {
                            "matchName": "OverflowTouch",
                            "calibrationMatrix": [1e40, 0.0, 0.0, 0.0, 1.0, 0.0]
                        }
                    ]
                }
            })");
        }

        PhosphorConfigManager mgr(cfgPath);
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().inputDevices.touch.outputName, std::string("DP-1"));
        QVERIFY(mgr.data().inputDevices.touch.hasCalibrationMatrix);
        QCOMPARE(mgr.data().inputDevices.touch.calibrationMatrix[1], -1.0f);
        QCOMPARE(mgr.data().inputDevices.touch.calibrationMatrix[2], 1.0f);

        // Serialized map reflects parsed touch config.
        const QVariantMap serializedTouch =
            mgr.toVariantMap().value(QStringLiteral("input")).toMap().value(QStringLiteral("touch")).toMap();
        QCOMPARE(serializedTouch.value(QStringLiteral("outputName")).toString(), QStringLiteral("DP-1"));
        QCOMPARE(serializedTouch.value(QStringLiteral("calibrationMatrix")).toList().size(), 6);

        // First override keeps explicit empty outputName and valid calibrationMatrix.
        // Second override with 1e40 matrix is rejected by validation and omitted.
        QCOMPARE(mgr.data().inputDevices.overrides.size(), std::size_t{1});
        QCOMPARE(mgr.data().inputDevices.overrides[0].matchName, std::string("ELAN"));
        QVERIFY(mgr.data().inputDevices.overrides[0].outputName.has_value());
        QVERIFY(mgr.data().inputDevices.overrides[0].outputName->empty());
        QVERIFY(mgr.data().inputDevices.overrides[0].calibrationMatrix.has_value());
        QCOMPARE((*mgr.data().inputDevices.overrides[0].calibrationMatrix)[0], -1.0f);

        // Live reload with updated touch settings applies to Compositor.
        Compositor comp;
        QVERIFY(initHeadless(comp));
        mgr.applyTo(comp);
        QCOMPARE(comp.input().inputDeviceConfigs().touch.outputName, std::string("DP-1"));

        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(R"({
                "input": {
                    "touch": {
                        "outputName": "HDMI-A-1"
                    }
                }
            })");
        }
        QVERIFY(mgr.reload());
        mgr.applyTo(comp);
        QCOMPARE(comp.input().inputDeviceConfigs().touch.outputName, std::string("HDMI-A-1"));
        QVERIFY(!comp.input().inputDeviceConfigs().touch.hasCalibrationMatrix);

        comp.shutdown();
    }

    /// A trackpoint scrolls with its button down. Without a button it does not scroll.
    void trackpointWithoutAScrollButton()
    {
        InputDeviceConfigs configs;
        const auto method = [&configs](std::string_view type) {
            return inputDeviceSettings(configs, type, "Own Device", 1, 2).scrollMethod;
        };
        QCOMPARE(method("trackpoint"), std::optional(ScrollMethod::OnButtonDown));
        configs.trackpoint.scrollButton = 0;
        QCOMPARE(method("trackpoint"), std::optional(ScrollMethod::None));

        // The settings for one device go before the ones for all devices.
        InputDeviceOverride own;
        own.matchName = "Own Device";
        own.scrollButton = 275;
        configs.overrides = {own};
        QCOMPARE(method("trackpoint"), std::optional(ScrollMethod::OnButtonDown));

        // On a mouse, 0 stays the button that the device gives.
        configs.overrides.clear();
        configs.mouse.scrollMethod = ScrollMethod::OnButtonDown;
        QCOMPARE(method("mouse"), std::optional(ScrollMethod::OnButtonDown));
    }

    void testShadedAnimatedMinimizeLayerSerialAndLateTouchBind()
    {
        TestRuntimeDir rt;
        QVERIFY(rt.dir.isValid());
        Compositor comp;
        QVERIFY(initHeadless(comp));
        comp.setDecorationMode(DecorationMode::ServerSide);
        comp.setVirtualTouchConnected(true);

        TouchClient client;
        QVERIFY(client.connect(comp));
        auto win = client.createWindow(comp, 400, 300, "polish");
        QVERIFY(win != nullptr);
        QCOMPARE(comp.views().ids().size(), std::size_t{1});
        const ViewId viewId = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(viewId, RectI{120, 120, 400, 300}));
        (void)comp.setViewServerDecorations(viewId, true);

        // (a) Shading a view cancels client touch while keeping a shaded SSD titlebar drag alive.
        client.clearTouchEvents();
        comp.injectTouchDownGlobal(100, 0, 220.0, 200.0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QCOMPARE(comp.activeTouchPointCount(), 1u);

        QVERIFY(comp.setViewShaded(viewId, true));
        pumpSingle(client.display, comp);
        QCOMPARE(client.cancelCount, 1);
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        const ViewHot* shadedHot = comp.views().hot(viewId);
        QVERIFY(shadedHot != nullptr);
        const RectI tbGeom = comp.scene().globalGeometry(shadedHot->ssdTitleBarNode);
        QVERIFY(!tbGeom.isEmpty());
        const double tbX = static_cast<double>(tbGeom.x + 80);
        const double tbY = static_cast<double>(tbGeom.y + tbGeom.height / 2);
        const RectI startShadedGeom = shadedHot->geometry;

        comp.injectTouchDownGlobal(120, 0, tbX, tbY);
        comp.injectTouchFrame();
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        QVERIFY(comp.interactiveGrab().isTouchGrab);
        // Trigger syncViewVisibility() on the shaded view mid-drag. The shaded SSD grab must survive.
        QVERIFY(comp.setViewSticky(viewId, true));
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        QCOMPARE(comp.activeTouchPointCount(), 1u);
        comp.injectTouchMotionGlobal(130, 0, tbX + 50.0, tbY + 30.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(140, 0);
        comp.injectTouchFrame();
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QCOMPARE(comp.views().hot(viewId)->geometry.x, startShadedGeom.x + 50);
        QCOMPARE(comp.views().hot(viewId)->geometry.y, startShadedGeom.y + 30);
        QVERIFY(comp.setViewShaded(viewId, false));

        // (b) Animated minimize immediately cancels active touch even while minimize animation retains visibility.
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = true;
        comp.setEffectsConfig(fx);

        const RectI minGeom = comp.views().hot(viewId)->geometry;
        client.clearTouchEvents();
        comp.injectTouchDownGlobal(200, 0, static_cast<double>(minGeom.x + 80), static_cast<double>(minGeom.y + 80));
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QCOMPARE(comp.activeTouchPointCount(), 1u);

        QVERIFY(comp.setViewMinimized(viewId, true));
        pumpSingle(client.display, comp);
        QVERIFY(comp.hasActiveMinimizeTransform(viewId));
        QCOMPARE(client.cancelCount, 1);
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        fx.animationsEnabled = false;
        comp.setEffectsConfig(fx);
        QVERIFY(comp.setViewMinimized(viewId, false));

        // (c) Layer-surface touch down serial from the same client is rejected by xdg_toplevel.move.
        auto panel =
            client.createLayerSurface(comp, 1280, 40, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, ZWLR_LAYER_SHELL_V1_LAYER_TOP);
        QVERIFY(panel != nullptr);
        client.clearTouchEvents();
        comp.injectTouchDownGlobal(300, 0, 100.0, 20.0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.downs.size(), std::size_t{1});
        QCOMPARE(client.downs[0].surface, panel->surface);
        const std::uint32_t layerSerial = client.downs[0].serial;
        QVERIFY(layerSerial != 0u);

        xdg_toplevel_move(win->toplevel, client.seat, layerSerial);
        pumpSingle(client.display, comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QCOMPARE(client.cancelCount, 0);
        comp.injectTouchUp(310, 0);
        comp.injectTouchFrame();
        pumpSingle(client.display, comp);
        QCOMPARE(client.ups.size(), std::size_t{1});
        panel.reset();

        // (d) Client that binds wl_touch after touch down does not receive orphaned motion or up.
        TouchClient lateClient;
        QVERIFY(lateClient.connect(comp, /*bindTouchAutomatically=*/false));
        QVERIFY(lateClient.touch == nullptr);
        auto lateWin = lateClient.createWindow(comp, 300, 200, "late");
        QVERIFY(lateWin != nullptr);
        ViewId lateView;
        for (const ViewId vid : comp.views().ids()) {
            if (const ViewCold* vc = comp.views().cold(vid); vc && vc->title == "late") {
                lateView = vid;
                break;
            }
        }
        QVERIFY(lateView.isValid());
        QVERIFY(comp.setViewGeometry(lateView, RectI{650, 150, 300, 200}));

        comp.injectTouchDownGlobal(400, 0, 750.0, 220.0);
        comp.injectTouchFrame();
        pumpSingle(lateClient.display, comp);
        QCOMPARE(comp.activeTouchPointCount(), 1u);

        // Bind wl_touch while the finger is still down, then send motion and up.
        lateClient.bindTouch();
        pumpSingle(lateClient.display, comp);
        comp.injectTouchMotionGlobal(410, 0, 780.0, 240.0);
        comp.injectTouchFrame();
        comp.injectTouchUp(420, 0);
        comp.injectTouchFrame();
        pumpSingle(lateClient.display, comp);

        QVERIFY(lateClient.downs.empty());
        QVERIFY(lateClient.motions.empty());
        QVERIFY(lateClient.ups.empty());
        QCOMPARE(comp.activeTouchPointCount(), 0u);

        lateWin.reset();
        win.reset();
        comp.shutdown();
    }
};

QTEST_GUILESS_MAIN(TestTouchInput)
#include "test_touch_input.moc"
