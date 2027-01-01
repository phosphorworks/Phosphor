// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/DecorationStyle.h>

#ifndef Q_MOC_RUN
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define namespace layer_namespace
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#undef namespace
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#endif
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <QByteArray>
#include <QScopeGuard>
#include <QString>
#include <QTemporaryDir>
#include <QTest>

#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Phosphor {

char* toString(const RectI& rect)
{
    return QTest::toString(QStringLiteral("%1,%2 %3x%4").arg(rect.x).arg(rect.y).arg(rect.width).arg(rect.height));
}

} // namespace Phosphor

using namespace Phosphor;

namespace {

struct ScopedRuntimeDir
{
    QTemporaryDir dir;
    QByteArray prevRuntimeDir;
    bool hadPrevRuntimeDir = false;

    ScopedRuntimeDir()
        : dir(QStringLiteral("/tmp/pfp-XXXXXX"))
    {
        hadPrevRuntimeDir = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        if (hadPrevRuntimeDir) {
            prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        }
        if (dir.isValid()) {
            qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        }
    }

    ~ScopedRuntimeDir()
    {
        if (hadPrevRuntimeDir) {
            qputenv("XDG_RUNTIME_DIR", prevRuntimeDir);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }
};

OutputSpec makeOutput(std::string name, std::int32_t width, std::int32_t height, std::int32_t x = 0, std::int32_t y = 0)
{
    OutputSpec spec;
    spec.name = std::move(name);
    spec.width = width;
    spec.height = height;
    spec.refreshMilliHz = 60000;
    spec.x = x;
    spec.y = y;
    spec.scale = 1.0;
    return spec;
}

class PlacementClient
{
public:
    PlacementClient() = default;
    PlacementClient(const PlacementClient&) = delete;
    PlacementClient& operator=(const PlacementClient&) = delete;

    ~PlacementClient()
    {
        disconnect();
    }

    bool connect(Compositor& comp)
    {
        display = wl_display_connect(comp.display().socketName().c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static const wl_registry_listener kRegistryListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version) {
                    static_cast<PlacementClient*>(data)->bindGlobal(reg, name, iface, version);
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegistryListener, this);
        pump(comp);
        return compositor && shm && wmBase && layerShell && decorationMgr;
    }

    void pump(Compositor& comp, int rounds = 6)
    {
        for (int i = 0; i < rounds && display; ++i) {
            wl_display_flush(display);
            comp.display().dispatchPending(0);
            comp.display().flushClients();
            wl_display_dispatch_pending(display);
            if (wl_display_prepare_read(display) == 0) {
                pollfd pfd{.fd = wl_display_get_fd(display), .events = POLLIN, .revents = 0};
                if (::poll(&pfd, 1, 0) > 0) {
                    wl_display_read_events(display);
                } else {
                    wl_display_cancel_read(display);
                }
                wl_display_dispatch_pending(display);
            }
        }
    }

    wl_buffer* createBuffer(std::int32_t width, std::int32_t height)
    {
        const std::size_t size = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U;
        const int fd = ::memfd_create("phosphor-floating-placement", MFD_CLOEXEC);
        if (fd < 0) {
            return nullptr;
        }
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            ::close(fd);
            return nullptr;
        }
        wl_shm_pool* const pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        ::close(fd);
        wl_buffer* const buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        return buffer;
    }

    void disconnect()
    {
        if (decorationMgr) {
            zxdg_decoration_manager_v1_destroy(decorationMgr);
            decorationMgr = nullptr;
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

    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;
    zwlr_layer_shell_v1* layerShell = nullptr;
    zxdg_decoration_manager_v1* decorationMgr = nullptr;

private:
    void bindGlobal(wl_registry* reg, std::uint32_t name, std::string_view iface, std::uint32_t version)
    {
        if (iface == wl_compositor_interface.name) {
            compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 4u)));
        } else if (iface == wl_shm_interface.name) {
            shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (iface == xdg_wm_base_interface.name) {
            wmBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 5u)));
            static const xdg_wm_base_listener kWmListener = {
                .ping =
                    [](void*, xdg_wm_base* base, std::uint32_t serial) {
                        xdg_wm_base_pong(base, serial);
                    },
            };
            xdg_wm_base_add_listener(wmBase, &kWmListener, nullptr);
        } else if (iface == zwlr_layer_shell_v1_interface.name) {
            layerShell = static_cast<zwlr_layer_shell_v1*>(
                wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, std::min(version, 4u)));
        } else if (iface == zxdg_decoration_manager_v1_interface.name) {
            decorationMgr = static_cast<zxdg_decoration_manager_v1*>(
                wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1));
        }
    }
};

class TopBar
{
public:
    TopBar() = default;
    TopBar(const TopBar&) = delete;
    TopBar& operator=(const TopBar&) = delete;

    ~TopBar()
    {
        destroy();
    }

    bool map(PlacementClient& client, Compositor& comp, std::int32_t width, std::int32_t height)
    {
        surface = wl_compositor_create_surface(client.compositor);
        layerSurface = zwlr_layer_shell_v1_get_layer_surface(client.layerShell, surface, nullptr,
                                                             ZWLR_LAYER_SHELL_V1_LAYER_TOP, "top-bar");
        if (!surface || !layerSurface) {
            return false;
        }
        static const zwlr_layer_surface_v1_listener kListener = {
            .configure =
                [](void* data, zwlr_layer_surface_v1* ls, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                    static_cast<TopBar*>(data)->configured = true;
                    zwlr_layer_surface_v1_ack_configure(ls, serial);
                },
            .closed = [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(layerSurface, &kListener, this);
        zwlr_layer_surface_v1_set_size(layerSurface, 0, static_cast<std::uint32_t>(height));
        zwlr_layer_surface_v1_set_anchor(layerSurface,
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                                             | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(layerSurface, height);
        wl_surface_commit(surface);
        client.pump(comp);
        if (!configured) {
            return false;
        }
        buffer = client.createBuffer(width, height);
        if (!buffer) {
            return false;
        }
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, width, height);
        wl_surface_commit(surface);
        client.pump(comp);
        return true;
    }

    void destroy()
    {
        if (layerSurface) {
            zwlr_layer_surface_v1_destroy(layerSurface);
            layerSurface = nullptr;
        }
        if (surface) {
            wl_surface_destroy(surface);
            surface = nullptr;
        }
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
    }

    wl_surface* surface = nullptr;
    zwlr_layer_surface_v1* layerSurface = nullptr;
    wl_buffer* buffer = nullptr;
    bool configured = false;
};

class FloatingWindow
{
public:
    FloatingWindow() = default;
    FloatingWindow(const FloatingWindow&) = delete;
    FloatingWindow& operator=(const FloatingWindow&) = delete;

    ~FloatingWindow()
    {
        destroy();
    }

    bool createUnmapped(PlacementClient& client, Compositor& comp, const char* appId, bool negotiateSsd)
    {
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        if (!surface || !xdgSurface) {
            return false;
        }
        static const xdg_surface_listener kSurfaceListener = {
            .configure =
                [](void* data, xdg_surface*, std::uint32_t serial) {
                    auto* const self = static_cast<FloatingWindow*>(data);
                    self->lastConfigureSerial = serial;
                    self->configured = true;
                },
        };
        xdg_surface_add_listener(xdgSurface, &kSurfaceListener, this);

        toplevel = xdg_surface_get_toplevel(xdgSurface);
        if (!toplevel) {
            return false;
        }
        static const xdg_toplevel_listener kToplevelListener = []() {
            xdg_toplevel_listener l{};
            l.configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { };
            l.close = [](void*, xdg_toplevel*) { };
            l.configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { };
            l.wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { };
            return l;
        }();
        xdg_toplevel_add_listener(toplevel, &kToplevelListener, this);
        xdg_toplevel_set_app_id(toplevel, appId);

        if (negotiateSsd) {
            decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(client.decorationMgr, toplevel);
            if (!decoration) {
                return false;
            }
            static const zxdg_toplevel_decoration_v1_listener kDecoListener = {
                .configure =
                    [](void* data, zxdg_toplevel_decoration_v1*, std::uint32_t mode) {
                        static_cast<FloatingWindow*>(data)->configuredDecorationMode = mode;
                    },
            };
            zxdg_toplevel_decoration_v1_add_listener(decoration, &kDecoListener, this);
            zxdg_toplevel_decoration_v1_set_mode(decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }

        // Initial empty commit triggers xdg_surface.configure.
        wl_surface_commit(surface);
        client.pump(comp);
        return configured && lastConfigureSerial != 0;
    }

    bool commitFrame(PlacementClient& client, Compositor& comp, std::int32_t bufferWidth, std::int32_t bufferHeight,
                     std::optional<RectI> windowGeometry = std::nullopt, bool ackConfigure = true)
    {
        if (ackConfigure && lastConfigureSerial != 0) {
            xdg_surface_ack_configure(xdgSurface, lastConfigureSerial);
        }
        if (windowGeometry) {
            xdg_surface_set_window_geometry(xdgSurface, windowGeometry->x, windowGeometry->y, windowGeometry->width,
                                            windowGeometry->height);
        }
        wl_buffer* const nextBuffer = client.createBuffer(bufferWidth, bufferHeight);
        if (!nextBuffer) {
            return false;
        }
        if (buffer) {
            wl_buffer_destroy(buffer);
        }
        buffer = nextBuffer;
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, bufferWidth, bufferHeight);
        wl_surface_commit(surface);
        client.pump(comp);
        return true;
    }

    void destroy()
    {
        if (decoration) {
            zxdg_toplevel_decoration_v1_destroy(decoration);
            decoration = nullptr;
        }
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
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
    }

    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    zxdg_toplevel_decoration_v1* decoration = nullptr;
    wl_buffer* buffer = nullptr;
    std::uint32_t lastConfigureSerial = 0;
    std::uint32_t configuredDecorationMode = 0;
    bool configured = false;
};

} // namespace

class TestFloatingPlacement : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void twoGtkStyleCsdWindowsCascadeBelowTopBar()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutput("OUT-1", 1280, 720)})));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        PlacementClient client;
        QVERIFY(client.connect(comp));

        TopBar bar;
        QVERIFY(bar.map(client, comp, 1280, 66));
        const OutputId outId = comp.outputs().ids().front();
        const RectI workArea = comp.outputs().hot(outId)->workArea();
        QCOMPARE(workArea, (RectI{0, 66, 1280, 654}));

        // GTK4/GTK3 Wayland toplevels skip xdg-decoration (CSD) and attach drop-shadow buffers with
        // non-zero xdg_surface.set_window_geometry margins.
        FloatingWindow gtk1;
        QVERIFY(gtk1.createUnmapped(client, comp, "org.gtk.Demo1", /*negotiateSsd=*/false));
        QVERIFY(gtk1.commitFrame(client, comp, 448, 348, RectI{24, 24, 400, 300}));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId v1 = comp.views().ids()[0];

        FloatingWindow gtk2;
        QVERIFY(gtk2.createUnmapped(client, comp, "org.gtk.Demo2", /*negotiateSsd=*/false));
        QVERIFY(gtk2.commitFrame(client, comp, 448, 348, RectI{24, 24, 400, 300}));
        QCOMPARE(comp.views().size(), std::size_t{2});
        const ViewId v2 = comp.views().ids()[1];

        const ViewHot* const vh1 = comp.views().hot(v1);
        const ViewHot* const vh2 = comp.views().hot(v2);
        QVERIFY(vh1 && vh2 && vh1->mapped && vh2->mapped);
        QVERIFY(!vh1->serverDecorations);
        QVERIFY(!vh2->serverDecorations);

        // Neither GTK window stacks at workArea.topLeft() == (0, 66). They cascade cleanly.
        QCOMPARE(vh1->geometry, (RectI{workArea.x + 48, workArea.y + 36, 400, 300}));
        QCOMPARE(vh2->geometry, (RectI{workArea.x + 88, workArea.y + 76, 400, 300}));
        QVERIFY(vh2->geometry.x > vh1->geometry.x);
        QVERIFY(vh2->geometry.y > vh1->geometry.y);

        // Subsequent commits with window geometry keep the staggered positions.
        QVERIFY(gtk1.commitFrame(client, comp, 448, 348, RectI{24, 24, 400, 300}, /*ackConfigure=*/false));
        QVERIFY(gtk2.commitFrame(client, comp, 448, 348, RectI{24, 24, 400, 300}, /*ackConfigure=*/false));
        QCOMPARE(comp.views().hot(v1)->geometry, (RectI{workArea.x + 48, workArea.y + 36, 400, 300}));
        QCOMPARE(comp.views().hot(v2)->geometry, (RectI{workArea.x + 88, workArea.y + 76, 400, 300}));
    }

    void concurrentGtkStyleCsdWindowsStillStagger()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutput("OUT-1", 1280, 720)})));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        PlacementClient client;
        QVERIFY(client.connect(comp));

        TopBar bar;
        QVERIFY(bar.map(client, comp, 1280, 66));
        const OutputId outId = comp.outputs().ids().front();
        const RectI workArea = comp.outputs().hot(outId)->workArea();

        // Both toplevels create roles and complete their initial configure before either maps a buffer.
        FloatingWindow gtk1;
        FloatingWindow gtk2;
        QVERIFY(gtk1.createUnmapped(client, comp, "org.gtk.Concurrent1", /*negotiateSsd=*/false));
        QVERIFY(gtk2.createUnmapped(client, comp, "org.gtk.Concurrent2", /*negotiateSsd=*/false));
        QCOMPARE(comp.views().size(), std::size_t{2});
        const ViewId v1 = comp.views().ids()[0];
        const ViewId v2 = comp.views().ids()[1];

        QVERIFY(gtk1.commitFrame(client, comp, 440, 340, RectI{20, 20, 400, 300}));
        QVERIFY(gtk2.commitFrame(client, comp, 440, 340, RectI{20, 20, 400, 300}));

        const ViewHot* const vh1 = comp.views().hot(v1);
        const ViewHot* const vh2 = comp.views().hot(v2);
        QVERIFY(vh1 && vh2 && vh1->mapped && vh2->mapped);
        QCOMPARE(vh1->geometry, (RectI{workArea.x + 48, workArea.y + 36, 400, 300}));
        QCOMPARE(vh2->geometry, (RectI{workArea.x + 88, workArea.y + 76, 400, 300}));
    }

    void qtStyleSsdAndGtkStyleCsdWindowsCascadeTogether()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutput("OUT-1", 1280, 720)})));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        DecorationStyle style = comp.decorationStyle();
        style.enabled = true;
        style.titleBarHeight = 36;
        style.borderWidth = 1;
        comp.setDecorationStyle(style);
        comp.setDecorationMode(DecorationMode::ServerSide);

        PlacementClient client;
        QVERIFY(client.connect(comp));

        TopBar bar;
        QVERIFY(bar.map(client, comp, 1280, 66));
        const OutputId outId = comp.outputs().ids().front();
        const RectI workArea = comp.outputs().hot(outId)->workArea();

        FloatingWindow qt1;
        QVERIFY(qt1.createUnmapped(client, comp, "org.qt.App1", /*negotiateSsd=*/true));
        QVERIFY(qt1.commitFrame(client, comp, 400, 300));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vQt1 = comp.views().ids()[0];

        FloatingWindow gtk1;
        QVERIFY(gtk1.createUnmapped(client, comp, "org.gtk.App1", /*negotiateSsd=*/false));
        QVERIFY(gtk1.commitFrame(client, comp, 448, 348, RectI{24, 24, 400, 300}));
        QCOMPARE(comp.views().size(), std::size_t{2});
        const ViewId vGtk1 = comp.views().ids()[1];

        FloatingWindow qt2;
        QVERIFY(qt2.createUnmapped(client, comp, "org.qt.App2", /*negotiateSsd=*/true));
        QVERIFY(qt2.commitFrame(client, comp, 400, 300));
        QCOMPARE(comp.views().size(), std::size_t{3});
        const ViewId vQt2 = comp.views().ids()[2];

        const ViewHot* const vhQt1 = comp.views().hot(vQt1);
        const ViewHot* const vhGtk1 = comp.views().hot(vGtk1);
        const ViewHot* const vhQt2 = comp.views().hot(vQt2);
        QVERIFY(vhQt1 && vhGtk1 && vhQt2);
        QVERIFY(vhQt1->serverDecorations);
        QVERIFY(!vhGtk1->serverDecorations);
        QVERIFY(vhQt2->serverDecorations);

        // Outer frames stagger strictly in X and Y and stay below the top bar.
        const RectI frameQt1 = comp.viewFrameGeometry(vQt1);
        const RectI frameGtk1 = comp.viewFrameGeometry(vGtk1);
        const RectI frameQt2 = comp.viewFrameGeometry(vQt2);
        QVERIFY(frameQt1.y >= workArea.y);
        QVERIFY(frameGtk1.y >= workArea.y);
        QVERIFY(frameQt2.y >= workArea.y);
        QCOMPARE(vhQt1->geometry.x, workArea.x + 48);
        QCOMPARE(vhGtk1->geometry.x, workArea.x + 88);
        QCOMPARE(vhQt2->geometry.x, workArea.x + 128);
        QVERIFY(frameQt1.y < frameGtk1.y && frameGtk1.y < frameQt2.y);
    }

    void csdWindowsHonorCenteredSmartAndUnderCursorPolicies()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{
            makeOutput("OUT-1", 1280, 720, 0, 0),
            makeOutput("OUT-2", 1280, 720, 1280, 0),
        })));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        PlacementClient client;
        QVERIFY(client.connect(comp));

        TopBar bar;
        QVERIFY(bar.map(client, comp, 1280, 66));
        const OutputId out1 = comp.outputByName("OUT-1");
        const OutputId out2 = comp.outputByName("OUT-2");
        const OutputHot* const oh1 = comp.outputs().hot(out1);
        const OutputHot* const oh2 = comp.outputs().hot(out2);
        QVERIFY(oh1 != nullptr && oh2 != nullptr);
        const RectI workArea1 = oh1->workArea();
        const RectI workArea2 = oh2->workArea();
        QCOMPARE(workArea1, (RectI{0, 66, 1280, 654}));
        QCOMPARE(workArea2, (RectI{1280, 0, 1280, 720}));

        // 1. Centered policy places CSD window at the center of workArea.
        WindowBehaviorConfig cfg = comp.windowBehaviorConfig();
        cfg.floatingPlacement = FloatingPlacementPolicy::Centered;
        comp.setWindowBehaviorConfig(cfg);

        FloatingWindow centeredWin;
        QVERIFY(centeredWin.createUnmapped(client, comp, "org.gtk.Centered", /*negotiateSsd=*/false));
        QVERIFY(centeredWin.commitFrame(client, comp, 440, 340, RectI{20, 20, 400, 300}));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vCentered = comp.views().ids().back();
        const ViewHot* const vhCentered = comp.views().hot(vCentered);
        QVERIFY(vhCentered != nullptr);
        const RectI centeredGeom = vhCentered->geometry;
        QCOMPARE(
            centeredGeom,
            (RectI{workArea1.x + (workArea1.width - 400) / 2, workArea1.y + (workArea1.height - 300) / 2, 400, 300}));

        // 2. Smart policy places the next CSD window without overlapping the first window.
        cfg.floatingPlacement = FloatingPlacementPolicy::Smart;
        comp.setWindowBehaviorConfig(cfg);

        FloatingWindow smartWin;
        QVERIFY(smartWin.createUnmapped(client, comp, "org.gtk.Smart", /*negotiateSsd=*/false));
        QVERIFY(smartWin.commitFrame(client, comp, 440, 340, RectI{20, 20, 400, 300}));
        QCOMPARE(comp.views().size(), std::size_t{2});
        const ViewId vSmart = comp.views().ids().back();
        const ViewHot* const vhSmart = comp.views().hot(vSmart);
        QVERIFY(vhSmart != nullptr);
        const RectI smartGeom = vhSmart->geometry;
        QVERIFY(smartGeom.x >= workArea1.x + 16 && smartGeom.y >= workArea1.y + 12);
        QVERIFY(smartGeom.intersected(centeredGeom).isEmpty());

        // 3. UnderCursor policy selects the output under the pointer and centers the CSD window around it.
        cfg.floatingPlacement = FloatingPlacementPolicy::UnderCursor;
        comp.setWindowBehaviorConfig(cfg);
        comp.injectPointerMotionAbsolute(1, 1900.0, 360.0);

        FloatingWindow cursorWin;
        QVERIFY(cursorWin.createUnmapped(client, comp, "org.gtk.UnderCursor", /*negotiateSsd=*/false));
        QVERIFY(cursorWin.commitFrame(client, comp, 440, 340, RectI{20, 20, 400, 300}));
        QCOMPARE(comp.views().size(), std::size_t{3});
        const ViewId vCursor = comp.views().ids().back();
        const ViewHot* const vhCursor = comp.views().hot(vCursor);
        QVERIFY(vhCursor != nullptr);
        QCOMPARE(vhCursor->output, out2);
        QVERIFY(std::abs((vhCursor->geometry.x + vhCursor->geometry.width / 2) - 1900) <= 2);
        QVERIFY(std::abs((vhCursor->geometry.y + vhCursor->geometry.height / 2) - 360) <= 2);

        // 4. Large CSD window (1250x700) under UnderCursor on OUT-2 without a top bar clamps onto OUT-2
        // instead of staying stranded at (0, 0) on OUT-1.
        FloatingWindow largeCursorWin;
        QVERIFY(largeCursorWin.createUnmapped(client, comp, "org.gtk.LargeUnderCursor", /*negotiateSsd=*/false));
        QVERIFY(largeCursorWin.commitFrame(client, comp, 1290, 740, RectI{20, 20, 1250, 700}));
        QCOMPARE(comp.views().size(), std::size_t{4});
        const ViewId vLarge = comp.views().ids().back();
        const ViewHot* const vhLarge = comp.views().hot(vLarge);
        QVERIFY(vhLarge != nullptr);
        QCOMPARE(vhLarge->output, out2);
        QVERIFY(vhLarge->geometry.x >= workArea2.x);
        QVERIFY(vhLarge->geometry.x + vhLarge->geometry.width <= workArea2.x + workArea2.width);
        QVERIFY(vhLarge->geometry.y >= workArea2.y);
        QVERIFY(vhLarge->geometry.y + vhLarge->geometry.height <= workArea2.y + workArea2.height);
    }
};

QTEST_GUILESS_MAIN(TestFloatingPlacement)
#include "test_floating_placement.moc"
