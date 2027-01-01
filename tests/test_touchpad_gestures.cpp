// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <placement/PlacementController.h>

#include <PhosphorEngine/ScrollEngineBase.h>
#include <PhosphorEngine/TouchpadGestures.h>
#include <PhosphorEngineRuntime/ControlService.h>
#include <PhosphorEngineRuntime/ScrollingService.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/TilingService.h>
#include <PhosphorIdentity/VirtualScreenId.h>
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

} // namespace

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
    QTest::newRow("horizontal") << false;
    QTest::newRow("vertical") << true;
}

/// A scroll that starts in the middle of a morph shows each window where it was, also when the layout puts its column
/// out of view or brings it back. At the end, each window is at its place.
void TestTouchpadGestures::aMorphMovesWithTheStripOfItsWindow()
{
    QFETCH(const bool, isVertical);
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
        const int offset = static_cast<int>(std::lround(controller.motionRuntime()->stripOffset({.output = output})));
        const QPoint moved = isVertical ? QPoint(0, offset) : QPoint(offset, 0);
        for (const OverviewStripPlace& place : placesOf()) {
            const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(place.view);
            const RectI rect = morph ? morph->interpolatedRect() : comp.views().hot(place.view)->geometry;
            const RectI frame = comp.viewFrameGeometry(place.view);
            const QPoint parked = isParked(place.view) ? QPoint(frame.x - place.x, frame.y - place.y) : QPoint();
            at.push_back(QPoint(rect.x, rect.y) - parked + moved);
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
            comp.startGeometryMorph(view, geometry.translated(0, -60), geometry, LayoutCrossfadeKind::LayoutSwitch);
            QVERIFY(comp.activeLayoutCrossfadeForView(view));
            wasParked.push_back(isParked(view));
        }
        advance(300);
        for (const ViewId view : views) {
            const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(view);
            QVERIFY(morph && !morph->gliding);
            QCOMPARE(morph->toRect, comp.views().hot(view)->geometry);
        }
        const std::vector<QPoint> before = shown();
        // The strip of another part does not move them.
        comp.scrollMorphs({.output = output, .part = 7}, 50, 50);
        comp.focusView(toFirst ? views.front() : views.back());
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
        // The user goes back before the strip moved.
        comp.focusView(toFirst ? views.back() : views.front());
        QVERIFY(settle());
        QCOMPARE(controller.motionRuntime()->stripOffset({.output = output}), 0.0);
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
                                         .targetGeometry = RectI{old.x - 50, old.y, old.width - 40, old.height}};
    comp.scrollMorphs({.output = output}, -50, 0);
    QVERIFY(comp.beginLayoutTransaction(std::span(&target, 1)) != 0);
    QVERIFY(comp.layoutTransactions().entryFor(visible->view));
    advance(0);
    QCOMPARE(comp.activeLayoutCrossfadeForView(visible->view)->fromRect, old.translated(0, -60));
    QVERIFY(settle());
    advance(0);
    QCOMPARE(comp.activeLayoutCrossfadeForView(visible->view)->fromRect, old.translated(-50, -60));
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
