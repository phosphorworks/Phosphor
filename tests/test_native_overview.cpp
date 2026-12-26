// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <ipc/EffectsIpcTarget.h>

#include <PhosphorIpc/IpcRouter.h>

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
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QString>
#include <QTemporaryDir>
#include <QTest>
#include <QVariantList>
#include <QVariantMap>
#include <QtPlugin>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using namespace Phosphor;

struct ScopedTestEnv
{
    QTemporaryDir dir;
    struct SavedVar
    {
        QByteArray name;
        QByteArray value;
        bool wasSet = false;
    };
    std::vector<SavedVar> saved;

    ScopedTestEnv()
    {
        if (!dir.isValid()) {
            return;
        }
        const QString runtime = dir.path() + QStringLiteral("/runtime");
        const QString config = dir.path() + QStringLiteral("/config");
        const QString data = dir.path() + QStringLiteral("/data");
        const QString cache = dir.path() + QStringLiteral("/cache");
        QDir().mkpath(runtime);
        QDir().mkpath(config);
        QDir().mkpath(data);
        QDir().mkpath(cache);
        QFile::setPermissions(runtime, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        setVar("XDG_RUNTIME_DIR", runtime.toUtf8());
        setVar("XDG_CONFIG_HOME", config.toUtf8());
        setVar("XDG_DATA_HOME", data.toUtf8());
        setVar("XDG_CACHE_HOME", cache.toUtf8());
        setVar("HOME", dir.path().toUtf8());
    }

    void setVar(const char* name, const QByteArray& val)
    {
        SavedVar sv;
        sv.name = QByteArray(name);
        sv.wasSet = qEnvironmentVariableIsSet(name);
        if (sv.wasSet) {
            sv.value = qgetenv(name);
        }
        saved.push_back(std::move(sv));
        qputenv(name, val);
    }

    [[nodiscard]] QString runtimePath(const QString& rel) const
    {
        return dir.path() + QStringLiteral("/runtime/") + rel;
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

OutputSpec makeOutputSpec(std::int32_t w, std::int32_t h, const char* name = "HEADLESS-1")
{
    OutputSpec spec;
    spec.name = name;
    spec.width = w;
    spec.height = h;
    spec.refreshMilliHz = 60000;
    spec.scale = 1.0;
    return spec;
}

int createMemfd(std::size_t size)
{
    const int fd = static_cast<int>(syscall(SYS_memfd_create, "phosphor-overview-test", 0u));
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

struct ShmBuffer
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    void* data = nullptr;
    std::size_t size = 0;

    bool createSolid(wl_shm* shm, int w, int h, std::uint32_t argb)
    {
        const int stride = w * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        const int fd = createMemfd(size);
        if (fd < 0) {
            return false;
        }
        data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) {
            data = nullptr;
            close(fd);
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(data);
        for (int i = 0; i < w * h; ++i) {
            px[i] = argb;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        close(fd);
        if (!pool) {
            return false;
        }
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
        return buffer != nullptr;
    }

    void destroy()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
        }
        if (data) {
            munmap(data, size);
            data = nullptr;
        }
        size = 0;
    }

    ~ShmBuffer()
    {
        destroy();
    }
};

struct OverviewTestClient
{
    wl_display* dpy = nullptr;
    wl_registry* reg = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_keyboard* keyboard = nullptr;
    wl_pointer* pointer = nullptr;
    wl_output* output = nullptr;
    xdg_wm_base* wmBase = nullptr;
    zwlr_layer_shell_v1* layerShell = nullptr;

    std::vector<std::pair<std::uint32_t, std::uint32_t>> keyEvents; // (key, state)
    std::vector<std::uint32_t> lastEnterKeys;
    wl_surface* keyboardEnterSurface = nullptr;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pointerButtonEvents; // (button, state)
    wl_surface* pointerEnterSurface = nullptr;
    int pointerEnterCount = 0;
    int pointerMotionCount = 0;

    static void pump(wl_display* d, Compositor& comp, int rounds = 16)
    {
        const int fd = wl_display_get_fd(d);
        for (int i = 0; i < rounds; ++i) {
            wl_display_flush(d);
            comp.display().dispatchPending(0);
            comp.display().flushClients();
            wl_display_dispatch_pending(d);
            if (wl_display_prepare_read(d) == 0) {
                pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLIN;
                if (poll(&pfd, 1, 5) > 0 && (pfd.revents & POLLIN) != 0) {
                    wl_display_read_events(d);
                    wl_display_dispatch_pending(d);
                } else {
                    wl_display_cancel_read(d);
                }
            }
        }
    }

    bool connect(const std::string& sockName, Compositor& comp)
    {
        dpy = wl_display_connect(sockName.c_str());
        if (!dpy) {
            return false;
        }
        reg = wl_display_get_registry(dpy);
        static const wl_registry_listener kRegListener = {
            .global =
                [](void* data, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                    auto* c = static_cast<OverviewTestClient*>(data);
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
                    } else if (std::strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
                        c->layerShell = static_cast<zwlr_layer_shell_v1*>(
                            wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, std::min(ver, 4u)));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(reg, &kRegListener, this);
        pump(dpy, comp, 12);

        if (wmBase) {
            static const xdg_wm_base_listener kWmListener = {
                .ping =
                    [](void*, xdg_wm_base* base, std::uint32_t serial) {
                        xdg_wm_base_pong(base, serial);
                    },
            };
            xdg_wm_base_add_listener(wmBase, &kWmListener, this);
        }
        if (seat) {
            keyboard = wl_seat_get_keyboard(seat);
            static const wl_keyboard_listener kKbListener = {
                .keymap =
                    [](void*, wl_keyboard*, std::uint32_t, std::int32_t fd, std::uint32_t) {
                        if (fd >= 0) {
                            close(fd);
                        }
                    },
                .enter =
                    [](void* data, wl_keyboard*, std::uint32_t, wl_surface* surface, wl_array* keys) {
                        auto* c = static_cast<OverviewTestClient*>(data);
                        c->keyboardEnterSurface = surface;
                        c->lastEnterKeys.clear();
                        if (keys && keys->data) {
                            const auto* begin = static_cast<const std::uint32_t*>(keys->data);
                            const std::size_t count = keys->size / sizeof(std::uint32_t);
                            c->lastEnterKeys.assign(begin, begin + count);
                        }
                    },
                .leave =
                    [](void* data, wl_keyboard*, std::uint32_t, wl_surface* surface) {
                        auto* c = static_cast<OverviewTestClient*>(data);
                        if (c->keyboardEnterSurface == surface) {
                            c->keyboardEnterSurface = nullptr;
                        }
                    },
                .key =
                    [](void* data, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t key, std::uint32_t state) {
                        auto* c = static_cast<OverviewTestClient*>(data);
                        c->keyEvents.emplace_back(key, state);
                    },
                .modifiers = [](void*, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                                std::uint32_t) { },
                .repeat_info = [](void*, wl_keyboard*, std::int32_t, std::int32_t) { },
            };
            wl_keyboard_add_listener(keyboard, &kKbListener, this);

            pointer = wl_seat_get_pointer(seat);
            static const wl_pointer_listener kPtrListener = []() {
                wl_pointer_listener l{};
                l.enter = [](void* data, wl_pointer*, std::uint32_t, wl_surface* surface, wl_fixed_t, wl_fixed_t) {
                    auto* c = static_cast<OverviewTestClient*>(data);
                    c->pointerEnterSurface = surface;
                    ++c->pointerEnterCount;
                };
                l.leave = [](void* data, wl_pointer*, std::uint32_t, wl_surface* surface) {
                    auto* c = static_cast<OverviewTestClient*>(data);
                    if (c->pointerEnterSurface == surface) {
                        c->pointerEnterSurface = nullptr;
                    }
                };
                l.motion = [](void* data, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) {
                    auto* c = static_cast<OverviewTestClient*>(data);
                    ++c->pointerMotionCount;
                };
                l.button = [](void* data, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t button,
                              std::uint32_t state) {
                    auto* c = static_cast<OverviewTestClient*>(data);
                    c->pointerButtonEvents.emplace_back(button, state);
                };
                l.axis = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) { };
                l.frame = [](void*, wl_pointer*) { };
                l.axis_source = [](void*, wl_pointer*, std::uint32_t) { };
                l.axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
                l.axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
                l.axis_value120 = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
                l.axis_relative_direction = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
                return l;
            }();
            wl_pointer_add_listener(pointer, &kPtrListener, this);
        }
        pump(dpy, comp, 12);
        return compositor && shm && wmBase;
    }

    void disconnect()
    {
        if (pointer) {
            wl_pointer_destroy(pointer);
            pointer = nullptr;
        }
        if (keyboard) {
            wl_keyboard_destroy(keyboard);
            keyboard = nullptr;
        }
        if (layerShell) {
            zwlr_layer_shell_v1_destroy(layerShell);
            layerShell = nullptr;
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
            wmBase = nullptr;
        }
        if (output) {
            wl_output_destroy(output);
            output = nullptr;
        }
        if (seat) {
            wl_seat_destroy(seat);
            seat = nullptr;
        }
        if (shm) {
            wl_shm_destroy(shm);
            shm = nullptr;
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
            compositor = nullptr;
        }
        if (reg) {
            wl_registry_destroy(reg);
            reg = nullptr;
        }
        if (dpy) {
            wl_display_disconnect(dpy);
            dpy = nullptr;
        }
    }

    ~OverviewTestClient()
    {
        disconnect();
    }
};

struct TestToplevel
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    ShmBuffer buf;
    std::uint32_t lastConfigureSerial = 0;

    bool map(OverviewTestClient& c, Compositor& comp, int w, int h, std::uint32_t argb)
    {
        surface = wl_compositor_create_surface(c.compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(c.wmBase, surface);
        toplevel = xdg_surface_get_toplevel(xdgSurface);
        static const xdg_surface_listener kXdgListener = {
            .configure =
                [](void* data, xdg_surface* xs, std::uint32_t serial) {
                    auto* self = static_cast<TestToplevel*>(data);
                    self->lastConfigureSerial = serial;
                    xdg_surface_ack_configure(xs, serial);
                },
        };
        static const xdg_toplevel_listener kTlListener = {
            .configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
            .close = [](void*, xdg_toplevel*) { },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_surface_add_listener(xdgSurface, &kXdgListener, this);
        xdg_toplevel_add_listener(toplevel, &kTlListener, this);
        wl_surface_commit(surface);
        OverviewTestClient::pump(c.dpy, comp, 12);
        if (lastConfigureSerial == 0) {
            return false;
        }
        if (!buf.createSolid(c.shm, w, h, argb)) {
            return false;
        }
        wl_surface_attach(surface, buf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        OverviewTestClient::pump(c.dpy, comp, 12);
        return true;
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
        buf.destroy();
    }

    ~TestToplevel()
    {
        destroy();
    }
};

struct TestLayerSurface
{
    wl_surface* surface = nullptr;
    zwlr_layer_surface_v1* layerSurface = nullptr;
    ShmBuffer buf;
    std::uint32_t configuredSerial = 0;
    std::uint32_t configuredW = 0;
    std::uint32_t configuredH = 0;

    bool map(OverviewTestClient& c, Compositor& comp, std::uint32_t layer, const char* ns, std::uint32_t anchor,
             std::uint32_t w, std::uint32_t h, std::int32_t exclusiveZone, std::uint32_t argb, std::int32_t margin = 0)
    {
        if (!c.layerShell) {
            return false;
        }
        surface = wl_compositor_create_surface(c.compositor);
        layerSurface = zwlr_layer_shell_v1_get_layer_surface(c.layerShell, surface, c.output, layer, ns);
        static const zwlr_layer_surface_v1_listener kListener = {
            .configure =
                [](void* data, zwlr_layer_surface_v1* ls, std::uint32_t serial, std::uint32_t cw, std::uint32_t ch) {
                    auto* self = static_cast<TestLayerSurface*>(data);
                    self->configuredSerial = serial;
                    self->configuredW = cw;
                    self->configuredH = ch;
                    zwlr_layer_surface_v1_ack_configure(ls, serial);
                },
            .closed = [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(layerSurface, &kListener, this);
        zwlr_layer_surface_v1_set_anchor(layerSurface, anchor);
        zwlr_layer_surface_v1_set_size(layerSurface, w, h);
        zwlr_layer_surface_v1_set_exclusive_zone(layerSurface, exclusiveZone);
        if (margin != 0) {
            zwlr_layer_surface_v1_set_margin(layerSurface, margin, margin, margin, margin);
        }
        wl_surface_commit(surface);
        OverviewTestClient::pump(c.dpy, comp, 12);
        if (configuredSerial == 0) {
            return false;
        }
        const int bufW = static_cast<int>(configuredW > 0 ? configuredW : w);
        const int bufH = static_cast<int>(configuredH > 0 ? configuredH : h);
        if (!buf.createSolid(c.shm, bufW, bufH, argb)) {
            return false;
        }
        wl_surface_attach(surface, buf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, bufW, bufH);
        wl_surface_commit(surface);
        OverviewTestClient::pump(c.dpy, comp, 12);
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
        buf.destroy();
    }

    ~TestLayerSurface()
    {
        destroy();
    }
};

/// The surface of the layer surface with namespace @p ns.
SurfaceId layerSurfaceByNamespace(const Compositor& comp, std::string_view ns)
{
    for (const LayerSurfaceId lsid : comp.layerSurfaces().ids()) {
        const LayerSurfaceHot* const lh = comp.layerSurfaces().hot(lsid);
        const LayerSurfaceCold* const lc = comp.layerSurfaces().cold(lsid);
        if (lh && lc && lc->namespaceName == ns) {
            return lh->surface;
        }
    }
    return {};
}

/// True when the final pass of @p plan for @p outputId draws @p surface.
bool outputPassDrawsSurface(const FramePlan& plan, OutputId outputId, SurfaceId surface)
{
    for (const OutputFramePlan& pass : plan.outputPasses) {
        if (pass.output != outputId) {
            continue;
        }
        for (const QuadDrawItem& draw : pass.draws) {
            if (draw.surface == surface) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

class NativeOverviewTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void smoothZoomAnimationAndReducedMotion();
    void keyboardNavigationAndClientSuppression();
    void arrowKeysGoFromWindowToWindow();
    void keyboardBalanceAndPreOverviewRelease();
    void perOutputKeyboardDoesNotMigrateWorkspaces();
    void windowHoverClickDismissAndCrossWorkspaceDrag();
    void stillPointerMarksTheWindowThatComesBelowIt();
    void layerShellVisibilityBackdropAndRules();
    void layerRulesConfigValidationAndReload();
    void ipcToggleSetStateAndEvents();
    void overviewTilesStayInsideWorkArea_data();
    void overviewTilesStayInsideWorkArea();
    void topAndOverlayLayersStayOverEveryStream();
    void overviewRowIsBelowTheTagPills();
    void overviewTextShowsOnEachWallpaper();
    void overviewMarginReachesNoOtherOutput();
};

void NativeOverviewTest::smoothZoomAnimationAndReducedMotion()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-anim"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });

    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("WS2");
    QVERIFY(ws1.isValid() && ws2.isValid());

    // 1. Core fallback smooth enter/exit progression and mid-flight reversal.
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 200;
    comp.setEffectsConfig(fx);

    comp.setClockOverrideNs(1'000'000'000ULL);
    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());
    QVERIFY(comp.isOverviewAnimating());
    QVERIFY(comp.hasActiveEffects());
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::Overview);
    QCOMPARE(comp.overviewProgress(), 0.0f);
    {
        // The zoom starts at the picture of the whole output.
        const RectI screen = comp.outputs().hot(outId)->logicalGeometry;
        std::vector<WorkspaceStreamTile> startTiles;
        comp.computeOverviewTiles(outId, startTiles);
        QCOMPARE(startTiles[0].dstRect, screen);
        QCOMPARE(startTiles[0].insetX, 0.0f);
        QCOMPARE(startTiles[0].insetY, 0.0f);
        QCOMPARE(startTiles[0].zoomScale, 1.0f);
    }

    // At 100ms (halfway), progress must be strictly between 0 and 1, and interpolated tiles must be mid-zoom.
    comp.setClockOverrideNs(1'100'000'000ULL);
    QVERIFY(comp.advanceEffects(1'100'000'000ULL));
    const float midEnter = comp.overviewProgress();
    QVERIFY2(midEnter > 0.1f && midEnter < 0.99f, qPrintable(QStringLiteral("midEnter=%1").arg(midEnter)));
    QVERIFY(comp.isOverviewAnimating());
    {
        const OutputHot* const oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        // The large workspace is on its way from the whole screen to its place, and the small cards have their places.
        const OverviewSections sections = comp.overviewSections(outId);
        std::vector<WorkspaceStreamTile> midTiles;
        comp.computeOverviewTiles(outId, sections, midTiles);
        QCOMPARE(midTiles.size(), std::size_t{3});
        QCOMPARE(midTiles[0].workspace, ws1);
        QVERIFY(midTiles[0].dstRect.width > sections.layout.large.width);
        QVERIFY(midTiles[0].dstRect.width < oh->logicalGeometry.width);
        QCOMPARE(midTiles[1].dstRect, sections.card(0));
        QCOMPARE(midTiles[2].dstRect, sections.card(1));
    }

    // At 200ms, enter completes cleanly at 1.0.
    comp.setClockOverrideNs(1'200'000'000ULL);
    comp.advanceEffects(1'200'000'000ULL);
    QCOMPARE(comp.overviewProgress(), 1.0f);
    QVERIFY(!comp.isOverviewAnimating());
    QVERIFY(comp.isWorkspaceOverview());

    // Exit animates smoothly 1.0 -> 0.0 while keeping WorkspaceStreamMode::Overview until settled.
    comp.setClockOverrideNs(2'000'000'000ULL);
    comp.setWorkspaceOverview(false);
    QVERIFY(!comp.isWorkspaceOverview());
    QVERIFY(comp.isOverviewAnimating());
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::Overview);
    QCOMPARE(comp.overviewProgress(), 1.0f);

    comp.setClockOverrideNs(2'100'000'000ULL);
    QVERIFY(comp.advanceEffects(2'100'000'000ULL));
    const float midExit = comp.overviewProgress();
    QVERIFY2(midExit > 0.01f && midExit < 0.9f, qPrintable(QStringLiteral("midExit=%1").arg(midExit)));

    // Mid-exit reversal preserves current progress cleanly without snapping to 0.
    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());
    QVERIFY(comp.isOverviewAnimating());
    QVERIFY(std::abs(comp.overviewProgress() - midExit) < 1e-4f);
    comp.setClockOverrideNs(2'350'000'000ULL);
    comp.advanceEffects(2'350'000'000ULL);
    QCOMPARE(comp.overviewProgress(), 1.0f);
    QVERIFY(!comp.isOverviewAnimating());

    // Full exit settles back to 0.0 and WorkspaceStreamMode::None.
    comp.setClockOverrideNs(3'000'000'000ULL);
    comp.setWorkspaceOverview(false);
    comp.setClockOverrideNs(3'200'000'000ULL);
    comp.advanceEffects(3'200'000'000ULL);
    QCOMPARE(comp.overviewProgress(), 0.0f);
    QVERIFY(!comp.isOverviewAnimating());
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::None);

    // 2. MotionRuntime spring/curve pipeline integration.
    MotionRuntime motion;
    motion.attachCompositor(comp);
    auto detachMotion = qScopeGuard([&]() {
        motion.detachCompositor(comp);
    });
    comp.setClockOverrideNs(4'000'000'000ULL);
    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isOverviewAnimating());
    QVERIFY(comp.workspaceStream().motionTrackId != 0);
    comp.setClockOverrideNs(4'080'000'000ULL);
    comp.advanceEffects(4'080'000'000ULL);
    const float motionMid = comp.overviewProgress();
    QVERIFY2(motionMid > 0.05f && motionMid < 0.99f, qPrintable(QStringLiteral("motionMid=%1").arg(motionMid)));
    comp.setClockOverrideNs(4'500'000'000ULL);
    comp.advanceEffects(4'500'000'000ULL);
    QCOMPARE(comp.overviewProgress(), 1.0f);
    QVERIFY(!comp.isOverviewAnimating());
    comp.setClockOverrideNs(4'600'000'000ULL);
    comp.setWorkspaceOverview(false);
    comp.setClockOverrideNs(5'100'000'000ULL);
    comp.advanceEffects(5'100'000'000ULL);
    QCOMPARE(comp.overviewProgress(), 0.0f);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::None);
    motion.detachCompositor(comp);
    detachMotion.dismiss();

    // 3. Reduced motion completes immediately on enter and exit even when animationsEnabled is true.
    comp.setReducedMotion(true);
    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());
    QVERIFY(!comp.isOverviewAnimating());
    QCOMPARE(comp.overviewProgress(), 1.0f);

    comp.setWorkspaceOverview(false);
    QVERIFY(!comp.isWorkspaceOverview());
    QVERIFY(!comp.isOverviewAnimating());
    QCOMPARE(comp.overviewProgress(), 0.0f);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::None);

    // 4. Zero-duration workspaceSwitchMs also completes immediately.
    comp.setReducedMotion(false);
    fx.workspaceSwitchMs = 0;
    comp.setEffectsConfig(fx);
    comp.setWorkspaceOverview(true);
    QVERIFY(!comp.isOverviewAnimating());
    QCOMPARE(comp.overviewProgress(), 1.0f);
    comp.setWorkspaceOverview(false);
    QVERIFY(!comp.isOverviewAnimating());
    QCOMPARE(comp.overviewProgress(), 0.0f);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::None);
}

void NativeOverviewTest::keyboardNavigationAndClientSuppression()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-kbd"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });

    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("WS2");
    const WorkspaceId ws3 = comp.createWorkspace("WS3");
    const WorkspaceId ws4 = comp.createWorkspace("WS4");
    QVERIFY(ws1.isValid() && ws2.isValid() && ws3.isValid() && ws4.isValid());

    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win1;
    QVERIFY(win1.map(client, comp, 320, 240, 0xFF3366CCu));
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId v1 = comp.views().ids().front();
    comp.focusView(v1);
    OverviewTestClient::pump(client.dpy, comp, 8);

    auto tapKey = [&](std::uint32_t code, std::uint32_t& t) {
        comp.injectKey(t, code, true);
        t += 10;
        comp.injectKey(t, code, false);
        t += 10;
        OverviewTestClient::pump(client.dpy, comp, 6);
    };

    // Before overview opens, the focused Wayland client receives keystrokes normally.
    std::uint32_t t = 100;
    tapKey(KEY_A, t);
    QVERIFY2(client.keyEvents.size() >= 2, "Focused Wayland client should receive keys outside overview");
    client.keyEvents.clear();

    // Enter overview with the selected tile starting on active workspace ws1.
    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1);

    // With one window, left and right move along the workspaces and stop at the ends. Up and down do nothing.
    tapKey(KEY_LEFT, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1);
    tapKey(KEY_RIGHT, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);
    tapKey(KEY_DOWN, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);
    tapKey(KEY_UP, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);
    tapKey(KEY_LEFT, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1);
    tapKey(KEY_PAGEUP, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1);
    tapKey(KEY_PAGEDOWN, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);
    tapKey(KEY_PAGEUP, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1);

    // Tab gives the keyboard to the controls, and Shift+Tab comes to them from their end.
    tapKey(KEY_TAB, t);
    QCOMPARE(comp.workspaceStream().overviewControlsOutput, comp.outputs().ids().front());
    QVERIFY(!comp.workspaceStream().overviewControlsFromEnd);
    comp.setOverviewControlsFocus({});
    comp.injectKey(t, KEY_LEFTSHIFT, true);
    t += 5;
    tapKey(KEY_TAB, t);
    comp.injectKey(t, KEY_LEFTSHIFT, false);
    t += 5;
    OverviewTestClient::pump(client.dpy, comp, 6);
    QVERIFY(comp.workspaceStream().overviewControlsOutput.isValid());
    QVERIFY(comp.workspaceStream().overviewControlsFromEnd);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1);
    comp.setOverviewControlsFocus({});

    // Arbitrary character key during overview must NOT leak to focused Wayland client.
    tapKey(KEY_A, t);
    QVERIFY2(client.keyEvents.empty(), "Focused Wayland client must receive zero keys during overview");

    // Move to ws2 and press Escape to dismiss overview and keep original workspace ws1.
    tapKey(KEY_RIGHT, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);
    tapKey(KEY_ESC, t);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws1);
    QVERIFY2(client.keyEvents.empty(), "Escape press/release must not leak to focused Wayland client");

    // Re-enter overview, move Right to ws2, and press Return to switch to ws2 and close overview.
    comp.setWorkspaceOverview(true);
    tapKey(KEY_RIGHT, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);
    tapKey(KEY_ENTER, t);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws2);
    QVERIFY2(client.keyEvents.empty(), "Return press/release must not leak to focused Wayland client");

    // Re-enter overview and press number key 3 with no modifiers to jump directly to ws3 and close overview.
    comp.setWorkspaceOverview(true);
    tapKey(KEY_3, t);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws3);

    // Re-enter overview and press Shift+1 so the modifier blocks direct jump. Then move right to ws4 and confirm with
    // Space.
    comp.setWorkspaceOverview(true);
    comp.injectKey(t, KEY_LEFTSHIFT, true);
    t += 5;
    tapKey(KEY_1, t);
    comp.injectKey(t, KEY_LEFTSHIFT, false);
    t += 5;
    OverviewTestClient::pump(client.dpy, comp, 6);
    QVERIFY(comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws3);
    tapKey(KEY_RIGHT, t);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws4);
    tapKey(KEY_SPACE, t);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws4);

    win1.destroy();
    client.disconnect();
}

void NativeOverviewTest::arrowKeysGoFromWindowToWindow()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-arrows"));
    const auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });
    const OutputId output = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("WS2");
    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    // One window at the left, and two at the right above each other.
    std::array<TestToplevel, 3> windows;
    const std::array places{RectI{10, 10, 380, 580}, RectI{410, 10, 380, 280}, RectI{410, 310, 380, 280}};
    for (std::size_t i = 0; i < windows.size(); ++i) {
        QVERIFY(windows[i].map(client, comp, places[i].width, places[i].height, 0xFF3366CCu));
        QVERIFY(comp.setViewGeometry(comp.views().ids()[i], places[i], false));
    }
    const std::vector<ViewId> views = comp.views().ids();
    comp.focusView(views[0]);

    std::uint32_t t = 100;
    const auto tap = [&](std::uint32_t code) {
        comp.injectKey(t++, code, true);
        comp.injectKey(t++, code, false);
    };
    const auto selected = [&] {
        return comp.overviewSections(output).selectedView;
    };
    comp.setWorkspaceOverview(true);
    QCOMPARE(selected(), views[0]);
    QVERIFY2(!comp.workspaceStream().overviewShowsCursor, "the cursor shows after the first key");
    tap(KEY_RIGHT);
    QVERIFY(comp.workspaceStream().overviewShowsCursor);
    const ViewId right = selected();
    QVERIFY(right == views[1] || right == views[2]);
    QCOMPARE(comp.overviewSections(output).windows.back().view, right);
    tap(KEY_DOWN);
    QCOMPARE(selected(), views[2]);
    tap(KEY_DOWN);
    QCOMPARE(selected(), views[2]);
    tap(KEY_UP);
    QCOMPARE(selected(), views[1]);
    tap(KEY_LEFT);
    QCOMPARE(selected(), views[0]);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1);

    // At the edge, the next key goes to the next workspace. That one is empty, and Left goes back.
    tap(KEY_RIGHT);
    tap(KEY_RIGHT);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);
    QVERIFY(!selected().isValid());
    tap(KEY_LEFT);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1);
    QCOMPARE(selected(), views[0]);

    // Two windows with the same place: the key goes through both.
    QVERIFY(comp.setViewGeometry(views[1], places[2], false));
    tap(KEY_RIGHT);
    QCOMPARE(selected(), views[1]);
    tap(KEY_RIGHT);
    QCOMPARE(selected(), views[2]);
    tap(KEY_LEFT);
    QCOMPARE(selected(), views[1]);
    tap(KEY_LEFT);
    QCOMPARE(selected(), views[0]);
    QVERIFY(comp.setViewGeometry(views[1], places[1], false));

    // Enter goes to the selected window.
    tap(KEY_RIGHT);
    tap(KEY_DOWN);
    QCOMPARE(selected(), views[2]);
    tap(KEY_ENTER);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.input().activeView(), views[2]);
    QCOMPARE(comp.stackingOrder().back(), views[2]);

    // Escape goes back, and forgets the selected window.
    comp.setWorkspaceOverview(true);
    tap(KEY_LEFT);
    QCOMPARE(selected(), views[0]);
    tap(KEY_ESC);
    QCOMPARE(comp.input().activeView(), views[2]);
    comp.setWorkspaceOverview(true);
    QCOMPARE(selected(), views[2]);

    // Enter on an empty workspace closes the overview and stays there.
    tap(KEY_PAGEDOWN);
    tap(KEY_ENTER);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws2);
    for (TestToplevel& window : windows) {
        window.destroy();
    }
    client.disconnect();
}

void NativeOverviewTest::keyboardBalanceAndPreOverviewRelease()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-kbal"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });

    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("WS2");
    QVERIFY(ws1.isValid() && ws2.isValid());

    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel win1;
    TestToplevel win2;
    QVERIFY(win1.map(client, comp, 320, 240, 0xFF3366CCu));
    QVERIFY(win2.map(client, comp, 320, 240, 0xFF33CC66u));
    QCOMPARE(comp.views().size(), std::size_t{2});
    const ViewId v1 = comp.views().ids()[0];
    const ViewId v2 = comp.views().ids()[1];
    QVERIFY(comp.moveViewToWorkspace(v2, ws2));
    comp.focusView(v1);
    OverviewTestClient::pump(client.dpy, comp, 8);
    client.keyEvents.clear();

    // 1. Pre-overview Super key press followed by release inside overview must deliver the release to the client.
    comp.injectKey(10, KEY_LEFTMETA, true);
    OverviewTestClient::pump(client.dpy, comp, 6);
    QCOMPARE(client.keyEvents.size(), std::size_t{1});
    QCOMPARE(client.keyEvents[0].first, static_cast<std::uint32_t>(KEY_LEFTMETA));
    QCOMPARE(client.keyEvents[0].second, static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_PRESSED));
    client.keyEvents.clear();

    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());

    comp.injectKey(20, KEY_LEFTMETA, false);
    OverviewTestClient::pump(client.dpy, comp, 6);
    QCOMPARE(client.keyEvents.size(), std::size_t{1});
    QCOMPARE(client.keyEvents[0].first, static_cast<std::uint32_t>(KEY_LEFTMETA));
    QCOMPARE(client.keyEvents[0].second, static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_RELEASED));
    client.keyEvents.clear();

    // 2. Pressing Return in overview to switch to ws2 and focus win2 must NOT include KEY_ENTER in wl_keyboard.enter.
    comp.injectKey(30, KEY_RIGHT, true);
    comp.injectKey(40, KEY_RIGHT, false);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);

    client.lastEnterKeys.clear();
    comp.injectKey(50, KEY_ENTER, true);
    OverviewTestClient::pump(client.dpy, comp, 8);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws2);
    QCOMPARE(comp.activeView(), v2);
    QCOMPARE(client.keyboardEnterSurface, win2.surface);
    QVERIFY2(std::find(client.lastEnterKeys.begin(), client.lastEnterKeys.end(), static_cast<std::uint32_t>(KEY_ENTER))
                 == client.lastEnterKeys.end(),
             "Overview-consumed KEY_ENTER must not appear in wl_keyboard.enter keys");

    comp.injectKey(60, KEY_ENTER, false);
    OverviewTestClient::pump(client.dpy, comp, 6);
    QVERIFY2(client.keyEvents.empty(), "Swallowed KEY_ENTER press and release must not leak to win2");

    win2.destroy();
    win1.destroy();
    client.disconnect();
}

void NativeOverviewTest::perOutputKeyboardDoesNotMigrateWorkspaces()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    OutputSpec s1 = makeOutputSpec(800, 600, "DP-1");
    OutputSpec s2 = makeOutputSpec(800, 600, "DP-2");
    s2.x = 800;
    std::vector<OutputSpec> specs{s1, s2};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-perout"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });

    WorkspaceConfig gridCfg;
    gridCfg.mode = WorkspaceSwitchMode::PerOutput;
    comp.setWorkspaceConfig(gridCfg);

    QCOMPARE(comp.outputs().ids().size(), std::size_t{2});
    const OutputId dp1 = comp.outputs().ids()[0];
    const OutputId dp2 = comp.outputs().ids()[1];
    const WorkspaceId ws1a = comp.activeWorkspaceForOutput(dp1);
    const WorkspaceId ws2a = comp.activeWorkspaceForOutput(dp2);
    const WorkspaceId ws1b = comp.createWorkspace("DP1-WS2", dp1);
    const WorkspaceId ws2b = comp.createWorkspace("DP2-WS2", dp2);
    QVERIFY(ws1a.isValid() && ws2a.isValid() && ws1b.isValid() && ws2b.isValid());

    // Open overview with pointer on DP-1, move selection right on DP-1, then move pointer to DP-2 and press Escape.
    comp.injectPointerMotionAbsolute(10, 200.0, 200.0);
    comp.setWorkspaceOverview(true);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1a);
    comp.injectKey(20, KEY_RIGHT, true);
    comp.injectKey(25, KEY_RIGHT, false);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1b);

    comp.injectPointerMotionAbsolute(30, 1000.0, 200.0);
    comp.injectKey(40, KEY_ESC, true);
    comp.injectKey(45, KEY_ESC, false);
    QVERIFY(!comp.isWorkspaceOverview());
    const WorkspaceHot* ws1aHot = comp.workspaces().hot(ws1a);
    QVERIFY(ws1aHot != nullptr);
    QCOMPARE(ws1aHot->output, dp1);
    QCOMPARE(comp.activeWorkspaceForOutput(dp1), ws1a);
    QCOMPARE(comp.activeWorkspaceForOutput(dp2), ws2a);

    // Open overview on DP-1, select ws1b, move pointer to DP-2, and press Return. ws1b must stay owned by DP-1.
    comp.injectPointerMotionAbsolute(50, 200.0, 200.0);
    comp.setWorkspaceOverview(true);
    comp.injectKey(60, KEY_RIGHT, true);
    comp.injectKey(65, KEY_RIGHT, false);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws1b);

    comp.injectPointerMotionAbsolute(70, 1000.0, 200.0);
    // The next key, and not the pointer, brings the selection to the other output.
    QCOMPARE(comp.overviewCursorOutput(), dp1);
    comp.injectKey(80, KEY_ENTER, true);
    comp.injectKey(85, KEY_ENTER, false);
    QVERIFY(!comp.isWorkspaceOverview());
    const WorkspaceHot* ws1bHot = comp.workspaces().hot(ws1b);
    QVERIFY(ws1bHot != nullptr);
    QCOMPARE(ws1bHot->output, dp1);
    QCOMPARE(comp.activeWorkspaceForOutput(dp1), ws1b);
    QCOMPARE(comp.activeWorkspaceForOutput(dp2), ws2a);

    comp.injectPointerMotionAbsolute(90, 200.0, 200.0);
    comp.setWorkspaceOverview(true);
    comp.injectPointerMotionAbsolute(100, 1000.0, 200.0);
    comp.injectKey(110, KEY_PAGEDOWN, true);
    comp.injectKey(115, KEY_PAGEDOWN, false);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2b);
    QCOMPARE(comp.overviewCursorOutput(), dp2);
    comp.setWorkspaceOverview(false);

    // A key does this also when it finds no next workspace, and so does Tab.
    std::uint32_t now = 120;
    for (const std::uint32_t key : {KEY_PAGEUP, KEY_LEFT, KEY_UP, KEY_TAB}) {
        comp.injectPointerMotionAbsolute(now, 200.0, 200.0);
        comp.setWorkspaceOverview(true);
        comp.injectPointerMotionAbsolute(now + 1, 1000.0, 200.0);
        QCOMPARE(comp.overviewCursorOutput(), dp1);
        comp.injectKey(now + 2, key, true);
        comp.injectKey(now + 3, key, false);
        QCOMPARE(comp.overviewSelectedWorkspace(), ws2a);
        comp.setOverviewControlsFocus({});
        QCOMPARE(comp.overviewCursorOutput(), dp2);
        comp.setWorkspaceOverview(false);
        now += 10;
    }
}

void NativeOverviewTest::stillPointerMarksTheWindowThatComesBelowIt()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-still"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel w1, w2;
    QVERIFY(w1.map(client, comp, 300, 220, 0xFFFF3333u));
    QVERIFY(w2.map(client, comp, 300, 220, 0xFF33FF33u));
    const ViewId v1 = comp.views().ids()[0];
    const ViewId v2 = comp.views().ids()[1];
    const RectI left{40, 40, 300, 220};
    const RectI right{420, 300, 300, 220};
    QVERIFY(comp.setViewGeometry(v1, left, false));
    QVERIFY(comp.setViewGeometry(v2, right, false));
    comp.focusView(v2);

    comp.setWorkspaceOverview(true);
    const auto frame = [&comp] {
        comp.advanceOverview(comp.currentMonotonicNs());
    };
    frame();
    const OverviewSections shown = comp.overviewSections(comp.outputs().ids().front());
    const double zoom = static_cast<double>(shown.layout.picture.width) / shown.layout.area.width;
    comp.injectPointerMotionAbsolute(10,
                                     shown.layout.picture.x + (left.x + left.width / 2 - shown.layout.area.x) * zoom,
                                     shown.layout.picture.y + (left.y + left.height / 2 - shown.layout.area.y) * zoom);
    QCOMPARE(comp.overviewHoveredView(), v1);

    // The windows change their places, as "Promote" does, and the pointer does not move.
    QVERIFY(comp.setViewGeometry(v1, right, false));
    QVERIFY(comp.setViewGeometry(v2, left, false));
    frame();
    QCOMPARE(comp.overviewHoveredView(), v2);

    // The window leaves the pointer, and no window comes there.
    QVERIFY(comp.setViewGeometry(v2, right, false));
    frame();
    QVERIFY(!comp.overviewHoveredView().isValid());

    // A window comes back below the pointer.
    QVERIFY(comp.setViewGeometry(v1, left, false));
    frame();
    QCOMPARE(comp.overviewHoveredView(), v1);

    // A frame with no change draws nothing.
    const OutputId output = comp.outputs().ids().front();
    comp.outputDamageRing(output)->commitFrame(1);
    QVERIFY(!comp.hasPendingOutputDamage());
    frame();
    frame();
    QVERIFY(!comp.hasPendingOutputDamage());

    // An arrow key selects the other window. The pointer lies on this one, and does not take the selection back.
    QCOMPARE(comp.overviewSections(output).selectedView, v2);
    const auto press = [&comp](std::uint32_t key) {
        comp.injectKey(20, key, true);
        comp.injectKey(21, key, false);
    };
    press(KEY_LEFT);
    QCOMPARE(comp.overviewSections(output).selectedView, v1);
    press(KEY_RIGHT);
    QCOMPARE(comp.overviewSections(output).selectedView, v2);
    comp.outputDamageRing(output)->commitFrame(1);
    frame();
    frame();
    QCOMPARE(comp.overviewSections(output).selectedView, v2);
    QCOMPARE(comp.overviewHoveredView(), v1);
    QVERIFY(!comp.hasPendingOutputDamage());

    // After a key, a window that leaves the pointer loses its mark, and one that opens there gets none.
    QVERIFY(comp.setViewGeometry(v1, RectI{40, 340, 300, 220}, false));
    frame();
    QVERIFY(!comp.overviewHoveredView().isValid());
    TestToplevel w3;
    QVERIFY(w3.map(client, comp, 300, 220, 0xFF3333FFu));
    const ViewId v3 = comp.views().ids()[2];
    QVERIFY(comp.setViewGeometry(v3, left, false));
    const ViewId selected = comp.overviewSections(output).selectedView;
    frame();
    QVERIFY(!comp.overviewHoveredView().isValid());
    QCOMPARE(comp.overviewSections(output).selectedView, selected);

    // The pointer moves again, so its window has the mark, and keeps up with the windows again.
    comp.injectPointerMotionRelative(30, 1.0, 0.0);
    QCOMPARE(comp.overviewHoveredView(), v3);
    QVERIFY(comp.setViewGeometry(v3, right, false));
    frame();
    QVERIFY(!comp.overviewHoveredView().isValid());
    QVERIFY(comp.setViewGeometry(v1, left, false));
    frame();
    QCOMPARE(comp.overviewHoveredView(), v1);

    // A key that shows another workspace marks no window of it, and a press makes the pointer the last input again.
    const WorkspaceId other = comp.createWorkspace("Other");
    QVERIFY(comp.moveViewToWorkspace(v3, other));
    QVERIFY(comp.setViewGeometry(v3, left, false));
    frame();
    press(KEY_PAGEDOWN);
    QCOMPARE(comp.overviewSelectedWorkspace(), other);
    frame();
    QVERIFY(!comp.overviewHoveredView().isValid());
    press(KEY_PAGEUP);
    frame();
    QVERIFY(!comp.overviewHoveredView().isValid());
    comp.injectPointerButton(40, BTN_RIGHT, true);
    comp.injectPointerButton(41, BTN_RIGHT, false);
    comp.closeOverviewMenu();
    frame();
    QCOMPARE(comp.overviewHoveredView(), v1);

    // A gesture that closes the overview makes the workspace larger, and the mark stays until its end. The window at
    // the right moves away from the pointer at its first corner then.
    const auto pointAt = [&](double x, double y) {
        comp.injectPointerMotionAbsolute(45, shown.layout.picture.x + (x - shown.layout.area.x) * zoom,
                                         shown.layout.picture.y + (y - shown.layout.area.y) * zoom);
    };
    pointAt(right.x + 6.0, right.y + 6.0);
    QCOMPARE(comp.overviewHoveredView(), v2);
    comp.beginOverviewInteractiveZoom();
    for (const float progress : {0.8f, 0.5f, 0.2f}) {
        comp.updateOverviewInteractiveZoom(progress);
        frame();
        QVERIFY(comp.overviewHitAt(comp.input().pointerX(), comp.input().pointerY()).view != v2);
        QCOMPARE(comp.overviewHoveredView(), v2);
    }
    comp.endOverviewInteractiveZoom(true);
    frame();
    QCOMPARE(comp.overviewHoveredView(), v2);
    pointAt(left.x + left.width / 2.0, left.y + left.height / 2.0);

    // A layer surface that opens below the pointer covers the window.
    TestLayerSurface popout;
    QVERIFY(popout.map(client, comp, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "popout",
                       ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
                           | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                       0, 0, -1, 0xFF2050FFu));
    frame();
    QVERIFY(!comp.overviewHoveredView().isValid());
    popout.destroy();
    OverviewTestClient::pump(client.dpy, comp, 12);
    frame();
    QCOMPARE(comp.overviewHoveredView(), v1);

    // A window that the user holds still draws nothing new.
    comp.injectPointerButton(50, BTN_LEFT, true);
    comp.injectPointerMotionRelative(51, 30.0, 0.0);
    QVERIFY(comp.overviewDrag().dragging);
    frame();
    comp.outputDamageRing(output)->commitFrame(1);
    frame();
    frame();
    QVERIFY(!comp.hasPendingOutputDamage());
    comp.injectKey(52, KEY_ESC, true);
    comp.injectKey(53, KEY_ESC, false);
    comp.injectPointerButton(54, BTN_LEFT, false);
}

void NativeOverviewTest::windowHoverClickDismissAndCrossWorkspaceDrag()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-pick"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });

    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("WS2");

    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel w1, w2, w3;
    QVERIFY(w1.map(client, comp, 300, 220, 0xFFFF3333u));
    QVERIFY(w2.map(client, comp, 300, 220, 0xFF33FF33u));
    QVERIFY(w3.map(client, comp, 300, 220, 0xFF3333FFu));
    QCOMPARE(comp.views().size(), std::size_t{3});
    const ViewId v1 = comp.views().ids()[0];
    const ViewId v2 = comp.views().ids()[1];
    const ViewId v3 = comp.views().ids()[2];
    QVERIFY(comp.setViewGeometry(v1, RectI{40, 40, 300, 220}, false));
    QVERIFY(comp.setViewGeometry(v2, RectI{420, 300, 300, 220}, false));
    QVERIFY(comp.setViewGeometry(v3, RectI{80, 120, 300, 220}, false));
    QVERIFY(comp.moveViewToWorkspace(v3, ws2));

    const OutputHot* const oh = comp.outputs().hot(outId);
    QVERIFY(oh != nullptr);
    std::vector<WorkspaceStreamTile> tiles;

    auto viewCenterInTile = [&](const WorkspaceStreamTile& tile, ViewId vid) -> std::pair<double, double> {
        const RectI g = comp.viewFrameGeometry(vid);
        const double cx = tile.dstRect.x + static_cast<double>(tile.insetX)
            + static_cast<double>(g.x + g.width / 2 - oh->logicalGeometry.x) * static_cast<double>(tile.zoomScale);
        const double cy = tile.dstRect.y + static_cast<double>(tile.insetY)
            + static_cast<double>(g.y + g.height / 2 - oh->logicalGeometry.y) * static_cast<double>(tile.zoomScale);
        return {cx, cy};
    };

    // The accent edges of windows in the picture of the large workspace, at their places on the output.
    const auto windowEdges = [&] {
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildWorkspaceStreamPlan(outId, arena, plan);
        std::vector<WorkspaceStreamTile> now;
        comp.computeOverviewTiles(outId, now);
        std::vector<RectI> edges;
        for (const OffscreenPassPlan& pass : plan.offscreenPasses) {
            for (const QuadDrawItem& draw : pass.draws) {
                if (draw.op == DrawOpKind::SolidRect && !draw.cutoutPixels.isEmpty()
                    && std::equal(draw.colorRgba.begin(), draw.colorRgba.begin() + 3,
                                  comp.decorationStyle().accentColor.begin())) {
                    RectI edge = draw.dstPixels;
                    edge.x += now[0].dstRect.x + static_cast<std::int32_t>(std::lround(now[0].insetX));
                    edge.y += now[0].dstRect.y + static_cast<std::int32_t>(std::lround(now[0].insetY));
                    edges.push_back(edge);
                }
            }
        }
        return edges;
    };

    // 1. The focused window of the current workspace has an edge inside its frame.
    comp.focusView(v1);
    comp.setWorkspaceOverview(true);
    comp.computeOverviewTiles(outId, tiles);
    QCOMPARE(tiles.size(), std::size_t{3});
    const std::vector<RectI> focused = windowEdges();
    QCOMPARE(focused.size(), std::size_t{1});
    const auto [focusX, focusY] = viewCenterInTile(tiles[0], v1);
    QVERIFY(std::abs(focused[0].x + focused[0].width / 2.0 - focusX) <= 1.5);
    QVERIFY(std::abs(focused[0].y + focused[0].height / 2.0 - focusY) <= 1.5);

    // A window of the large workspace below the pointer has an edge too. Only a small card is a hovered workspace.
    const auto [v2X, v2Y] = viewCenterInTile(tiles[0], v2);
    comp.injectPointerMotionAbsolute(10, v2X, v2Y);
    QVERIFY(!comp.overviewHoveredWorkspace().isValid());
    QCOMPARE(comp.overviewHoveredView(), v2);
    QCOMPARE(windowEdges().size(), std::size_t{2});
    comp.injectPointerMotionAbsolute(11, tiles[2].dstRect.x + 12.0, tiles[2].dstRect.y + 12.0);
    QCOMPARE(comp.overviewHoveredWorkspace(), ws2);
    QVERIFY(!comp.overviewHoveredView().isValid());
    QCOMPARE(windowEdges().size(), std::size_t{1});

    // A press on an empty place of the large workspace does nothing.
    comp.injectPointerMotionAbsolute(17, tiles[0].dstRect.x + 2.0, tiles[0].dstRect.y + 2.0);
    QVERIFY(!comp.overviewHoveredWorkspace().isValid());
    QVERIFY(!comp.overviewHoveredView().isValid());
    comp.injectPointerButton(18, BTN_LEFT, true);
    comp.injectPointerButton(19, BTN_LEFT, false);
    QVERIFY(comp.isWorkspaceOverview());

    // 2. Clicking empty space outside all tiles dismisses overview cleanly without switching workspace.
    comp.injectPointerMotionAbsolute(20, 4.0, 4.0);
    QVERIFY(!comp.overviewHoveredWorkspace().isValid());
    comp.injectPointerButton(21, BTN_LEFT, true);
    comp.injectPointerButton(22, BTN_LEFT, false);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws1);

    // 3. Dragging v1 from the large workspace onto the small card of ws2 moves v1 to ws2 while keeping overview open.
    comp.setWorkspaceOverview(true);
    const auto [v1X, v1Y] = viewCenterInTile(tiles[0], v1);
    const double ws2EmptyX = static_cast<double>(tiles[2].dstRect.right() - 12);
    const double ws2EmptyY = static_cast<double>(tiles[2].dstRect.bottom() - 12);
    comp.injectPointerMotionAbsolute(30, v1X, v1Y);
    comp.injectPointerButton(31, BTN_LEFT, true);
    comp.injectPointerMotionAbsolute(32, ws2EmptyX, ws2EmptyY);
    QVERIFY(comp.overviewDrag().dragging);
    QCOMPARE(comp.overviewDrag().draggedView, v1);
    QCOMPARE(comp.overviewDrag().hoverWorkspace, ws2);
    comp.injectPointerButton(33, BTN_LEFT, false);
    QVERIFY(comp.isWorkspaceOverview());
    const ViewHot* const v1AfterDrag = comp.views().hot(v1);
    QVERIFY(v1AfterDrag != nullptr);
    QCOMPARE(v1AfterDrag->workspace, ws2);

    // 4. A press on the small card of ws2 makes it the large workspace. A press on v3 there switches to ws2, focuses
    // v3, and closes overview cleanly (even with animations on).
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 180;
    comp.setEffectsConfig(fx);
    comp.setClockOverrideNs(5'000'000'000ULL);

    comp.injectPointerMotionAbsolute(34, ws2EmptyX, ws2EmptyY);
    comp.injectPointerButton(35, BTN_LEFT, true);
    comp.injectPointerButton(36, BTN_LEFT, false);
    QVERIFY(comp.isWorkspaceOverview());
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);
    QCOMPARE(comp.activeWorkspace(), ws1);
    comp.computeOverviewTiles(outId, tiles);
    QCOMPARE(tiles[0].workspace, ws2);

    const auto [v3X, v3Y] = viewCenterInTile(tiles[0], v3);
    comp.injectPointerMotionAbsolute(40, v3X, v3Y);
    comp.injectPointerButton(41, BTN_LEFT, true);
    comp.injectPointerButton(42, BTN_LEFT, false);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws2);
    QCOMPARE(comp.activeView(), v3);
    // Must zoom out via Overview close animation (not clobbered by a redundant SwitchSlide).
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::Overview);
    QVERIFY(comp.isOverviewAnimating());
    comp.setClockOverrideNs(5'250'000'000ULL);
    comp.advanceEffects(5'250'000'000ULL);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::None);

    w3.destroy();
    w2.destroy();
    w1.destroy();
    client.disconnect();
}

void NativeOverviewTest::layerShellVisibilityBackdropAndRules()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    // Verify layerRules config loading, validation, schema, and application via PhosphorConfigManager.
    const QByteArray cfgJson = R"JSON({
        "effects": {
            "wobblyEnabled": false
        },
        "layerRules": [
            { "namespace": "lambent-backdrop", "overviewBackdrop": true },
            { "namespace": "hidden-*", "hideInOverview": true }
        ]
    })JSON";
    const QVariantMap validation = PhosphorConfigManager::validateJsonBytes(cfgJson, QStringLiteral("test.json"));
    QVERIFY2(validation.value(QStringLiteral("valid")).toBool(), "layerRules config must validate cleanly");
    QVERIFY(validation.value(QStringLiteral("warnings")).toList().isEmpty());
    QVERIFY(PhosphorConfigManager::configSchema()
                .value(QStringLiteral("properties"))
                .toMap()
                .contains(QStringLiteral("layerRules")));

    const QString cfgPath = env.dir.path() + QStringLiteral("/config/phosphor/config.json");
    QDir().mkpath(QFileInfo(cfgPath).absolutePath());
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(cfgJson);
    }

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(400, 300)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-layers"));

    PhosphorConfigManager cfgMgr(cfgPath);
    QVERIFY(cfgMgr.reload());
    QCOMPARE(cfgMgr.data().layerRules.size(), std::size_t{2});
    QCOMPARE(cfgMgr.toVariantMap().value(QStringLiteral("layerRules")).toList().size(), 2);
    cfgMgr.applyTo(comp);
    QCOMPARE(comp.layerRules().size(), std::size_t{2});

    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("WS2");
    QVERIFY(ws1.isValid() && ws2.isValid());

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        comp.shutdown();
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto cleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 400, 300);

    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));

    // BACKGROUND layer with overviewBackdrop=true (bright blue 0xFF2050FF).
    TestLayerSurface backdropLayer;
    QVERIFY(backdropLayer.map(client, comp, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "lambent-backdrop",
                              ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
                                  | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                              0, 0, -1, 0xFF2050FFu));

    // TOP layer bar (40px tall, bright yellow 0xFFFFFF20) stays visible and clickable in overview.
    TestLayerSurface topBar;
    QVERIFY(topBar.map(client, comp, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "lambent-bar",
                       ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                           | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                       0, 40, 40, 0xFFFFFF20u));

    // TOP layer matching "hidden-*" (hideInOverview=true, bright magenta 0xFFFF20FF) hides in overview.
    TestLayerSurface hiddenOsd;
    QVERIFY(hiddenOsd.map(client, comp, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "hidden-osd",
                          ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, 80, 40, 0,
                          0xFFFF20FFu));

    // Map one red window on ws1 so workspace tiles have distinct content.
    TestToplevel w1;
    QVERIFY(w1.map(client, comp, 360, 220, 0xFFE02020u));
    QVERIFY(!comp.views().ids().empty());
    const ViewId v1 = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(v1, RectI{20, 50, 360, 220}, false));

    // Enter overview and verify pixel output.
    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());

    // The picture of the large workspace has its window and no layer surface.
    {
        FrameArena arena;
        FramePlan ovPlan(arena.resource());
        comp.buildWorkspaceStreamPlan(outId, arena, ovPlan);
        QCOMPARE(ovPlan.offscreenPasses.size(), std::size_t{1});
        for (const QuadDrawItem& draw : ovPlan.offscreenPasses[0].draws) {
            QVERIFY(!draw.surface.isValid() || draw.surface == comp.views().hot(v1)->surface);
        }
    }

    QImage img;
    QVERIFY(renderer.captureOutput(comp, outId, img));
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    QCOMPARE(img.width(), 400);
    QCOMPARE(img.height(), 300);

    // 1. Top bar (y=15, x=200) must remain bright yellow above overview!
    const QColor barPx = img.pixelColor(200, 15);
    QVERIFY2(barPx.red() > 220 && barPx.green() > 220 && barPx.blue() < 60,
             qPrintable(QStringLiteral("Expected yellow TOP bar above overview, got r=%1 g=%2 b=%3")
                            .arg(barPx.red())
                            .arg(barPx.green())
                            .arg(barPx.blue())));

    // 2. Hidden OSD area (bottom-right x=360, y=280) must NOT show magenta (shows dimmed blue backdrop instead).
    const QColor hiddenPx = img.pixelColor(360, 280);
    QVERIFY2(hiddenPx.blue() > hiddenPx.red() + 40 && hiddenPx.red() < 80,
             qPrintable(QStringLiteral("Expected hidden-osd omitted over blue overview backdrop, got r=%1 g=%2 b=%3")
                            .arg(hiddenPx.red())
                            .arg(hiddenPx.green())
                            .arg(hiddenPx.blue())));

    // 3. Backdrop area outside tiles (bottom-left x=20, y=280) must show dimmed blue backdrop layer.
    const QColor backdropPx = img.pixelColor(20, 280);
    QVERIFY2(backdropPx.blue() > 80 && backdropPx.blue() > backdropPx.red() + 40,
             qPrintable(QStringLiteral("Expected blue overview backdrop behind tiles, got r=%1 g=%2 b=%3")
                            .arg(backdropPx.red())
                            .arg(backdropPx.green())
                            .arg(backdropPx.blue())));

    // 4. Pointer hovering and clicking TOP bar reaches the layer client and keeps overview open!
    client.pointerButtonEvents.clear();
    client.pointerEnterSurface = nullptr;
    comp.injectPointerMotionAbsolute(100, 200.0, 15.0);
    comp.injectPointerButton(101, BTN_LEFT, true);
    comp.injectPointerButton(102, BTN_LEFT, false);
    OverviewTestClient::pump(client.dpy, comp, 12);
    QCOMPARE(client.pointerEnterSurface, topBar.surface);
    QCOMPARE(client.pointerButtonEvents.size(), std::size_t{2});
    QCOMPARE(client.pointerButtonEvents[0].first, static_cast<std::uint32_t>(BTN_LEFT));
    QCOMPARE(client.pointerButtonEvents[0].second, static_cast<std::uint32_t>(WL_POINTER_BUTTON_STATE_PRESSED));
    QCOMPARE(client.pointerButtonEvents[1].second, static_cast<std::uint32_t>(WL_POINTER_BUTTON_STATE_RELEASED));
    QVERIFY2(comp.isWorkspaceOverview(), "Clicking TOP bar surface must NOT dismiss overview");

    // 5. Moving pointer over hidden-osd rect must NOT focus the hidden layer surface.
    comp.injectPointerMotionAbsolute(110, 360.0, 280.0);
    OverviewTestClient::pump(client.dpy, comp, 8);
    QVERIFY(client.pointerEnterSurface != hiddenOsd.surface);

    w1.destroy();
    hiddenOsd.destroy();
    topBar.destroy();
    backdropLayer.destroy();
    client.disconnect();
}

void NativeOverviewTest::layerRulesConfigValidationAndReload()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    // Malformed layerRules entries must fail validation and never silently match all namespaces.
    const QByteArray malformedJson = R"JSON({
        "layerRules": [
            "not-an-object",
            { "hideInOverview": true },
            { "namespace": "   ", "hideInOverview": true },
            { "namespace": "bad-bool", "overviewBackdrop": "yes", "hideInOverview": 1 },
            { "namespace": "valid-bar", "overviewBackdrop": false, "hideInOverview": true, "extraKey": 42 }
        ]
    })JSON";
    const QVariantMap val = PhosphorConfigManager::validateJsonBytes(malformedJson, QStringLiteral("malformed.json"));
    QCOMPARE(val.value(QStringLiteral("valid")).toBool(), false);
    QCOMPARE(val.value(QStringLiteral("errors")).toList().size(), 4);
    QVERIFY(!val.value(QStringLiteral("warnings")).toList().isEmpty());

    const QString cfgPath = env.dir.path() + QStringLiteral("/config/phosphor/config.json");
    QDir().mkpath(QFileInfo(cfgPath).absolutePath());
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(malformedJson);
    }

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-cfg"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });

    PhosphorConfigManager cfgMgr(cfgPath);
    QVERIFY(cfgMgr.reload());
    cfgMgr.applyTo(comp);
    // A wrong entry is left out.
    QCOMPARE(comp.layerRules().size(), std::size_t{1});
    QCOMPARE(comp.layerRules()[0].namespacePattern, std::string("valid-bar"));
    QCOMPARE(comp.layerRules()[0].hideInOverview, true);

    // Reloading after removing layerRules clears active rules cleanly.
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("{}");
    }
    QVERIFY(cfgMgr.reload());
    cfgMgr.applyTo(comp);
    QVERIFY(comp.layerRules().empty());
}

void NativeOverviewTest::ipcToggleSetStateAndEvents()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-ipc"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });

    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("Workspace 2");
    QVERIFY(ws1.isValid() && ws2.isValid());
    const WorkspaceCold* const ws1Cold = comp.workspaces().cold(ws1);
    const WorkspaceCold* const ws2Cold = comp.workspaces().cold(ws2);
    QVERIFY(ws1Cold != nullptr && ws2Cold != nullptr);
    const QString ws1Uuid = QString::fromStdString(ws1Cold->uuid);
    const QString ws2Uuid = QString::fromStdString(ws2Cold->uuid);

    PhosphorIpc::IpcRouter router;
    EffectsIpcTarget effectsIpc(&comp, &router);
    QVERIFY(router.registerTarget(QStringLiteral("effects"), &effectsIpc));
    const QString sockPath = env.runtimePath(QStringLiteral("phosphor-overview-ipc.sock"));
    QVERIFY(router.start(sockPath));

    QLocalSocket sub;
    sub.connectToServer(sockPath);
    QVERIFY(sub.waitForConnected(2000));
    sub.write("{\"id\":1,\"type\":\"subscribe\",\"target\":\"effects\",\"signal\":\"overviewChanged\"}\n");
    QVERIFY(sub.waitForBytesWritten(2000));
    QTRY_VERIFY(router.hasSubscribers(QStringLiteral("effects"), QStringLiteral("overviewChanged")));

    QSignalSpy spy(&effectsIpc, &EffectsIpcTarget::overviewChanged);

    // 1. setOverview(true) + overviewState() + status() query.
    QVERIFY(router.invoke(QStringLiteral("effects"), QStringLiteral("setOverview"), {true}).toBool());
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toBool(), true);

    const QVariantMap st = router.invoke(QStringLiteral("effects"), QStringLiteral("overviewState"), {}).toMap();
    QCOMPARE(st.value(QStringLiteral("active")).toBool(), true);
    QCOMPARE(st.value(QStringLiteral("overviewActive")).toBool(), true);
    QCOMPARE(st.value(QStringLiteral("overviewProgress")).toDouble(), 1.0);
    QCOMPARE(st.value(QStringLiteral("selectedWorkspace")).toString(), ws1Uuid);
    QCOMPARE(st.value(QStringLiteral("selectedWorkspaceNumber")).toInt(), 1);

    const QVariantMap statusMap = router.invoke(QStringLiteral("effects"), QStringLiteral("status"), {}).toMap();
    QCOMPARE(statusMap.value(QStringLiteral("overviewActive")).toBool(), true);
    QCOMPARE(statusMap.value(QStringLiteral("overviewProgress")).toDouble(), 1.0);
    QCOMPARE(statusMap.value(QStringLiteral("selectedWorkspace")).toString(), ws1Uuid);

    // 2. Keyboard navigation updates selectedWorkspace visible via overviewState().
    comp.injectKey(10, KEY_RIGHT, true);
    comp.injectKey(20, KEY_RIGHT, false);
    const QVariantMap stMoved = router.invoke(QStringLiteral("effects"), QStringLiteral("overviewState"), {}).toMap();
    QCOMPARE(stMoved.value(QStringLiteral("selectedWorkspace")).toString(), ws2Uuid);
    QCOMPARE(stMoved.value(QStringLiteral("selectedWorkspaceNumber")).toInt(), 2);

    // 3. toggleOverview() closes overview and broadcasts overviewChanged(false).
    QCOMPARE(router.invoke(QStringLiteral("effects"), QStringLiteral("toggleOverview"), {}).toBool(), false);
    QCOMPARE(spy.count(), 2);
    QCOMPARE(spy.at(1).at(0).toBool(), false);

    const QVariantMap stClosed = router.invoke(QStringLiteral("effects"), QStringLiteral("overviewState"), {}).toMap();
    QCOMPARE(stClosed.value(QStringLiteral("overviewActive")).toBool(), false);
    QCOMPARE(stClosed.value(QStringLiteral("overviewProgress")).toDouble(), 0.0);

    // 4. Verify wire subscriber received both overviewChanged events over Unix socket.
    QByteArray payload;
    QList<bool> receivedStates;
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            if (sub.bytesAvailable() > 0 || sub.waitForReadyRead(20)) {
                payload.append(sub.readAll());
            }
            receivedStates.clear();
            for (const QByteArray& line : payload.split('\n')) {
                if (line.trimmed().isEmpty()) {
                    continue;
                }
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                if (obj.value(QStringLiteral("type")).toString() == QLatin1String("event")
                    && obj.value(QStringLiteral("subscriptionId")).toInt() == 1) {
                    const QJsonArray args = obj.value(QStringLiteral("args")).toArray();
                    if (!args.isEmpty()) {
                        receivedStates.append(args.at(0).toBool());
                    }
                }
            }
            return receivedStates.size() >= 2;
        }(),
        2000);
    QCOMPARE(receivedStates.at(0), true);
    QCOMPARE(receivedStates.at(1), false);
}

void NativeOverviewTest::overviewTilesStayInsideWorkArea_data()
{
    QTest::addColumn<double>("scale");
    QTest::addColumn<std::uint32_t>("edge");
    QTest::addColumn<std::int32_t>("margin");

    const std::pair<const char*, std::uint32_t> edges[] = {
        {"top", ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP},
        {"bottom", ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM},
        {"left", ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT},
        {"right", ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT},
    };
    for (const double scale : {1.0, 1.5}) {
        for (const auto& [name, edge] : edges) {
            for (const std::int32_t margin : {0, 12}) {
                QTest::addRow("%s-scale%.1f-margin%d", name, scale, margin) << scale << edge << margin;
            }
        }
    }
}

void NativeOverviewTest::overviewTilesStayInsideWorkArea()
{
    QFETCH(double, scale);
    QFETCH(std::uint32_t, edge);
    QFETCH(std::int32_t, margin);

    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    OutputSpec spec = makeOutputSpec(1280, 720);
    spec.scale = scale;
    spec.hasExplicitScale = true;
    std::vector<OutputSpec> specs{spec};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-workarea"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    const OutputId outId = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    QVERIFY(comp.createWorkspace("WS2").isValid());
    QVERIFY(comp.createWorkspace("WS3").isValid());
    QVERIFY(ws1.isValid());

    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));

    // A floating panel on one edge: anchored to that edge and both perpendicular edges, 48 logical pixels
    // thick, with an exclusive zone of its thickness and, when floating, a margin on every side.
    const bool horizontal = edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP || edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
    const std::uint32_t anchor = edge
        | (horizontal ? (ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)
                      : (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM));
    constexpr std::int32_t kThickness = 48;
    TestLayerSurface panel;
    QVERIFY(panel.map(client, comp, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-panel", anchor, horizontal ? 0 : kThickness,
                      horizontal ? kThickness : 0, kThickness, 0xFF20C0FFu, margin));

    const OutputHot* const oh = comp.outputs().hot(outId);
    QVERIFY(oh != nullptr);
    const RectI out = oh->logicalGeometry;
    const RectI work = oh->workArea();
    const std::int32_t reserved = kThickness + margin;
    if (edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) {
        QCOMPARE(work.y, out.y + reserved);
    } else if (edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) {
        QCOMPARE(work.bottom(), out.bottom() - reserved);
    } else if (edge == ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) {
        QCOMPARE(work.x, out.x + reserved);
    } else {
        QCOMPARE(work.right(), out.right() - reserved);
    }

    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());
    QCOMPARE(comp.overviewProgress(), 1.0f);

    // The tiles that the pointer hits lie inside the work area, so the panel covers none of them.
    std::vector<WorkspaceStreamTile> tiles;
    comp.computeOverviewTiles(outId, tiles);
    QCOMPARE(tiles.size(), std::size_t{4});
    for (const WorkspaceStreamTile& tile : tiles) {
        QVERIFY2(work.intersected(tile.dstRect) == tile.dstRect,
                 qPrintable(QStringLiteral("tile %1,%2 %3x%4 is outside the work area %5,%6 %7x%8")
                                .arg(tile.dstRect.x)
                                .arg(tile.dstRect.y)
                                .arg(tile.dstRect.width)
                                .arg(tile.dstRect.height)
                                .arg(work.x)
                                .arg(work.y)
                                .arg(work.width)
                                .arg(work.height)));
    }
    // The large card shows the whole work area, and no window touches its edge.
    const WorkspaceStreamTile& large = tiles.front();
    const auto zoom = static_cast<double>(large.zoomScale);
    const double left = large.insetX + (work.x - out.x) * zoom;
    const double top = large.insetY + (work.y - out.y) * zoom;
    for (const double margin :
         {left, top, large.dstRect.width - left - work.width * zoom, large.dstRect.height - top - work.height * zoom}) {
        QVERIFY2(std::abs(margin - kOverviewLargePadding) <= 1.0, qPrintable(QStringLiteral("margin %1").arg(margin)));
    }

    // The frame plan draws the tiles, and the selection frame around the active one, inside the work area.
    FrameArena arena;
    FramePlan plan(arena.resource());
    comp.buildWorkspaceStreamPlan(outId, arena, plan);
    QCOMPARE(plan.outputPasses.size(), std::size_t{1});
    const RectI workPx{static_cast<std::int32_t>(std::floor((work.x - out.x) * scale)),
                       static_cast<std::int32_t>(std::floor((work.y - out.y) * scale)),
                       static_cast<std::int32_t>(std::ceil(work.width * scale)),
                       static_cast<std::int32_t>(std::ceil(work.height * scale))};
    int tileDraws = 0;
    bool panelDrawn = false;
    const SurfaceId panelSurface = layerSurfaceByNamespace(comp, "test-panel");
    QVERIFY(panelSurface.isValid());
    for (const QuadDrawItem& draw : plan.outputPasses.front().draws) {
        if (draw.surface == panelSurface) {
            panelDrawn = true;
            continue;
        }
        const bool isTile = draw.op == DrawOpKind::OffscreenTexture;
        const bool isFrame = draw.op == DrawOpKind::SolidRect && !draw.cutoutPixels.isEmpty();
        if (!isTile && !isFrame) {
            continue;
        }
        tileDraws += isTile ? 1 : 0;
        QVERIFY2(workPx.intersected(draw.dstPixels) == draw.dstPixels,
                 qPrintable(QStringLiteral("draw %1,%2 %3x%4 is outside the work area %5,%6 %7x%8 in pixels")
                                .arg(draw.dstPixels.x)
                                .arg(draw.dstPixels.y)
                                .arg(draw.dstPixels.width)
                                .arg(draw.dstPixels.height)
                                .arg(workPx.x)
                                .arg(workPx.y)
                                .arg(workPx.width)
                                .arg(workPx.height)));
    }
    QCOMPARE(tileDraws, 1);
    QVERIFY2(panelDrawn, "the panel stays on the screen above the overview");
}

void NativeOverviewTest::overviewTextShowsOnEachWallpaper()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(1280, 720)}),
                      "phosphor-overview-ground"));
    const auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    const auto rgba = [](const char* name) {
        const QColor color(QString::fromLatin1(name));
        return std::array<float, 4>{color.redF(), color.greenF(), color.blueF(), color.alphaF()};
    };
    DecorationPalette light;
    light.desktop = rgba("#DDE4EF");
    light.shade = rgba("#330B1730");
    light.muted = rgba("#4B5A75");
    const auto luminance = [](const std::array<double, 3>& color) {
        const auto linear = [](double v) {
            return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * linear(color[0]) + 0.7152 * linear(color[1]) + 0.0722 * linear(color[2]);
    };
    const RectI full{0, 0, 1280, 720};
    for (const DecorationPalette& palette : {DecorationPalette{}, light}) {
        comp.setDecorationPalette(palette);
        comp.setWorkspaceOverview(true);
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildWorkspaceStreamPlan(comp.outputs().ids().front(), arena, plan);
        comp.setWorkspaceOverview(false);
        QCOMPARE(plan.outputPasses.size(), std::size_t{1});
        for (const double wallpaper : {0.0, 1.0}) {
            std::array<double, 3> ground{wallpaper, wallpaper, wallpaper};
            for (const QuadDrawItem& draw : plan.outputPasses.front().draws) {
                if (draw.op != DrawOpKind::SolidRect || draw.dstPixels != full) {
                    continue;
                }
                for (std::size_t i = 0; i < ground.size(); ++i) {
                    ground[i] += (static_cast<double>(draw.colorRgba[i]) - ground[i]) * draw.opacity;
                }
            }
            const double text = luminance({palette.muted[0], palette.muted[1], palette.muted[2]});
            const double back = luminance(ground);
            const double contrast = (std::max(text, back) + 0.05) / (std::min(text, back) + 0.05);
            QVERIFY2(contrast >= 3.0, qPrintable(QStringLiteral("contrast %1").arg(contrast)));
        }
    }
}

void NativeOverviewTest::overviewMarginReachesNoOtherOutput()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(1280, 720), makeOutputSpec(1280, 720)};
    specs[1].name = "HEADLESS-2";
    specs[1].x = 1280;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-margin"));
    const auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);
    const std::vector<OutputId> outputs = comp.outputs().ids();
    QCOMPARE(outputs.size(), std::size_t{2});
    QCOMPARE(comp.outputs().hot(outputs[1])->logicalGeometry.x, 1280);

    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestToplevel window;
    QVERIFY(window.map(client, comp, 400, 300, 0xFFE02020u));
    const ViewId view = comp.views().ids().front();
    // The window is on the second output, at its left edge.
    QVERIFY(comp.setViewGeometry(view, RectI{1282, 200, 400, 300}, false));
    comp.focusView(view);
    comp.setWorkspaceOverview(true);

    std::vector<WorkspaceStreamTile> tiles;
    comp.computeOverviewTiles(outputs[0], tiles);
    const WorkspaceStreamTile& tile = tiles.front();
    const double y = tile.dstRect.y + static_cast<double>(tile.insetY) + 350.0 * static_cast<double>(tile.zoomScale);
    comp.injectPointerMotionAbsolute(10, tile.dstRect.right() - 3.0, y);
    QCOMPARE(comp.overviewHitAt(tile.dstRect.right() - 3.0, y).workspace, tile.workspace);
    QVERIFY2(!comp.workspaceStream().overviewHoveredView.isValid(), "the margin has no window");

    const auto edges = [&](OutputId output) {
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildWorkspaceStreamPlan(output, arena, plan);
        const auto& draws = plan.offscreenPasses.front().draws;
        return std::ranges::count_if(draws, [](const QuadDrawItem& draw) {
            return draw.op == DrawOpKind::SolidRect && !draw.cutoutPixels.isEmpty();
        });
    };
    QCOMPARE(edges(outputs[0]), 0);
    QVERIFY(edges(outputs[1]) > 0);
}

void NativeOverviewTest::topAndOverlayLayersStayOverEveryStream()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-streams"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 200;
    comp.setEffectsConfig(fx);
    comp.setClockOverrideNs(1'000'000'000ULL);

    const OutputId outId = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("WS2");
    QVERIFY(ws1.isValid() && ws2.isValid());

    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestLayerSurface bar;
    QVERIFY(bar.map(client, comp, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-bar",
                    ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                        | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                    0, 40, 40, 0xFFFFFF20u));
    TestLayerSurface osd;
    QVERIFY(osd.map(client, comp, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "test-osd", 0, 200, 60, -1, 0xFFFF20FFu));
    const SurfaceId barSurface = layerSurfaceByNamespace(comp, "test-bar");
    const SurfaceId osdSurface = layerSurfaceByNamespace(comp, "test-osd");
    QVERIFY(barSurface.isValid() && osdSurface.isValid());

    TestToplevel window;
    QVERIFY(window.map(client, comp, 400, 300, 0xFFE02020u));
    const ViewId view = comp.views().ids().front();

    const auto plan = [&](FramePlan& out, FrameArena& arena) {
        comp.buildWorkspaceStreamPlan(outId, arena, out);
    };

    // 1. A workspace slide keeps the bar and the OSD fixed on the screen above both workspaces.
    QVERIFY(comp.activateWorkspace(ws2));
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::SwitchSlide);
    {
        FrameArena arena;
        FramePlan slide(arena.resource());
        plan(slide, arena);
        QVERIFY2(outputPassDrawsSurface(slide, outId, barSurface), "the bar stays on the screen during a slide");
        QVERIFY2(outputPassDrawsSurface(slide, outId, osdSurface), "the OSD stays on the screen during a slide");
    }
    comp.setClockOverrideNs(2'000'000'000ULL);
    comp.advanceEffects(2'000'000'000ULL);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::None);

    // 2. The cube and the 3D overview keep them too.
    comp.setWorkspaceCube(true);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::Cube);
    {
        FrameArena arena;
        FramePlan cube(arena.resource());
        plan(cube, arena);
        QVERIFY2(outputPassDrawsSurface(cube, outId, barSurface), "the bar stays on the screen over the cube");
        QVERIFY2(outputPassDrawsSurface(cube, outId, osdSurface), "the OSD stays on the screen over the cube");
    }
    comp.setWorkspaceCube(false);
    comp.setClockOverrideNs(3'000'000'000ULL);
    comp.advanceEffects(3'000'000'000ULL);
    comp.setWorkspaceOverview3D(true);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::Overview3D);
    {
        FrameArena arena;
        FramePlan wall(arena.resource());
        plan(wall, arena);
        QVERIFY2(outputPassDrawsSurface(wall, outId, barSurface), "the bar stays on the screen over the 3D overview");
        QVERIFY2(outputPassDrawsSurface(wall, outId, osdSurface), "the OSD stays on the screen over the 3D overview");
    }
    comp.setWorkspaceOverview3D(false);
    comp.setClockOverrideNs(4'000'000'000ULL);
    comp.advanceEffects(4'000'000'000ULL);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::None);

    // 3. A fullscreen view covers the top layer, and the overlay layer stays above it. A slide shows the
    // workspaces at full size, so it keeps that order. The overview shows every window small, so it shows
    // the bar again.
    QVERIFY(comp.moveViewToWorkspace(view, ws2));
    QVERIFY(comp.setViewFullscreen(view, true, true));
    OverviewTestClient::pump(client.dpy, comp, 12);
    comp.applyCommits();
    QVERIFY(comp.isViewFullscreen(view));
    QVERIFY(comp.activateWorkspace(ws1));
    QVERIFY(comp.activateWorkspace(ws2));
    comp.applyCommits();
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::SwitchSlide);
    {
        FrameArena arena;
        FramePlan slide(arena.resource());
        plan(slide, arena);
        QVERIFY2(!outputPassDrawsSurface(slide, outId, barSurface),
                 "a fullscreen view covers the bar during a slide to its workspace");
        QVERIFY2(outputPassDrawsSurface(slide, outId, osdSurface), "the OSD stays above a fullscreen view");
    }
    comp.setClockOverrideNs(5'000'000'000ULL);
    comp.advanceEffects(5'000'000'000ULL);
    comp.setWorkspaceOverview(true);
    comp.applyCommits();
    {
        FrameArena arena;
        FramePlan overview(arena.resource());
        plan(overview, arena);
        QVERIFY2(outputPassDrawsSurface(overview, outId, barSurface), "the overview shows the bar");
        QVERIFY2(outputPassDrawsSurface(overview, outId, osdSurface), "the overview shows the OSD");
    }
}

void NativeOverviewTest::overviewRowIsBelowTheTagPills()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{makeOutputSpec(1280, 720)};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-overview-pills"));
    auto cleanup = qScopeGuard([&]() {
        comp.shutdown();
    });
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);
    const OutputId outId = comp.outputs().ids().front();
    QVERIFY(comp.createWorkspace("WS2").isValid());

    OverviewTestClient client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    TestLayerSurface bar;
    QVERIFY(bar.map(client, comp, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-bar",
                    ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                        | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                    0, 48, 48, 0xFFFFFF20u, 12));
    TestToplevel window;
    QVERIFY(window.map(client, comp, 400, 300, 0xFFE02020u));
    QVERIFY(comp.addViewTag(comp.views().ids().front(), "code"));

    comp.setWorkspaceOverview(true);
    std::vector<OverviewTagPill> pills;
    QVERIFY(comp.computeOverviewTagPills(outId, pills));
    QCOMPARE(pills.size(), std::size_t{1});
    const RectI work = comp.outputs().hot(outId)->workArea();
    QCOMPARE(work.y, 60);
    QVERIFY2(pills[0].rect.y >= work.y, "the pills sit below the bar");

    std::vector<WorkspaceStreamTile> tiles;
    comp.computeOverviewTiles(outId, tiles);
    QCOMPARE(tiles.size(), std::size_t{3});
    for (const WorkspaceStreamTile& tile : tiles) {
        QVERIFY2(tile.dstRect.y >= pills[0].rect.bottom(),
                 qPrintable(QStringLiteral("tile top %1 is above the bottom %2 of the pill row")
                                .arg(tile.dstRect.y)
                                .arg(pills[0].rect.bottom())));
        QVERIFY(!tile.dstRect.intersects(pills[0].rect));
        QVERIFY(work.intersected(tile.dstRect) == tile.dstRect);
    }
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    NativeOverviewTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_native_overview.moc"
