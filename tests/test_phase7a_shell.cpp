// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <ipc/OutputsIpcTarget.h>
#include <placement/PhosphorHost.h>
#include <placement/PlacementController.h>

#include <PhosphorEngineRuntime/EngineRuntime.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/SettingsService.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorScreens/Manager.h>

#include "content-type-v1-client-protocol.h"
#include "ext-idle-notify-v1-client-protocol.h"
#include "ext-session-lock-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "security-context-v1-client-protocol.h"
#include "single-pixel-buffer-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define namespace namespace_
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#undef namespace
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
#include "ext-background-effect-v1-client-protocol.h"
#endif
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <QCoreApplication>
#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QPoint>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <linux/input-event-codes.h>
#include <memory>
#include <poll.h>
#include <set>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

using namespace Phosphor;

namespace Phase7aTest {

struct ScopedTestEnv
{
    struct SavedVar
    {
        QByteArray name;
        QByteArray value;
        bool wasSet = false;
    };

    QTemporaryDir dir;
    std::vector<SavedVar> saved;

    void setVar(const char* name, const QByteArray& value)
    {
        SavedVar sv;
        sv.name = name;
        sv.wasSet = qEnvironmentVariableIsSet(name);
        if (sv.wasSet) {
            sv.value = qgetenv(name);
        }
        saved.push_back(std::move(sv));
        qputenv(name, value);
    }

    void unsetVar(const char* name)
    {
        SavedVar sv;
        sv.name = name;
        sv.wasSet = qEnvironmentVariableIsSet(name);
        if (sv.wasSet) {
            sv.value = qgetenv(name);
        }
        saved.push_back(std::move(sv));
        qunsetenv(name);
    }

    ScopedTestEnv()
    {
        dir.setAutoRemove(true);
        if (dir.isValid()) {
            const QString base = dir.path();
            const QString runtime = base + QStringLiteral("/runtime");
            const QString home = base + QStringLiteral("/home");
            const QString config = base + QStringLiteral("/config");
            const QString cache = base + QStringLiteral("/cache");
            const QString data = base + QStringLiteral("/data");
            const QString state = base + QStringLiteral("/state");
            QDir().mkpath(runtime);
            QDir().mkpath(home);
            QDir().mkpath(config);
            QDir().mkpath(cache);
            QDir().mkpath(data);
            QDir().mkpath(state);
            ::chmod(runtime.toUtf8().constData(), 0700);
            setVar("XDG_RUNTIME_DIR", runtime.toUtf8());
            setVar("HOME", home.toUtf8());
            setVar("XDG_CONFIG_HOME", config.toUtf8());
            setVar("XDG_CACHE_HOME", cache.toUtf8());
            setVar("XDG_DATA_HOME", data.toUtf8());
            setVar("XDG_STATE_HOME", state.toUtf8());
            unsetVar("DBUS_SESSION_BUS_ADDRESS");
        }
    }

    ~ScopedTestEnv()
    {
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
            if (it->wasSet) {
                qputenv(it->name.constData(), it->value);
            } else {
                qunsetenv(it->name.constData());
            }
        }
    }
};

struct ClientConn
{
    wl_display* dpy = nullptr;
    wl_registry* reg = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_output* output = nullptr;
    xdg_wm_base* wmBase = nullptr;
    zwlr_layer_shell_v1* layerShell = nullptr;
    ext_session_lock_manager_v1* sessionLockMgr = nullptr;
    wp_security_context_manager_v1* securityCtxMgr = nullptr;
    wp_single_pixel_buffer_manager_v1* singlePixelMgr = nullptr;
    wp_viewporter* viewporter = nullptr;
    wp_fractional_scale_manager_v1* fractionalScaleMgr = nullptr;
    zxdg_decoration_manager_v1* decorationMgr = nullptr;
    wp_content_type_manager_v1* contentTypeMgr = nullptr;
    ext_idle_notifier_v1* idleNotifier = nullptr;
    zwp_idle_inhibit_manager_v1* idleInhibitMgr = nullptr;
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    ext_background_effect_manager_v1* bgEffectMgr = nullptr;
    std::uint32_t bgEffectCapabilities = 0xFFFFFFFFu;
    bool gotBgEffectCapabilities = false;
#endif
    std::set<std::string> advertisedGlobals;

    ~ClientConn()
    {
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        if (bgEffectMgr) {
            ext_background_effect_manager_v1_destroy(bgEffectMgr);
        }
#endif
        if (idleInhibitMgr) {
            zwp_idle_inhibit_manager_v1_destroy(idleInhibitMgr);
        }
        if (idleNotifier) {
            ext_idle_notifier_v1_destroy(idleNotifier);
        }
        if (contentTypeMgr) {
            wp_content_type_manager_v1_destroy(contentTypeMgr);
        }
        if (decorationMgr) {
            zxdg_decoration_manager_v1_destroy(decorationMgr);
        }
        if (fractionalScaleMgr) {
            wp_fractional_scale_manager_v1_destroy(fractionalScaleMgr);
        }
        if (viewporter) {
            wp_viewporter_destroy(viewporter);
        }
        if (singlePixelMgr) {
            wp_single_pixel_buffer_manager_v1_destroy(singlePixelMgr);
        }
        if (securityCtxMgr) {
            wp_security_context_manager_v1_destroy(securityCtxMgr);
        }
        if (sessionLockMgr) {
            ext_session_lock_manager_v1_destroy(sessionLockMgr);
        }
        if (layerShell) {
            zwlr_layer_shell_v1_destroy(layerShell);
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
        }
        if (output) {
            wl_output_destroy(output);
        }
        if (seat) {
            wl_seat_destroy(seat);
        }
        if (shm) {
            wl_shm_destroy(shm);
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
        }
        if (reg) {
            wl_registry_destroy(reg);
        }
        if (dpy) {
            wl_display_disconnect(dpy);
        }
    }

    bool connectToDisplay(wl_display* existingDpy)
    {
        dpy = existingDpy;
        if (!dpy) {
            return false;
        }
        reg = wl_display_get_registry(dpy);
        static const wl_registry_listener kRegListener = {
            .global =
                [](void* data, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                    auto* c = static_cast<ClientConn*>(data);
                    c->advertisedGlobals.insert(iface ? iface : "");
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        c->compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(r, name, &wl_compositor_interface, std::min(ver, 6u)));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        c->shm = static_cast<wl_shm*>(wl_registry_bind(r, name, &wl_shm_interface, 1));
                    } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
                        c->seat =
                            static_cast<wl_seat*>(wl_registry_bind(r, name, &wl_seat_interface, std::min(ver, 8u)));
                    } else if (std::strcmp(iface, wl_output_interface.name) == 0 && !c->output) {
                        c->output =
                            static_cast<wl_output*>(wl_registry_bind(r, name, &wl_output_interface, std::min(ver, 4u)));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        c->wmBase = static_cast<xdg_wm_base*>(
                            wl_registry_bind(r, name, &xdg_wm_base_interface, std::min(ver, 6u)));
                        static const xdg_wm_base_listener kWmListener = {
                            .ping =
                                [](void*, xdg_wm_base* base, std::uint32_t serial) {
                                    xdg_wm_base_pong(base, serial);
                                },
                        };
                        xdg_wm_base_add_listener(c->wmBase, &kWmListener, c);
                    } else if (std::strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
                        c->layerShell = static_cast<zwlr_layer_shell_v1*>(
                            wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, std::min(ver, 4u)));
                    } else if (std::strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
                        c->sessionLockMgr = static_cast<ext_session_lock_manager_v1*>(
                            wl_registry_bind(r, name, &ext_session_lock_manager_v1_interface, 1));
                    } else if (std::strcmp(iface, wp_security_context_manager_v1_interface.name) == 0) {
                        c->securityCtxMgr = static_cast<wp_security_context_manager_v1*>(
                            wl_registry_bind(r, name, &wp_security_context_manager_v1_interface, 1));
                    } else if (std::strcmp(iface, wp_single_pixel_buffer_manager_v1_interface.name) == 0) {
                        c->singlePixelMgr = static_cast<wp_single_pixel_buffer_manager_v1*>(
                            wl_registry_bind(r, name, &wp_single_pixel_buffer_manager_v1_interface, 1));
                    } else if (std::strcmp(iface, wp_viewporter_interface.name) == 0) {
                        c->viewporter =
                            static_cast<wp_viewporter*>(wl_registry_bind(r, name, &wp_viewporter_interface, 1));
                    } else if (std::strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
                        c->fractionalScaleMgr = static_cast<wp_fractional_scale_manager_v1*>(
                            wl_registry_bind(r, name, &wp_fractional_scale_manager_v1_interface, 1));
                    } else if (std::strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
                        c->decorationMgr = static_cast<zxdg_decoration_manager_v1*>(
                            wl_registry_bind(r, name, &zxdg_decoration_manager_v1_interface, 1));
                    } else if (std::strcmp(iface, wp_content_type_manager_v1_interface.name) == 0) {
                        c->contentTypeMgr = static_cast<wp_content_type_manager_v1*>(
                            wl_registry_bind(r, name, &wp_content_type_manager_v1_interface, 1));
                    } else if (std::strcmp(iface, ext_idle_notifier_v1_interface.name) == 0) {
                        c->idleNotifier = static_cast<ext_idle_notifier_v1*>(
                            wl_registry_bind(r, name, &ext_idle_notifier_v1_interface, std::min(ver, 2u)));
                    } else if (std::strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
                        c->idleInhibitMgr = static_cast<zwp_idle_inhibit_manager_v1*>(
                            wl_registry_bind(r, name, &zwp_idle_inhibit_manager_v1_interface, 1));
                    }
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
                    else if (std::strcmp(iface, ext_background_effect_manager_v1_interface.name) == 0) {
                        c->bgEffectMgr = static_cast<ext_background_effect_manager_v1*>(
                            wl_registry_bind(r, name, &ext_background_effect_manager_v1_interface, 1));
                        static const ext_background_effect_manager_v1_listener kBgListener = {
                            .capabilities =
                                [](void* d, ext_background_effect_manager_v1*, std::uint32_t caps) {
                                    auto* cc = static_cast<ClientConn*>(d);
                                    cc->bgEffectCapabilities = caps;
                                    cc->gotBgEffectCapabilities = true;
                                },
                        };
                        ext_background_effect_manager_v1_add_listener(c->bgEffectMgr, &kBgListener, c);
                    }
#endif
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(reg, &kRegListener, this);
        return true;
    }

    bool connect(const std::string& socketName)
    {
        return connectToDisplay(wl_display_connect(socketName.c_str()));
    }
};

void pump(Compositor& comp, std::initializer_list<ClientConn*> clients, int rounds = 6)
{
    for (int i = 0; i < rounds; ++i) {
        for (ClientConn* c : clients) {
            if (c && c->dpy) {
                wl_display_flush(c->dpy);
            }
        }
        comp.display().dispatchPending(0);
        comp.display().flushClients();
        for (ClientConn* c : clients) {
            if (!c || !c->dpy) {
                continue;
            }
            if (wl_display_prepare_read(c->dpy) == 0) {
                pollfd pfd{};
                pfd.fd = wl_display_get_fd(c->dpy);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 2) > 0 && (pfd.revents & POLLIN) != 0) {
                    (void)wl_display_read_events(c->dpy);
                } else {
                    wl_display_cancel_read(c->dpy);
                }
            }
            (void)wl_display_dispatch_pending(c->dpy);
        }
        QCoreApplication::processEvents();
    }
}

struct ShmBuf
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    int fd = -1;
    std::size_t size = 0;

    ~ShmBuf()
    {
        destroyBuffer();
        if (pool) {
            wl_shm_pool_destroy(pool);
        }
        if (fd >= 0) {
            ::close(fd);
        }
    }

    void destroyBuffer()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
    }

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h, std::uint32_t argb = 0xFF336699u)
    {
        const std::int32_t stride = w * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        fd = ::memfd_create("phosphor-p7a", MFD_CLOEXEC);
        if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            return false;
        }
        void* map = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(map);
        std::fill_n(px, static_cast<std::size_t>(w) * static_cast<std::size_t>(h), argb);
        ::munmap(map, size);

        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
        return buffer != nullptr;
    }
};

struct LayerSurfaceClient
{
    wl_surface* surface = nullptr;
    zwlr_layer_surface_v1* layerSurf = nullptr;
    std::uint32_t configuredSerial = 0;
    std::uint32_t configuredWidth = 0;
    std::uint32_t configuredHeight = 0;
    int configureCount = 0;
    bool closed = false;

    ~LayerSurfaceClient()
    {
        if (layerSurf) {
            zwlr_layer_surface_v1_destroy(layerSurf);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
    }

    void create(ClientConn& c, std::uint32_t layer, const char* ns)
    {
        createOn(c, c.output, layer, ns);
    }

    /// Creates the surface on @p output, or lets the compositor choose when it is null.
    void createOn(ClientConn& c, wl_output* output, std::uint32_t layer, const char* ns)
    {
        surface = wl_compositor_create_surface(c.compositor);
        layerSurf = zwlr_layer_shell_v1_get_layer_surface(c.layerShell, surface, output, layer, ns);
        static const zwlr_layer_surface_v1_listener kListener = {
            .configure =
                [](void* d, zwlr_layer_surface_v1*, std::uint32_t serial, std::uint32_t w, std::uint32_t h) {
                    auto* s = static_cast<LayerSurfaceClient*>(d);
                    s->configuredSerial = serial;
                    s->configuredWidth = w;
                    s->configuredHeight = h;
                    ++s->configureCount;
                },
            .closed =
                [](void* d, zwlr_layer_surface_v1*) {
                    auto* s = static_cast<LayerSurfaceClient*>(d);
                    s->closed = true;
                },
        };
        zwlr_layer_surface_v1_add_listener(layerSurf, &kListener, this);
    }
};

struct ToplevelClient
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    std::uint32_t configuredSerial = 0;
    std::int32_t configuredW = 0;
    std::int32_t configuredH = 0;
    int configureCount = 0;

    ~ToplevelClient()
    {
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
        }
        if (xdgSurf) {
            xdg_surface_destroy(xdgSurf);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
    }

    void create(ClientConn& c)
    {
        surface = wl_compositor_create_surface(c.compositor);
        xdgSurf = xdg_wm_base_get_xdg_surface(c.wmBase, surface);
        toplevel = xdg_surface_get_toplevel(xdgSurf);
        static const xdg_surface_listener kSurfListener = {
            .configure =
                [](void* d, xdg_surface*, std::uint32_t serial) {
                    auto* t = static_cast<ToplevelClient*>(d);
                    t->configuredSerial = serial;
                    ++t->configureCount;
                },
        };
        static const xdg_toplevel_listener kTlListener = {
            .configure =
                [](void* d, xdg_toplevel*, std::int32_t w, std::int32_t h, wl_array*) {
                    auto* t = static_cast<ToplevelClient*>(d);
                    t->configuredW = w;
                    t->configuredH = h;
                },
            .close = [](void*, xdg_toplevel*) { },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_surface_add_listener(xdgSurf, &kSurfListener, this);
        xdg_toplevel_add_listener(toplevel, &kTlListener, this);
    }
};

/// A popup of a layer surface.
struct PopupClient
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_popup* popup = nullptr;
    std::uint32_t configuredSerial = 0;

    ~PopupClient()
    {
        if (popup) {
            xdg_popup_destroy(popup);
        }
        if (xdgSurf) {
            xdg_surface_destroy(xdgSurf);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
    }

    /// Puts the top left corner of the popup at @p x and @p y of @p parent.
    void create(ClientConn& c, zwlr_layer_surface_v1* parent, int x, int y, int width, int height)
    {
        surface = wl_compositor_create_surface(c.compositor);
        xdgSurf = xdg_wm_base_get_xdg_surface(c.wmBase, surface);
        xdg_positioner* const positioner = xdg_wm_base_create_positioner(c.wmBase);
        xdg_positioner_set_size(positioner, width, height);
        xdg_positioner_set_anchor_rect(positioner, x, y, 1, 1);
        xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        popup = xdg_surface_get_popup(xdgSurf, nullptr, positioner);
        xdg_positioner_destroy(positioner);
        static const xdg_surface_listener kSurfListener = {
            .configure =
                [](void* d, xdg_surface*, std::uint32_t serial) {
                    static_cast<PopupClient*>(d)->configuredSerial = serial;
                },
        };
        static const xdg_popup_listener kPopupListener = {
            .configure = [](void*, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { },
            .popup_done = [](void*, xdg_popup*) { },
            .repositioned = [](void*, xdg_popup*, std::uint32_t) { },
        };
        xdg_surface_add_listener(xdgSurf, &kSurfListener, this);
        xdg_popup_add_listener(popup, &kPopupListener, this);
        zwlr_layer_surface_v1_get_popup(parent, popup);
        wl_surface_commit(surface);
    }
};

} // namespace Phase7aTest

using namespace Phase7aTest;

class TestPhase7aShell : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testLayerShellWorkAreaPopupAndFocus()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 1920;
        outSpec.height = 1080;
        outSpec.scale = 1.0;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        const auto outputIds = comp.outputs().ids();
        QVERIFY(!outputIds.empty());
        const OutputId outId = outputIds.front();

        PlacementControllerOptions opts;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());

        ClientConn c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});
        QVERIFY(c.layerShell != nullptr);

        // Regression test: non-exclusive (zone=0) layer created BEFORE an exclusive panel
        // must still be laid out inside the post-exclusive usable area (two-pass layout).
        LayerSurfaceClient nonExclOverlay;
        nonExclOverlay.create(c, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "non-excl-client");
        zwlr_layer_surface_v1_set_anchor(nonExclOverlay.layerSurf,
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
                                             | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_size(nonExclOverlay.layerSurf, 0, 0);
        zwlr_layer_surface_v1_set_exclusive_zone(nonExclOverlay.layerSurf, 0);
        zwlr_layer_surface_v1_set_keyboard_interactivity(nonExclOverlay.layerSurf,
                                                         ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND);
        wl_surface_commit(nonExclOverlay.surface);
        pump(comp, {&c});
        QCOMPARE(nonExclOverlay.configuredWidth, 1920u);
        QCOMPARE(nonExclOverlay.configuredHeight, 1080u);

        // Top panel: 40px tall, anchored TOP|LEFT|RIGHT, exclusiveZone=40.
        LayerSurfaceClient topBar;
        topBar.create(c, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "top-bar");
        zwlr_layer_surface_v1_set_anchor(topBar.layerSurf,
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                                             | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_size(topBar.layerSurf, 0, 40);
        zwlr_layer_surface_v1_set_exclusive_zone(topBar.layerSurf, 40);
        wl_surface_commit(topBar.surface);
        pump(comp, {&c});

        QVERIFY(topBar.configureCount >= 1);
        QCOMPARE(topBar.configuredWidth, 1920u);
        QCOMPARE(topBar.configuredHeight, 40u);

        ShmBuf barBuf;
        QVERIFY(barBuf.create(c.shm, 1920, 40));
        zwlr_layer_surface_v1_ack_configure(topBar.layerSurf, topBar.configuredSerial);
        wl_surface_attach(topBar.surface, barBuf.buffer, 0, 0);
        wl_surface_commit(topBar.surface);
        pump(comp, {&c});

        // Two-pass layout must reconfigure nonExclOverlay to avoid the 40px top panel.
        QCOMPARE(nonExclOverlay.configuredWidth, 1920u);
        QCOMPARE(nonExclOverlay.configuredHeight, 1040u);

        // Bottom dock: 400x32, anchored BOTTOM, exclusiveZone=32, marginBottom=4.
        LayerSurfaceClient bottomDock;
        bottomDock.create(c, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "bottom-dock");
        zwlr_layer_surface_v1_set_anchor(bottomDock.layerSurf, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
        zwlr_layer_surface_v1_set_size(bottomDock.layerSurf, 400, 32);
        zwlr_layer_surface_v1_set_margin(bottomDock.layerSurf, 0, 0, 4, 0);
        zwlr_layer_surface_v1_set_exclusive_zone(bottomDock.layerSurf, 32);
        wl_surface_commit(bottomDock.surface);
        pump(comp, {&c});

        QCOMPARE(bottomDock.configuredWidth, 400u);
        QCOMPARE(bottomDock.configuredHeight, 32u);

        ShmBuf dockBuf;
        QVERIFY(dockBuf.create(c.shm, 400, 32));
        zwlr_layer_surface_v1_ack_configure(bottomDock.layerSurf, bottomDock.configuredSerial);
        wl_surface_attach(bottomDock.surface, dockBuf.buffer, 0, 0);
        wl_surface_commit(bottomDock.surface);
        pump(comp, {&c});

        // Non-exclusive surface must now avoid both top (40) and bottom (36) panels.
        QCOMPARE(nonExclOverlay.configuredHeight, 1004u);

        // Map nonExclOverlay so we can verify ON_DEMAND focus survives unrelated layer commits.
        ShmBuf nonExclBuf;
        QVERIFY(nonExclBuf.create(c.shm, 1920, 1004));
        zwlr_layer_surface_v1_ack_configure(nonExclOverlay.layerSurf, nonExclOverlay.configuredSerial);
        wl_surface_attach(nonExclOverlay.surface, nonExclBuf.buffer, 0, 0);
        wl_surface_commit(nonExclOverlay.surface);
        pump(comp, {&c});

        const OutputHot* oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        QCOMPARE(oh->exclusiveInsets.top, 40);
        QCOMPARE(oh->exclusiveInsets.bottom, 36);
        QCOMPARE(oh->usableArea, (RectI{0, 40, 1920, 1004}));

        // Verify PhosphorHost & ScreenManager observe the panel-excluded work area.
        const auto hostSnap = placement.host()->outputSnapshot(PhosphorHost::toOutputId(outId));
        QVERIFY(hostSnap.has_value());
        QCOMPARE(hostSnap->workArea, QRectF(0, 40, 1920, 1004));
        QCOMPARE(placement.runtime()->screenManager()->screenAvailableGeometry(QStringLiteral("HEADLESS-1")),
                 QRect(0, 40, 1920, 1004));

        // Verify maximizing a toplevel uses usableArea rather than full output geometry.
        ToplevelClient win;
        win.create(c);
        wl_surface_commit(win.surface);
        pump(comp, {&c});
        ShmBuf winBuf;
        QVERIFY(winBuf.create(c.shm, 400, 300));
        xdg_surface_ack_configure(win.xdgSurf, win.configuredSerial);
        wl_surface_attach(win.surface, winBuf.buffer, 0, 0);
        wl_surface_commit(win.surface);
        pump(comp, {&c});

        const auto viewIds = comp.views().ids();
        QCOMPARE(viewIds.size(), std::size_t{1});
        const ViewId vid = viewIds.front();
        QVERIFY(comp.setViewMaximized(vid, true));
        pump(comp, {&c});
        QCOMPARE(win.configuredW, 1920);
        QCOMPARE(win.configuredH, 1004);

        // Clicking the ON_DEMAND layer surface focuses it, and an unrelated topBar commit preserves focus.
        comp.injectPointerMotionAbsolute(10, 500.0, 500.0);
        comp.injectPointerButton(11, BTN_LEFT, true);
        comp.injectPointerButton(12, BTN_LEFT, false);
        const SurfaceId onDemandFocus = comp.input().keyboardFocus();
        QVERIFY(onDemandFocus.isValid());
        const SurfaceHot* onDemandHot = comp.surfaces().hot(onDemandFocus);
        QVERIFY(onDemandHot != nullptr);
        QCOMPARE(onDemandHot->role, SurfaceRole::LayerSurface);
        wl_surface_commit(topBar.surface);
        pump(comp, {&c});
        QCOMPARE(comp.input().keyboardFocus(), onDemandFocus);

        // Destroy nonExclOverlay so remaining checks focus solely on topBar, bottomDock, and win.
        zwlr_layer_surface_v1_destroy(nonExclOverlay.layerSurf);
        nonExclOverlay.layerSurf = nullptr;
        pump(comp, {&c});

        // Verify zwlr_layer_surface_v1.get_popup + popup_done on layer destruction.
        wl_surface* popSurf = wl_compositor_create_surface(c.compositor);
        xdg_surface* popXdg = xdg_wm_base_get_xdg_surface(c.wmBase, popSurf);
        xdg_positioner* pos = xdg_wm_base_create_positioner(c.wmBase);
        xdg_positioner_set_size(pos, 120, 80);
        xdg_positioner_set_anchor_rect(pos, 10, 0, 20, 32);
        xdg_popup* pop = xdg_surface_get_popup(popXdg, nullptr, pos);
        auto cleanupPopup = qScopeGuard([&]() {
            if (pop) {
                xdg_popup_destroy(pop);
            }
            if (pos) {
                xdg_positioner_destroy(pos);
            }
            if (popXdg) {
                xdg_surface_destroy(popXdg);
            }
            if (popSurf) {
                wl_surface_destroy(popSurf);
            }
        });
        bool popupDone = false;
        static const xdg_popup_listener kPopListener = {
            .configure = [](void*, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { },
            .popup_done =
                [](void* d, xdg_popup*) {
                    *static_cast<bool*>(d) = true;
                },
            .repositioned = [](void*, xdg_popup*, std::uint32_t) { },
        };
        xdg_popup_add_listener(pop, &kPopListener, &popupDone);
        zwlr_layer_surface_v1_get_popup(bottomDock.layerSurf, pop);
        wl_surface_commit(popSurf);
        pump(comp, {&c});
        QVERIFY(!popupDone);

        // Verify EXCLUSIVE keyboard interactivity takes focus and resists focusView stealing.
        zwlr_layer_surface_v1_set_keyboard_interactivity(bottomDock.layerSurf,
                                                         ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        wl_surface_commit(bottomDock.surface);
        pump(comp, {&c});
        const SurfaceId dockSurfId = comp.input().keyboardFocus();
        QVERIFY(dockSurfId.isValid());
        const SurfaceHot* dockHot = comp.surfaces().hot(dockSurfId);
        QVERIFY(dockHot != nullptr);
        QCOMPARE(dockHot->role, SurfaceRole::LayerSurface);
        comp.focusView(vid);
        QCOMPARE(comp.input().keyboardFocus(), dockSurfId);

        // Destroy bottomDock -> popup_done fires, exclusive inset clears, focus returns to toplevel.
        zwlr_layer_surface_v1_destroy(bottomDock.layerSurf);
        bottomDock.layerSurf = nullptr;
        pump(comp, {&c});
        QVERIFY(popupDone);
        oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        QCOMPARE(oh->exclusiveInsets.bottom, 0);
        QCOMPARE(oh->usableArea, (RectI{0, 40, 1920, 1040}));
        const SurfaceId restoredFocus = comp.input().keyboardFocus();
        QVERIFY(restoredFocus.isValid());
        const SurfaceHot* restoredHot = comp.surfaces().hot(restoredFocus);
        QVERIFY(restoredHot != nullptr);
        QCOMPARE(restoredHot->role, SurfaceRole::XdgToplevel);

        // Removing the output sends closed to remaining layer surface.
        QVERIFY(comp.removeOutput(outId));
        pump(comp, {&c});
        QVERIFY(topBar.closed);

        placement.stop();
        comp.shutdown();
    }

    /// The compositor chooses the output of a layer surface when its client names none. That is the output that the
    /// user works on, and not the one that was connected first.
    void testLayerSurfaceWithNoOutputGoesToTheActiveOutput()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec left;
        left.name = "HEADLESS-1";
        left.width = 1920;
        left.height = 1080;
        OutputSpec right;
        right.name = "HEADLESS-2";
        right.x = 1920;
        right.width = 1280;
        right.height = 720;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{left, right})));
        const auto outputIds = comp.outputs().ids();
        QCOMPARE(outputIds.size(), std::size_t{2});
        const OutputId first = outputIds[0];
        const OutputId second = outputIds[1];

        ClientConn c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});
        QVERIFY(c.layerShell != nullptr);
        QVERIFY(c.output != nullptr);

        const auto outputOf = [&comp](const char* ns) {
            for (const LayerSurfaceId id : comp.layerSurfaces().ids()) {
                if (comp.layerSurfaces().cold(id)->namespaceName == ns) {
                    return comp.layerSurfaces().hot(id)->output;
                }
            }
            return OutputId{};
        };
        const auto pointAt = [&comp](OutputId id) {
            const RectI area = comp.outputs().hot(id)->logicalGeometry;
            comp.putPointerAt(area.x + area.width / 2.0, area.y + area.height / 2.0);
        };

        // With no active window, the output below the pointer.
        pointAt(second);
        QCOMPARE(comp.activeOutput(), second);
        LayerSurfaceClient below;
        below.createOn(c, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "below-pointer");
        zwlr_layer_surface_v1_set_size(below.layerSurf, 200, 100);
        wl_surface_commit(below.surface);
        pump(comp, {&c});
        QCOMPARE(outputOf("below-pointer"), second);
        QVERIFY(below.configureCount >= 1);

        // The surface keeps its output when another one becomes active.
        pointAt(first);
        QCOMPARE(comp.activeOutput(), first);
        pump(comp, {&c});
        QCOMPARE(outputOf("below-pointer"), second);
        LayerSurfaceClient other;
        other.createOn(c, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "other-output");
        pump(comp, {&c});
        QCOMPARE(outputOf("other-output"), first);

        // An output that the client names wins. The client bound one output.
        const OutputId named = comp.outputManager().outputIdFromResource(
            wl_client_get_object(wl_resource_get_client(comp.surfaces().cold(comp.surfaces().ids().front())->resource),
                                 wl_proxy_get_id(reinterpret_cast<wl_proxy*>(c.output))));
        QVERIFY(named.isValid());
        pointAt(named == first ? second : first);
        LayerSurfaceClient chosen;
        chosen.create(c, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "named-output");
        pump(comp, {&c});
        QCOMPARE(outputOf("named-output"), named);

        // The output of the active window comes before the one below the pointer.
        pointAt(first);
        ToplevelClient win;
        win.create(c);
        wl_surface_commit(win.surface);
        pump(comp, {&c});
        ShmBuf winBuf;
        QVERIFY(winBuf.create(c.shm, 400, 300));
        xdg_surface_ack_configure(win.xdgSurf, win.configuredSerial);
        wl_surface_attach(win.surface, winBuf.buffer, 0, 0);
        wl_surface_commit(win.surface);
        pump(comp, {&c});
        const ViewId active = comp.input().activeView();
        QVERIFY(active.isValid());
        QCOMPARE(comp.views().hot(active)->output, first);
        pointAt(second);
        LayerSurfaceClient beside;
        beside.createOn(c, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "active-window");
        pump(comp, {&c});
        QCOMPARE(outputOf("active-window"), first);

        comp.shutdown();
    }

    void testLayerSurfaceKeepsItsPlaceWhenItsBufferChangesSize_data()
    {
        constexpr std::uint32_t top = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
        constexpr std::uint32_t bottom = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
        constexpr std::uint32_t left = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
        constexpr std::uint32_t right = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        QTest::addColumn<std::uint32_t>("anchor");
        QTest::addColumn<int>("zone");
        // The corner of the surface on an output of 1280x720, with 200x100 and then with 300x160.
        QTest::addColumn<QPoint>("before");
        QTest::addColumn<QPoint>("after");
        QTest::newRow("top edge") << top << 40 << QPoint(540, 0) << QPoint(490, 0);
        QTest::newRow("bottom edge") << bottom << 40 << QPoint(540, 620) << QPoint(490, 560);
        QTest::newRow("left edge") << left << 40 << QPoint(0, 310) << QPoint(0, 280);
        QTest::newRow("right edge") << right << 40 << QPoint(1080, 310) << QPoint(980, 280);
        QTest::newRow("bottom right corner") << (bottom | right) << 0 << QPoint(1080, 620) << QPoint(980, 560);
        QTest::newRow("center") << 0u << 0 << QPoint(540, 310) << QPoint(490, 280);
        QTest::newRow("center, over the panels") << 0u << -1 << QPoint(540, 310) << QPoint(490, 280);
    }

    /// A layer surface keeps its edge or its center when a commit brings a buffer of another size. A client requests
    /// the new size in one commit and draws it in a later one, which changes no state of the layer. Its popup moves
    /// with it, and the work area of the windows stays the same.
    void testLayerSurfaceKeepsItsPlaceWhenItsBufferChangesSize()
    {
        QFETCH(const std::uint32_t, anchor);
        QFETCH(const int, zone);
        QFETCH(const QPoint, before);
        QFETCH(const QPoint, after);

        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 1280;
        spec.height = 720;
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        ClientConn c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});
        QVERIFY(c.layerShell != nullptr);

        LayerSurfaceClient panel;
        panel.create(c, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel");
        zwlr_layer_surface_v1_set_anchor(panel.layerSurf, anchor);
        zwlr_layer_surface_v1_set_exclusive_zone(panel.layerSurf, zone);
        zwlr_layer_surface_v1_set_size(panel.layerSurf, 200, 100);
        wl_surface_commit(panel.surface);
        pump(comp, {&c});
        ShmBuf small;
        QVERIFY(small.create(c.shm, 200, 100));
        zwlr_layer_surface_v1_ack_configure(panel.layerSurf, panel.configuredSerial);
        wl_surface_attach(panel.surface, small.buffer, 0, 0);
        wl_surface_commit(panel.surface);
        pump(comp, {&c});

        PopupClient popup;
        popup.create(c, panel.layerSurf, 10, 5, 60, 40);
        pump(comp, {&c});
        QVERIFY(popup.configuredSerial != 0);
        ShmBuf popupBuf;
        QVERIFY(popupBuf.create(c.shm, 60, 40));
        xdg_surface_ack_configure(popup.xdgSurf, popup.configuredSerial);
        wl_surface_attach(popup.surface, popupBuf.buffer, 0, 0);
        wl_surface_commit(popup.surface);
        pump(comp, {&c});

        QCOMPARE(comp.layerSurfaces().ids().size(), std::size_t{1});
        const LayerSurfaceId id = comp.layerSurfaces().ids().front();
        QCOMPARE(comp.xdgPopups().ids().size(), std::size_t{1});
        const XdgPopupId popupId = comp.xdgPopups().ids().front();
        const auto geometry = [&comp, id] {
            return comp.layerSurfaces().hot(id)->geometry;
        };
        const auto drawnAt = [&comp](SurfaceId surface) {
            return comp.scene().globalGeometry(comp.surfaces().hot(surface)->contentNode);
        };
        const auto verifyPlace = [&](const RectI& place) {
            QCOMPARE(geometry(), place);
            QCOMPARE(drawnAt(comp.layerSurfaces().hot(id)->surface), place);
            const RectI popupPlace{place.x + 10, place.y + 5, 60, 40};
            QCOMPARE(drawnAt(comp.xdgPopups().hot(popupId)->surface), popupPlace);
        };
        const RectI smallPlace{before.x(), before.y(), 200, 100};
        const RectI largePlace{after.x(), after.y(), 300, 160};
        verifyPlace(smallPlace);

        int workAreaChanges = 0;
        PlacementObserver observer;
        observer.userData = &workAreaChanges;
        observer.onOutputWorkAreaChanged = [](void* d, OutputId, const OutputHot&, const OutputCold&) {
            ++*static_cast<int*>(d);
        };
        comp.setPlacementObserver(observer);
        const auto resetObserver = qScopeGuard([&comp] {
            comp.setPlacementObserver(PlacementObserver{});
        });
        const OutputId output = comp.outputs().ids().front();
        const RectI workArea = comp.outputs().hot(output)->usableArea;

        // The request alone moves nothing, because the surface still has its old buffer.
        zwlr_layer_surface_v1_set_size(panel.layerSurf, 300, 160);
        wl_surface_commit(panel.surface);
        pump(comp, {&c});
        QCOMPARE(panel.configuredHeight, 160u);
        verifyPlace(smallPlace);

        ShmBuf large;
        QVERIFY(large.create(c.shm, 300, 160));
        zwlr_layer_surface_v1_ack_configure(panel.layerSurf, panel.configuredSerial);
        wl_surface_attach(panel.surface, large.buffer, 0, 0);
        wl_surface_commit(panel.surface);
        pump(comp, {&c});
        verifyPlace(largePlace);

        // An animation that changes only the drawn size. It gets no new configure, and the windows stay.
        const int configures = panel.configureCount;
        for (int frame = 0; frame < 5; ++frame) {
            wl_surface_attach(panel.surface, small.buffer, 0, 0);
            wl_surface_commit(panel.surface);
            pump(comp, {&c});
            verifyPlace(smallPlace);
            wl_surface_attach(panel.surface, large.buffer, 0, 0);
            wl_surface_commit(panel.surface);
            pump(comp, {&c});
            verifyPlace(largePlace);
        }
        QCOMPARE(panel.configureCount, configures);
        QCOMPARE(workAreaChanges, 0);
        QCOMPARE(comp.outputs().hot(output)->usableArea, workArea);

        comp.shutdown();
    }

    void testSessionLockLifecycleAndCrashSafety()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 1280;
        outSpec.height = 720;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        const auto outputIds = comp.outputs().ids();
        QVERIFY(!outputIds.empty());
        const OutputId outId = outputIds.front();

        // Register a global shortcut to verify it does not fire while session is locked.
        int shortcutHits = 0;
        comp.input().setCommandRunner(
            [](void* ud, const std::vector<std::string>&) {
                ++(*static_cast<int*>(ud));
            },
            &shortcutHits);
        comp.input().addUserCommandBind("lock-test-bind", ModNone, XKB_KEY_a, {"noop"});

        ClientConn c1;
        ClientConn c2;
        QVERIFY(c1.connect(comp.display().socketName()));
        QVERIFY(c2.connect(comp.display().socketName()));
        pump(comp, {&c1, &c2});
        QVERIFY(c1.sessionLockMgr != nullptr);
        QVERIFY(c2.sessionLockMgr != nullptr);

        // Regression test: an unparented xdg_popup commit raises invalid_popup_parent
        // and cannot map above m_layerLock.
        {
            ClientConn rogue;
            QVERIFY(rogue.connect(comp.display().socketName()));
            pump(comp, {&rogue});
            wl_surface* rSurf = wl_compositor_create_surface(rogue.compositor);
            xdg_surface* rXdg = xdg_wm_base_get_xdg_surface(rogue.wmBase, rSurf);
            xdg_positioner* rPos = xdg_wm_base_create_positioner(rogue.wmBase);
            xdg_positioner_set_size(rPos, 100, 100);
            xdg_positioner_set_anchor_rect(rPos, 0, 0, 10, 10);
            xdg_popup* rPop = xdg_surface_get_popup(rXdg, nullptr, rPos);
            auto cleanupRogue = qScopeGuard([&]() {
                xdg_popup_destroy(rPop);
                xdg_positioner_destroy(rPos);
                xdg_surface_destroy(rXdg);
                wl_surface_destroy(rSurf);
            });
            wl_surface_commit(rSurf);
            pump(comp, {&rogue});
            QCOMPARE(wl_display_get_error(rogue.dpy), EPROTO);
            const wl_interface* errIface = nullptr;
            std::uint32_t errId = 0;
            const std::uint32_t errCode = wl_display_get_protocol_error(rogue.dpy, &errIface, &errId);
            QVERIFY(errIface != nullptr);
            QCOMPARE(std::string(errIface->name), std::string("xdg_wm_base"));
            QCOMPARE(errCode, static_cast<std::uint32_t>(XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT));
        }

        // Lock with client 1.
        ext_session_lock_v1* lock1 = ext_session_lock_manager_v1_lock(c1.sessionLockMgr);
        static const ext_session_lock_v1_listener kLockListener = {
            .locked =
                [](void* d, ext_session_lock_v1*) {
                    static_cast<bool*>(d)[0] = true;
                },
            .finished =
                [](void* d, ext_session_lock_v1*) {
                    static_cast<bool*>(d)[1] = true;
                },
        };
        bool c1Flags[2] = {false, false};
        ext_session_lock_v1_add_listener(lock1, &kLockListener, c1Flags);

        // Competing lock with client 2 must receive finished.
        bool c2Flags[2] = {false, false};
        ext_session_lock_v1* lock2 = ext_session_lock_manager_v1_lock(c2.sessionLockMgr);
        ext_session_lock_v1_add_listener(lock2, &kLockListener, c2Flags);

        auto cleanupLock1 = qScopeGuard([&]() {
            if (lock1) {
                ext_session_lock_v1_destroy(lock1);
            }
        });
        auto cleanupLock2 = qScopeGuard([&]() {
            if (lock2) {
                ext_session_lock_v1_destroy(lock2);
            }
        });

        pump(comp, {&c1, &c2});
        QVERIFY(c1Flags[0]);
        QVERIFY(!c1Flags[1]);
        QVERIFY(!c2Flags[0]);
        QVERIFY(c2Flags[1]);
        QVERIFY(comp.isSessionLocked());

        // Destroying finished lock2 is valid.
        ext_session_lock_v1_destroy(lock2);
        lock2 = nullptr;
        pump(comp, {&c1, &c2});

        // Create lock surface on output 1, receive configure(1280, 720), ack and map.
        wl_surface* lockSurfWl = wl_compositor_create_surface(c1.compositor);
        ext_session_lock_surface_v1* lockSurf = ext_session_lock_v1_get_lock_surface(lock1, lockSurfWl, c1.output);
        auto cleanupLockSurf = qScopeGuard([&]() {
            if (lockSurf) {
                ext_session_lock_surface_v1_destroy(lockSurf);
            }
            if (lockSurfWl) {
                wl_surface_destroy(lockSurfWl);
            }
        });
        struct LockSurfState
        {
            std::uint32_t serial = 0;
            std::uint32_t w = 0;
            std::uint32_t h = 0;
        } lsState;
        static const ext_session_lock_surface_v1_listener kLsListener = {
            .configure =
                [](void* d, ext_session_lock_surface_v1*, std::uint32_t serial, std::uint32_t w, std::uint32_t h) {
                    auto* s = static_cast<LockSurfState*>(d);
                    s->serial = serial;
                    s->w = w;
                    s->h = h;
                },
        };
        ext_session_lock_surface_v1_add_listener(lockSurf, &kLsListener, &lsState);
        pump(comp, {&c1});
        QVERIFY(lsState.serial != 0);
        QCOMPARE(lsState.w, 1280u);
        QCOMPARE(lsState.h, 720u);

        // Regression test: resize output BEFORE client acks old serial 1280x720.
        // Client's in-flight commit matching its acked serial must succeed (not DIMENSIONS_MISMATCH).
        const std::uint32_t firstSerial = lsState.serial;
        QVERIFY(comp.resizeOutput(outId, 1600, 900, 1.0));
        pump(comp, {&c1});
        QCOMPARE(lsState.w, 1600u);
        QCOMPARE(lsState.h, 900u);

        ShmBuf lockBuf;
        QVERIFY(lockBuf.create(c1.shm, 1280, 720, 0xFF112233u));
        ext_session_lock_surface_v1_ack_configure(lockSurf, firstSerial);
        wl_surface_attach(lockSurfWl, lockBuf.buffer, 0, 0);
        wl_surface_commit(lockSurfWl);
        pump(comp, {&c1});
        QCOMPARE(wl_display_get_error(c1.dpy), 0);

        // Regression test: destroying the committed SHM wl_buffer and committing a damage update
        // must NOT trigger EXT_SESSION_LOCK_SURFACE_V1_ERROR_NULL_BUFFER.
        lockBuf.destroyBuffer();
        wl_surface_damage_buffer(lockSurfWl, 0, 0, 10, 10);
        wl_surface_commit(lockSurfWl);
        pump(comp, {&c1});
        QCOMPARE(wl_display_get_error(c1.dpy), 0);

        const SurfaceId lockFocus = comp.input().keyboardFocus();
        QVERIFY(lockFocus.isValid());
        const SurfaceHot* lockFocusHot = comp.surfaces().hot(lockFocus);
        QVERIFY(lockFocusHot != nullptr);
        QCOMPARE(lockFocusHot->role, SurfaceRole::SessionLock);

        // Global shortcut must NOT run while locked.
        comp.injectKey(100, KEY_A, true);
        comp.injectKey(110, KEY_A, false);
        QCOMPARE(shortcutHits, 0);

        // Regression test: unlock_and_destroy BEFORE destroying lockSurf, then immediately
        // lock again on the same output with client 2 -> must NOT fail with DUPLICATE_OUTPUT.
        ext_session_lock_v1_unlock_and_destroy(lock1);
        lock1 = nullptr;
        pump(comp, {&c1});
        QVERIFY(!comp.isSessionLocked());

        // Now global shortcut works again.
        comp.injectKey(200, KEY_A, true);
        comp.injectKey(210, KEY_A, false);
        QCOMPARE(shortcutHits, 1);

        {
            bool relockFlags[2] = {false, false};
            ext_session_lock_v1* relock = ext_session_lock_manager_v1_lock(c2.sessionLockMgr);
            ext_session_lock_v1_add_listener(relock, &kLockListener, relockFlags);
            pump(comp, {&c2});
            QVERIFY(relockFlags[0]);
            wl_surface* ls2Wl = wl_compositor_create_surface(c2.compositor);
            ext_session_lock_surface_v1* ls2 = ext_session_lock_v1_get_lock_surface(relock, ls2Wl, c2.output);
            auto cleanupRelock = qScopeGuard([&]() {
                ext_session_lock_surface_v1_destroy(ls2);
                wl_surface_destroy(ls2Wl);
                ext_session_lock_v1_unlock_and_destroy(relock);
            });
            pump(comp, {&c2});
            QCOMPARE(wl_display_get_error(c2.dpy), 0);
        }
        pump(comp, {&c1, &c2});
        QVERIFY(!comp.isSessionLocked());

        // Now destroy c1's old lockSurf cleanly.
        ext_session_lock_surface_v1_destroy(lockSurf);
        lockSurf = nullptr;
        wl_surface_destroy(lockSurfWl);
        lockSurfWl = nullptr;
        pump(comp, {&c1});

        // Lock again and abruptly disconnect the locking client without unlock_and_destroy.
        // The session must remain locked behind an opaque black backdrop.
        {
            auto crashClient = std::make_unique<ClientConn>();
            QVERIFY(crashClient->connect(comp.display().socketName()));
            pump(comp, {crashClient.get()});
            bool crashFlags[2] = {false, false};
            ext_session_lock_v1* crashLock = ext_session_lock_manager_v1_lock(crashClient->sessionLockMgr);
            ext_session_lock_v1_add_listener(crashLock, &kLockListener, crashFlags);
            pump(comp, {crashClient.get()});
            QVERIFY(crashFlags[0]);
            QVERIFY(comp.isSessionLocked());
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(crashLock));
        }
        pump(comp, {&c1, &c2});
        QVERIFY(comp.isSessionLocked());

        // Verify frame plan contains the opaque black backdrop covering the output.
        comp.tickFrame(300);
        OutputFramePlan plan(comp.frameArena().resource());
        comp.buildOutputPlan(outId, 1, plan);
        bool foundBlackBackdrop = false;
        for (const QuadDrawItem& item : plan.draws) {
            if (item.op == DrawOpKind::SolidRect && item.opaque && item.colorRgba[0] == 0.0f
                && item.colorRgba[1] == 0.0f && item.colorRgba[2] == 0.0f && item.colorRgba[3] == 1.0f
                && item.dstPixels.width == 1600 && item.dstPixels.height == 900) {
                foundBlackBackdrop = true;
            }
        }
        QVERIFY(foundBlackBackdrop);

        comp.shutdown();
    }

    void testSecurityContextSandboxing()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 800;
        outSpec.height = 600;

        Compositor comp;
        comp.setTestMode(true);
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));

        ClientConn launcher;
        QVERIFY(launcher.connect(comp.display().socketName()));
        pump(comp, {&launcher});
        QVERIFY(launcher.securityCtxMgr != nullptr);

        // Create a Unix listening socket and close_fd pipe with RAII cleanup.
        const QString sandboxSockPath = env.dir.path() + QStringLiteral("/sandbox.sock");
        int listenFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int closePipe[2] = {-1, -1};
        auto cleanupFds = qScopeGuard([&]() {
            if (listenFd >= 0) {
                ::close(listenFd);
            }
            if (closePipe[0] >= 0) {
                ::close(closePipe[0]);
            }
            if (closePipe[1] >= 0) {
                ::close(closePipe[1]);
            }
        });
        QVERIFY(listenFd >= 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const QByteArray sockUtf8 = sandboxSockPath.toUtf8();
        QVERIFY(static_cast<std::size_t>(sockUtf8.size()) < sizeof(addr.sun_path));
        std::memcpy(addr.sun_path, sockUtf8.constData(), static_cast<std::size_t>(sockUtf8.size()) + 1);
        QCOMPARE(::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        QCOMPARE(::listen(listenFd, 4), 0);
        QCOMPARE(::pipe2(closePipe, O_CLOEXEC), 0);

        wp_security_context_v1* ctx =
            wp_security_context_manager_v1_create_listener(launcher.securityCtxMgr, listenFd, closePipe[0]);
        auto cleanupCtx = qScopeGuard([&]() {
            if (ctx) {
                wp_security_context_v1_destroy(ctx);
            }
        });
        ::close(listenFd);
        listenFd = -1;
        ::close(closePipe[0]);
        closePipe[0] = -1;
        wp_security_context_v1_set_sandbox_engine(ctx, "flatpak");
        wp_security_context_v1_set_app_id(ctx, "org.example.Sandboxed");
        wp_security_context_v1_set_instance_id(ctx, "inst-42");
        wp_security_context_v1_commit(ctx);
        wp_security_context_v1_destroy(ctx);
        ctx = nullptr;
        pump(comp, {&launcher});
        QCOMPARE(comp.securityContext().activeListenerCount(), std::size_t{1});

        // Connect a sandboxed Wayland client over the sandboxed socket.
        int clientFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        auto cleanupClientFd = qScopeGuard([&]() {
            if (clientFd >= 0) {
                ::close(clientFd);
            }
        });
        QVERIFY(clientFd >= 0);
        QCOMPARE(::connect(clientFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

        ClientConn sandboxed;
        wl_display* sandboxDpy = wl_display_connect_to_fd(clientFd);
        QVERIFY(sandboxDpy != nullptr);
        clientFd = -1; // Ownership transferred to wl_display.
        QVERIFY(sandboxed.connectToDisplay(sandboxDpy));
        pump(comp, {&launcher, &sandboxed}, 10);
        QCOMPARE(wl_display_get_error(sandboxed.dpy), 0);

        // Privileged globals must not be advertised to the sandboxed client.
        QVERIFY(sandboxed.advertisedGlobals.count("wl_compositor") == 1);
        QVERIFY(sandboxed.advertisedGlobals.count("zwlr_layer_shell_v1") == 1);
        QVERIFY(sandboxed.advertisedGlobals.count("ext_session_lock_manager_v1") == 0);
        QVERIFY(sandboxed.advertisedGlobals.count("wp_security_context_manager_v1") == 0);
        QVERIFY(sandboxed.advertisedGlobals.count("zwp_virtual_keyboard_manager_v1") == 0);
        QVERIFY(sandboxed.advertisedGlobals.count("zwlr_virtual_pointer_manager_v1") == 0);

        // Sandboxed client attempting OVERLAY layer must receive EPROTO.
        QVERIFY(sandboxed.layerShell != nullptr);
        wl_surface* badSurf = wl_compositor_create_surface(sandboxed.compositor);
        zwlr_layer_surface_v1* badLayer = zwlr_layer_shell_v1_get_layer_surface(
            sandboxed.layerShell, badSurf, sandboxed.output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "denied");
        auto cleanupBad = qScopeGuard([&]() {
            zwlr_layer_surface_v1_destroy(badLayer);
            wl_surface_destroy(badSurf);
        });
        pump(comp, {&sandboxed});
        QCOMPARE(wl_display_get_error(sandboxed.dpy), EPROTO);

        // Closing the write end of close_fd tears down the security-context listener.
        ::close(closePipe[1]);
        closePipe[1] = -1;
        pump(comp, {&launcher});
        QCOMPARE(comp.securityContext().activeListenerCount(), std::size_t{0});

        comp.shutdown();
    }

    void testSinglePixelViewporterAndFractionalScale()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 600;
        outSpec.height = 450;
        outSpec.scale = 1.5;

        GpuDevice gpu;
        QVERIFY(gpu.initVulkan(/*enableValidation=*/false));
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        renderer.attachCompositor(comp);
        const auto outputIds = comp.outputs().ids();
        QVERIFY(!outputIds.empty());
        const OutputId outId = outputIds.front();
        renderer.onOutputAdded(outId, outSpec.width, outSpec.height);

        ClientConn c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});
        QVERIFY(c.singlePixelMgr != nullptr);
        QVERIFY(c.viewporter != nullptr);
        QVERIFY(c.fractionalScaleMgr != nullptr);

        // Create toplevel with single-pixel red buffer scaled to 200x100 via wp_viewport.
        ToplevelClient win;
        win.create(c);
        wp_fractional_scale_v1* fsObj =
            wp_fractional_scale_manager_v1_get_fractional_scale(c.fractionalScaleMgr, win.surface);
        wp_viewport* vp = nullptr;
        wl_buffer* redBuf = nullptr;
        auto cleanupObjs = qScopeGuard([&]() {
            if (redBuf) {
                wl_buffer_destroy(redBuf);
            }
            if (vp) {
                wp_viewport_destroy(vp);
            }
            if (fsObj) {
                wp_fractional_scale_v1_destroy(fsObj);
            }
            renderer.detachCompositor(comp);
            comp.shutdown();
            renderer.shutdown();
            gpu.shutdown();
        });

        std::uint32_t preferredScale120 = 0;
        static const wp_fractional_scale_v1_listener kFsListener = {
            .preferred_scale =
                [](void* d, wp_fractional_scale_v1*, std::uint32_t s) {
                    *static_cast<std::uint32_t*>(d) = s;
                },
        };
        wp_fractional_scale_v1_add_listener(fsObj, &kFsListener, &preferredScale120);

        wl_surface_commit(win.surface);
        pump(comp, {&c});
        QCOMPARE(preferredScale120, 180u);

        vp = wp_viewporter_get_viewport(c.viewporter, win.surface);
        wp_viewport_set_destination(vp, 200, 100);
        redBuf = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(c.singlePixelMgr,
                                                                          std::numeric_limits<std::uint32_t>::max(), 0,
                                                                          0, std::numeric_limits<std::uint32_t>::max());
        xdg_surface_ack_configure(win.xdgSurf, win.configuredSerial);
        wl_surface_attach(win.surface, redBuf, 0, 0);
        wl_surface_commit(win.surface);
        pump(comp, {&c});

        const auto viewIds = comp.views().ids();
        QVERIFY(!viewIds.empty());
        const ViewHot* vh = comp.views().hot(viewIds.front());
        QVERIFY(vh != nullptr);
        const SurfaceId sid = vh->surface;
        const SurfaceHot* sh = comp.surfaces().hot(sid);
        QVERIFY(sh != nullptr);
        QVERIFY(sh->committed.isSinglePixel);
        QVERIFY(!sh->committed.shmUploadNeeded);
        QCOMPARE(sh->committed.surfaceWidth, 200);
        QCOMPARE(sh->committed.surfaceHeight, 100);

        // Verify SolidRect fast path in frame plan (no GPU texture allocation).
        comp.tickFrame(10);
        OutputFramePlan plan(comp.frameArena().resource());
        comp.buildOutputPlan(outId, 99, plan);
        QVERIFY(!plan.draws.empty());
        QCOMPARE(plan.draws[0].op, DrawOpKind::SolidRect);
        QVERIFY(plan.draws[0].opaque);
        QVERIFY(plan.draws[0].colorRgba[0] > 0.99f);
        QVERIFY(plan.draws[0].colorRgba[1] < 0.01f);
        QVERIFY(plan.draws[0].colorRgba[2] < 0.01f);

        // Render through Vulkan Renderer and verify rendered pixels are red.
        QVERIFY(renderer.renderFrame(comp, 20, /*forceRenderAll=*/true));
        QImage img;
        QVERIFY(renderer.captureOutput(comp, outId, img));
        QVERIFY(!img.isNull());
        QVERIFY(img.width() > 50 && img.height() > 50);
        const QRgb sample = img.pixel(50, 50);
        QVERIFY(qRed(sample) >= 250);
        QVERIFY(qGreen(sample) <= 5);
        QVERIFY(qBlue(sample) <= 5);

        // Attach a 100x100 SHM buffer and crop with wp_viewport.set_source(10, 20, 40, 30) without dest.
        ShmBuf shmBuf;
        QVERIFY(shmBuf.create(c.shm, 100, 100, 0xFF00FF00u));
        wp_viewport_set_destination(vp, -1, -1);
        wp_viewport_set_source(vp, wl_fixed_from_int(10), wl_fixed_from_int(20), wl_fixed_from_int(40),
                               wl_fixed_from_int(30));
        wl_surface_attach(win.surface, shmBuf.buffer, 0, 0);
        wl_surface_commit(win.surface);
        pump(comp, {&c});

        sh = comp.surfaces().hot(sid);
        QVERIFY(sh != nullptr);
        QCOMPARE(sh->committed.surfaceWidth, 40);
        QCOMPARE(sh->committed.surfaceHeight, 30);
        comp.tickFrame(30);
        OutputFramePlan cropPlan(comp.frameArena().resource());
        comp.buildOutputPlan(outId, 100, cropPlan);
        QVERIFY(!cropPlan.draws.empty());
        QCOMPARE(cropPlan.draws[0].op, DrawOpKind::TexturedSurface);
        QVERIFY(std::abs(cropPlan.draws[0].srcUv[0] - 0.1f) < 1e-4f);
        QVERIFY(std::abs(cropPlan.draws[0].srcUv[1] - 0.2f) < 1e-4f);
        QVERIFY(std::abs(cropPlan.draws[0].srcUv[2] - 0.5f) < 1e-4f);
        QVERIFY(std::abs(cropPlan.draws[0].srcUv[3] - 0.5f) < 1e-4f);

        // Changing output scale to 2.0 updates preferred_scale to 240.
        QVERIFY(comp.setOutputScale(outId, 2.0));
        pump(comp, {&c});
        QCOMPARE(preferredScale120, 240u);
    }

    void testXdgDecorationContentTypeAndBackgroundEffect()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 800;
        outSpec.height = 600;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));

        ClientConn c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});
        QVERIFY(c.decorationMgr != nullptr);
        QVERIFY(c.contentTypeMgr != nullptr);
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        QVERIFY(c.bgEffectMgr != nullptr);
        QVERIFY(c.gotBgEffectCapabilities);
        QCOMPARE(c.bgEffectCapabilities, static_cast<std::uint32_t>(EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR));
#endif

        ToplevelClient win;
        win.create(c);
        zxdg_toplevel_decoration_v1* dec =
            zxdg_decoration_manager_v1_get_toplevel_decoration(c.decorationMgr, win.toplevel);
        wp_content_type_v1* ct = wp_content_type_manager_v1_get_surface_content_type(c.contentTypeMgr, win.surface);
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        ext_background_effect_surface_v1* bgEff =
            ext_background_effect_manager_v1_get_background_effect(c.bgEffectMgr, win.surface);
#endif
        auto cleanupExts = qScopeGuard([&]() {
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
            if (bgEff) {
                ext_background_effect_surface_v1_destroy(bgEff);
            }
#endif
            if (ct) {
                wp_content_type_v1_destroy(ct);
            }
            if (dec) {
                zxdg_toplevel_decoration_v1_destroy(dec);
            }
        });

        std::vector<std::uint32_t> decModes;
        static const zxdg_toplevel_decoration_v1_listener kDecListener = {
            .configure =
                [](void* d, zxdg_toplevel_decoration_v1*, std::uint32_t mode) {
                    static_cast<std::vector<std::uint32_t>*>(d)->push_back(mode);
                },
        };
        zxdg_toplevel_decoration_v1_add_listener(dec, &kDecListener, &decModes);
        wp_content_type_v1_set_content_type(ct, WP_CONTENT_TYPE_V1_TYPE_VIDEO);

#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        wl_region* blurReg = wl_compositor_create_region(c.compositor);
        wl_region_add(blurReg, 5, 5, 100, 80);
        ext_background_effect_surface_v1_set_blur_region(bgEff, blurReg);
        wl_region_destroy(blurReg);
#endif

        wl_surface_commit(win.surface);
        pump(comp, {&c});

        QVERIFY(!decModes.empty());
        QCOMPARE(decModes.back(), static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE));

        // Requesting CLIENT_SIDE while in ServerSide policy still configures SERVER_SIDE.
        zxdg_toplevel_decoration_v1_set_mode(dec, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
        pump(comp, {&c});
        QVERIFY(decModes.size() >= 2);
        QCOMPARE(decModes.back(), static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE));

        // Switching compositor policy to ClientSide reconfigures active decorations to CLIENT_SIDE.
        comp.setDecorationMode(DecorationMode::ClientSide);
        pump(comp, {&c});
        QVERIFY(decModes.size() >= 3);
        QCOMPARE(decModes.back(), static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE));

        const auto viewIds = comp.views().ids();
        QVERIFY(!viewIds.empty());
        const ViewHot* vh = comp.views().hot(viewIds.front());
        QVERIFY(vh != nullptr);
        const SurfaceId sid = vh->surface;
        const SurfaceHot* sh = comp.surfaces().hot(sid);
        const SurfaceCold* sc = comp.surfaces().cold(sid);
        QVERIFY(sh != nullptr && sc != nullptr);
        QCOMPARE(sh->committed.contentType, static_cast<std::uint32_t>(WP_CONTENT_TYPE_V1_TYPE_VIDEO));
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        QVERIFY(sh->committed.hasBlurRegion);
        QCOMPARE(sc->committedRegions.blurRegion.rects().size(), std::size_t{1});
        ext_background_effect_surface_v1_destroy(bgEff);
        bgEff = nullptr;
#endif

        wp_content_type_v1_destroy(ct);
        ct = nullptr;
        wl_surface_commit(win.surface);
        pump(comp, {&c});
        sh = comp.surfaces().hot(sid);
        QVERIFY(sh != nullptr);
        QCOMPARE(sh->committed.contentType, static_cast<std::uint32_t>(WP_CONTENT_TYPE_V1_TYPE_NONE));
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        QVERIFY(!sh->committed.hasBlurRegion);
#endif

        zxdg_toplevel_decoration_v1_destroy(dec);
        dec = nullptr;

        // Invalid decoration mode must raise ZXDG_TOPLEVEL_DECORATION_V1_ERROR_INVALID_MODE.
        {
            ClientConn bad;
            QVERIFY(bad.connect(comp.display().socketName()));
            pump(comp, {&bad});
            ToplevelClient badWin;
            badWin.create(bad);
            zxdg_toplevel_decoration_v1* badDec =
                zxdg_decoration_manager_v1_get_toplevel_decoration(bad.decorationMgr, badWin.toplevel);
            auto cleanupBadDec = qScopeGuard([&]() {
                zxdg_toplevel_decoration_v1_destroy(badDec);
            });
            zxdg_toplevel_decoration_v1_set_mode(badDec, 99);
            pump(comp, {&bad});
            QCOMPARE(wl_display_get_error(bad.dpy), EPROTO);
            const wl_interface* errIface = nullptr;
            std::uint32_t errId = 0;
            const std::uint32_t errCode = wl_display_get_protocol_error(bad.dpy, &errIface, &errId);
            QVERIFY(errIface != nullptr);
            QCOMPARE(std::string(errIface->name), std::string("zxdg_toplevel_decoration_v1"));
            QCOMPARE(errCode, static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_ERROR_INVALID_MODE));
        }

        comp.shutdown();
    }

    void testIdleNotifyInhibitAndRuntimeIdleSource()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 800;
        outSpec.height = 600;

        Compositor comp;
        constexpr std::uint64_t kT0 = 10'000'000'000ULL;
        comp.setClockOverrideNs(kT0);
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));

        PlacementControllerOptions opts;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());

        // End-to-end EngineRuntime -> PhosphorIdleSource regression test (verifies ms units).
        QVERIFY(placement.runtime() != nullptr);
        QVERIFY(placement.runtime()->settings() != nullptr);
        QVERIFY(placement.runtime()->settingsService() != nullptr);
        placement.runtime()->settings()->setDecorationPauseWhenIdle(true);
        QCoreApplication::processEvents();
        const int timeoutSec = placement.runtime()->settings()->decorationIdleTimeoutSec();
        QVERIFY(timeoutSec > 0);
        QSignalSpy sessionIdleSpy(placement.runtime()->settingsService(),
                                  &PhosphorEngineRuntime::SettingsService::sessionIdleChanged);

        // One second before the configured timeout must not fire idle yet.
        const std::uint64_t kTBefore = kT0 + static_cast<std::uint64_t>(timeoutSec - 1) * 1'000'000'000ULL;
        comp.setClockOverrideNs(kTBefore);
        comp.tickFrame(1);
        QCoreApplication::processEvents();
        QCOMPARE(sessionIdleSpy.count(), 0);

        // One second past the configured timeout must fire idle (proving ms units, not 1000x seconds).
        const std::uint64_t kTCreate = kT0 + static_cast<std::uint64_t>(timeoutSec + 1) * 1'000'000'000ULL;
        comp.setClockOverrideNs(kTCreate);
        comp.tickFrame(2);
        QCoreApplication::processEvents();
        QCOMPARE(sessionIdleSpy.count(), 1);
        QCOMPARE(sessionIdleSpy.last().at(0).toBool(), true);

        // User activity resumes EngineRuntime session idle state.
        comp.injectPointerMotionAbsolute(10, 50.0, 50.0);
        QCoreApplication::processEvents();
        QCOMPARE(sessionIdleSpy.last().at(0).toBool(), false);

        ClientConn c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});
        QVERIFY(c.idleNotifier != nullptr);
        QVERIFY(c.idleInhibitMgr != nullptr);

        // Map a visible toplevel and attach an idle inhibitor to it.
        ToplevelClient win;
        win.create(c);
        wl_surface_commit(win.surface);
        pump(comp, {&c});
        ShmBuf buf;
        QVERIFY(buf.create(c.shm, 200, 200));
        xdg_surface_ack_configure(win.xdgSurf, win.configuredSerial);
        wl_surface_attach(win.surface, buf.buffer, 0, 0);
        wl_surface_commit(win.surface);
        pump(comp, {&c});
        comp.tickFrame(3);

        zwp_idle_inhibitor_v1* inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(c.idleInhibitMgr, win.surface);
        ext_idle_notification_v1* inhibitableNotif = nullptr;
#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
        ext_idle_notification_v1* inputOnlyNotif = nullptr;
#endif
        auto cleanupIdle = qScopeGuard([&]() {
            if (inhibitor) {
                zwp_idle_inhibitor_v1_destroy(inhibitor);
            }
            if (inhibitableNotif) {
                ext_idle_notification_v1_destroy(inhibitableNotif);
            }
#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
            if (inputOnlyNotif) {
                ext_idle_notification_v1_destroy(inputOnlyNotif);
            }
#endif
        });

        struct IdleCounters
        {
            int idled = 0;
            int resumed = 0;
        } inhibitableState, inputOnlyState;
        static const ext_idle_notification_v1_listener kIdleListener = {
            .idled =
                [](void* d, ext_idle_notification_v1*) {
                    ++static_cast<IdleCounters*>(d)->idled;
                },
            .resumed =
                [](void* d, ext_idle_notification_v1*) {
                    ++static_cast<IdleCounters*>(d)->resumed;
                },
        };

        inhibitableNotif = ext_idle_notifier_v1_get_idle_notification(c.idleNotifier, 5000, c.seat);
        ext_idle_notification_v1_add_listener(inhibitableNotif, &kIdleListener, &inhibitableState);
#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
        inputOnlyNotif = ext_idle_notifier_v1_get_input_idle_notification(c.idleNotifier, 5000, c.seat);
        ext_idle_notification_v1_add_listener(inputOnlyNotif, &kIdleListener, &inputOnlyState);
#endif
        pump(comp, {&c});

        QVERIFY(comp.idle().isInhibited());
        // Freshly created notifications must start non-idle.
        QCOMPARE(inhibitableState.idled, 0);
        QCOMPARE(inputOnlyState.idled, 0);

        // Advance clock by 6 seconds while inhibitor is active:
        // input-only fires idled, inhibitable does not.
        comp.setClockOverrideNs(kTCreate + 6'000'000'000ULL);
        comp.advanceIdleTimers(kTCreate + 6'000'000'000ULL);
        pump(comp, {&c});
#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
        QCOMPARE(inputOnlyState.idled, 1);
        QCOMPARE(inputOnlyState.resumed, 0);
#endif
        QCOMPARE(inhibitableState.idled, 0);

        // Destroy inhibitor and advance 6 more seconds -> inhibitable fires idled.
        zwp_idle_inhibitor_v1_destroy(inhibitor);
        inhibitor = nullptr;
        pump(comp, {&c});
        QVERIFY(!comp.idle().isInhibited());
        comp.setClockOverrideNs(kTCreate + 12'000'000'000ULL);
        comp.advanceIdleTimers(kTCreate + 12'000'000'000ULL);
        pump(comp, {&c});
        QCOMPARE(inhibitableState.idled, 1);
#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
        QCOMPARE(inputOnlyState.idled, 1);
#endif

        // Inject user activity -> notifications fire resumed once.
        comp.injectPointerMotionAbsolute(100, 100.0, 100.0);
        pump(comp, {&c});
        QCOMPARE(inhibitableState.resumed, 1);
#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
        QCOMPARE(inputOnlyState.resumed, 1);
#endif

        placement.stop();
        comp.shutdown();
    }

    void testOutputsIpcTarget()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec outSpec;
        outSpec.name = "DP-1";
        outSpec.width = 1920;
        outSpec.height = 1080;
        outSpec.scale = 1.0;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        const auto outputIds = comp.outputs().ids();
        QVERIFY(!outputIds.empty());
        const OutputId outId = outputIds.front();

        PlacementControllerOptions opts;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());

        PhosphorIpc::IpcRouter router;
        OutputsIpcTarget outputsTarget(&comp, &placement, &router);
        QVERIFY(router.registerTarget(QStringLiteral("outputs"), &outputsTarget));

        QSignalSpy changedSpy(&outputsTarget, &OutputsIpcTarget::outputChanged);
        QSignalSpy addedSpy(&outputsTarget, &OutputsIpcTarget::outputAdded);
        QSignalSpy removedSpy(&outputsTarget, &OutputsIpcTarget::outputRemoved);

        const QVariantList initial = outputsTarget.list();
        QCOMPARE(initial.size(), 1);
        QCOMPARE(initial[0].toMap().value(QStringLiteral("name")).toString(), QStringLiteral("DP-1"));
        QCOMPARE(initial[0].toMap().value(QStringLiteral("pixelWidth")).toInt(), 1920);

        QVERIFY(outputsTarget.setMode(QStringLiteral("DP-1"), 2560, 1440, 144000));
        const OutputHot* oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        QCOMPARE(oh->pixelWidth, 2560);
        QCOMPARE(oh->pixelHeight, 1440);
        QCOMPARE(oh->refreshMilliHz, 144000);

        QVERIFY(outputsTarget.setScale(QStringLiteral("DP-1"), 2.0));
        oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        QCOMPARE(oh->logicalGeometry.width, 1280);
        QCOMPARE(oh->logicalGeometry.height, 720);

        QVERIFY(outputsTarget.setTransform(QStringLiteral("DP-1"), QStringLiteral("90")));
        oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        QCOMPARE(oh->transform, 1);
        QCOMPARE(oh->logicalGeometry.width, 720);
        QCOMPARE(oh->logicalGeometry.height, 1280);

        // Regression test: changing scale on a rotated output must preserve swapped logical orientation.
        QVERIFY(outputsTarget.setScale(QStringLiteral("DP-1"), 1.0));
        oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        QCOMPARE(oh->logicalGeometry.width, 1440);
        QCOMPARE(oh->logicalGeometry.height, 2560);

        // Out-of-bounds scale must be rejected.
        QVERIFY(!outputsTarget.setScale(QStringLiteral("DP-1"), 1e-9));
        QVERIFY(!outputsTarget.setScale(QStringLiteral("DP-1"), 100.0));

        QVERIFY(outputsTarget.setPosition(QStringLiteral("DP-1"), 100, 50));
        oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        QCOMPARE(oh->logicalGeometry.x, 100);
        QCOMPARE(oh->logicalGeometry.y, 50);

        // The last output that is on stays on.
        QVERIFY(!outputsTarget.setEnabled(QStringLiteral("DP-1"), false));

        // Add and remove a second output to verify outputAdded / outputRemoved events.
        OutputSpec out2;
        out2.name = "HDMI-A-1";
        out2.width = 1280;
        out2.height = 720;
        const OutputId out2Id = comp.addOutput(out2);
        QVERIFY(out2Id.isValid());
        QCOMPARE(addedSpy.count(), 1);

        // Disabling an output removes it from ScreenManager. Re-enabling restores it.
        QVERIFY(outputsTarget.setEnabled(QStringLiteral("DP-1"), false));
        oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        QVERIFY(!oh->enabled);
        QVERIFY(!placement.runtime()->screenManager()->screenByName(QStringLiteral("DP-1")).isValid());
        QVERIFY(outputsTarget.setEnabled(QStringLiteral("DP-1"), true));
        QVERIFY(placement.runtime()->screenManager()->screenByName(QStringLiteral("DP-1")).isValid());
        QVERIFY(changedSpy.count() >= 6);

        QVERIFY(comp.removeOutput(out2Id));
        QCOMPARE(removedSpy.count(), 1);
        QCOMPARE(removedSpy.first().first().toMap().value(QStringLiteral("name")).toString(),
                 QStringLiteral("HDMI-A-1"));

        router.unregisterTarget(QStringLiteral("outputs"), &outputsTarget);
        placement.stop();
        comp.shutdown();
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase7aShell tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase7a_shell.moc"
