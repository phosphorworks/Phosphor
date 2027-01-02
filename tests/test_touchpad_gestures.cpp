// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/FramePlan.h>
#include <core/LayoutTransaction.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <placement/PlacementController.h>

#include <PhosphorEngine/ScrollEngineBase.h>
#include <PhosphorEngine/TouchpadGestures.h>
#include <PhosphorEngineRuntime/WindowTracker.h>
#include <PhosphorPlacement/WindowTrackingService.h>
#include <PhosphorEngineRuntime/ControlService.h>
#include <PhosphorEngineRuntime/ScrollingService.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/TilingService.h>
#include <PhosphorIdentity/VirtualScreenId.h>
#include <PhosphorProtocol/AutotileTypes.h>
#include <PhosphorScreens/Manager.h>
#include <PhosphorScreens/VirtualScreen.h>
#include <PhosphorZones/LayoutRegistry.h>

#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

#include <QDir>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <cmath>
#include <cstring>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace Phosphor;

namespace {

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

struct GestureClientState
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    xdg_wm_base* xdgWmBase = nullptr;
    zwp_pointer_gestures_v1* pointerGestures = nullptr;
    zwp_pointer_gesture_swipe_v1* swipe = nullptr;
    zwp_pointer_gesture_pinch_v1* pinch = nullptr;
    zwp_pointer_gesture_hold_v1* hold = nullptr;

    struct ClientWindow
    {
        wl_surface* surf = nullptr;
        xdg_surface* xSurf = nullptr;
        xdg_toplevel* xTop = nullptr;
        wl_buffer* shmBuf = nullptr;
    };
    std::vector<ClientWindow> windows;

    int swipeBegins = 0;
    int swipeUpdates = 0;
    int swipeEnds = 0;
    int swipeCancelled = 0;
    double lastSwipeDx = 0.0;
    double lastSwipeDy = 0.0;

    int pinchBegins = 0;
    int pinchUpdates = 0;
    int pinchEnds = 0;
    int pinchCancelled = 0;

    int holdBegins = 0;
    int holdEnds = 0;
    int holdCancelled = 0;

    void resetCounts() noexcept
    {
        swipeBegins = 0;
        swipeUpdates = 0;
        swipeEnds = 0;
        swipeCancelled = 0;
        lastSwipeDx = 0.0;
        lastSwipeDy = 0.0;
        pinchBegins = 0;
        pinchUpdates = 0;
        pinchEnds = 0;
        pinchCancelled = 0;
        holdBegins = 0;
        holdEnds = 0;
        holdCancelled = 0;
    }

    ~GestureClientState()
    {
        for (auto& w : windows) {
            if (w.xTop) {
                xdg_toplevel_destroy(w.xTop);
            }
            if (w.xSurf) {
                xdg_surface_destroy(w.xSurf);
            }
            if (w.surf) {
                wl_surface_destroy(w.surf);
            }
            if (w.shmBuf) {
                wl_buffer_destroy(w.shmBuf);
            }
        }
        if (hold) {
            zwp_pointer_gesture_hold_v1_destroy(hold);
        }
        if (pinch) {
            zwp_pointer_gesture_pinch_v1_destroy(pinch);
        }
        if (swipe) {
            zwp_pointer_gesture_swipe_v1_destroy(swipe);
        }
        if (pointer) {
            wl_pointer_destroy(pointer);
        }
        if (pointerGestures) {
            zwp_pointer_gestures_v1_release(pointerGestures);
        }
        if (xdgWmBase) {
            xdg_wm_base_destroy(xdgWmBase);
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
        if (registry) {
            wl_registry_destroy(registry);
        }
        if (display) {
            wl_display_disconnect(display);
        }
    }
};

void handleRegistryGlobal(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver)
{
    auto* c = static_cast<GestureClientState*>(data);
    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 4));
    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
    } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
        c->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min<uint32_t>(ver, 7)));
    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdgWmBase = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
    } else if (std::strcmp(iface, zwp_pointer_gestures_v1_interface.name) == 0) {
        c->pointerGestures = static_cast<zwp_pointer_gestures_v1*>(
            wl_registry_bind(reg, name, &zwp_pointer_gestures_v1_interface, std::min<uint32_t>(ver, 3)));
    }
}

void handleRegistryGlobalRemove(void*, wl_registry*, uint32_t)
{
}

const wl_registry_listener kRegistryListener = {
    .global = handleRegistryGlobal,
    .global_remove = handleRegistryGlobalRemove,
};

void handleXdgWmBasePing(void*, xdg_wm_base* base, uint32_t serial)
{
    xdg_wm_base_pong(base, serial);
}

const xdg_wm_base_listener kXdgWmBaseListener = {
    .ping = handleXdgWmBasePing,
};

void handleXdgSurfaceConfigure(void*, xdg_surface* xsurf, uint32_t serial)
{
    xdg_surface_ack_configure(xsurf, serial);
}

const xdg_surface_listener kXdgSurfaceListener = {
    .configure = handleXdgSurfaceConfigure,
};

void handleXdgToplevelConfigure(void*, xdg_toplevel*, int32_t, int32_t, wl_array*)
{
}

void handleXdgToplevelClose(void*, xdg_toplevel*)
{
}

const xdg_toplevel_listener kXdgToplevelListener = {
    .configure = handleXdgToplevelConfigure,
    .close = handleXdgToplevelClose,
    .configure_bounds = nullptr,
    .wm_capabilities = nullptr,
};

void handleSwipeBegin(void* data, zwp_pointer_gesture_swipe_v1*, uint32_t, uint32_t, wl_surface*, uint32_t)
{
    static_cast<GestureClientState*>(data)->swipeBegins++;
}

void handleSwipeUpdate(void* data, zwp_pointer_gesture_swipe_v1*, uint32_t, wl_fixed_t dx, wl_fixed_t dy)
{
    auto* c = static_cast<GestureClientState*>(data);
    c->swipeUpdates++;
    c->lastSwipeDx = wl_fixed_to_double(dx);
    c->lastSwipeDy = wl_fixed_to_double(dy);
}

void handleSwipeEnd(void* data, zwp_pointer_gesture_swipe_v1*, uint32_t, uint32_t, int32_t cancelled)
{
    auto* c = static_cast<GestureClientState*>(data);
    c->swipeEnds++;
    if (cancelled != 0) {
        c->swipeCancelled++;
    }
}

const zwp_pointer_gesture_swipe_v1_listener kSwipeListener = {
    .begin = handleSwipeBegin,
    .update = handleSwipeUpdate,
    .end = handleSwipeEnd,
};

void handlePinchBegin(void* data, zwp_pointer_gesture_pinch_v1*, uint32_t, uint32_t, wl_surface*, uint32_t)
{
    static_cast<GestureClientState*>(data)->pinchBegins++;
}

void handlePinchUpdate(void* data, zwp_pointer_gesture_pinch_v1*, uint32_t, wl_fixed_t, wl_fixed_t, wl_fixed_t,
                       wl_fixed_t)
{
    static_cast<GestureClientState*>(data)->pinchUpdates++;
}

void handlePinchEnd(void* data, zwp_pointer_gesture_pinch_v1*, uint32_t, uint32_t, int32_t cancelled)
{
    auto* c = static_cast<GestureClientState*>(data);
    c->pinchEnds++;
    if (cancelled != 0) {
        c->pinchCancelled++;
    }
}

const zwp_pointer_gesture_pinch_v1_listener kPinchListener = {
    .begin = handlePinchBegin,
    .update = handlePinchUpdate,
    .end = handlePinchEnd,
};

void handleHoldBegin(void* data, zwp_pointer_gesture_hold_v1*, uint32_t, uint32_t, wl_surface*, uint32_t)
{
    static_cast<GestureClientState*>(data)->holdBegins++;
}

void handleHoldEnd(void* data, zwp_pointer_gesture_hold_v1*, uint32_t, uint32_t, int32_t cancelled)
{
    auto* c = static_cast<GestureClientState*>(data);
    c->holdEnds++;
    if (cancelled != 0) {
        c->holdCancelled++;
    }
}

const zwp_pointer_gesture_hold_v1_listener kHoldListener = {
    .begin = handleHoldBegin,
    .end = handleHoldEnd,
};

void pumpWayland(Compositor& comp, wl_display* clientDisp)
{
    for (int i = 0; i < 8; ++i) {
        if (clientDisp) {
            (void)wl_display_flush(clientDisp);
            (void)wl_display_dispatch_pending(clientDisp);
        }
        wl_event_loop_dispatch(comp.display().eventLoop(), 0);
        comp.applyCommits();
        comp.display().flushClients();
        if (clientDisp) {
            if (wl_display_prepare_read(clientDisp) == 0) {
                (void)wl_display_flush(clientDisp);
                pollfd pfd{wl_display_get_fd(clientDisp), POLLIN, 0};
                if (::poll(&pfd, 1, 10) > 0 && (pfd.revents & POLLIN) != 0) {
                    (void)wl_display_read_events(clientDisp);
                } else {
                    wl_display_cancel_read(clientDisp);
                }
            }
            (void)wl_display_dispatch_pending(clientDisp);
        }
        QCoreApplication::processEvents();
    }
}

wl_buffer* createShmBuffer(wl_shm* shm, int w, int h)
{
    const int stride = w * 4;
    const int size = stride * h;
    const int fd = ::memfd_create("phosphor-gesture-test", MFD_CLOEXEC);
    if (fd < 0 || ::ftruncate(fd, size) != 0) {
        if (fd >= 0) {
            ::close(fd);
        }
        return nullptr;
    }
    wl_shm_pool* pool = wl_shm_create_pool(shm, fd, size);
    ::close(fd);
    if (!pool) {
        return nullptr;
    }
    wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    return buf;
}

bool connectAndMapWindow(Compositor& comp, GestureClientState& c, const char* appId, int w, int h)
{
    if (!c.display) {
        c.display = wl_display_connect(comp.display().socketName().c_str());
        if (!c.display) {
            return false;
        }
        c.registry = wl_display_get_registry(c.display);
        wl_registry_add_listener(c.registry, &kRegistryListener, &c);
        pumpWayland(comp, c.display);
        if (!c.compositor || !c.shm || !c.seat || !c.xdgWmBase || !c.pointerGestures) {
            return false;
        }
        xdg_wm_base_add_listener(c.xdgWmBase, &kXdgWmBaseListener, &c);
        c.pointer = wl_seat_get_pointer(c.seat);
        c.swipe = zwp_pointer_gestures_v1_get_swipe_gesture(c.pointerGestures, c.pointer);
        c.pinch = zwp_pointer_gestures_v1_get_pinch_gesture(c.pointerGestures, c.pointer);
        c.hold = zwp_pointer_gestures_v1_get_hold_gesture(c.pointerGestures, c.pointer);
        zwp_pointer_gesture_swipe_v1_add_listener(c.swipe, &kSwipeListener, &c);
        zwp_pointer_gesture_pinch_v1_add_listener(c.pinch, &kPinchListener, &c);
        zwp_pointer_gesture_hold_v1_add_listener(c.hold, &kHoldListener, &c);
    }
    GestureClientState::ClientWindow win;
    win.surf = wl_compositor_create_surface(c.compositor);
    win.xSurf = xdg_wm_base_get_xdg_surface(c.xdgWmBase, win.surf);
    xdg_surface_add_listener(win.xSurf, &kXdgSurfaceListener, &c);
    win.xTop = xdg_surface_get_toplevel(win.xSurf);
    xdg_toplevel_add_listener(win.xTop, &kXdgToplevelListener, &c);
    xdg_toplevel_set_app_id(win.xTop, appId);
    wl_surface_commit(win.surf);
    pumpWayland(comp, c.display);
    win.shmBuf = createShmBuffer(c.shm, w, h);
    if (!win.shmBuf) {
        return false;
    }
    wl_surface_attach(win.surf, win.shmBuf, 0, 0);
    wl_surface_commit(win.surf);
    c.windows.push_back(win);
    pumpWayland(comp, c.display);
    return true;
}

/// Two outputs side by side. The first one has a horizontal strip with five columns of half its width.
struct StripScene
{
    ScopedTestEnv env;
    Compositor comp;
    GpuDevice gpu;
    Renderer renderer;
    std::unique_ptr<PlacementController> controller;
    GestureClientState client;
    std::vector<ViewId> views;
    OutputId output;
    OutputId other;
    std::uint64_t simNs = 1'000'000'000ULL;

    ~StripScene()
    {
        if (controller) {
            controller->stop();
            controller.reset();
            renderer.detachCompositor(comp);
            renderer.shutdown();
        }
        gpu.shutdown();
        comp.shutdown();
    }

    /// @p columnWidth is the share of the strip that each column has. With @p isSplit the first output has two parts,
    /// and the strip is in the right one.
    [[nodiscard]] bool start(double columnWidth = 0.5, bool isSplit = false)
    {
        std::vector<OutputSpec> specs{
            OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0},
            OutputSpec{.name = "OUT-2",
                       .width = 1200,
                       .height = 800,
                       .x = 1200,
                       .scale = 1.0,
                       .hasExplicitPosition = true},
        };
        if (!env.dir.isValid() || !comp.init(std::make_unique<HeadlessBackend>(std::move(specs)))) {
            return false;
        }
        output = comp.outputs().ids().front();
        other = comp.outputs().ids().back();
        comp.setClockOverrideNs(simNs);
        if (!renderer.init(&gpu)) {
            return false;
        }
        renderer.onOutputAdded(output, 1200, 800);
        renderer.onOutputAdded(other, 1200, 800);
        renderer.attachCompositor(comp);
        PlacementControllerOptions opts;
        opts.enableInProcessOverlays = false;
        opts.enableEffectsRuntime = true;
        opts.discoverSystemEffectPacks = false;
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;
        controller = std::make_unique<PlacementController>(&comp, opts);
        if (!controller->start()) {
            return false;
        }
        auto* const settings = controller->runtime()->settings();
        settings->setAnimationsEnabled(true);
        settings->setScrollingEnabled(true);
        settings->setScrollingStripAxis(1);
        settings->setScrollingDefaultColumnWidthKind(0);
        settings->setScrollingDefaultColumnWidthValue(columnWidth);
        if (!comp.setWorkspaceLayoutMode(comp.activeWorkspace(), WorkspaceLayoutMode::Scroll)) {
            return false;
        }
        QCoreApplication::processEvents();
        if (isSplit && !split()) {
            return false;
        }
        comp.injectPointerMotionAbsolute(10, 300.0, 200.0);
        comp.injectPointerFrame();
        for (const char* const app : {"a", "b", "c", "d", "e"}) {
            if (!connectAndMapWindow(comp, client, app, 300, 300)) {
                return false;
            }
            views.push_back(comp.stackingOrder().back());
        }
        EffectsConfig effects = comp.effectsConfig();
        effects.animationsEnabled = true;
        effects.layoutTransitionMs = 1500;
        comp.setEffectsConfig(effects);
        return true;
    }

    /// The first output gets two parts side by side, each with a strip. The left one is so narrow that the center of a
    /// new window is in the right one.
    [[nodiscard]] bool split()
    {
        auto* const runtime = controller->runtime();
        const QString name = QStringLiteral("OUT-1");
        PhosphorScreens::VirtualScreenConfig config{name, {}};
        config.screens = {
            {PhosphorIdentity::VirtualScreenId::make(name, 0), name, QStringLiteral("left"), QRectF(0, 0, 0.1, 1), 0},
            {PhosphorIdentity::VirtualScreenId::make(name, 1), name, QStringLiteral("right"), QRectF(0.1, 0, 0.9, 1),
             1},
        };
        if (!runtime->screenManager()->setVirtualScreenConfig(name, config)) {
            return false;
        }
        return std::ranges::all_of(config.screens, [&](const auto& part) {
            runtime->layoutManager()->assignLayoutById(part.id, 0, QString(), QStringLiteral("scrolling:"));
            return QTest::qWaitFor([&] {
                return controller->tilingHandler()->isScrollingScreen(part.id);
            });
        });
    }

    void advance(std::uint64_t milliseconds)
    {
        simNs += milliseconds * 1'000'000ULL;
        comp.setClockOverrideNs(simNs);
        (void)comp.advanceEffects(simNs);
    }

    /// Each client answers.
    [[nodiscard]] bool answer()
    {
        for (int i = 0; i < 12 && (i < 2 || comp.layoutTransactions().hasActiveTransaction()); ++i) {
            QCoreApplication::processEvents();
            pumpWayland(comp, client.display);
            for (const GestureClientState::ClientWindow& window : client.windows) {
                wl_surface_commit(window.surf);
            }
            pumpWayland(comp, client.display);
        }
        return !comp.layoutTransactions().hasActiveTransaction();
    }

    /// Each client answers, and then each animation ends.
    [[nodiscard]] bool rest()
    {
        (void)answer();
        for (int i = 0; i < 120; ++i) {
            advance(16);
        }
        return !comp.layoutTransactions().hasActiveTransaction() && !comp.activeStripScrollForOutput(output);
    }

    /// Scrolls from the first two columns to the second and the third one. The clients do not answer.
    [[nodiscard]] bool scroll()
    {
        comp.focusView(views.front());
        if (!rest()) {
            return false;
        }
        comp.focusView(views[2]);
        QCoreApplication::processEvents();
        advance(0);
        return comp.activeStripScrollForOutput(output) && comp.layoutTransactions().entryFor(views[1]);
    }

    /// A new X11 window maps. Its client has no counter for the answers.
    [[nodiscard]] ViewId openX11()
    {
        const std::vector<SurfaceId> before = comp.surfaces().ids();
        GestureClientState::ClientWindow window;
        window.surf = wl_compositor_create_surface(client.compositor);
        window.shmBuf = createShmBuffer(client.shm, 300, 300);
        wl_surface_attach(window.surf, window.shmBuf, 0, 0);
        wl_surface_commit(window.surf);
        client.windows.push_back(window);
        pumpWayland(comp, client.display);
        const std::vector<SurfaceId> now = comp.surfaces().ids();
        const auto surface = std::ranges::find_if(now, [&](SurfaceId id) {
            return !std::ranges::contains(before, id);
        });
        if (surface == now.end()) {
            return {};
        }
        const ViewId view = comp.createXwaylandView(*surface, RectI{100, 100, 300, 300}, "x", "x", ViewSizeHints{});
        comp.setXwaylandViewMapped(view, true);
        return view;
    }

    /// The place of the content of @p view in the strip at rest.
    [[nodiscard]] std::optional<QPoint> placeOf(ViewId view) const
    {
        for (const OutputId on : {output, other}) {
            const std::vector<OverviewStripPlace> places = comp.stripPlacesOn(on);
            if (const auto place = std::ranges::find(places, view, &OverviewStripPlace::view); place != places.end()) {
                const RectI frame = comp.viewFrameGeometry(view);
                const RectI content = comp.views().hot(view)->geometry;
                return QPoint(place->x + content.x - frame.x, place->y + content.y - frame.y);
            }
        }
        return std::nullopt;
    }

    /// How far the geometry of @p view is from its place.
    [[nodiscard]] std::array<std::int32_t, 2> parkedAt(ViewId view) const
    {
        const RectI content = comp.views().hot(view)->geometry;
        const QPoint place = placeOf(view).value_or(QPoint());
        return {content.x - place.x(), content.y - place.y()};
    }

    /// The tiles on @p on whose record does not agree with their place in the strip. No tile waits.
    [[nodiscard]] QString wrongRecords(OutputId on) const
    {
        QStringList wrong;
        for (const OverviewStripPlace& place : comp.stripPlacesOn(on)) {
            const StripPlace& record = comp.views().hot(place.view)->strip;
            const RectI frame = comp.viewFrameGeometry(place.view);
            const std::array<std::int32_t, 2> parked = comp.isOutOfView(frame) && !place.overflows
                ? std::array{frame.x - place.x, frame.y - place.y}
                : std::array<std::int32_t, 2>{};
            if (record.id != StripId{.output = on, .part = place.part} || record.parked != parked
                || record.left() != std::array<std::int32_t, 2>{} || comp.layoutTransactions().entryFor(place.view)) {
                wrong.append(QStringLiteral("%1: in strip %2, parked %3,%4 and not %5,%6")
                                 .arg(std::ranges::find(views, place.view) - views.begin())
                                 .arg(record.id.output == on)
                                 .arg(record.parked[0])
                                 .arg(record.parked[1])
                                 .arg(parked[0])
                                 .arg(parked[1]));
            }
        }
        return wrong.join(QStringLiteral(", "));
    }

    /// The tiles that the picture of the strip does not draw at their place, in the scroll of now.
    [[nodiscard]] QString wrongDraws()
    {
        QStringList wrong;
        for (const OverviewStripPlace& place : comp.stripPlacesOn(output)) {
            const StripId strip{.output = output, .part = place.part};
            const auto offset = static_cast<int>(std::lround(controller->motionRuntime()->stripOffset(strip)));
            const QPoint want = *placeOf(place.view) + QPoint(offset, 0);
            const RectI content = comp.views().hot(place.view)->geometry;
            const std::optional<QPoint> at = drawnAt(place.view);
            const RectI area = place.part == 0 ? RectI{0, 0, 1200, 800} : place.area;
            const bool isInView = want.x() < area.x + area.width && want.x() + content.width > area.x;
            if (at ? *at != want : isInView) {
                wrong.append(QStringLiteral("%1: %2 and not %3")
                                 .arg(std::ranges::find(views, place.view) - views.begin())
                                 .arg(at ? QString::number(at->x()) : QStringLiteral("not drawn"))
                                 .arg(want.x()));
            }
        }
        return wrong.join(QStringLiteral(", "));
    }

    /// Where the picture of the scrolled strip draws the content of @p view.
    [[nodiscard]] std::optional<QPoint> drawnAt(ViewId view)
    {
        return drawnIn(&Compositor::buildStripScrollPlan, view);
    }

    /// The same for the picture that @p build makes.
    [[nodiscard]] std::optional<QPoint>
    drawnIn(void (Compositor::*build)(OutputId, FrameArena&, FramePlan&) const noexcept, ViewId view)
    {
        FrameArena arena;
        FramePlan plan(arena.resource());
        (comp.*build)(output, arena, plan);
        const SurfaceId surface = comp.views().hot(view)->surface;
        std::vector<QPoint> at;
        const auto find = [&](const auto& draws) {
            for (const QuadDrawItem& item : draws) {
                if (item.op == DrawOpKind::TexturedSurface && item.surface == surface) {
                    at.push_back(QPoint(item.dstPixels.x, item.dstPixels.y));
                }
            }
        };
        for (const OffscreenPassPlan& pass : plan.offscreenPasses) {
            find(pass.draws);
        }
        for (const OutputFramePlan& pass : plan.outputPasses) {
            find(pass.draws);
        }
        return at.size() == 1 ? std::optional(at.front()) : std::nullopt;
    }
};

/// True while the picture of @p strip stays for a window that waits.
bool isStripWaiting(const Compositor& comp, const StripId& strip)
{
    return std::ranges::contains(comp.layoutTransactions().waitingStrips(comp), strip);
}

enum class Leaves {
    FloatsByOrder,
    Floats,
    ToOutput,
    ToPart,
    ToOutputAtOnce,
};

enum class WhenFloats {
    AtRest,
    Scrolling,
    Waiting,
};

enum class StripChange {
    Scrolls,
    Minimized,
    MinimizedInTheSameFrame,
    MinimizedInAPart,
    ToOutput,
    Closes,
    Scale,
    Gap,
    Hidden,
    DragCancelled,
    Dropped,
};

enum class LockedIn {
    Scroll,
    HeldPan,
    Wait,
};

} // namespace

Q_DECLARE_METATYPE(Leaves)
Q_DECLARE_METATYPE(WhenFloats)
Q_DECLARE_METATYPE(StripChange)
Q_DECLARE_METATYPE(LockedIn)

class TestTouchpadGestures : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void motionRuntimeInteractivePanAndZeroJumpHandoff();
    void placementControllerClaimingAndPassthrough();
    void scrollingContinuousPanAndAutotileDispatch();
    void aSwipeScrollsOnlyThePartBelowThePointer();
    void aMorphMovesWithTheStripOfItsWindow_data();
    void aMorphMovesWithTheStripOfItsWindow();
    void aWaitingWindowThatLeavesTheStripStaysInItsPicture_data();
    void aWaitingWindowThatLeavesTheStripStaysInItsPicture();
    void aWindowThatDoesNotWaitDepartsFromWhereItIsShown_data();
    void aWindowThatDoesNotWaitDepartsFromWhereItIsShown();
    void aTileOutOfViewKeepsItsDistanceFromItsPlace();
    void aColumnComesIntoViewAfterAChangeOfItsStrip_data();
    void aColumnComesIntoViewAfterAChangeOfItsStrip();
    void aWaitingColumnInViewDoesNotJumpWithItsStrip();
    void aColumnInViewDoesNotJumpWhenItStartsToWait_data();
    void aColumnInViewDoesNotJumpWhenItStartsToWait();
    void anOutputThatGoesAwayKeepsTheStrips();
    void aResizeKeepsTheTilesInTheirStrip_data();
    void aResizeKeepsTheTilesInTheirStrip();
    void aPictureOfTheDesktopHasAWaitingWindowAtItsPlace_data();
    void aPictureOfTheDesktopHasAWaitingWindowAtItsPlace();
    void aWaitingWindowKeepsItsPictureAfterASwitchBack();
    void aFloatStaysInPlaceWhenItsStripClosesTheGap_data();
    void aFloatStaysInPlaceWhenItsStripClosesTheGap();
    void aFloatInThePlaceOfItsTileLeavesTheStrip();
    void aWindowThatLeavesBeforeTheNextFrameDepartsFromItsPlace_data();
    void aWindowThatLeavesBeforeTheNextFrameDepartsFromItsPlace();
    void aScrollMovesOnlyTheWindowsOfItsWorkspace();
    void anX11WindowTakesItsTargetBeforeTheOthers();
    void aLockEndsTheScrollOfAStrip_data();
    void aLockEndsTheScrollOfAStrip();
};

void TestTouchpadGestures::motionRuntimeInteractivePanAndZeroJumpHandoff()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{.name = "HEADLESS-1", .width = 1920, .height = 1080, .scale = 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    QVERIFY(outId.isValid());

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    comp.setEffectsConfig(fx);

    MotionRuntime motion;
    motion.attachCompositor(comp);
    auto motionGuard = qScopeGuard([&motion, &comp]() {
        motion.detachCompositor(comp);
    });

    std::uint64_t simNs = 1'000'000'000ULL;
    comp.setClockOverrideNs(simNs);
    motion.tickOutputClock(outId, simNs, 60.0);

    // 1. Begin interactive pan and update 1:1.
    motion.beginStripInteractivePan({outId}, /*verticalAxis=*/false, RectI{0, 0, 1920, 1080});
    QVERIFY(motion.isStripInteractivePanning({outId}));
    QVERIFY(motion.hasActiveStripAnimations());

    motion.updateStripInteractivePan({outId}, 150.0);
    QVERIFY(std::abs(motion.stripOffset({outId}) - (-150.0)) < 1e-6);
    QVERIFY(comp.activeStripScrollForOutput(outId) != nullptr);
    QVERIFY(std::abs(comp.activeStripScrollForOutput(outId)->offsetLogicalPx - (-150.0)) < 1e-6);

    // 2. End interactive pan and verify zero-jump handoff to applyStripBatchDelta(+400).
    motion.endStripInteractivePan({outId});
    QVERIFY(!motion.isStripInteractivePanning({outId}));
    QVERIFY(std::abs(motion.stripOffset({outId}) - (-150.0)) < 1e-3);

    QVERIFY(motion.applyStripBatchDelta({outId}, 400.0, /*verticalAxis=*/false, RectI{0, 0, 1920, 1080}));
    QVERIFY(std::abs(motion.stripOffset({outId}) - 250.0) < 1e-3);

    // 3. Exact landing (pan +400 then commit +400) stops the leg cleanly without replaying a slide.
    motion.beginStripInteractivePan({outId}, /*verticalAxis=*/false, RectI{0, 0, 1920, 1080});
    motion.updateStripInteractivePan({outId}, 400.0 + motion.stripOffset({outId}));
    motion.endStripInteractivePan({outId});
    QVERIFY(!motion.applyStripBatchDelta({outId}, 400.0, /*verticalAxis=*/false, RectI{0, 0, 1920, 1080}));
    QCOMPARE(motion.stripOffset({outId}), 0.0);
    QVERIFY(comp.activeStripScrollForOutput(outId) == nullptr);

    // The same while the touchpad still holds the strip.
    motion.beginStripInteractivePan({outId}, /*verticalAxis=*/false, RectI{0, 0, 1920, 1080});
    motion.updateStripInteractivePan({outId}, 400.0);
    QVERIFY(comp.activeStripScrollForOutput(outId) != nullptr);
    QVERIFY(!motion.applyStripBatchDelta({outId}, 400.0, /*verticalAxis=*/false, RectI{0, 0, 1920, 1080}));
    QVERIFY(comp.activeStripScrollForOutput(outId) == nullptr);

    // 4. Mid-flight grab captures exact current spring offset without discontinuity.
    QVERIFY(motion.applyStripBatchDelta({outId}, 250.0, /*verticalAxis=*/false, RectI{0, 0, 1920, 1080}));
    simNs += 32'000'000ULL;
    comp.setClockOverrideNs(simNs);
    (void)comp.advanceEffects(simNs);
    const double midFlightOffset = motion.stripOffset({outId});
    QVERIFY(midFlightOffset > 1.0 && midFlightOffset < 250.0);

    motion.beginStripInteractivePan({outId}, /*verticalAxis=*/false, RectI{0, 0, 1920, 1080});
    QVERIFY(motion.isStripInteractivePanning({outId}));
    QVERIFY(std::abs(motion.stripOffset({outId}) - midFlightOffset) < 1e-6);

    // A part with another area starts again, and the same area goes on.
    const StripId part{.output = outId, .part = 1};
    const RectI area{0, 0, 960, 1080};
    QVERIFY(motion.applyStripBatchDelta(part, 400.0, /*verticalAxis=*/false, area, area));
    QVERIFY(motion.applyStripBatchDelta(part, 100.0, /*verticalAxis=*/false, area, area));
    QVERIFY(std::abs(motion.stripOffset(part) - 500.0) < 1e-3);
    const RectI smaller{0, 0, 600, 1080};
    QVERIFY(motion.applyStripBatchDelta(part, 100.0, /*verticalAxis=*/false, smaller, smaller));
    QVERIFY(std::abs(motion.stripOffset(part) - 100.0) < 1e-3);
    motion.forgetStrip(part);
    QCOMPARE(motion.stripOffset(part), 0.0);

    // 5. Disabling animations clears StripScrollState cleanly on the next advanceEffects.
    motion.cancelStripInteractivePan({outId});
    QVERIFY(!motion.isStripInteractivePanning({outId}));
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);
    simNs += 16'000'000ULL;
    comp.setClockOverrideNs(simNs);
    (void)comp.advanceEffects(simNs);
    QVERIFY(!motion.hasActiveStripAnimations());
    QVERIFY(comp.activeStripScrollForOutput(outId) == nullptr);

    // 6. Detach while panning clears StripScrollState on Compositor so no state sticks.
    fx.animationsEnabled = true;
    comp.setEffectsConfig(fx);
    motion.beginStripInteractivePan({outId}, /*verticalAxis=*/false, RectI{0, 0, 1920, 1080});
    motion.updateStripInteractivePan({outId}, 80.0);
    QVERIFY(comp.activeStripScrollForOutput(outId) != nullptr);
    motion.detachCompositor(comp);
    motionGuard.dismiss();
    QVERIFY(comp.activeStripScrollForOutput(outId) == nullptr);
}

void TestTouchpadGestures::placementControllerClaimingAndPassthrough()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{.name = "HEADLESS-1", .width = 1920, .height = 1080, .scale = 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });
    QVERIFY(!comp.display().socketName().empty());
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    QVERIFY(outId.isValid());

    struct RecordedAction
    {
        QString screenId;
        int mode = 0;
        int action = 0;
        int direction = 0;
    };
    std::vector<RecordedAction> actions;

    PlacementControllerOptions opts;
    opts.enableInProcessOverlays = false;
    opts.enableEffectsRuntime = false;
    PlacementController controller(&comp, opts);
    QVERIFY(controller.start());
    auto controllerGuard = qScopeGuard([&controller]() {
        controller.stop();
    });
    QVERIFY(controller.runtime() != nullptr);
    QVERIFY(controller.runtime()->controlService() != nullptr);
    QVERIFY(controller.runtime()->settings() != nullptr);

    controller.runtime()->controlService()->setGestureActionHandler(
        [&actions](const QString& screenId, int mode, int action, int direction) {
            actions.push_back(RecordedAction{screenId, mode, action, direction});
        });

    GestureClientState c;
    QVERIFY(connectAndMapWindow(comp, c, "test.gestures", 640, 480));

    // Place pointer onto mapped surface so client has pointer focus.
    comp.injectPointerMotionAbsolute(10, 120.0, 120.0);
    comp.injectPointerFrame();
    pumpWayland(comp, c.display);

    namespace TG = PhosphorEngine::TouchpadGestures;

    // Configure explicit bindings for Snap mode. Leave 3-finger Up/Down unbound so deadzone replay runs.
    QVector<TG::GestureBinding> bindings;
    bindings.push_back({TG::PlacementMode::Snap, TG::GestureType::Swipe, 3, TG::GestureDirection::Left,
                        TG::GestureAction::SnapFocusDirection});
    bindings.push_back({TG::PlacementMode::Snap, TG::GestureType::Swipe, 3, TG::GestureDirection::Right,
                        TG::GestureAction::SnapFocusDirection});
    bindings.push_back({TG::PlacementMode::Snap, TG::GestureType::Pinch, 3, TG::GestureDirection::PinchIn,
                        TG::GestureAction::SnapToggleOverlay});
    bindings.push_back({TG::PlacementMode::Snap, TG::GestureType::Hold, 3, TG::GestureDirection::Any,
                        TG::GestureAction::SnapToggleFloat});

    auto* settings = controller.runtime()->settings();
    settings->setGesturesEnabled(true);
    settings->setGesturesNaturalScroll(false);
    settings->setGesturesSwipeThreshold(60.0);
    settings->setGesturesPinchThreshold(0.20);
    settings->setGesturesAxisLockDeadzone(12.0);
    settings->setGesturesBindings(TG::bindingsToVariantList(bindings));
    QCoreApplication::processEvents();

    // 1. 2-finger swipe passes straight through to the Wayland client untouched.
    c.resetCounts();
    actions.clear();
    comp.injectPointerSwipeBegin(100, 2);
    comp.injectPointerSwipeUpdate(110, 40.0, 0.0);
    comp.injectPointerSwipeEnd(120, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.swipeBegins, 1);
    QCOMPARE(c.swipeUpdates, 1);
    QCOMPARE(c.swipeEnds, 1);
    QCOMPARE(c.swipeCancelled, 0);
    QVERIFY(actions.empty());

    // 2. 3-finger horizontal swipe (bound) is claimed and dispatches SnapFocusDirection. The client sees nothing.
    c.resetCounts();
    actions.clear();
    comp.injectPointerSwipeBegin(200, 3);
    comp.injectPointerSwipeUpdate(216, 20.0, 1.0);
    comp.injectPointerSwipeUpdate(232, 70.0, 0.0);
    comp.injectPointerSwipeEnd(248, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.swipeBegins, 0);
    QCOMPARE(c.swipeUpdates, 0);
    QCOMPARE(c.swipeEnds, 0);
    QCOMPARE(actions.size(), std::size_t{1});
    QCOMPARE(actions[0].mode, static_cast<int>(TG::PlacementMode::Snap));
    QCOMPARE(actions[0].action, static_cast<int>(TG::GestureAction::SnapFocusDirection));
    QCOMPARE(actions[0].direction, static_cast<int>(TG::GestureDirection::Right));

    // 3. 3-finger vertical swipe (unbound axis) buffers deadzone then replays cleanly to client with zero cancel.
    c.resetCounts();
    actions.clear();
    comp.injectPointerSwipeBegin(300, 3);
    comp.injectPointerSwipeUpdate(310, 1.0, 5.0);
    comp.injectPointerSwipeUpdate(320, 0.0, 25.0);
    comp.injectPointerSwipeUpdate(330, 0.0, 30.0);
    comp.injectPointerSwipeEnd(340, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.swipeBegins, 1);
    QCOMPARE(c.swipeUpdates, 3);
    QCOMPARE(c.swipeEnds, 1);
    QCOMPARE(c.swipeCancelled, 0);
    QVERIFY(actions.empty());

    // 3b. Short 3-finger swipe ending inside deadzone replays Begin, Update, and End cleanly to client.
    c.resetCounts();
    actions.clear();
    comp.injectPointerSwipeBegin(360, 3);
    comp.injectPointerSwipeUpdate(370, 3.0, 1.0);
    comp.injectPointerSwipeEnd(380, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.swipeBegins, 1);
    QCOMPARE(c.swipeUpdates, 1);
    QCOMPARE(c.swipeEnds, 1);
    QCOMPARE(c.swipeCancelled, 0);
    QVERIFY(actions.empty());

    // 4. 3-finger pinch-in (bound) is claimed and dispatches SnapToggleOverlay. 2-finger pinch passes through.
    c.resetCounts();
    actions.clear();
    comp.injectPointerPinchBegin(400, 3);
    comp.injectPointerPinchUpdate(416, 0.0, 0.0, 0.70, 0.0);
    comp.injectPointerPinchEnd(432, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.pinchBegins, 0);
    QCOMPARE(actions.size(), std::size_t{1});
    QCOMPARE(actions[0].action, static_cast<int>(TG::GestureAction::SnapToggleOverlay));

    // Cancelled pinch does not fire an action.
    actions.clear();
    comp.injectPointerPinchBegin(436, 3);
    comp.injectPointerPinchUpdate(440, 0.0, 0.0, 0.60, 0.0);
    comp.injectPointerPinchEnd(444, true);
    pumpWayland(comp, c.display);
    QVERIFY(actions.empty());

    c.resetCounts();
    actions.clear();
    comp.injectPointerPinchBegin(450, 2);
    comp.injectPointerPinchUpdate(466, 0.0, 0.0, 1.4, 0.0);
    comp.injectPointerPinchEnd(480, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.pinchBegins, 1);
    QCOMPARE(c.pinchUpdates, 1);
    QCOMPARE(c.pinchEnds, 1);
    QVERIFY(actions.empty());

    // 5. 3-finger hold (bound) dispatches SnapToggleFloat, and cancelled hold fires nothing.
    c.resetCounts();
    actions.clear();
    comp.injectPointerHoldBegin(500, 3);
    comp.injectPointerHoldEnd(520, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.holdBegins, 0);
    QCOMPARE(actions.size(), std::size_t{1});
    QCOMPARE(actions[0].action, static_cast<int>(TG::GestureAction::SnapToggleFloat));

    actions.clear();
    comp.injectPointerHoldBegin(530, 3);
    comp.injectPointerHoldEnd(540, true);
    pumpWayland(comp, c.display);
    QVERIFY(actions.empty());

    // 5b. Deferred mid-gesture settings update applies after gesture ends.
    actions.clear();
    comp.injectPointerSwipeBegin(545, 3);
    comp.injectPointerSwipeUpdate(548, 25.0, 0.0);
    settings->setGesturesSwipeThreshold(200.0);
    QCoreApplication::processEvents();
    comp.injectPointerSwipeUpdate(552, 50.0, 0.0);
    comp.injectPointerSwipeEnd(556, false);
    pumpWayland(comp, c.display);
    // In-flight swipe still used the original 60 px threshold (75 px crossed).
    QCOMPARE(actions.size(), std::size_t{1});
    // Next swipe uses the deferred 200 px threshold (75 px does not cross).
    actions.clear();
    comp.injectPointerSwipeBegin(558, 3);
    comp.injectPointerSwipeUpdate(560, 75.0, 0.0);
    comp.injectPointerSwipeEnd(562, false);
    pumpWayland(comp, c.display);
    QVERIFY(actions.empty());
    settings->setGesturesSwipeThreshold(60.0);
    QCoreApplication::processEvents();

    // 6. Disabling gestures mid-swipe drains remaining Update/End without leaking unpaired events to client.
    c.resetCounts();
    actions.clear();
    comp.injectPointerSwipeBegin(565, 3);
    comp.injectPointerSwipeUpdate(576, 40.0, 0.0);
    settings->setGesturesEnabled(false);
    settings->setGesturesNaturalScroll(true);
    QCoreApplication::processEvents();
    comp.injectPointerSwipeUpdate(592, 50.0, 0.0);
    comp.injectPointerSwipeEnd(608, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.swipeBegins, 0);
    QCOMPARE(c.swipeUpdates, 0);
    QCOMPARE(c.swipeEnds, 0);
    QVERIFY(actions.empty());

    // Next 3-finger horizontal swipe passes straight through to client while disabled.
    c.resetCounts();
    actions.clear();
    comp.injectPointerSwipeBegin(620, 3);
    comp.injectPointerSwipeUpdate(636, 80.0, 0.0);
    comp.injectPointerSwipeEnd(652, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.swipeBegins, 1);
    QCOMPARE(c.swipeUpdates, 1);
    QCOMPARE(c.swipeEnds, 1);
    QVERIFY(actions.empty());

    // 7. Re-enable and verify fullscreen view suppresses gesture claiming.
    settings->setGesturesNaturalScroll(false);
    settings->setGesturesEnabled(true);
    QCoreApplication::processEvents();
    QVERIFY(!comp.views().ids().empty());
    const ViewId viewId = comp.views().ids().front();
    comp.setViewFullscreen(viewId, true, /*forceConfigure=*/true, outId);
    pumpWayland(comp, c.display);
    c.resetCounts();
    actions.clear();
    comp.injectPointerSwipeBegin(700, 3);
    comp.injectPointerSwipeUpdate(716, 80.0, 0.0);
    comp.injectPointerSwipeEnd(732, false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.swipeBegins, 1);
    QCOMPARE(c.swipeEnds, 1);
    QVERIFY(actions.empty());
    comp.setViewFullscreen(viewId, false, /*forceConfigure=*/true, outId);
    pumpWayland(comp, c.display);

    // 8. Session lock mid-swipe drains trailing End with zero actions and zero client events.
    c.resetCounts();
    actions.clear();
    comp.injectPointerSwipeBegin(800, 3);
    comp.injectPointerSwipeUpdate(816, 90.0, 0.0);
    comp.setSessionLocked(true);
    comp.injectPointerSwipeEnd(832, false);
    comp.setSessionLocked(false);
    pumpWayland(comp, c.display);
    QCOMPARE(c.swipeBegins, 0);
    QCOMPARE(c.swipeUpdates, 0);
    QCOMPARE(c.swipeEnds, 0);
    QVERIFY(actions.empty());

    // 8b. Workspace switch and interactive grab cancel an active gesture cleanly.
    comp.injectPointerMotionAbsolute(840, 120.0, 120.0);
    comp.injectPointerFrame();
    pumpWayland(comp, c.display);
    const WorkspaceId ws2 = comp.createWorkspace("ws2");
    QVERIFY(ws2.isValid());
    comp.injectPointerSwipeBegin(845, 3);
    comp.injectPointerSwipeUpdate(850, 90.0, 0.0);
    comp.activateWorkspace(ws2);
    comp.injectPointerSwipeEnd(855, false);
    pumpWayland(comp, c.display);
    QVERIFY(actions.empty());
    comp.activateWorkspace(comp.workspaces().ids().front());
    pumpWayland(comp, c.display);

    comp.injectPointerSwipeBegin(860, 3);
    comp.injectPointerSwipeUpdate(865, 90.0, 0.0);
    QVERIFY(comp.beginInteractiveMove(viewId, 0));
    comp.endInteractiveGrab(/*cancelled=*/true);
    comp.injectPointerSwipeEnd(870, false);
    pumpWayland(comp, c.display);
    QVERIFY(actions.empty());

    // Next 3-finger horizontal swipe works normally after unlock and cancellation.
    comp.injectPointerMotionAbsolute(880, 120.0, 120.0);
    comp.injectPointerFrame();
    pumpWayland(comp, c.display);
    comp.injectPointerSwipeBegin(900, 3);
    comp.injectPointerSwipeUpdate(916, 90.0, 0.0);
    comp.injectPointerSwipeEnd(932, false);
    pumpWayland(comp, c.display);
    QCOMPARE(actions.size(), std::size_t{1});
    QCOMPARE(actions[0].action, static_cast<int>(TG::GestureAction::SnapFocusDirection));
}

void TestTouchpadGestures::aSwipeScrollsOnlyThePartBelowThePointer()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{
        OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0},
        OutputSpec{.name = "OUT-2", .width = 1200, .height = 800, .x = 1200, .scale = 1.0, .hasExplicitPosition = true},
    };
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    QVERIFY(outId.isValid());
    comp.setClockOverrideNs(1'000'000'000ULL);

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    auto gpuGuard = qScopeGuard([&gpu]() {
        gpu.shutdown();
    });

    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.onOutputAdded(outId, 1200, 800);
    renderer.attachCompositor(comp);
    auto rendererGuard = qScopeGuard([&renderer, &comp]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
    });

    PlacementControllerOptions opts;
    opts.enableInProcessOverlays = false;
    opts.enableEffectsRuntime = true;
    opts.discoverSystemEffectPacks = false;
    opts.gpuDevice = &gpu;
    opts.renderer = &renderer;
    PlacementController controller(&comp, opts);
    QVERIFY(controller.start());
    auto controllerGuard = qScopeGuard([&controller]() {
        controller.stop();
    });
    QVERIFY(controller.motionRuntime() != nullptr);

    auto* rt = controller.runtime();
    QVERIFY(rt != nullptr);

    namespace TG = PhosphorEngine::TouchpadGestures;
    const QVector<TG::GestureBinding> bindings{{TG::PlacementMode::Scroll, TG::GestureType::Swipe, 3,
                                                TG::GestureDirection::AlongAxis, TG::GestureAction::ScrollPanStrip}};
    auto* settings = rt->settings();
    settings->setAnimationsEnabled(true);
    settings->setGesturesEnabled(true);
    settings->setGesturesNaturalScroll(false);
    settings->setGesturesAxisLockDeadzone(12.0);
    settings->setGesturesPanSensitivity(1.0);
    settings->setGesturesBindings(TG::bindingsToVariantList(bindings));
    settings->setScrollingEnabled(true);
    settings->setScrollingStripAxis(1); // Horizontal. A part that is higher than wide has a vertical strip.
    settings->setScrollingDefaultColumnWidthKind(0);
    settings->setScrollingDefaultColumnWidthValue(0.5);
    const QString output = QStringLiteral("OUT-1");
    PhosphorScreens::VirtualScreenConfig config{output, {}};
    for (int i = 0; i < 2; ++i) {
        config.screens.append({PhosphorIdentity::VirtualScreenId::make(output, i), output, QString::number(i),
                               QRectF(i / 2.0, 0, 0.5, 1), i});
    }
    QVERIFY(rt->screenManager()->setVirtualScreenConfig(output, config));
    for (const int i : {0, 1}) {
        const QString part = PhosphorIdentity::VirtualScreenId::make(output, i);
        rt->layoutManager()->assignLayoutById(part, 0, QString(), QStringLiteral("scrolling:"));
        QTRY_VERIFY(controller.tilingHandler()->isScrollingScreen(part));
    }

    // Three columns of half the part, in each part.
    GestureClientState c;
    for (const double x : {900.0, 300.0}) {
        comp.injectPointerMotionAbsolute(10, x, 200.0);
        comp.injectPointerFrame();
        for (const char* const app : {"a", "b", "c"}) {
            QVERIFY(connectAndMapWindow(comp, c, app, 300, 800));
        }
    }
    std::uint64_t simNs = 1'000'000'000ULL;
    const auto rest = [&] {
        for (int i = 0; i < 120; ++i) {
            simNs += 16'000'000ULL;
            comp.setClockOverrideNs(simNs);
            comp.applyCommits(); // As in each frame. A layout that waits ends after some time.
            (void)comp.advanceEffects(simNs);
        }
    };
    rest();
    const StripId left{.output = outId, .part = 1};
    const StripId right{.output = outId, .part = 2};
    const MotionRuntime& motion = *controller.motionRuntime();
    std::uint32_t timeMs = 100;
    for (const bool isRight : {true, false}) {
        const StripId& moving = isRight ? right : left;
        const StripId& still = isRight ? left : right;
        comp.injectPointerMotionAbsolute(timeMs, isRight ? 900.0 : 300.0, 200.0);
        comp.injectPointerFrame();
        comp.injectPointerSwipeBegin(timeMs + 10, 3);
        comp.injectPointerSwipeUpdate(timeMs + 26, -60.0, 0.0);
        comp.injectPointerSwipeUpdate(timeMs + 42, -140.0, 0.0);
        QVERIFY(motion.isStripInteractivePanning(moving));
        QVERIFY(!motion.isStripInteractivePanning(still));
        const StripScrollState* const state = comp.activeStripScroll(moving);
        QVERIFY(state);
        QCOMPARE(state->partLogical, (isRight ? RectI{600, 0, 600, 800} : RectI{0, 0, 600, 800}));
        QVERIFY(!comp.activeStripScroll(still) && !comp.activeStripScroll({.output = outId}));

        // The layout then scrolls to a column, which goes on in the same strip.
        const double atEnd = motion.stripOffset(moving);
        QVERIFY(atEnd > 100.0);
        comp.injectPointerSwipeEnd(timeMs + 58, false);
        pumpWayland(comp, c.display);
        QVERIFY(motion.stripOffset(moving) != 0.0);
        QCOMPARE(motion.stripOffset(still), 0.0);
        QVERIFY(!comp.activeStripScroll(still));
        rest();
        QVERIFY(!comp.activeStripScrollForOutput(outId));
        timeMs += 5000;
    }

    const auto pan = [&] {
        comp.injectPointerMotionAbsolute(timeMs, 300.0, 200.0);
        comp.injectPointerFrame();
        comp.injectPointerSwipeBegin(timeMs + 10, 3);
        comp.injectPointerSwipeUpdate(timeMs + 26, -60.0, 0.0);
        timeMs += 5000;
        return motion.isStripInteractivePanning(left) && comp.activeStripScroll(left);
    };
    const auto isStopped = [&] {
        return !motion.isStripInteractivePanning(left) && !comp.activeStripScrollForOutput(outId);
    };
    const auto setParts = [&](const QString& name, const QString& prefix, const QRectF& first, const QRectF& second) {
        PhosphorScreens::VirtualScreenConfig parts{name, {}};
        for (int i = 0; i < 2; ++i) {
            parts.screens.append({PhosphorIdentity::VirtualScreenId::make(name, i), name, prefix + QString::number(i),
                                  i == 0 ? first : second, i});
        }
        return rt->screenManager()->setVirtualScreenConfig(name, parts);
    };
    const QRectF leftHalf(0, 0, 0.5, 1);
    const QRectF rightHalf(0.5, 0, 0.5, 1);
    const QString nextOutput = QStringLiteral("OUT-2");
    QVERIFY(setParts(nextOutput, QStringLiteral("n"), leftHalf, rightHalf));

    // A change that leaves the part where it is does not stop its strip.
    QVERIFY(pan());
    QVERIFY(setParts(nextOutput, QStringLiteral("n"), QRectF(0, 0, 0.3, 1), QRectF(0.3, 0, 0.7, 1)));
    QVERIFY2(!isStopped(), "the parts of another output changed");
    QVERIFY(setParts(output, QStringLiteral("name "), leftHalf, rightHalf));
    QVERIFY2(!isStopped(), "only the names changed");

    // The divider between two other parts.
    const auto setThreeParts = [&](double divider) {
        PhosphorScreens::VirtualScreenConfig parts{output, {}};
        const std::array<QRectF, 3> areas{leftHalf, QRectF(0.5, 0, divider - 0.5, 1),
                                          QRectF(divider, 0, 1 - divider, 1)};
        for (int i = 0; i < 3; ++i) {
            parts.screens.append({PhosphorIdentity::VirtualScreenId::make(output, i), output, QString::number(i),
                                  areas[static_cast<std::size_t>(i)], i});
        }
        return rt->screenManager()->setVirtualScreenConfig(output, parts);
    };
    QVERIFY(setThreeParts(0.75));
    rest();
    QVERIFY(pan());
    QVERIFY(controller.motionRuntime()->applyStripBatchDelta({.output = outId, .part = 3}, 50.0, false, {},
                                                             RectI{900, 0, 300, 800}));
    QVERIFY(setThreeParts(0.8));
    QVERIFY2(!isStopped(), "the divider of two other parts moved");
    QCOMPARE(motion.stripOffset({.output = outId, .part = 3}), 0.0);
    QVERIFY(setParts(output, QStringLiteral("name "), leftHalf, rightHalf));
    rest();
    QVERIFY(pan());

    // Other areas stop it, also together with other names.
    QVERIFY(setParts(output, QStringLiteral("name "), QRectF(0, 0, 0.4, 1), QRectF(0.4, 0, 0.6, 1)));
    QVERIFY(isStopped());
    QVERIFY(setParts(output, QStringLiteral("name "), leftHalf, rightHalf));
    rest();
    QVERIFY(pan());
    QVERIFY(setParts(output, QStringLiteral("other "), QRectF(0, 0, 1, 0.5), QRectF(0, 0.5, 1, 0.5)));
    QVERIFY(isStopped());
    QVERIFY(setParts(output, QStringLiteral("other "), leftHalf, rightHalf));
    rest();

    // The next workspace does not take the movement of the last one.
    const WorkspaceId first = comp.activeWorkspace();
    const WorkspaceId second = comp.createWorkspace("second");
    QVERIFY(pan());
    QVERIFY(comp.activateWorkspace(second));
    QVERIFY(isStopped());
    QCOMPARE(motion.stripOffset(left), 0.0);
    QVERIFY(comp.activateWorkspace(first));
    rest();

    // A new split stops a strip, because a number can then belong to another part.
    QVERIFY(pan());
    QVERIFY(rt->screenManager()->setVirtualScreenConfig(output, PhosphorScreens::VirtualScreenConfig{output, {}}));
    QVERIFY(!motion.isStripInteractivePanning(left));
    QVERIFY(!comp.activeStripScrollForOutput(outId));
}

void TestTouchpadGestures::aMorphMovesWithTheStripOfItsWindow_data()
{
    QTest::addColumn<bool>("isVertical");
    QTest::addColumn<bool>("hasMorph");
    QTest::newRow("horizontal") << false << true;
    QTest::newRow("vertical") << true << true;
    QTest::newRow("horizontal, no morph") << false << false;
    QTest::newRow("vertical, no morph") << true << false;
}

/// A scroll that starts in the middle of a morph shows each window where it was, also when the layout puts its column
/// out of view or brings it back. At the end, each window is at its place.
void TestTouchpadGestures::aMorphMovesWithTheStripOfItsWindow()
{
    QFETCH(const bool, isVertical);
    QFETCH(const bool, hasMorph);
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });
    const OutputId output = comp.outputs().ids().front();
    std::uint64_t simNs = 1'000'000'000ULL;
    comp.setClockOverrideNs(simNs);

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    auto gpuGuard = qScopeGuard([&gpu]() {
        gpu.shutdown();
    });
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.onOutputAdded(output, 1200, 800);
    renderer.attachCompositor(comp);
    auto rendererGuard = qScopeGuard([&renderer, &comp]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
    });
    PlacementControllerOptions opts;
    opts.enableInProcessOverlays = false;
    opts.enableEffectsRuntime = true;
    opts.discoverSystemEffectPacks = false;
    opts.gpuDevice = &gpu;
    opts.renderer = &renderer;
    PlacementController controller(&comp, opts);
    QVERIFY(controller.start());
    auto controllerGuard = qScopeGuard([&controller]() {
        controller.stop();
    });
    auto* const settings = controller.runtime()->settings();
    settings->setAnimationsEnabled(true);
    settings->setScrollingEnabled(true);
    settings->setScrollingStripAxis(isVertical ? 2 : 1);
    settings->setScrollingDefaultColumnWidthKind(0);
    settings->setScrollingDefaultColumnWidthValue(0.5);
    QVERIFY(comp.setWorkspaceLayoutMode(comp.activeWorkspace(), WorkspaceLayoutMode::Scroll));
    QCoreApplication::processEvents();

    GestureClientState c;
    std::vector<ViewId> views;
    for (const char* const app : {"a", "b", "c", "d", "e"}) {
        QVERIFY(connectAndMapWindow(comp, c, app, 300, 300));
        views.push_back(comp.stackingOrder().back());
    }
    const auto advance = [&](std::uint64_t milliseconds) {
        simNs += milliseconds * 1'000'000ULL;
        comp.setClockOverrideNs(simNs);
        (void)comp.advanceEffects(simNs);
    };
    // Each client answers its last configure, until no layout waits.
    const auto settle = [&] {
        for (int i = 0; i < 12 && (i < 2 || comp.layoutTransactions().hasActiveTransaction()); ++i) {
            QCoreApplication::processEvents();
            pumpWayland(comp, c.display);
            for (const GestureClientState::ClientWindow& window : c.windows) {
                wl_surface_commit(window.surf);
            }
            pumpWayland(comp, c.display);
            comp.applyCommits();
        }
        return !comp.layoutTransactions().hasActiveTransaction();
    };
    const auto rest = [&] {
        QVERIFY(settle());
        for (int i = 0; i < 120; ++i) {
            advance(16);
        }
        QVERIFY(!comp.activeStripScrollForOutput(output));
    };
    EffectsConfig effects = comp.effectsConfig();
    effects.animationsEnabled = true;
    effects.layoutTransitionMs = 1500;
    comp.setEffectsConfig(effects);

    const auto placesOf = [&] {
        std::vector<OverviewStrip> strips;
        controller.collectOverviewStrips(output, strips);
        return strips.empty() ? std::vector<OverviewStripPlace>{} : strips.front().places;
    };
    const auto isParked = [&](ViewId view) {
        return !comp.viewFrameGeometry(view).intersects(RectI{0, 0, 1200, 800});
    };
    // Where the picture of the strip has the corner of each window.
    const auto shown = [&] {
        std::vector<QPoint> at;
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildStripScrollPlan(output, arena, plan);
        const auto picture = std::ranges::find_if(plan.offscreenPasses, &OffscreenPassPlan::isDesktopPicture);
        for (const OverviewStripPlace& place : placesOf()) {
            const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(place.view);
            const RectI rect = morph ? morph->interpolatedRect() : comp.views().hot(place.view)->geometry;
            const RectI frame = comp.viewFrameGeometry(place.view);
            QPoint shift = isParked(place.view) ? QPoint(place.x - frame.x, place.y - frame.y) : QPoint();
            if (picture != plan.offscreenPasses.end()) {
                shift = QPoint(picture->windowShiftX, picture->windowShiftY);
                if (const auto own = std::ranges::find(picture->stripShifts, place.view, &StripShift::view);
                    own != picture->stripShifts.end()) {
                    shift += QPoint(own->x, own->y);
                }
            }
            at.push_back(QPoint(rect.x, rect.y) + shift);
        }
        return at;
    };
    for (const bool toFirst : {true, false}) {
        comp.focusView(toFirst ? views.back() : views.front());
        rest();
        QVERIFY(!QTest::currentTestFailed());
        QCOMPARE(placesOf().size(), views.size());
        std::vector<bool> wasParked;
        for (const ViewId view : views) {
            const RectI geometry = comp.views().hot(view)->geometry;
            if (hasMorph) {
                comp.startGeometryMorph(view, geometry.translated(0, -60), geometry, LayoutCrossfadeKind::LayoutSwitch);
            }
            QCOMPARE(comp.activeLayoutCrossfadeForView(view) != nullptr, hasMorph);
            wasParked.push_back(isParked(view));
        }
        advance(300);
        for (const ViewId view : hasMorph ? views : std::vector<ViewId>{}) {
            const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(view);
            QVERIFY(morph && !morph->gliding);
            QCOMPARE(morph->toRect, comp.views().hot(view)->geometry);
        }
        const std::vector<QPoint> before = shown();
        // The strip of another part does not move them.
        comp.scrollStrip({.output = output, .part = 7}, 50, 50);
        // The layout waits for the client that got or lost the focus. The next scrolls come in that time.
        for (const ViewId focus :
             {toFirst ? views.front() : views.back(), views[2], toFirst ? views.front() : views.back()}) {
            comp.focusView(focus);
            QCoreApplication::processEvents();
            QVERIFY(comp.layoutTransactions().hasActiveTransaction());
            advance(0);
            QVERIFY(comp.activeStripScrollForOutput(output));
            QCOMPARE(shown(), before);
        }
        QVERIFY(settle());
        QVERIFY(std::abs(controller.motionRuntime()->stripOffset({.output = output})) > 300.0);
        advance(0);
        int parked = 0;
        int returned = 0;
        for (std::size_t i = 0; i < views.size(); ++i) {
            parked += !wasParked[i] && isParked(views[i]) ? 1 : 0;
            returned += wasParked[i] && !isParked(views[i]) ? 1 : 0;
        }
        QVERIFY(parked > 0);
        QVERIFY(returned > 0);
        QCOMPARE(shown(), before);
        // The user goes back before the strip moved. The strip stands still at once, and the layout waits.
        comp.focusView(toFirst ? views.back() : views.front());
        QCoreApplication::processEvents();
        QVERIFY(comp.layoutTransactions().hasActiveTransaction());
        QCOMPARE(controller.motionRuntime()->stripOffset({.output = output}), 0.0);
        advance(0);
        QCOMPARE(shown(), before);
        QVERIFY(settle());
        advance(0);
        QCOMPARE(shown(), before);
        rest();
        QVERIFY(!QTest::currentTestFailed());
        const std::vector<OverviewStripPlace> places = placesOf();
        const std::vector<QPoint> after = shown();
        for (std::size_t i = 0; i < places.size(); ++i) {
            QVERIFY(!comp.activeLayoutCrossfadeForView(places[i].view));
            const RectI content = comp.views().hot(places[i].view)->geometry;
            const RectI frame = comp.viewFrameGeometry(places[i].view);
            QCOMPARE(after[i], QPoint(places[i].x + content.x - frame.x, places[i].y + content.y - frame.y));
        }
    }

    // The strip comes to rest before the clients answer. Each window is at its new place from then on.
    const auto restPlaces = [&] {
        std::vector<QPoint> at;
        for (const OverviewStripPlace& place : placesOf()) {
            const RectI geometry = comp.views().hot(place.view)->geometry;
            const RectI frame = comp.viewFrameGeometry(place.view);
            at.push_back(QPoint(place.x + geometry.x - frame.x, place.y + geometry.y - frame.y));
        }
        return at;
    };
    OutputFrameScheduler& scheduler = *comp.outputScheduler(output);
    for (const bool isCancelled : {false, true}) {
        comp.focusView(comp.activeView() == views.front() ? views.back() : views.front());
        QCoreApplication::processEvents();
        QVERIFY(comp.layoutTransactions().hasActiveTransaction());
        for (int i = 0; i < 120; ++i) {
            advance(16);
        }
        QVERIFY(comp.layoutTransactions().hasActiveTransaction());
        QVERIFY(!controller.motionRuntime()->hasActiveStripAnimations());
        const auto* const held = comp.activeStripScrollForOutput(output);
        QVERIFY(held);
        QCOMPARE(held->offsetLogicalPx, 0.0);
        QCOMPARE(held->velocityLogicalPxPerSec, 0.0);
        QCOMPARE(shown(), restPlaces());
        // The picture does not change while it waits, so there is nothing to paint.
        scheduler.damagePending = false;
        advance(16);
        QVERIFY(!scheduler.damagePending);
        if (isCancelled) {
            // A window that loses its target is at its own place again, and the others stay where they are.
            const std::vector<OverviewStripPlace> waiting = placesOf();
            const auto leftOf = [&](ViewId view) {
                return comp.views().hot(view)->strip.left();
            };
            const auto isHeld = [&](const OverviewStripPlace& place) {
                const LayoutTransactionEntry* const entry = comp.layoutTransactions().entryFor(place.view);
                return entry && leftOf(place.view) != std::array<std::int32_t, 2>{} && !isParked(place.view);
            };
            QVERIFY(std::ranges::count_if(waiting, isHeld) > 1);
            const auto released = std::ranges::find_if(waiting, isHeld);
            std::vector<QPoint> expected = shown();
            const RectI own = comp.views().hot(released->view)->geometry;
            QVERIFY(expected[static_cast<std::size_t>(released - waiting.begin())] != QPoint(own.x, own.y));
            expected[static_cast<std::size_t>(released - waiting.begin())] = QPoint(own.x, own.y);
            comp.layoutTransactions().cancelView(comp, released->view, /*getsTarget=*/false);
            advance(0);
            QVERIFY(comp.activeStripScrollForOutput(output));
            QCOMPARE(shown(), expected);
            scheduler.damagePending = false;
            for (const ViewId view : views) {
                comp.layoutTransactions().cancelView(comp, view, /*getsTarget=*/false);
            }
        } else {
            QVERIFY(settle());
        }
        QVERIFY(scheduler.damagePending);
        advance(0);
        QVERIFY(!comp.activeStripScrollForOutput(output));
        if (!isCancelled) {
            QCOMPARE(shown(), restPlaces());
        }
        // A strip at rest with no layout that waits has no picture, and nothing to paint.
        scheduler.damagePending = false;
        advance(16);
        QVERIFY(!scheduler.damagePending);
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildStripScrollPlan(output, arena, plan);
        QVERIFY(plan.offscreenPasses.empty());
    }
    // The cancelled layout left the windows where they were.
    comp.focusView(views[2]);
    rest();
    QVERIFY(!QTest::currentTestFailed());
    comp.focusView(views.back());
    rest();
    QVERIFY(!QTest::currentTestFailed());
    if (!hasMorph) {
        return;
    }

    // The overview shows the windows at rest, and it stays where it is when the layout scrolls. The morphs go on from
    // the new places.
    const auto startMorphs = [&] {
        for (const ViewId view : views) {
            const RectI geometry = comp.views().hot(view)->geometry;
            comp.startGeometryMorph(view, geometry.translated(0, -60), geometry, LayoutCrossfadeKind::LayoutSwitch);
            QVERIFY(comp.activeLayoutCrossfadeForView(view));
        }
    };
    const auto fromPlaces = [&] {
        std::vector<QPoint> from;
        for (const ViewId view : views) {
            const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(view);
            const RectI rect = morph ? morph->interpolatedRect() : RectI{};
            const RectI geometry = comp.views().hot(view)->geometry;
            from.push_back(QPoint(rect.x - geometry.x, rect.y - geometry.y));
        }
        return from;
    };
    startMorphs();
    QVERIFY(!QTest::currentTestFailed());
    comp.setWorkspaceOverview(true);
    advance(300);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::Overview);
    const std::vector<QPoint> beforeScroll = fromPlaces();
    const std::vector<OverviewStripPlace> oldPlaces = placesOf();
    comp.focusView(views.back() == comp.activeView() ? views.front() : views.back());
    QVERIFY(settle());
    advance(0);
    QVERIFY(placesOf() != oldPlaces);
    QVERIFY(!comp.activeStripScrollForOutput(output));
    QCOMPARE(fromPlaces(), beforeScroll);
    comp.setWorkspaceOverview(false);
    rest();
    QVERIFY(!QTest::currentTestFailed());

    // Another workspace shows, and the strip of this one has no places then.
    startMorphs();
    QVERIFY(!QTest::currentTestFailed());
    advance(300);
    const std::vector<QPoint> beforeSwitch = fromPlaces();
    const WorkspaceId first = comp.activeWorkspace();
    QVERIFY(comp.activateWorkspace(comp.createWorkspace("second")));
    QCoreApplication::processEvents();
    advance(0);
    QCOMPARE(fromPlaces(), beforeSwitch);
    for (const ViewId view : views) {
        const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(view);
        QVERIFY(morph && !morph->gliding);
    }
    QVERIFY(comp.activateWorkspace(first));
    QCoreApplication::processEvents();
    advance(0);
    QCOMPARE(fromPlaces(), beforeSwitch);
    rest();
    QVERIFY(!QTest::currentTestFailed());

    // A window that is out of view departs from its place in the strip.
    const std::vector<OverviewStripPlace> places = placesOf();
    const auto away = std::ranges::find_if(places, isParked, &OverviewStripPlace::view);
    QVERIFY(away != places.end());
    const RectI content = comp.views().hot(away->view)->geometry;
    const RectI frame = comp.viewFrameGeometry(away->view);
    comp.startGeometryMorph(away->view, content, RectI{100, 100, content.width, content.height},
                            LayoutCrossfadeKind::LayoutSwitch);
    const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(away->view);
    QVERIFY(morph);
    QCOMPARE(morph->fromRect, content.translated(away->x - frame.x, away->y - frame.y));
    QCOMPARE(morph->toRect, (RectI{100, 100, content.width, content.height}));

    // A window whose client still has to answer the layout is at its old place, and so is its morph.
    const auto visible = std::ranges::find_if_not(places, isParked, &OverviewStripPlace::view);
    QVERIFY(visible != places.end());
    const RectI old = comp.views().hot(visible->view)->geometry;
    comp.startGeometryMorph(visible->view, old.translated(0, -60), old, LayoutCrossfadeKind::LayoutSwitch);
    const LayoutTransactionTarget target{.view = visible->view,
                                         .targetGeometry = RectI{old.x - 50, old.y, old.width - 40, old.height},
                                         .output = output,
                                         .isInStrip = true};
    comp.scrollStrip({.output = output}, -50, 0);
    QVERIFY(comp.beginLayoutTransaction(std::span(&target, 1)) != 0);
    QVERIFY(comp.layoutTransactions().entryFor(visible->view));
    // A new border gives the window another target in the same layout, and the scroll stays.
    LayoutTransactionTarget next{.view = visible->view, .targetGeometry = target.targetGeometry, .output = output};
    next.targetGeometry.height -= 10;
    QVERIFY(comp.layoutTransactions().replaceTarget(comp, next, comp.currentMonotonicNs()));
    const LayoutTransactionEntry* const replaced = comp.layoutTransactions().entryFor(visible->view);
    QVERIFY(replaced);
    QCOMPARE(replaced->targetGeometry, next.targetGeometry);
    QCOMPARE(replaced->strip, StripId{.output = output});
    QCOMPARE(comp.views().hot(visible->view)->strip.left(), (std::array<std::int32_t, 2>{-50, 0}));
    advance(0);
    QCOMPARE(comp.activeLayoutCrossfadeForView(visible->view)->fromRect, old.translated(0, -60));
    QVERIFY(settle());
    advance(0);
    QCOMPARE(comp.activeLayoutCrossfadeForView(visible->view)->fromRect, old.translated(-50, -60));

    // Only a window that shows and whose own strip scrolled keeps the picture of that strip.
    comp.cancelLayoutCrossfade(visible->view);
    QVERIFY(settle());
    advance(0);
    const auto waitWith = [&](std::uint32_t part, int scrolledBy) {
        RectI geometry = comp.views().hot(visible->view)->geometry;
        geometry.width -= 20;
        const LayoutTransactionTarget waits{.view = visible->view,
                                            .targetGeometry = geometry,
                                            .output = output,
                                            .part = part,
                                            .isInStrip = true};
        comp.setStripPlace(visible->view, {.id = {.output = output, .part = part}});
        comp.scrollStrip({.output = output, .part = part}, scrolledBy, 0);
        QVERIFY(comp.beginLayoutTransaction(std::span(&waits, 1)) != 0);
        QVERIFY(comp.layoutTransactions().entryFor(visible->view));
        advance(0);
    };
    const auto isWaiting = [&](std::uint32_t part) {
        return isStripWaiting(comp, {.output = output, .part = part});
    };
    waitWith(0, 0);
    QVERIFY(!QTest::currentTestFailed());
    QVERIFY(!isWaiting(0));
    QVERIFY(!comp.activeStripScrollForOutput(output));
    QVERIFY(settle());
    waitWith(3, -50);
    QVERIFY(!QTest::currentTestFailed());
    QVERIFY(isWaiting(3));
    QVERIFY(!isWaiting(0));
    QVERIFY(comp.activeStripScroll({.output = output, .part = 3}));
    QVERIFY(!comp.activeStripScroll({.output = output}));
    QVERIFY(settle());
    waitWith(0, -50);
    QVERIFY(!QTest::currentTestFailed());
    QVERIFY(isWaiting(0));
    QVERIFY(comp.activateWorkspace(comp.createWorkspace("third")));
    QVERIFY(comp.layoutTransactions().entryFor(visible->view));
    QCOMPARE(comp.views().hot(visible->view)->strip.left(), (std::array<std::int32_t, 2>{-50, 0}));
    QVERIFY(!isWaiting(0));
    QVERIFY(settle());
    QVERIFY(comp.activateWorkspace(first));
    QVERIFY(settle());
    advance(0);

    // A scroll that follows the pointer has no animation of the strip, and the morph glides to the new place.
    comp.cancelLayoutCrossfade(visible->view);
    QVERIFY(settle());
    const RectI last = comp.views().hot(visible->view)->geometry;
    const RectI lastFrame = comp.viewFrameGeometry(visible->view);
    comp.startGeometryMorph(visible->view, last.translated(0, -60), last, LayoutCrossfadeKind::LayoutSwitch);
    const LayoutCrossfadeState* gliding = comp.activeLayoutCrossfadeForView(visible->view);
    QVERIFY(gliding);
    const RectI shownBefore = gliding->interpolatedRect();
    PhosphorProtocol::TileRequestEntry request;
    request.windowId = controller.canonicalIdForView(visible->view);
    request.screenId = controller.screenIdForOutput(output);
    request.x = lastFrame.x - (isVertical ? 0 : 100);
    request.y = lastFrame.y - (isVertical ? 100 : 0);
    request.width = lastFrame.width;
    request.height = lastFrame.height;
    request.viewDelta = 100;
    request.viewImmediate = true;
    Q_EMIT controller.runtime()->tilingService()->windowsTileRequested({request});
    QVERIFY(settle());
    advance(0);
    QCOMPARE(comp.views().hot(visible->view)->geometry, last.translated(isVertical ? 0 : -100, isVertical ? -100 : 0));
    gliding = comp.activeLayoutCrossfadeForView(visible->view);
    QVERIFY(gliding && gliding->gliding);
    QCOMPARE(gliding->interpolatedRect(), shownBefore);
}

void TestTouchpadGestures::aWaitingWindowThatLeavesTheStripStaysInItsPicture_data()
{
    QTest::addColumn<Leaves>("leaves");
    QTest::addColumn<bool>("isAtRest");
    QTest::addColumn<int>("column"); // The scroll keeps column 1 in view. Column 0 goes out, and column 2 comes in.
    QTest::addRow("column 0 floats by order") << Leaves::FloatsByOrder << false << 0;
    QTest::addRow("column 0 to an output at once") << Leaves::ToOutputAtOnce << false << 0;
    for (const int column : {1, 2}) {
        for (const bool isAtRest : {false, true}) {
            const std::string when =
                "column " + std::to_string(column) + (isAtRest ? ", strip at rest" : ", strip moves");
            QTest::addRow("floats by order, %s", when.c_str()) << Leaves::FloatsByOrder << isAtRest << column;
            QTest::addRow("floats, %s", when.c_str()) << Leaves::Floats << isAtRest << column;
            QTest::addRow("to an output, %s", when.c_str()) << Leaves::ToOutput << isAtRest << column;
            QTest::addRow("to a part, %s", when.c_str()) << Leaves::ToPart << isAtRest << column;
            QTest::addRow("to an output at once, %s", when.c_str()) << Leaves::ToOutputAtOnce << isAtRest << column;
        }
    }
}

/// The client did not answer the scroll yet, and the window gets a target out of the strip. Until the client answers,
/// the window stays where the picture of the strip shows it.
void TestTouchpadGestures::aWaitingWindowThatLeavesTheStripStaysInItsPicture()
{
    QFETCH(const Leaves, leaves);
    QFETCH(const bool, isAtRest);
    QFETCH(const int, column);
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    QVERIFY(scene.scroll());
    const ViewId view = scene.views[static_cast<std::size_t>(column)];
    const MotionRuntime& motion = *scene.controller->motionRuntime();
    scene.advance(column == 0 ? 20 : 60);
    for (int i = 0; isAtRest && i < 120; ++i) {
        scene.advance(16);
    }
    const double offset = motion.stripOffset({.output = scene.output});
    QVERIFY(isAtRest ? offset == 0.0 : offset > 50.0 && offset < 595.0);
    const LayoutTransactionManager& layouts = comp.layoutTransactions();
    QVERIFY(layouts.entryFor(view));
    const auto placeOf = [&](ViewId window) -> const StripPlace& {
        return comp.views().hot(window)->strip;
    };
    const std::array<std::int32_t, 2> scrolledBy = placeOf(view).left();
    QVERIFY(scrolledBy[0] < -500);
    const RectI old = comp.views().hot(view)->geometry;
    const std::optional<QPoint> before = scene.drawnAt(view);
    QVERIFY(before);
    // Column 2 is still at its parked geometry, and column 0 gets one.
    const RectI inStrip = layouts.entryFor(view)->targetGeometry;
    const QPoint inPlace = column == 2 ? QPoint(inStrip.x, inStrip.y) : QPoint(old.x + scrolledBy[0], old.y);
    QCOMPARE(*before, inPlace + QPoint(static_cast<int>(std::lround(offset)), 0));

    if (leaves == Leaves::ToOutputAtOnce) {
        // This order does not wait for the client. The window departs from where it was shown.
        QVERIFY(comp.moveViewToOutput(view, scene.other));
        QVERIFY(placeOf(view).id.output != scene.output);
        const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(view);
        QVERIFY(morph);
        QCOMPARE(QPoint(morph->fromRect.x, morph->fromRect.y), *before);
        return;
    }
    if (leaves == Leaves::FloatsByOrder) {
        // The layout closes the gap in the strip, so the window gets the place of the scroll first. Then it waits for
        // its own frame.
        QVERIFY(comp.setViewFloating(view, true));
        QVERIFY(layouts.entryFor(view));
        QCOMPARE(placeOf(view).id, StripId{.output = scene.output});
        const std::optional<QPoint> after = scene.drawnAt(view);
        QVERIFY(after);
        QCOMPARE(*after, *before);
        QVERIFY(scene.rest());
        QVERIFY(!placeOf(view).id.output.isValid());

        // A tile belongs to its strip also when its layout came without a scroll.
        const ViewId tile = scene.views[column == 2 ? 1 : 2];
        const RectI place = comp.viewFrameGeometry(tile);
        PhosphorProtocol::TileRequestEntry request;
        request.windowId = scene.controller->canonicalIdForView(tile);
        request.screenId = scene.controller->screenIdForOutput(scene.output);
        request.x = place.x;
        request.y = place.y + 10;
        request.width = place.width;
        request.height = place.height;
        Q_EMIT scene.controller->runtime()->tilingService()->windowsTileRequested({request});
        QVERIFY(scene.rest());
        QCOMPARE(comp.viewFrameGeometry(tile).y, request.y);
        QCOMPARE(placeOf(tile).id, StripId{.output = scene.output});
        return;
    }
    if (leaves == Leaves::Floats) {
        comp.views().hot(view)->floating = true;
    }
    const bool isToOutput = leaves == Leaves::ToOutput;
    const LayoutTransactionTarget target{.view = view,
                                         .targetGeometry = RectI{isToOutput ? 1300 : 200, 100, 400, 300},
                                         .output = isToOutput ? scene.other : scene.output,
                                         .part = leaves == Leaves::ToPart ? 2u : 0u};
    QVERIFY(comp.beginLayoutTransaction(std::span(&target, 1)) != 0);
    QVERIFY(layouts.entryFor(view));
    QCOMPARE(layouts.entryFor(view)->targetGeometry, target.targetGeometry);
    QCOMPARE(comp.views().hot(view)->geometry, old);
    QCOMPARE(scene.drawnAt(view), before);
    if (leaves == Leaves::Floats) {
        // The decoration of the window finds it there too.
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildStripScrollPlan(scene.output, arena, plan);
        const auto& shifts = plan.outputPasses.back().stripShifts;
        const auto shift = std::ranges::find(shifts, view, &StripShift::view);
        QVERIFY(shift != shifts.end());
        QCOMPARE(QPoint(shift->x, shift->y), *before - QPoint(old.x, old.y));
    }
    // The picture of the strip stays for the window, and the window goes on with it.
    scene.advance(30);
    QVERIFY(comp.activeStripScrollForOutput(scene.output));
    const auto moved = static_cast<int>(std::lround(motion.stripOffset({.output = scene.output})));
    QCOMPARE(scene.drawnAt(view), std::optional(inPlace + QPoint(moved, 0)));
    for (int i = 0; i < 120; ++i) {
        scene.advance(16);
    }
    QVERIFY(isStripWaiting(comp, {.output = scene.output}));
    QCOMPARE(scene.drawnAt(view), std::optional(inPlace));
    if (column == 2) {
        if (leaves == Leaves::ToPart) {
            // The new layout has no place for the window in that strip, whose part crops it.
            comp.setPlacementObserver(PlacementObserver{});
            QCOMPARE(scene.drawnAt(view), std::optional(inPlace));
            comp.setOutputStripScrollState(scene.output,
                                           StripScrollState{.output = scene.output,
                                                            .partLogical = RectI{0, 0, 300, 800},
                                                            .workAreaLogical = {},
                                                            .active = true});
            FrameArena arena;
            FramePlan plan(arena.resource());
            comp.buildStripScrollPlan(scene.output, arena, plan);
            QVERIFY(std::ranges::any_of(plan.offscreenPasses, [&](const OffscreenPassPlan& pass) {
                return std::ranges::any_of(pass.draws, [&](const QuadDrawItem& item) {
                    return item.surface == comp.views().hot(view)->surface && item.cropPixels == RectI{0, 0, 300, 800};
                });
            }));
            return;
        }
        QVERIFY(scene.rest());
        QCOMPARE(placeOf(view).parked, (std::array<std::int32_t, 2>{}));
        return;
    }

    if (isToOutput) {
        // The strip scrolls again, and the window that goes away is in none of its targets.
        // The time of the layout is over, so the window gets its target again.
        QVERIFY(comp.beginLayoutTransaction(std::span(&target, 1)) != 0);
        QCOMPARE(placeOf(view).left(), scrolledBy);
        const RectI third = comp.views().hot(scene.views[2])->geometry;
        const LayoutTransactionTarget next{.view = scene.views[2],
                                           .targetGeometry = RectI{third.x, third.y, third.width - 20, third.height},
                                           .output = scene.output,
                                           .isInStrip = true};
        std::array<LayoutTransactionTarget, 2> tiles{next, next};
        tiles[1].view = scene.views[3];
        comp.scrollStrip({.output = scene.output}, -30, 0);
        QVERIFY(comp.beginLayoutTransaction(tiles) != 0);
        QVERIFY(layouts.entryFor(view));
        QCOMPARE(placeOf(view).left(), (std::array<std::int32_t, 2>{scrolledBy[0] - 30, 0}));
        // The strip of the other output does not count.
        comp.scrollStrip({.output = scene.other}, 70, 0);
        QVERIFY(comp.beginLayoutTransaction(std::span(&target, 1)) != 0);
        QCOMPARE(placeOf(view).left(), (std::array<std::int32_t, 2>{scrolledBy[0] - 30, 0}));
        QVERIFY(!isStripWaiting(comp, {.output = scene.other}));
        QVERIFY(layouts.entryFor(next.view));
        QCOMPARE(placeOf(next.view).left(), (std::array<std::int32_t, 2>{-30, 0}));
    }
    if (leaves == Leaves::Floats) {
        // The picture of the other output does not move the window, however far its own strip scrolls.
        QVERIFY(comp.beginLayoutTransaction(std::span(&target, 1)) != 0);
        comp.scrollStrip({.output = scene.output}, 1400, 0);
        scene.advance(0);
        QCOMPARE(placeOf(view).left(), (std::array<std::int32_t, 2>{scrolledBy[0] + 1400, 0}));
        QVERIFY(comp.activeStripScrollForOutput(scene.output));
        StripScrollState otherStrip;
        otherStrip.active = true;
        comp.setOutputStripScrollState(scene.other, otherStrip);
        comp.views().hot(view)->sticky = true; // Each output has its own workspaces, and this window is on all of them.
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildStripScrollPlan(scene.other, arena, plan);
        QVERIFY(!plan.outputPasses.empty());
        QVERIFY(!std::ranges::contains(plan.outputPasses.back().stripShifts, view, &StripShift::view));
        comp.views().hot(view)->sticky = false;
        comp.clearOutputStripScrollState(scene.other);
        QVERIFY(comp.beginLayoutTransaction(std::span(&target, 1)) != 0);
    }
    // The wait ends, and the window is at its new place.
    QVERIFY(scene.rest());
    QVERIFY(!layouts.entryFor(view));
    QVERIFY(placeOf(view).id.output != scene.output);

    // The strip that a window goes to does not count either when the window did not wait before.
    const RectI last = comp.views().hot(scene.views[2])->geometry;
    const LayoutTransactionTarget away{.view = scene.views[2],
                                       .targetGeometry = RectI{1300, last.y, last.width - 40, last.height},
                                       .output = scene.other,
                                       .isInStrip = true};
    comp.scrollStrip({.output = scene.other}, 70, 0);
    QVERIFY(comp.beginLayoutTransaction(std::span(&away, 1)) != 0);
    QVERIFY(layouts.entryFor(away.view));
    QCOMPARE(placeOf(away.view).id, StripId{.output = scene.output});
    QCOMPARE(placeOf(away.view).left(), (std::array<std::int32_t, 2>{}));
    comp.layoutTransactions().cancelView(comp, away.view, /*getsTarget=*/false);

    // A window that comes into a strip that moves is at its own place until its client answers.
    QVERIFY(comp.setViewGeometry(away.view, last.translated(0, 20), /*interactive=*/false, /*forceConfigure=*/false,
                                 /*skipAnimation=*/true));
    comp.setStripPlace(away.view, {});
    LayoutTransactionTarget comes = away;
    comes.targetGeometry.x = last.x;
    comes.output = scene.output;
    comp.scrollStrip({.output = scene.output}, -40, 0);
    QVERIFY(comp.beginLayoutTransaction(std::span(&comes, 1)) != 0);
    QCOMPARE(placeOf(away.view).left(), (std::array<std::int32_t, 2>{}));
    comp.setOutputStripScrollState(
        scene.output,
        StripScrollState{.output = scene.output, .workAreaLogical = {}, .offsetLogicalPx = 90.0, .active = true});
    QCOMPARE(scene.drawnAt(away.view), std::optional(QPoint(last.x, last.y + 20)));
    comp.clearOutputStripScrollState(scene.output);
    comp.layoutTransactions().cancelView(comp, away.view, /*getsTarget=*/false);

    // The strip scrolls after the target. The target does not have that scroll, also when a new one replaces it.
    comp.setStripPlace(away.view, {.id = {.output = scene.output}});
    for (const bool isReplaced : {false, true}) {
        QVERIFY(comp.beginLayoutTransaction(std::span(&comes, 1)) != 0);
        comp.scrollStrip({.output = scene.output}, -40, 0);
        if (isReplaced) {
            LayoutTransactionTarget next = comes;
            next.targetGeometry.height -= 10;
            next.isInStrip = false;
            QVERIFY(comp.layoutTransactions().replaceTarget(comp, next, comp.currentMonotonicNs()));
        }
        QVERIFY(layouts.entryFor(away.view));
        comp.takeStripPlace(*layouts.entryFor(away.view));
        QCOMPARE(placeOf(away.view).id, StripId{.output = scene.output});
        QCOMPARE(placeOf(away.view).left(), (std::array<std::int32_t, 2>{-40, 0}));
        comp.layoutTransactions().cancelView(comp, away.view, /*getsTarget=*/false);
        // No layout waits, so the window is at its geometry.
        scene.advance(0);
        QCOMPARE(placeOf(away.view).id, StripId{.output = scene.output});
        QCOMPARE(placeOf(away.view).left(), (std::array<std::int32_t, 2>{}));
    }

    // A target in another strip has nothing of the scroll of the old one.
    QVERIFY(comp.beginLayoutTransaction(std::span(&away, 1)) != 0);
    comp.scrollStrip({.output = scene.output}, -40, 0);
    comp.takeStripPlace(*layouts.entryFor(away.view));
    QCOMPARE(placeOf(away.view).id, StripId{.output = scene.other});
    QCOMPARE(placeOf(away.view).left(), (std::array<std::int32_t, 2>{}));
    comp.layoutTransactions().cancelView(comp, away.view, /*getsTarget=*/false);
    comp.setStripPlace(away.view, {.id = {.output = scene.output}});

    // A window that the pointer moves is where the pointer has it.
    const ViewId dragged = scene.views[2];
    QCOMPARE(placeOf(dragged).id, StripId{.output = scene.output});
    const RectI frame = comp.viewFrameGeometry(dragged);
    comp.injectPointerMotionAbsolute(5000, frame.x + 100.0, frame.y + 100.0);
    comp.injectPointerFrame();
    QVERIFY(comp.beginInteractiveMove(dragged, 0x110));
    comp.injectPointerMotionAbsolute(5010, frame.x + 180.0, frame.y + 160.0);
    comp.injectPointerFrame();
    QVERIFY(!placeOf(dragged).id.output.isValid());
}

void TestTouchpadGestures::aWindowThatDoesNotWaitDepartsFromWhereItIsShown_data()
{
    QTest::addColumn<bool>("isLeaving");
    QTest::addColumn<bool>("isFloating");
    QTest::newRow("to another output") << true << false;
    QTest::newRow("as a float") << true << true;
    QTest::newRow("in its strip") << false << false;
}

/// The clients answered, and the strip still scrolls. A window that gets a new place starts its morph where it is
/// shown.
void TestTouchpadGestures::aWindowThatDoesNotWaitDepartsFromWhereItIsShown()
{
    QFETCH(const bool, isLeaving);
    QFETCH(const bool, isFloating);
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    QVERIFY(scene.scroll());
    scene.advance(60);
    QVERIFY(scene.answer());
    scene.advance(0);
    const ViewId view = scene.views[1];
    QVERIFY(!comp.layoutTransactions().entryFor(view));
    const double offset = scene.controller->motionRuntime()->stripOffset({.output = scene.output});
    QVERIFY(offset > 50.0 && offset < 550.0);
    const auto shift = static_cast<int>(std::lround(offset));
    const RectI old = comp.views().hot(view)->geometry;
    const std::optional<QPoint> before = scene.drawnAt(view);
    QCOMPARE(before, std::optional(QPoint(old.x + shift, old.y)));
    if (isFloating) {
        comp.views().hot(view)->floating = true;
        QVERIFY(comp.setViewGeometry(view, old.translated(0, 40)));
        QVERIFY(!comp.views().hot(view)->strip.id.output.isValid());
    } else if (isLeaving) {
        QVERIFY(comp.moveViewToOutput(view, scene.other));
    } else {
        // The strip moves the morph too, so its path has no offset.
        QVERIFY(comp.setViewGeometry(view, old.translated(0, 40)));
        QCOMPARE(comp.views().hot(view)->strip.id, StripId{.output = scene.output});
    }
    const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(view);
    QVERIFY(morph);
    QCOMPARE(QPoint(morph->fromRect.x + (isLeaving ? 0 : shift), morph->fromRect.y), *before);
}

/// The layout keeps a tile below the outputs when its place is out of view. Its distance from the place stays right
/// after a scroll that gives the tile no new geometry, and after something else moves the tile.
void TestTouchpadGestures::aTileOutOfViewKeepsItsDistanceFromItsPlace()
{
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    QVERIFY(scene.scroll());
    QVERIFY(scene.rest());
    const ViewId parked = scene.views.front();
    const auto distance = [&] {
        const std::vector<OverviewStripPlace> places = comp.stripPlacesOn(scene.output);
        const auto place = std::ranges::find(places, parked, &OverviewStripPlace::view);
        const RectI frame = comp.viewFrameGeometry(parked);
        return place == places.end() ? std::array<std::int32_t, 2>{}
                                     : std::array<std::int32_t, 2>{frame.x - place->x, frame.y - place->y};
    };
    QVERIFY(distance() != (std::array<std::int32_t, 2>{}));
    QCOMPARE(comp.views().hot(parked)->strip.parked, distance());
    // The distance belongs to the scroll that the geometry has, also while the clients did not answer.
    const std::array<std::int32_t, 2> before = distance();
    comp.focusView(scene.views[3]);
    QCoreApplication::processEvents();
    scene.advance(0);
    QVERIFY(comp.layoutTransactions().entryFor(parked));
    const StripPlace& waiting = comp.views().hot(parked)->strip;
    QVERIFY(distance() != before);
    QCOMPARE(waiting.parked,
             (std::array<std::int32_t, 2>{distance()[0] + waiting.left()[0], distance()[1] + waiting.left()[1]}));
    QVERIFY(scene.rest());
    QCOMPARE(comp.views().hot(parked)->strip.parked, distance());
    const RectI out = comp.views().hot(parked)->geometry;
    QVERIFY(comp.setViewGeometry(parked, out.translated(0, 10)));
    QCOMPARE(comp.views().hot(parked)->strip.parked, distance());
    LayoutTransactionTarget again{.view = parked,
                                  .targetGeometry = RectI{out.x, out.y, out.width - 20, out.height},
                                  .output = scene.output,
                                  .isInStrip = true};
    QVERIFY(comp.beginLayoutTransaction(std::span(&again, 1)) != 0);
    again.targetGeometry.y += 5;
    QVERIFY(comp.layoutTransactions().replaceTarget(comp, again, comp.currentMonotonicNs()));
    comp.takeStripPlace(*comp.layoutTransactions().entryFor(parked));
    QVERIFY(comp.setViewGeometry(parked, again.targetGeometry));
    QCOMPARE(comp.views().hot(parked)->strip.parked, distance());
    QVERIFY(scene.rest());

    // The layout of a workspace that did not show knew no place for the tile. The morph finds it.
    const RectI below = comp.views().hot(parked)->geometry;
    const std::array<std::int32_t, 2> away = distance();
    comp.setStripPlace(parked, {.id = {.output = scene.output}});
    QVERIFY(comp.setViewGeometry(parked, RectI{100, 100, below.width, below.height}));
    const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(parked);
    QVERIFY(morph);
    QCOMPARE(morph->fromRect, below.translated(-away[0], -away[1]));
}

void TestTouchpadGestures::aColumnComesIntoViewAfterAChangeOfItsStrip_data()
{
    QTest::addColumn<StripChange>("change");
    QTest::newRow("scrolls") << StripChange::Scrolls;
    QTest::newRow("a column is minimized") << StripChange::Minimized;
    QTest::newRow("a column is minimized in the same frame") << StripChange::MinimizedInTheSameFrame;
    QTest::newRow("a column is minimized in a part of the output") << StripChange::MinimizedInAPart;
    QTest::newRow("a column goes to another output") << StripChange::ToOutput;
    QTest::newRow("a column closes") << StripChange::Closes;
    QTest::newRow("the scale changes") << StripChange::Scale;
    QTest::newRow("the gap changes") << StripChange::Gap;
    QTest::newRow("a column closes while the workspace does not show") << StripChange::Hidden;
    QTest::newRow("a drag is cancelled") << StripChange::DragCancelled;
    QTest::newRow("a column is dropped") << StripChange::Dropped;
}

/// The last two columns show, the strip changes, and then the first column gets the focus. Its client does not answer.
void TestTouchpadGestures::aColumnComesIntoViewAfterAChangeOfItsStrip()
{
    QFETCH(const StripChange, change);
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start(0.5, /*isSplit=*/change == StripChange::MinimizedInAPart));
    Compositor& comp = scene.comp;
    const std::vector<ViewId> views = scene.views;
    QVERIFY(scene.rest());
    for (const std::size_t shown : {3u, 4u}) {
        comp.focusView(views[shown]);
        QVERIFY(scene.rest());
    }
    QCOMPARE(scene.wrongRecords(scene.output), QString());
    QVERIFY(comp.isOutOfView(comp.viewFrameGeometry(views[0])));
    QCOMPARE(comp.views().hot(views[0])->strip.id.part, change == StripChange::MinimizedInAPart ? 2u : 0u);
    const auto close = [&] {
        wl_surface_attach(scene.client.windows[1].surf, nullptr, 0, 0);
        wl_surface_commit(scene.client.windows[1].surf);
        pumpWayland(comp, scene.client.display);
    };
    switch (change) {
    case StripChange::Scrolls:
        comp.focusView(views[2]);
        break;
    case StripChange::Minimized:
    case StripChange::MinimizedInTheSameFrame:
    case StripChange::MinimizedInAPart:
        QVERIFY(comp.setViewMinimized(views[1], true));
        break;
    case StripChange::ToOutput:
        QVERIFY(comp.moveViewToOutput(views[1], scene.other));
        break;
    case StripChange::Closes:
        close();
        break;
    case StripChange::Scale:
        QVERIFY(comp.setOutputScale(scene.output, 1.5));
        // The engine applies the new size after the geometry debounce, while strip queries project it at once.
        QTRY_VERIFY((comp.layoutTransactions().entryFor(views[4])
                     && comp.layoutTransactions().entryFor(views[4])->targetGeometry.x < 600)
                    || comp.viewFrameGeometry(views[4]).x < 600);
        break;
    case StripChange::Gap:
        scene.controller->runtime()->settings()->setInnerGap(40);
        break;
    case StripChange::Hidden: {
        const WorkspaceId first = comp.activeWorkspace();
        const WorkspaceId second = comp.createWorkspace("second");
        QVERIFY(comp.setWorkspaceLayoutMode(second, WorkspaceLayoutMode::Scroll));
        QVERIFY(comp.activateWorkspace(second));
        QVERIFY(scene.rest());
        close();
        QVERIFY(scene.rest());
        // The engine gives a tile of a hidden workspace another frame.
        const RectI frame = comp.viewFrameGeometry(views[2]);
        PhosphorProtocol::TileRequestEntry request;
        request.windowId = scene.controller->canonicalIdForView(views[2]);
        request.screenId = scene.controller->screenIdForOutput(scene.output);
        request.x = frame.x;
        request.y = frame.y + 5;
        request.width = frame.width;
        request.height = frame.height;
        Q_EMIT scene.controller->runtime()->tilingService()->hiddenWindowsTileRequested({request});
        QVERIFY(scene.rest());
        QCOMPARE(comp.viewFrameGeometry(views[2]).y, frame.y + 5);
        QCOMPARE(comp.views().hot(views[2])->strip.id, StripId{.output = scene.output});
        QVERIFY(comp.activateWorkspace(first));
        scene.advance(0);
        // The layout of the hidden workspace has no distance, and the first frame needs it.
        QCOMPARE(scene.parkedAt(views[0]), comp.views().hot(views[0])->strip.parked);
        break;
    }
    case StripChange::DragCancelled:
    case StripChange::Dropped: {
        const RectI frame = comp.viewFrameGeometry(views[3]);
        comp.injectPointerMotionAbsolute(5000, frame.x + 100.0, frame.y + 20.0);
        comp.injectPointerFrame();
        QVERIFY(comp.beginInteractiveMove(views[3]));
        comp.injectPointerMotionAbsolute(5010, frame.x + 300.0, frame.y + 200.0);
        comp.injectPointerFrame();
        scene.advance(16);
        QVERIFY(!comp.views().hot(views[3])->strip.id.output.isValid());
        comp.endInteractiveGrab(/*cancelled=*/change == StripChange::DragCancelled);
        break;
    }
    }
    if (change != StripChange::MinimizedInTheSameFrame) {
        QVERIFY(scene.rest());
        QCOMPARE(scene.wrongRecords(scene.output), QString());
        QCOMPARE(scene.wrongRecords(scene.other), QString());
    }

    comp.focusView(views[0]);
    QCoreApplication::processEvents();
    scene.advance(0);
    QVERIFY(comp.layoutTransactions().entryFor(views[0]));
    QVERIFY(comp.activeStripScrollForOutput(scene.output));
    if (change == StripChange::Scale) {
        return; // The picture has pixels and not logical coordinates.
    }
    for (int i = 0; i < 12; ++i) {
        QCOMPARE(scene.wrongDraws(), QString());
        scene.advance(30);
    }
    QVERIFY(scene.drawnAt(views[0]));
    QVERIFY(scene.rest());
    QCOMPARE(scene.wrongRecords(scene.output), QString());
}

/// Two columns come into view and wait for their clients, and a column between them comes back.
void TestTouchpadGestures::aWaitingColumnInViewDoesNotJumpWithItsStrip()
{
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    QVERIFY(scene.rest());
    QVERIFY(comp.setViewMinimized(scene.views[1], true));
    for (const std::size_t shown : {3u, 4u}) {
        comp.focusView(scene.views[shown]);
        QVERIFY(scene.rest());
    }
    comp.focusView(scene.views[0]);
    QCoreApplication::processEvents();
    scene.advance(0);
    scene.advance(120);
    const ViewId view = scene.views[2];
    const std::optional<QPoint> before = scene.drawnAt(view);
    const auto placeInStrip = [&] {
        return scene.placeOf(view)->x() - scene.placeOf(scene.views[0])->x();
    };
    const int place = placeInStrip();
    QVERIFY(before && before->x() < 1200);
    QVERIFY(comp.layoutTransactions().entryFor(view));
    QVERIFY(comp.setViewMinimized(scene.views[1], false));
    QCoreApplication::processEvents();
    QVERIFY(placeInStrip() > place);
    QVERIFY(comp.layoutTransactions().entryFor(view));
    QCOMPARE(scene.drawnAt(view), before);
    QVERIFY(scene.rest());
    QCOMPARE(scene.wrongRecords(scene.output), QString());
}

void TestTouchpadGestures::aColumnInViewDoesNotJumpWhenItStartsToWait_data()
{
    QTest::addColumn<bool>("getsFocus");
    QTest::newRow("the strip scrolls on") << false;
    QTest::newRow("the last column gets the focus") << true;
}

/// The strip scrolls a column out of view that does not wait, and a column before it goes away.
void TestTouchpadGestures::aColumnInViewDoesNotJumpWhenItStartsToWait()
{
    QFETCH(const bool, getsFocus);
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start(1.0 / 3.0));
    Compositor& comp = scene.comp;
    QVERIFY(scene.rest());
    comp.focusView(scene.views[0]);
    QCoreApplication::processEvents();
    scene.advance(0);
    scene.advance(60);
    QVERIFY(scene.answer());
    scene.advance(0);
    const ViewId c = scene.views[2];
    const ViewId d = scene.views[3];
    const ViewId e = scene.views[4];
    const std::optional<QPoint> cBefore = scene.drawnAt(c);
    const std::optional<QPoint> dBefore = scene.drawnAt(d);
    QVERIFY(cBefore && dBefore);
    QVERIFY(!scene.drawnAt(e));
    QVERIFY(comp.isOutOfView(comp.viewFrameGeometry(d)));
    QVERIFY(comp.activeStripScrollForOutput(scene.output));
    QVERIFY(comp.setViewMinimized(scene.views[1], true));
    QCoreApplication::processEvents();
    QVERIFY(comp.layoutTransactions().entryFor(d));
    QCOMPARE(scene.drawnAt(c), cBefore);
    QCOMPARE(scene.drawnAt(d), dBefore);
    // The new place of the last column is where the picture still shows the column before it.
    QVERIFY(!scene.drawnAt(e));
    scene.advance(0);
    QCOMPARE(scene.drawnAt(d), dBefore);
    QVERIFY(!scene.drawnAt(e));
    if (getsFocus) {
        comp.focusView(e);
        QCoreApplication::processEvents();
        scene.advance(0);
        QVERIFY(comp.layoutTransactions().entryFor(e));
        const double offset = scene.controller->motionRuntime()->stripOffset({.output = scene.output});
        QCOMPARE(scene.drawnAt(d), dBefore);
        QCOMPARE(scene.drawnAt(e), *scene.placeOf(e) + QPoint(static_cast<int>(std::lround(offset)), 0));
    }
    QVERIFY(scene.rest());
    QCOMPARE(scene.wrongRecords(scene.output), QString());
    QCOMPARE(comp.views().hot(d)->geometry.x, getsFocus ? 406 : 802);
}

/// The tiles of an output that goes away float on the other one, and they are in no strip.
void TestTouchpadGestures::anOutputThatGoesAwayKeepsTheStrips()
{
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    QVERIFY(scene.rest());
    for (const std::size_t i : {1u, 2u, 3u}) {
        QVERIFY(comp.moveViewToOutput(scene.views[i], scene.other));
        QVERIFY(scene.rest());
    }
    QCOMPARE(comp.stripPlacesOn(scene.other).size(), std::size_t{3});
    QCOMPARE(scene.wrongRecords(scene.output), QString());
    QCOMPARE(scene.wrongRecords(scene.other), QString());
    QVERIFY(comp.removeOutput(scene.other));
    const std::vector<ViewId> moved(scene.views.begin() + 1, scene.views.begin() + 4);
    QTRY_VERIFY(std::ranges::all_of(moved, [&](ViewId view) {
        return comp.views().hot(view)->floating;
    }));
    QVERIFY(scene.rest());
    for (const ViewId view : moved) {
        QCOMPARE(comp.views().hot(view)->strip.id, StripId{});
    }
    QCOMPARE(comp.stripPlacesOn(scene.output).size(), std::size_t{2});
    QCOMPARE(scene.wrongRecords(scene.output), QString());
}

void TestTouchpadGestures::aResizeKeepsTheTilesInTheirStrip_data()
{
    QTest::addColumn<bool>("isCancelled");
    QTest::newRow("resized") << false;
    QTest::newRow("cancelled") << true;
}

/// The user makes the first column narrower, and then the strip scrolls. The clients do not answer the scroll.
void TestTouchpadGestures::aResizeKeepsTheTilesInTheirStrip()
{
    QFETCH(const bool, isCancelled);
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    QVERIFY(scene.rest());
    comp.focusView(scene.views[0]);
    QVERIFY(scene.rest());
    const RectI frame = comp.viewFrameGeometry(scene.views[0]);
    const std::int32_t second = comp.views().hot(scene.views[1])->geometry.x;
    const double edge = frame.x + frame.width - 4.0;
    comp.injectPointerMotionAbsolute(5000, edge, 300.0);
    comp.injectPointerFrame();
    QVERIFY(comp.beginInteractiveResize(scene.views[0], XDG_TOPLEVEL_RESIZE_EDGE_RIGHT));
    for (std::uint32_t i = 1; i < 6; ++i) {
        comp.injectPointerMotionAbsolute(5000 + i, edge - 20.0 * i, 300.0);
        comp.injectPointerFrame();
        (void)scene.answer();
        scene.advance(16);
        for (const ViewId view : scene.views) {
            QCOMPARE(comp.views().hot(view)->strip.id, StripId{.output = scene.output});
        }
    }
    // The clients keep their size, so the place of the next column tells the width of the first one.
    const std::int32_t next = comp.views().hot(scene.views[1])->geometry.x;
    QVERIFY(next < second);
    comp.endInteractiveGrab(isCancelled);
    QCoreApplication::processEvents();
    for (const ViewId view : scene.views) {
        QCOMPARE(comp.views().hot(view)->strip.id, StripId{.output = scene.output});
        if (const LayoutTransactionEntry* const entry = comp.layoutTransactions().entryFor(view)) {
            QCOMPARE(entry->strip, StripId{.output = scene.output});
        }
    }
    QVERIFY(scene.rest());
    QCOMPARE(comp.views().hot(scene.views[1])->geometry.x, isCancelled ? second : next);
    QCOMPARE(scene.wrongRecords(scene.output), QString());

    comp.focusView(scene.views[2]);
    QCoreApplication::processEvents();
    scene.advance(0);
    QVERIFY(comp.layoutTransactions().entryFor(scene.views[1]));
    for (int i = 0; i < 12; ++i) {
        QCOMPARE(scene.wrongDraws(), QString());
        scene.advance(30);
    }
}

void TestTouchpadGestures::aPictureOfTheDesktopHasAWaitingWindowAtItsPlace_data()
{
    QTest::addColumn<bool>("isPeek");
    QTest::newRow("workspace switch") << false;
    QTest::newRow("desktop peek") << true;
}

/// The strip scrolled, and its windows still wait for their clients. The pictures of a workspace switch and of the
/// desktop peek show the strip at rest.
void TestTouchpadGestures::aPictureOfTheDesktopHasAWaitingWindowAtItsPlace()
{
    QFETCH(const bool, isPeek);
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    QVERIFY(scene.rest());
    const WorkspaceId second = comp.createWorkspace("second");
    QVERIFY(scene.scroll());
    scene.advance(100);
    const std::array<ViewId, 2> waiting{scene.views[1], scene.views[2]}; // The second one was out of view.
    std::array<std::optional<QPoint>, 2> places;
    for (std::size_t i = 0; i < waiting.size(); ++i) {
        places[i] = scene.placeOf(waiting[i]);
        QVERIFY(places[i]);
        QVERIFY(*places[i]
                != QPoint(comp.views().hot(waiting[i])->geometry.x, comp.views().hot(waiting[i])->geometry.y));
    }
    if (isPeek) {
        comp.setDesktopPeek(true);
    } else {
        QVERIFY(comp.activateWorkspace(second));
        QCoreApplication::processEvents();
    }
    scene.advance(1);
    QVERIFY(isPeek ? comp.isDesktopPeekActive() : comp.isWorkspaceStreamActiveForOutput(scene.output));
    const auto build = isPeek ? &Compositor::buildDesktopPeekPlan : &Compositor::buildWorkspaceStreamPlan;
    for (std::size_t i = 0; i < waiting.size(); ++i) {
        QVERIFY(comp.layoutTransactions().entryFor(waiting[i]));
        QCOMPARE(scene.drawnIn(build, waiting[i]), places[i]);
    }
    // The stages of the pass know where its windows are.
    FrameArena arena;
    FramePlan plan(arena.resource());
    (comp.*build)(scene.output, arena, plan);
    QVERIFY(std::ranges::any_of(plan.offscreenPasses, [&](const OffscreenPassPlan& pass) {
        return std::ranges::contains(pass.stripShifts, waiting[0], &StripShift::view);
    }));
}

/// The user goes to another workspace and comes back, and the clients still did not answer the scroll of the strip.
void TestTouchpadGestures::aWaitingWindowKeepsItsPictureAfterASwitchBack()
{
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    QVERIFY(scene.rest());
    const WorkspaceId first = comp.activeWorkspace();
    const WorkspaceId second = comp.createWorkspace("second");
    QVERIFY(scene.scroll());
    scene.advance(100);
    const ViewId view = scene.views[1];
    for (const WorkspaceId shown : {second, first}) {
        QVERIFY(comp.activateWorkspace(shown));
        QCoreApplication::processEvents();
        scene.advance(1);
        QCOMPARE(comp.activeStripScrollForOutput(scene.output) != nullptr, shown == first);
    }
    for (int i = 0; i < 60; ++i) {
        scene.advance(16);
    }
    QVERIFY(!comp.isWorkspaceStreamActiveForOutput(scene.output));
    QVERIFY(comp.layoutTransactions().entryFor(view));
    const StripScrollState* const strip = comp.activeStripScroll({.output = scene.output});
    QVERIFY(strip);
    QCOMPARE(strip->workAreaLogical, comp.outputs().hot(scene.output)->workArea());
    QCOMPARE(scene.drawnAt(view), scene.placeOf(view));
    QCOMPARE(scene.wrongDraws(), QString());
    QVERIFY(scene.rest());
}

void TestTouchpadGestures::aFloatStaysInPlaceWhenItsStripClosesTheGap_data()
{
    QTest::addColumn<WhenFloats>("when");
    QTest::newRow("strip at rest") << WhenFloats::AtRest;
    QTest::newRow("strip scrolls") << WhenFloats::Scrolling;
    QTest::newRow("window waits") << WhenFloats::Waiting;
}

/// The last column floats, and its strip scrolls back over the gap. The layout has no target for the window, and the
/// window stays where it was shown until its client answers.
void TestTouchpadGestures::aFloatStaysInPlaceWhenItsStripClosesTheGap()
{
    QFETCH(const WhenFloats, when);
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start(/*columnWidth=*/1.0));
    Compositor& comp = scene.comp;
    const ViewId view = scene.views.back();
    const MotionRuntime& motion = *scene.controller->motionRuntime();
    const StripId strip{.output = scene.output};
    comp.focusView(view);
    QVERIFY(scene.rest());
    const RectI geometry = comp.views().hot(view)->geometry;
    std::optional<QPoint> before = QPoint(geometry.x, geometry.y);
    if (when != WhenFloats::AtRest) {
        comp.focusView(scene.views[3]);
        QCoreApplication::processEvents();
        scene.advance(60);
        comp.focusView(view);
        QCoreApplication::processEvents();
        scene.advance(0);
        for (int i = 0; when == WhenFloats::Waiting && i < 120; ++i) {
            scene.advance(16);
        }
        QVERIFY(comp.layoutTransactions().entryFor(view));
        QCOMPARE(motion.hasActiveStripAnimations(), when == WhenFloats::Scrolling);
        // The strip came back to where it was, so it has no picture once it stands still.
        QCOMPARE(comp.activeStripScroll(strip) != nullptr, when == WhenFloats::Scrolling);
        if (when == WhenFloats::Scrolling) {
            before = scene.drawnAt(view);
            QVERIFY(before != std::optional(QPoint(geometry.x, geometry.y)));
        }
    }
    QVERIFY(before);
    const double offset = motion.stripOffset(strip);
    QVERIFY(comp.setViewFloating(view, true));
    QCoreApplication::processEvents();
    QVERIFY(std::abs(motion.stripOffset(strip) - offset) > 100.0);
    QVERIFY(comp.layoutTransactions().entryFor(view));
    scene.advance(0);
    QCOMPARE(scene.drawnAt(view), before);
    QVERIFY(scene.rest());
    QVERIFY(!comp.views().hot(view)->strip.id.output.isValid());
}

/// A window floats at the place of its tile, and no layout waits for it. A later scroll does not move it.
void TestTouchpadGestures::aFloatInThePlaceOfItsTileLeavesTheStrip()
{
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    const ViewId view = scene.views[1];
    comp.focusView(scene.views.front());
    QVERIFY(scene.rest());
    comp.focusView(view);
    QVERIFY(scene.rest());
    const RectI tile = comp.views().hot(view)->geometry;
    auto& store = scene.controller->runtime()->windowTracker()->service()->placementStore();
    auto record = store.peekExact(scene.controller->canonicalIdForView(view));
    QVERIFY(record);
    record->freeGeometryByScreen.insert(scene.controller->screenIdForOutput(scene.output),
                                        QRect(tile.x, tile.y, tile.width, tile.height));
    QVERIFY(store.record(*record));
    QCOMPARE(comp.views().hot(view)->strip.id, StripId{.output = scene.output});
    QVERIFY(comp.setViewFloating(view, true));
    QCoreApplication::processEvents();
    QVERIFY(!comp.layoutTransactions().entryFor(view));
    QVERIFY(scene.rest());
    QCOMPARE(comp.views().hot(view)->geometry, tile);
    QVERIFY(!comp.views().hot(view)->strip.id.output.isValid());

    const LayoutTransactionTarget target{.view = view,
                                         .targetGeometry = RectI{tile.x, tile.y, tile.width - 40, tile.height},
                                         .output = scene.output};
    QVERIFY(comp.beginLayoutTransaction(std::span(&target, 1)) != 0);
    QVERIFY(comp.layoutTransactions().entryFor(view));
    comp.scrollStrip({.output = scene.output}, -100, 0);
    comp.setOutputStripScrollState(
        scene.output,
        StripScrollState{.output = scene.output, .workAreaLogical = {}, .offsetLogicalPx = 90.0, .active = true});
    QCOMPARE(scene.drawnAt(view), std::optional(QPoint(tile.x, tile.y)));
    comp.clearOutputStripScrollState(scene.output);
}

void TestTouchpadGestures::aWindowThatLeavesBeforeTheNextFrameDepartsFromItsPlace_data()
{
    QTest::addColumn<bool>("isMoving");
    QTest::newRow("strip at rest") << false;
    QTest::newRow("strip moves") << true;
}

/// The layout scrolls the strip, and a window leaves it before the picture of the strip has a new frame.
void TestTouchpadGestures::aWindowThatLeavesBeforeTheNextFrameDepartsFromItsPlace()
{
    QFETCH(const bool, isMoving);
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start(/*columnWidth=*/1.0));
    Compositor& comp = scene.comp;
    const ViewId view = scene.views.back();
    comp.focusView(view);
    QVERIFY(scene.rest());
    const RectI geometry = comp.views().hot(view)->geometry;
    std::optional<QPoint> before = QPoint(geometry.x, geometry.y);
    comp.focusView(scene.views[3]);
    QCoreApplication::processEvents();
    if (isMoving) {
        scene.advance(20);
        before = scene.drawnAt(view);
        QVERIFY(before && before->x() > geometry.x);
        comp.focusView(scene.views[2]);
        QCoreApplication::processEvents();
    }
    QVERIFY(comp.layoutTransactions().entryFor(view));
    QVERIFY(comp.moveViewToOutput(view, scene.other));
    const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(view);
    QVERIFY(morph);
    QCOMPARE(std::optional(QPoint(morph->fromRect.x, morph->fromRect.y)), before);
}

/// A window of a workspace that does not show waits for its client, and the strip of the workspace that shows scrolls.
void TestTouchpadGestures::aScrollMovesOnlyTheWindowsOfItsWorkspace()
{
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    const ViewId hidden = scene.views[1];
    comp.focusView(hidden);
    QVERIFY(scene.rest());
    const RectI geometry = comp.views().hot(hidden)->geometry;
    const WorkspaceId second = comp.createWorkspace("second");
    QVERIFY(comp.setWorkspaceLayoutMode(second, WorkspaceLayoutMode::Scroll));
    QVERIFY(comp.activateWorkspace(second));
    std::vector<ViewId> shown;
    for (const char* const app : {"f", "g", "h"}) {
        QVERIFY(connectAndMapWindow(comp, scene.client, app, 300, 300));
        shown.push_back(comp.stackingOrder().back());
    }
    comp.focusView(shown.front());
    QVERIFY(scene.rest());
    const LayoutTransactionTarget target{.view = hidden,
                                         .targetGeometry = RectI{geometry.x, geometry.y, 400, geometry.height},
                                         .output = scene.output,
                                         .isInStrip = true};
    QVERIFY(comp.beginLayoutTransaction(std::span(&target, 1)) != 0);
    comp.focusView(shown.back());
    QCoreApplication::processEvents();
    scene.advance(0);
    QVERIFY(comp.activeStripScrollForOutput(scene.output));
    QVERIFY(comp.layoutTransactions().entryFor(hidden));
    QCOMPARE(comp.views().hot(hidden)->strip.id, StripId{.output = scene.output});
    QCOMPARE(comp.views().hot(hidden)->strip.left(), (std::array<std::int32_t, 2>{}));
    // The offset of the strip that shows does not count for the morph either.
    QVERIFY(scene.controller->motionRuntime()->stripOffset({.output = scene.output}) != 0.0);
    comp.startGeometryMorph(hidden, geometry.translated(0, 50), geometry);
    const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(hidden);
    QVERIFY(morph);
    const RectI from = morph->fromRect;
    comp.setStripPlace(hidden, {});
    QCOMPARE(morph->fromRect, from);
}

/// The X server gives an X11 window its target at once, and the window of another client still waits.
void TestTouchpadGestures::anX11WindowTakesItsTargetBeforeTheOthers()
{
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    comp.focusView(scene.views[1]);
    QVERIFY(scene.rest());
    const ViewId view = scene.openX11();
    QVERIFY(view.isValid());
    QVERIFY(scene.rest());
    comp.focusView(scene.views[1]);
    QVERIFY(scene.rest());
    comp.focusView(scene.views[2]);
    QCoreApplication::processEvents();
    scene.advance(0);
    scene.advance(60);
    const LayoutTransactionEntry* const entry = comp.layoutTransactions().entryFor(view);
    QVERIFY(entry);
    const RectI old = comp.views().hot(view)->geometry;
    const RectI target = entry->targetGeometry;
    QVERIFY(target.x != old.x);
    const std::optional<QPoint> before = scene.drawnAt(view);
    QVERIFY(before);
    // A size of its own changes no place.
    const RectI smaller{old.x, old.y, old.width - 30, old.height - 30};
    comp.updateXwaylandViewGeometryFromClient(view, smaller);
    QCOMPARE(scene.drawnAt(view), before);
    comp.updateXwaylandViewGeometryFromClient(view, target);
    QVERIFY(comp.layoutTransactions().entryFor(view));
    QCOMPARE(scene.drawnAt(view), before);
    comp.updateXwaylandViewGeometryFromClient(view, target);
    QCOMPARE(scene.drawnAt(view), before);
    // The client chooses a place on the output, and the window is there until the layout is complete.
    comp.updateXwaylandViewGeometryFromClient(view, RectI{220, 130, 300, 300});
    QVERIFY(comp.layoutTransactions().entryFor(view));
    QCOMPARE(scene.drawnAt(view), std::optional(QPoint(220, 130)));
    QVERIFY(scene.rest());
    QCOMPARE(comp.views().hot(view)->geometry, target);
    QCOMPARE(comp.views().hot(view)->strip.id, StripId{.output = scene.output});
}

void TestTouchpadGestures::aLockEndsTheScrollOfAStrip_data()
{
    QTest::addColumn<LockedIn>("in");
    QTest::newRow("a scroll") << LockedIn::Scroll;
    QTest::newRow("a pan that the touchpad holds") << LockedIn::HeldPan;
    QTest::newRow("a window that waits") << LockedIn::Wait;
}

/// The first frame after the lock shows the lock screen on each output, and no scroll goes on after the unlock.
void TestTouchpadGestures::aLockEndsTheScrollOfAStrip()
{
    QFETCH(const LockedIn, in);
    StripScene scene;
    if (!scene.gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    QVERIFY(scene.start());
    Compositor& comp = scene.comp;
    MotionRuntime& motion = *scene.controller->motionRuntime();
    const StripId strip{.output = scene.output};
    const ViewId view = scene.views[1];
    comp.setBackgroundColor({0.0f, 1.0f, 0.0f, 1.0f});
    if (in == LockedIn::HeldPan) {
        namespace TG = PhosphorEngine::TouchpadGestures;
        auto* const settings = scene.controller->runtime()->settings();
        settings->setGesturesEnabled(true);
        settings->setGesturesAxisLockDeadzone(12.0);
        settings->setGesturesBindings(
            TG::bindingsToVariantList({{TG::PlacementMode::Scroll, TG::GestureType::Swipe, 3,
                                        TG::GestureDirection::AlongAxis, TG::GestureAction::ScrollPanStrip}}));
        QVERIFY(scene.rest());
        comp.injectPointerSwipeBegin(1000, 3);
        comp.injectPointerSwipeUpdate(1016, -60.0, 0.0);
        comp.injectPointerSwipeUpdate(1032, -140.0, 0.0);
        QVERIFY(motion.isStripInteractivePanning(strip));
        scene.advance(0);
    } else {
        QVERIFY(scene.scroll());
        scene.advance(60);
        for (int i = 0; in == LockedIn::Wait && i < 120; ++i) {
            scene.advance(16);
        }
        QCOMPARE(motion.hasActiveStripAnimations(), in == LockedIn::Scroll);
    }
    QVERIFY(comp.activeStripScroll(strip));
    // A strip that the motion runtime does not know.
    StripScrollState otherStrip;
    otherStrip.active = true;
    comp.setOutputStripScrollState(scene.other, otherStrip);

    const auto presented = [&](std::uint32_t timeMs) {
        const std::uint64_t before = scene.renderer.stats().outputsPresented;
        (void)scene.renderer.renderFrame(comp, timeMs, /*forceRenderAll=*/false);
        return scene.renderer.stats().outputsPresented - before;
    };
    const auto isLockScreen = [&](OutputId output) {
        QImage picture;
        return scene.renderer.captureOutput(comp, output, picture) && picture.pixelColor(600, 790) == QColor(Qt::black);
    };
    QVERIFY(presented(2000) > 0);
    QVERIFY(!isLockScreen(scene.output));
    comp.setSessionLocked(true);
    QVERIFY(!motion.hasActiveStripAnimations());
    QVERIFY(!motion.isStripInteractivePanning(strip));
    QCOMPARE(motion.stripOffset(strip), 0.0);
    QCOMPARE(presented(2016), std::uint64_t{2});
    QVERIFY(isLockScreen(scene.output));
    QVERIFY(isLockScreen(scene.other));
    comp.injectPointerSwipeUpdate(2020, -80.0, 0.0);
    QCOMPARE(motion.stripOffset(strip), 0.0);

    // A layout can also scroll the strip while the session is locked.
    QVERIFY(motion.applyStripBatchDelta(strip, 200.0, false, RectI{0, 0, 1200, 800}));
    scene.advance(16);
    QVERIFY(motion.hasActiveStripAnimations());
    QVERIFY(!comp.activeStripScroll(strip));
    QVERIFY(!comp.activeStripScrollForOutput(scene.output));
    comp.damageAllOutputs();
    QCOMPARE(presented(2032), std::uint64_t{2});
    for (int i = 0; i < 120; ++i) {
        scene.advance(16);
    }
    QVERIFY(!motion.hasActiveStripAnimations());

    comp.setSessionLocked(false);
    scene.advance(0);
    QCOMPARE(motion.stripOffset(strip), 0.0);
    QVERIFY(!comp.activeStripScrollForOutput(scene.other));
    const bool isWaiting = comp.layoutTransactions().entryFor(view) != nullptr;
    QCOMPARE(comp.activeStripScroll(strip) != nullptr, isStripWaiting(comp, strip));
    if (isWaiting && comp.activeStripScroll(strip)) {
        const RectI geometry = comp.views().hot(view)->geometry;
        QCOMPARE(scene.drawnAt(view),
                 std::optional(QPoint(geometry.x + comp.views().hot(view)->strip.left()[0], geometry.y)));
    }
    QVERIFY(presented(6000) > 0);
    QVERIFY(!isLockScreen(scene.output));
    QVERIFY(scene.rest());
}

void TestTouchpadGestures::scrollingContinuousPanAndAutotileDispatch()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    QVERIFY(outId.isValid());
    comp.setClockOverrideNs(1'000'000'000ULL);

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/false)) {
        QSKIP("Vulkan device unavailable in test environment");
    }
    auto gpuGuard = qScopeGuard([&gpu]() {
        gpu.shutdown();
    });

    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.onOutputAdded(outId, 1200, 800);
    renderer.attachCompositor(comp);
    auto rendererGuard = qScopeGuard([&renderer, &comp]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
    });

    struct RecordedAction
    {
        QString screenId;
        int mode = 0;
        int action = 0;
        int direction = 0;
    };
    std::vector<RecordedAction> actions;

    PlacementControllerOptions opts;
    opts.enableInProcessOverlays = false;
    opts.enableEffectsRuntime = true;
    opts.discoverSystemEffectPacks = false;
    opts.gpuDevice = &gpu;
    opts.renderer = &renderer;
    PlacementController controller(&comp, opts);
    QVERIFY(controller.start());
    auto controllerGuard = qScopeGuard([&controller]() {
        controller.stop();
    });
    QVERIFY(controller.motionRuntime() != nullptr);

    auto* rt = controller.runtime();
    QVERIFY(rt != nullptr);
    rt->controlService()->setGestureActionHandler(
        [&actions](const QString& screenId, int mode, int action, int direction) {
            actions.push_back(RecordedAction{screenId, mode, action, direction});
        });

    namespace TG = PhosphorEngine::TouchpadGestures;
    QVector<TG::GestureBinding> bindings;
    bindings.push_back({TG::PlacementMode::Scroll, TG::GestureType::Swipe, 3, TG::GestureDirection::AlongAxis,
                        TG::GestureAction::ScrollPanStrip});
    bindings.push_back({TG::PlacementMode::Autotile, TG::GestureType::Swipe, 3, TG::GestureDirection::Left,
                        TG::GestureAction::TileFocusDirection});
    bindings.push_back({TG::PlacementMode::Autotile, TG::GestureType::Swipe, 3, TG::GestureDirection::Right,
                        TG::GestureAction::TileFocusDirection});

    auto* settings = rt->settings();
    settings->setAnimationsEnabled(true);
    settings->setGesturesEnabled(true);
    settings->setGesturesNaturalScroll(false);
    settings->setGesturesAxisLockDeadzone(12.0);
    settings->setGesturesSwipeThreshold(60.0);
    settings->setGesturesPanSensitivity(1.0);
    settings->setGesturesBindings(TG::bindingsToVariantList(bindings));
    settings->setScrollingEnabled(true);
    settings->setScrollingDefaultColumnWidthKind(0);
    settings->setScrollingDefaultColumnWidthValue(0.5);
    rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(), QStringLiteral("scrolling:"));
    QCoreApplication::processEvents();

    auto* scrollEngine = qobject_cast<PhosphorEngine::ScrollEngineBase*>(rt->scrollEngine());
    QVERIFY(scrollEngine != nullptr);
    QTRY_VERIFY(scrollEngine->isActiveOnScreen(QStringLiteral("OUT-1")));
    QTRY_VERIFY(controller.tilingHandler()->isScrollingScreen(QStringLiteral("OUT-1")));

    // Map 3 windows (each 50% width = 600 px) so the strip overflows the 1200 px viewport.
    GestureClientState c;
    QVERIFY(connectAndMapWindow(comp, c, "scroll.a", 600, 800));
    QVERIFY(connectAndMapWindow(comp, c, "scroll.b", 600, 800));
    QVERIFY(connectAndMapWindow(comp, c, "scroll.c", 600, 800));

    // Settle any initial column-opening scroll spring so the strip starts at rest (offset 0).
    std::uint64_t simNs = 1'000'000'000ULL;
    for (int i = 0; i < 120; ++i) {
        simNs += 16'000'000ULL;
        comp.setClockOverrideNs(simNs);
        (void)comp.advanceEffects(simNs);
    }
    QCOMPARE(controller.motionRuntime()->stripOffset({outId}), 0.0);

    const auto readViewOffsetPx = [&rt]() -> int {
        const QJsonObject obj =
            QJsonDocument::fromJson(rt->scrollingService()->stripModelJson(QStringLiteral("OUT-1")).toUtf8()).object();
        return obj.value(QLatin1String("viewOffsetPx")).toInt(-1);
    };

    QVector<int> observedViewDeltas;
    QObject::connect(rt->tilingService(), &PhosphorEngineRuntime::TilingService::windowsTileRequested, this,
                     [&observedViewDeltas](const PhosphorProtocol::TileRequestList& requests) {
                         for (const auto& req : requests) {
                             if (!req.floating && req.viewDelta != 0) {
                                 observedViewDeltas.push_back(req.viewDelta);
                                 break;
                             }
                         }
                     });

    comp.injectPointerMotionAbsolute(10, 200.0, 200.0);
    comp.injectPointerFrame();
    pumpWayland(comp, c.display);

    const int offsetBeforeCancel = readViewOffsetPx();
    QVERIFY2(offsetBeforeCancel > 0,
             qPrintable(QStringLiteral("Expected rightmost strip offset > 0, got %1").arg(offsetBeforeCancel)));
    observedViewDeltas.clear();

    // 1. 3-finger horizontal swipe in Scrolling mode drives 1:1 MotionRuntime interactive pan.
    comp.injectPointerSwipeBegin(100, 3);
    comp.injectPointerSwipeUpdate(116, -40.0, 0.0);
    QVERIFY(controller.motionRuntime()->isStripInteractivePanning({outId}));
    QVERIFY(controller.motionRuntime()->stripOffset({outId}) > 10.0);

    // 2. Cancelling the scrolling pan rolls back via cancelStripInteractivePan without committing a column advance.
    comp.injectPointerSwipeEnd(132, true);
    QVERIFY(!controller.motionRuntime()->isStripInteractivePanning({outId}));
    QCoreApplication::processEvents();
    QCOMPARE(readViewOffsetPx(), offsetBeforeCancel);
    QVERIFY(observedViewDeltas.isEmpty());
    for (int i = 0; i < 120; ++i) {
        simNs += 16'000'000ULL;
        comp.setClockOverrideNs(simNs);
        (void)comp.advanceEffects(simNs);
    }
    QCOMPARE(controller.motionRuntime()->stripOffset({outId}), 0.0);
    QVERIFY(comp.activeStripScrollForOutput(outId) == nullptr);

    // 3. Committed negative 3-finger horizontal pan from the rightmost column triggers commitScrollPan,
    // windowsTileRequested viewDelta, and a continuous zero-jump handoff in MotionRuntime.
    observedViewDeltas.clear();
    comp.injectPointerSwipeBegin(200, 3);
    comp.injectPointerSwipeUpdate(216, -120.0, 0.0);
    comp.injectPointerSwipeUpdate(232, -220.0, 0.0);
    QVERIFY(controller.motionRuntime()->isStripInteractivePanning({outId}));
    const double preEndPanOffset = controller.motionRuntime()->stripOffset({outId});
    QVERIFY(preEndPanOffset > 300.0);

    comp.injectPointerSwipeEnd(248, false);
    QVERIFY(!controller.motionRuntime()->isStripInteractivePanning({outId}));
    pumpWayland(comp, c.display);

    const int offsetAfterCommit = readViewOffsetPx();
    QVERIFY2(offsetAfterCommit < offsetBeforeCancel,
             qPrintable(QStringLiteral("Expected strip to scroll left from %1, got %2")
                            .arg(offsetBeforeCancel)
                            .arg(offsetAfterCommit)));
    QVERIFY(!observedViewDeltas.isEmpty());
    const int committedDelta = observedViewDeltas.last();
    QCOMPARE(committedDelta, offsetAfterCommit - offsetBeforeCancel);
    // Continuous handoff: immediately after commit, strip offset equals preEndPanOffset + committedDelta.
    const double postCommitOffset = controller.motionRuntime()->stripOffset({outId});
    QVERIFY2(std::abs(postCommitOffset - (preEndPanOffset + static_cast<double>(committedDelta))) < 5.0,
             qPrintable(QStringLiteral("Expected continuous handoff ~%1, got %2")
                            .arg(preEndPanOffset + static_cast<double>(committedDelta))
                            .arg(postCommitOffset)));
    for (int i = 0; i < 120; ++i) {
        simNs += 16'000'000ULL;
        comp.setClockOverrideNs(simNs);
        (void)comp.advanceEffects(simNs);
    }
    QCOMPARE(controller.motionRuntime()->stripOffset({outId}), 0.0);

    // 4. Switch to Autotile mode and verify 3-finger horizontal swipe dispatches TileFocusDirection.
    settings->setAutotileEnabled(true);
    rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(), QStringLiteral("autotile:bsp"));
    QCoreApplication::processEvents();
    QTRY_VERIFY(controller.tilingHandler()->isManagedScreen(QStringLiteral("OUT-1")));
    QTRY_VERIFY(!controller.tilingHandler()->isScrollingScreen(QStringLiteral("OUT-1")));

    actions.clear();
    comp.injectPointerSwipeBegin(300, 3);
    comp.injectPointerSwipeUpdate(316, 90.0, 0.0);
    comp.injectPointerSwipeEnd(332, false);
    pumpWayland(comp, c.display);
    QCOMPARE(actions.size(), std::size_t{1});
    QCOMPARE(actions[0].mode, static_cast<int>(TG::PlacementMode::Autotile));
    QCOMPARE(actions[0].action, static_cast<int>(TG::GestureAction::TileFocusDirection));
    QCOMPARE(actions[0].direction, static_cast<int>(TG::GestureDirection::Right));
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestTouchpadGestures tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_touchpad_gestures.moc"
