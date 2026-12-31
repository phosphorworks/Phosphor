// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <core/Input.h>
#include <ipc/BindsIpcTarget.h>

#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QVariantList>
#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <string>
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
            const QString config = base + QStringLiteral("/config");
            QDir().mkpath(runtime);
            QDir().mkpath(config);
            ::chmod(runtime.toUtf8().constData(), 0700);
            setVar("XDG_RUNTIME_DIR", runtime.toUtf8());
            setVar("XDG_CONFIG_HOME", config.toUtf8());
            unsetVar("XKB_DEFAULT_RULES");
            unsetVar("XKB_DEFAULT_MODEL");
            unsetVar("XKB_DEFAULT_LAYOUT");
            unsetVar("XKB_DEFAULT_VARIANT");
            unsetVar("XKB_DEFAULT_OPTIONS");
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

struct TriggerClientState
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;
    xdg_wm_base* xdgWmBase = nullptr;
    zwp_pointer_gestures_v1* pointerGestures = nullptr;
    zwp_pointer_gesture_swipe_v1* swipe = nullptr;
    zwp_pointer_gesture_pinch_v1* pinch = nullptr;
    zwp_keyboard_shortcuts_inhibit_manager_v1* inhibitMgr = nullptr;
    zwp_keyboard_shortcuts_inhibitor_v1* inhibitor = nullptr;

    wl_surface* surf = nullptr;
    xdg_surface* xSurf = nullptr;
    xdg_toplevel* xTop = nullptr;
    wl_buffer* shmBuf = nullptr;

    int swipeBegins = 0;
    int swipeUpdates = 0;
    int swipeEnds = 0;
    int swipeCancelled = 0;

    int pinchBegins = 0;
    int pinchUpdates = 0;
    int pinchEnds = 0;
    int pinchCancelled = 0;

    int inhibitorActiveCount = 0;
    int inhibitorInactiveCount = 0;

    std::vector<std::pair<std::uint32_t, bool>> keyEvents;

    void resetCounts() noexcept
    {
        swipeBegins = 0;
        swipeUpdates = 0;
        swipeEnds = 0;
        swipeCancelled = 0;
        pinchBegins = 0;
        pinchUpdates = 0;
        pinchEnds = 0;
        pinchCancelled = 0;
        keyEvents.clear();
    }

    ~TriggerClientState()
    {
        if (inhibitor) {
            zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhibitor);
        }
        if (xTop) {
            xdg_toplevel_destroy(xTop);
        }
        if (xSurf) {
            xdg_surface_destroy(xSurf);
        }
        if (surf) {
            wl_surface_destroy(surf);
        }
        if (shmBuf) {
            wl_buffer_destroy(shmBuf);
        }
        if (pinch) {
            zwp_pointer_gesture_pinch_v1_destroy(pinch);
        }
        if (swipe) {
            zwp_pointer_gesture_swipe_v1_destroy(swipe);
        }
        if (keyboard) {
            wl_keyboard_destroy(keyboard);
        }
        if (pointer) {
            wl_pointer_destroy(pointer);
        }
        if (pointerGestures) {
            zwp_pointer_gestures_v1_release(pointerGestures);
        }
        if (inhibitMgr) {
            zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(inhibitMgr);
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

void handleRegGlobal(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver)
{
    auto* c = static_cast<TriggerClientState*>(data);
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
    } else if (std::strcmp(iface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0) {
        c->inhibitMgr = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1*>(
            wl_registry_bind(reg, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1));
    }
}

void handleRegRemove(void*, wl_registry*, uint32_t)
{
}

const wl_registry_listener kRegListener = {
    .global = handleRegGlobal,
    .global_remove = handleRegRemove,
};

const xdg_wm_base_listener kWmBaseListener = {
    .ping =
        [](void*, xdg_wm_base* base, uint32_t serial) {
            xdg_wm_base_pong(base, serial);
        },
};

const xdg_surface_listener kXdgSurfListener = {
    .configure =
        [](void*, xdg_surface* xs, uint32_t serial) {
            xdg_surface_ack_configure(xs, serial);
        },
};

const xdg_toplevel_listener kXdgTopListener = {
    .configure = [](void*, xdg_toplevel*, int32_t, int32_t, wl_array*) { },
    .close = [](void*, xdg_toplevel*) { },
    .configure_bounds = nullptr,
    .wm_capabilities = nullptr,
};

const zwp_pointer_gesture_swipe_v1_listener kSwipeListener = {
    .begin =
        [](void* data, zwp_pointer_gesture_swipe_v1*, uint32_t, uint32_t, wl_surface*, uint32_t) {
            static_cast<TriggerClientState*>(data)->swipeBegins++;
        },
    .update =
        [](void* data, zwp_pointer_gesture_swipe_v1*, uint32_t, wl_fixed_t, wl_fixed_t) {
            static_cast<TriggerClientState*>(data)->swipeUpdates++;
        },
    .end =
        [](void* data, zwp_pointer_gesture_swipe_v1*, uint32_t, uint32_t, int32_t cancelled) {
            auto* c = static_cast<TriggerClientState*>(data);
            c->swipeEnds++;
            if (cancelled != 0) {
                c->swipeCancelled++;
            }
        },
};

const zwp_pointer_gesture_pinch_v1_listener kPinchListener = {
    .begin =
        [](void* data, zwp_pointer_gesture_pinch_v1*, uint32_t, uint32_t, wl_surface*, uint32_t) {
            static_cast<TriggerClientState*>(data)->pinchBegins++;
        },
    .update =
        [](void* data, zwp_pointer_gesture_pinch_v1*, uint32_t, wl_fixed_t, wl_fixed_t, wl_fixed_t, wl_fixed_t) {
            static_cast<TriggerClientState*>(data)->pinchUpdates++;
        },
    .end =
        [](void* data, zwp_pointer_gesture_pinch_v1*, uint32_t, uint32_t, int32_t cancelled) {
            auto* c = static_cast<TriggerClientState*>(data);
            c->pinchEnds++;
            if (cancelled != 0) {
                c->pinchCancelled++;
            }
        },
};

const zwp_keyboard_shortcuts_inhibitor_v1_listener kInhibitorListener = {
    .active =
        [](void* data, zwp_keyboard_shortcuts_inhibitor_v1*) {
            static_cast<TriggerClientState*>(data)->inhibitorActiveCount++;
        },
    .inactive =
        [](void* data, zwp_keyboard_shortcuts_inhibitor_v1*) {
            static_cast<TriggerClientState*>(data)->inhibitorInactiveCount++;
        },
};

const wl_keyboard_listener kKeyboardListener = {
    .keymap =
        [](void*, wl_keyboard*, uint32_t, int32_t fd, uint32_t) {
            if (fd >= 0) {
                ::close(fd);
            }
        },
    .enter = [](void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) { },
    .leave = [](void*, wl_keyboard*, uint32_t, wl_surface*) { },
    .key =
        [](void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
            static_cast<TriggerClientState*>(data)->keyEvents.emplace_back(key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
        },
    .modifiers = [](void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { },
    .repeat_info = [](void*, wl_keyboard*, int32_t, int32_t) { },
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
    }
}

wl_buffer* createShmBuffer(wl_shm* shm, int w, int h)
{
    const int stride = w * 4;
    const int size = stride * h;
    const int fd = ::memfd_create("phosphor-input-trigger-test", MFD_CLOEXEC);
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

bool connectAndMapWindow(Compositor& comp, TriggerClientState& c, int w, int h)
{
    c.display = wl_display_connect(comp.display().socketName().c_str());
    if (!c.display) {
        return false;
    }
    c.registry = wl_display_get_registry(c.display);
    wl_registry_add_listener(c.registry, &kRegListener, &c);
    pumpWayland(comp, c.display);
    if (!c.compositor || !c.shm || !c.seat || !c.xdgWmBase || !c.pointerGestures) {
        return false;
    }
    xdg_wm_base_add_listener(c.xdgWmBase, &kWmBaseListener, &c);
    c.pointer = wl_seat_get_pointer(c.seat);
    c.keyboard = wl_seat_get_keyboard(c.seat);
    wl_keyboard_add_listener(c.keyboard, &kKeyboardListener, &c);
    c.swipe = zwp_pointer_gestures_v1_get_swipe_gesture(c.pointerGestures, c.pointer);
    c.pinch = zwp_pointer_gestures_v1_get_pinch_gesture(c.pointerGestures, c.pointer);
    zwp_pointer_gesture_swipe_v1_add_listener(c.swipe, &kSwipeListener, &c);
    zwp_pointer_gesture_pinch_v1_add_listener(c.pinch, &kPinchListener, &c);

    c.surf = wl_compositor_create_surface(c.compositor);
    c.xSurf = xdg_wm_base_get_xdg_surface(c.xdgWmBase, c.surf);
    xdg_surface_add_listener(c.xSurf, &kXdgSurfListener, &c);
    c.xTop = xdg_surface_get_toplevel(c.xSurf);
    xdg_toplevel_add_listener(c.xTop, &kXdgTopListener, &c);
    wl_surface_commit(c.surf);
    pumpWayland(comp, c.display);

    c.shmBuf = createShmBuffer(c.shm, w, h);
    if (!c.shmBuf) {
        return false;
    }
    wl_surface_attach(c.surf, c.shmBuf, 0, 0);
    wl_surface_commit(c.surf);
    pumpWayland(comp, c.display);
    return true;
}

bool writeTextFile(const QString& path, const QByteArray& content)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    return f.write(content) == content.size();
}

} // namespace

class TestInputTriggers : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void modifierOnlySuperTap();
    void touchpadSwipeAndPinchGestures();
    void hotCornersMultiOutputHysteresisAndSuppression();
    void defaultSessionKeybindsAndConfigOverride();
    void shiftTellsTheKeyOfTheDesktopFromTheKeyOfTheDashboard();
    void playerKeysCallLambent_data();
    void playerKeysCallLambent();
    void mediaKeysChangeTheValueOnce_data();
    void mediaKeysChangeTheValueOnce();
};

void TestInputTriggers::modifierOnlySuperTap()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    // 1. Trigger parser tests for lone modifiers and left/right modifier keysyms.
    BindTriggerKind kind = BindTriggerKind::Key;
    std::uint32_t mods = ModNone;
    std::uint32_t sym = 0;
    std::uint32_t btn = 0;
    WheelDirection wheel = WheelDirection::None;
    SwitchEventKind sw = SwitchEventKind::None;

    QVERIFY(parseBindTrigger("Super", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::ModifierTap);
    QCOMPARE(mods, static_cast<std::uint32_t>(ModSuper));
    QCOMPARE(sym, 0u);

    QVERIFY(parseBindTrigger("Meta", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::ModifierTap);
    QCOMPARE(mods, static_cast<std::uint32_t>(ModSuper));
    QCOMPARE(sym, 0u);

    QVERIFY(parseBindTrigger("Super_L", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::ModifierTap);
    QCOMPARE(mods, static_cast<std::uint32_t>(ModSuper));
    QVERIFY(sym != 0u);
    const std::uint32_t superLSym = sym;

    QVERIFY(parseBindTrigger("Super_R", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::ModifierTap);
    QCOMPARE(mods, static_cast<std::uint32_t>(ModSuper));
    QVERIFY(sym != 0u && sym != superLSym);

    QVERIFY(parseBindTrigger("Alt", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::ModifierTap);
    QCOMPARE(mods, static_cast<std::uint32_t>(ModAlt));

    QVERIFY(!parseBindTrigger("Super+Alt", kind, mods, sym, btn, wheel, sw));
    QVERIFY(!parseBindTrigger("Super+Super_L", kind, mods, sym, btn, wheel, sw));

    // 2. Live Compositor + Wayland client verification.
    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1920, .height = 1080, .scale = 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-input-triggers-tap"));
    auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });

    TriggerClientState client;
    QVERIFY(connectAndMapWindow(comp, client, 640, 480));
    comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
    comp.injectPointerFrame();
    pumpWayland(comp, client.display);

    std::vector<std::vector<std::string>> ranCommands;
    comp.input().setCommandRunner(
        [](void* ud, const std::vector<std::string>& cmd) {
            static_cast<std::vector<std::vector<std::string>>*>(ud)->push_back(cmd);
        },
        &ranCommands);

    auto addTriggerBind = [&](std::string id, std::string_view spec, std::string action,
                              std::vector<std::string> cmd = {}, std::uint32_t flags = BindFlagNone) -> bool {
        Keybind kb;
        kb.id = std::move(id);
        if (!parseBindTrigger(spec, kb.trigger, kb.mods, kb.keysym, kb.mouseButton, kb.wheelDirection,
                              kb.switchEvent)) {
            return false;
        }
        kb.action = std::move(action);
        kb.command = std::move(cmd);
        kb.flags = flags;
        comp.input().addUserBind(std::move(kb));
        return true;
    };

    QVERIFY(addTriggerBind("tap-super", "Super", {}, {"tap-super"}, BindFlagRepeat));
    QVERIFY(addTriggerBind("combo-super-q", "Super+q", {}, {"combo-q"}));

    // Clean Super_L tap: does NOT fire on press, fires on release, and delivers paired key events to client.
    client.resetCounts();
    ranCommands.clear();
    comp.injectKey(10, KEY_LEFTMETA, true);
    QVERIFY(ranCommands.empty());
    QVERIFY(!comp.input().hasActiveKeybindRepeat()); // ModifierTap never arms repeat
    comp.injectKey(20, KEY_LEFTMETA, false);
    QCOMPARE(ranCommands.size(), std::size_t{1});
    QCOMPARE(ranCommands[0], (std::vector<std::string>{"tap-super"}));
    pumpWayland(comp, client.display);
    QCOMPARE(client.keyEvents.size(), std::size_t{2});
    QCOMPARE(client.keyEvents[0], (std::pair<std::uint32_t, bool>{KEY_LEFTMETA, true}));
    QCOMPARE(client.keyEvents[1], (std::pair<std::uint32_t, bool>{KEY_LEFTMETA, false}));

    // Clean Super_R tap also fires generic "Super" tap bind on release.
    ranCommands.clear();
    comp.injectKey(30, KEY_RIGHTMETA, true);
    QVERIFY(ranCommands.empty());
    comp.injectKey(40, KEY_RIGHTMETA, false);
    QCOMPARE(ranCommands.size(), std::size_t{1});
    QCOMPARE(ranCommands[0], (std::vector<std::string>{"tap-super"}));

    // Super+Q fires combo immediately on Q press and suppresses Super tap on release.
    ranCommands.clear();
    comp.injectKey(50, KEY_LEFTMETA, true);
    comp.injectKey(55, KEY_Q, true);
    QCOMPARE(ranCommands.size(), std::size_t{1});
    QCOMPARE(ranCommands[0], (std::vector<std::string>{"combo-q"}));
    comp.injectKey(60, KEY_Q, false);
    comp.injectKey(65, KEY_LEFTMETA, false);
    QCOMPARE(ranCommands.size(), std::size_t{1});

    // Unbound Super+Tab suppresses Super tap on release.
    ranCommands.clear();
    comp.injectKey(70, KEY_LEFTMETA, true);
    comp.injectKey(75, KEY_TAB, true);
    comp.injectKey(80, KEY_TAB, false);
    comp.injectKey(85, KEY_LEFTMETA, false);
    QVERIFY(ranCommands.empty());

    // Super+click suppresses Super tap on release.
    ranCommands.clear();
    comp.injectKey(90, KEY_LEFTMETA, true);
    comp.injectPointerButton(95, BTN_LEFT, true);
    comp.injectPointerButton(100, BTN_LEFT, false);
    comp.injectKey(105, KEY_LEFTMETA, false);
    QVERIFY(ranCommands.empty());

    // Super+scroll suppresses Super tap on release.
    ranCommands.clear();
    comp.injectKey(110, KEY_LEFTMETA, true);
    comp.injectPointerScrollGroup(115, WL_POINTER_AXIS_SOURCE_WHEEL, true, -15.0, true, -120, false, false, 0.0, false,
                                  0, false);
    comp.injectKey(120, KEY_LEFTMETA, false);
    QVERIFY(ranCommands.empty());

    // Super + touchpad swipe suppresses Super tap on release.
    ranCommands.clear();
    comp.injectKey(125, KEY_LEFTMETA, true);
    comp.injectPointerSwipeBegin(130, 3);
    comp.injectPointerSwipeEnd(135, false);
    comp.injectKey(140, KEY_LEFTMETA, false);
    QVERIFY(ranCommands.empty());

    // Repeated press directly on InputManager::interceptKey suppresses tap (never fires on key repeat).
    ranCommands.clear();
    QVERIFY(!comp.input().interceptKey(KEY_LEFTMETA, true, false, false, 1'000'000ULL));
    QVERIFY(!comp.input().interceptKey(KEY_LEFTMETA, true, false, false, 2'000'000ULL));
    QVERIFY(!comp.input().interceptKey(KEY_LEFTMETA, false, false, false, 3'000'000ULL));
    QVERIFY(ranCommands.empty());

    // Specific Super_L vs Super_R binds match only their respective side.
    comp.input().clearUserCommandBinds();
    QVERIFY(addTriggerBind("tap-super-l", "Super_L", {}, {"left-only"}));
    QVERIFY(addTriggerBind("tap-super-r", "Super_R", {}, {"right-only"}));

    ranCommands.clear();
    comp.injectKey(150, KEY_LEFTMETA, true);
    comp.injectKey(155, KEY_LEFTMETA, false);
    QCOMPARE(ranCommands.size(), std::size_t{1});
    QCOMPARE(ranCommands[0], (std::vector<std::string>{"left-only"}));

    ranCommands.clear();
    comp.injectKey(160, KEY_RIGHTMETA, true);
    comp.injectKey(165, KEY_RIGHTMETA, false);
    QCOMPARE(ranCommands.size(), std::size_t{1});
    QCOMPARE(ranCommands[0], (std::vector<std::string>{"right-only"}));

    // Session lock suppresses Super tap when allowWhenLocked is false.
    ranCommands.clear();
    comp.setSessionLocked(true);
    comp.injectKey(170, KEY_LEFTMETA, true);
    comp.injectKey(175, KEY_LEFTMETA, false);
    QVERIFY(ranCommands.empty());
    comp.setSessionLocked(false);

    // Verify BindsIpcTarget::list() formats ModifierTap cleanly.
    comp.input().clearUserCommandBinds();
    QVERIFY(addTriggerBind("tap-super-overview", "Super", "overview"));
    QVERIFY(addTriggerBind("tap-super-l-cmd", "Super_L", {}, {"cmd-l"}));
    BindsIpcTarget bindsTarget(&comp, nullptr);
    const QVariantList listed = bindsTarget.list();
    QCOMPARE(listed.size(), 2);
    QCOMPARE(listed.at(0).toMap().value(QStringLiteral("trigger")).toString(), QStringLiteral("modifier-tap"));
    QCOMPARE(listed.at(0).toMap().value(QStringLiteral("combo")).toString(), QStringLiteral("Super"));
    QCOMPARE(listed.at(0).toMap().value(QStringLiteral("key")).toString(), QStringLiteral("Super"));
    QCOMPARE(listed.at(0).toMap().value(QStringLiteral("onRelease")).toBool(), true);
    QCOMPARE(listed.at(1).toMap().value(QStringLiteral("combo")).toString(), QStringLiteral("Super_L"));
}

void TestInputTriggers::touchpadSwipeAndPinchGestures()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1920, .height = 1080, .scale = 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-input-triggers-gestures"));
    auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });

    WorkspaceConfig config{};
    config.wrap = true;
    comp.setWorkspaceConfig(config);
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("ws-2");
    const WorkspaceId ws3 = comp.createWorkspace("ws-3");
    QVERIFY(ws1.isValid() && ws2.isValid() && ws3.isValid());

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    TriggerClientState client;
    QVERIFY(connectAndMapWindow(comp, client, 640, 480));
    comp.injectPointerMotionAbsolute(10, 200.0, 200.0);
    comp.injectPointerFrame();
    pumpWayland(comp, client.display);

    std::vector<std::vector<std::string>> ranCommands;
    comp.input().setCommandRunner(
        [](void* ud, const std::vector<std::string>& cmd) {
            static_cast<std::vector<std::vector<std::string>>*>(ud)->push_back(cmd);
        },
        &ranCommands);

    // 1. 3-finger vertical swipe interactively drives overview zoom and commits open at >= 0.5.
    GestureConfig gcfg;
    gcfg.swipe3Horizontal = SwipeGestureAction::WorkspaceSwitch;
    gcfg.swipe3Vertical = SwipeGestureAction::Overview;
    gcfg.swipe4Horizontal = SwipeGestureAction::None;
    gcfg.swipe4Vertical = SwipeGestureAction::None;
    gcfg.swipeDistancePx = 100;
    comp.setGestureConfig(gcfg);

    client.resetCounts();
    QCOMPARE(comp.isWorkspaceOverview(), false);
    QCOMPARE(comp.overviewProgress(), 0.0f);
    comp.injectPointerSwipeBegin(100, 3);
    comp.injectPointerSwipeUpdate(110, 0.0, -30.0);
    QVERIFY(comp.isOverviewInteractiveZoom());
    QVERIFY(comp.overviewProgress() > 0.25f && comp.overviewProgress() < 0.35f);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    comp.injectPointerSwipeUpdate(120, 0.0, -40.0);
    QVERIFY(comp.overviewProgress() > 0.65f && comp.overviewProgress() < 0.75f);
    comp.injectPointerSwipeEnd(130, false);
    QVERIFY(!comp.isOverviewInteractiveZoom());
    QCOMPARE(comp.isWorkspaceOverview(), true);
    QCOMPARE(comp.overviewProgress(), 1.0f);
    pumpWayland(comp, client.display);
    QCOMPARE(client.swipeBegins, 0);

    // 2. 3-finger horizontal swipe while overview is active navigates overviewSelectedWorkspace.
    const WorkspaceId selectedBefore = comp.overviewSelectedWorkspace();
    comp.injectPointerSwipeBegin(140, 3);
    comp.injectPointerSwipeUpdate(150, 110.0, 0.0);
    comp.injectPointerSwipeEnd(160, false);
    QVERIFY(comp.overviewSelectedWorkspace() != selectedBefore);
    QCOMPARE(comp.isWorkspaceOverview(), true);

    // 3. Cancelled downward swipe while overview is open reverts cleanly back to open (1.0).
    comp.injectPointerSwipeBegin(170, 3);
    comp.injectPointerSwipeUpdate(180, 0.0, 70.0);
    QVERIFY(comp.isOverviewInteractiveZoom());
    QVERIFY(comp.overviewProgress() < 0.4f);
    comp.injectPointerSwipeEnd(190, true);
    QVERIFY(!comp.isOverviewInteractiveZoom());
    QCOMPARE(comp.isWorkspaceOverview(), true);
    QCOMPARE(comp.overviewProgress(), 1.0f);

    // 4. Committed downward swipe closes overview smoothly.
    comp.injectPointerSwipeBegin(200, 3);
    comp.injectPointerSwipeUpdate(210, 0.0, 60.0);
    QVERIFY(comp.overviewProgress() < 0.45f);
    comp.injectPointerSwipeEnd(220, false);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    QCOMPARE(comp.overviewProgress(), 0.0f);

    // 5. Partial upward swipe (< 0.5) reverts cleanly back to desktop (0.0).
    comp.injectPointerSwipeBegin(230, 3);
    comp.injectPointerSwipeUpdate(240, 0.0, -30.0);
    QVERIFY(comp.overviewProgress() > 0.25f && comp.overviewProgress() < 0.35f);
    comp.injectPointerSwipeEnd(250, false);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    QCOMPARE(comp.overviewProgress(), 0.0f);

    // 6. 3-finger horizontal swipe switches workspaces on desktop (and invertHorizontal reverses it).
    QCOMPARE(comp.activeWorkspace(), ws1);
    comp.injectPointerSwipeBegin(260, 3);
    comp.injectPointerSwipeUpdate(270, 120.0, 0.0);
    comp.injectPointerSwipeEnd(280, false);
    QCOMPARE(comp.activeWorkspace(), ws2);

    gcfg.invertHorizontal = true;
    comp.setGestureConfig(gcfg);
    comp.injectPointerSwipeBegin(290, 3);
    comp.injectPointerSwipeUpdate(300, 120.0, 0.0); // Inverted right -> switches left back to ws1
    comp.injectPointerSwipeEnd(310, false);
    QCOMPARE(comp.activeWorkspace(), ws1);
    gcfg.invertHorizontal = false;

    // 7. Unmatched axis (3-finger horizontal None, vertical Overview) replays cleanly to Wayland client.
    gcfg.swipe3Horizontal = SwipeGestureAction::None;
    gcfg.swipe3Vertical = SwipeGestureAction::Overview;
    comp.setGestureConfig(gcfg);
    client.resetCounts();
    comp.injectPointerSwipeBegin(320, 3);
    comp.injectPointerSwipeUpdate(330, 6.0, 0.0);
    comp.injectPointerSwipeUpdate(340, 30.0, 1.0);
    comp.injectPointerSwipeUpdate(350, 40.0, 0.0);
    comp.injectPointerSwipeEnd(360, false);
    pumpWayland(comp, client.display);
    QCOMPARE(client.swipeBegins, 1);
    QCOMPARE(client.swipeUpdates, 3);
    QCOMPARE(client.swipeEnds, 1);
    QCOMPARE(client.swipeCancelled, 0);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    // 8. Custom pinch bindings: pinch:3:in drives overview zoom, pinch:3:out replays to client, pinch:4:out runs cmd.
    CompositorGestureBind pinchInOverview;
    pinchInOverview.id = "pinch-overview";
    pinchInOverview.kind = GestureKind::Pinch;
    pinchInOverview.fingers = 3;
    pinchInOverview.direction = GestureDirection::In;
    pinchInOverview.action = "overview";

    CompositorGestureBind pinchOutCmd;
    pinchOutCmd.id = "pinch-dashboard";
    pinchOutCmd.kind = GestureKind::Pinch;
    pinchOutCmd.fingers = 4;
    pinchOutCmd.direction = GestureDirection::Out;
    pinchOutCmd.command = {"lambentctl", "call", "dashboard.toggle"};

    gcfg.pinchThreshold = 0.25;
    gcfg.bindings = {pinchInOverview, pinchOutCmd};
    comp.setGestureConfig(gcfg);

    client.resetCounts();
    comp.injectPointerPinchBegin(400, 3);
    comp.injectPointerPinchUpdate(410, 0.0, 0.0, 0.85, 0.0);
    QVERIFY(comp.isOverviewInteractiveZoom());
    QVERIFY(comp.overviewProgress() > 0.5f);
    comp.injectPointerPinchEnd(420, false);
    QCOMPARE(comp.isWorkspaceOverview(), true);
    pumpWayland(comp, client.display);
    QCOMPARE(client.pinchBegins, 0);
    comp.setWorkspaceOverview(false);

    // Unbound pinch:3:out replays cleanly to client.
    client.resetCounts();
    comp.injectPointerPinchBegin(430, 3);
    comp.injectPointerPinchUpdate(440, 0.0, 0.0, 1.02, 0.0);
    comp.injectPointerPinchUpdate(450, 0.0, 0.0, 1.30, 0.0);
    comp.injectPointerPinchEnd(460, false);
    pumpWayland(comp, client.display);
    QCOMPARE(client.pinchBegins, 1);
    QCOMPARE(client.pinchUpdates, 2);
    QCOMPARE(client.pinchEnds, 1);
    QCOMPARE(client.pinchCancelled, 0);

    // Bound pinch:4:out runs command and suppresses client pinch.
    client.resetCounts();
    ranCommands.clear();
    comp.injectPointerPinchBegin(470, 4);
    comp.injectPointerPinchUpdate(480, 0.0, 0.0, 1.30, 0.0);
    comp.injectPointerPinchEnd(490, false);
    pumpWayland(comp, client.display);
    QCOMPARE(client.pinchBegins, 0);
    QCOMPARE(ranCommands.size(), std::size_t{1});
    QCOMPARE(ranCommands[0], (std::vector<std::string>{"lambentctl", "call", "dashboard.toggle"}));

    // 9. Regression tests: pinch reversal, swipe:3:down overview polarity, mid-gesture setGestureConfig,
    // m_swipeFired rebound not leaking to clients, and custom swipe:3:up loaded via config JSON.
    // Pinch reversal: locking pinch:4:out and reversing inward must NOT fire pinch:4:out.
    client.resetCounts();
    ranCommands.clear();
    comp.injectPointerPinchBegin(491, 4);
    comp.injectPointerPinchUpdate(492, 0.0, 0.0, 1.08, 0.0); // Locks Out
    comp.injectPointerPinchUpdate(493, 0.0, 0.0, 0.60, 0.0); // Reverses past threshold in opposite direction
    comp.injectPointerPinchEnd(494, false);
    pumpWayland(comp, client.display);
    QVERIFY(ranCommands.empty());
    QCOMPARE(client.pinchBegins, 0);

    // Custom directional swipe:3:down -> overview opens when swiping down.
    {
        GestureConfig downCfg;
        downCfg.swipe3Horizontal = SwipeGestureAction::None;
        downCfg.swipe3Vertical = SwipeGestureAction::None;
        downCfg.swipe4Horizontal = SwipeGestureAction::None;
        downCfg.swipe4Vertical = SwipeGestureAction::None;
        downCfg.swipeDistancePx = 100;
        CompositorGestureBind downOv;
        downOv.id = "swipe-down-overview";
        downOv.kind = GestureKind::Swipe;
        downOv.fingers = 3;
        downOv.direction = GestureDirection::Down;
        downOv.action = "overview";
        downCfg.bindings = {downOv};
        comp.setGestureConfig(downCfg);

        QCOMPARE(comp.isWorkspaceOverview(), false);
        comp.injectPointerSwipeBegin(495, 3);
        comp.injectPointerSwipeUpdate(496, 0.0, 70.0);
        QVERIFY(comp.isOverviewInteractiveZoom());
        QVERIFY(comp.overviewProgress() > 0.65f && comp.overviewProgress() < 0.75f);
        comp.injectPointerSwipeEnd(497, false);
        QVERIFY(!comp.isOverviewInteractiveZoom());
        QCOMPARE(comp.isWorkspaceOverview(), true);
        QCOMPARE(comp.overviewProgress(), 1.0f);
        comp.setWorkspaceOverview(false);
    }

    // Mid-gesture setGestureConfig() cancels interactive overview zoom cleanly.
    {
        GestureConfig midCfg;
        midCfg.swipe3Horizontal = SwipeGestureAction::None;
        midCfg.swipe3Vertical = SwipeGestureAction::Overview;
        midCfg.swipeDistancePx = 100;
        comp.setGestureConfig(midCfg);

        comp.injectPointerSwipeBegin(498, 3);
        comp.injectPointerSwipeUpdate(499, 0.0, -40.0);
        QVERIFY(comp.isOverviewInteractiveZoom());
        QVERIFY(comp.overviewProgress() > 0.35f);
        comp.setGestureConfig(midCfg);
        QVERIFY(!comp.isOverviewInteractiveZoom());
        QCOMPARE(comp.isWorkspaceOverview(), false);
        QCOMPARE(comp.overviewProgress(), 0.0f);
    }

    // Custom swipe:3:up loaded via config JSON fires once, and rebounding downward never leaks to client.
    {
        const QString customSwipeCfgPath = env.dir.filePath(QStringLiteral("custom-swipe.json"));
        QVERIFY(writeTextFile(customSwipeCfgPath, R"json({
            "gestures": {
                "swipe3Horizontal": "none",
                "swipe3Vertical": "none",
                "swipe4Horizontal": "none",
                "swipe4Vertical": "none",
                "swipeDistancePx": 100,
                "bindings": [
                    { "id": "swipe-up-cmd", "gesture": "swipe:3:up", "command": ["lambentctl", "call", "launcher.toggle"] }
                ]
            }
        })json"));
        PhosphorConfigManager customMgr(customSwipeCfgPath);
        QVERIFY(customMgr.reload());
        customMgr.applyTo(comp);

        client.resetCounts();
        ranCommands.clear();
        comp.injectPointerSwipeBegin(500, 3);
        comp.injectPointerSwipeUpdate(501, 0.0, -120.0); // Fires swipe:3:up
        comp.injectPointerSwipeUpdate(502, 0.0, 260.0); // Rebounds downward after firing
        comp.injectPointerSwipeEnd(503, false);
        pumpWayland(comp, client.display);
        QCOMPARE(ranCommands.size(), std::size_t{1});
        QCOMPARE(ranCommands[0], (std::vector<std::string>{"lambentctl", "call", "launcher.toggle"}));
        QCOMPARE(client.swipeBegins, 0);
        QCOMPARE(client.swipeUpdates, 0);
        QCOMPARE(client.swipeEnds, 0);
    }

    // 10. Disabling all gestures in config.json forwards 3-finger and 4-finger swipes to client.
    const QString cfgPath = env.dir.filePath(QStringLiteral("gestures-disabled.json"));
    QVERIFY(writeTextFile(cfgPath, R"json({
        "gestures": {
            "swipe3Horizontal": "none",
            "swipe3Vertical": "none",
            "swipe4Horizontal": "none",
            "swipe4Vertical": "none",
            "bindings": []
        }
    })json"));
    PhosphorConfigManager cfgMgr(cfgPath);
    QVERIFY(cfgMgr.reload());
    cfgMgr.applyTo(comp);

    client.resetCounts();
    comp.injectPointerSwipeBegin(510, 4);
    comp.injectPointerSwipeUpdate(511, 0.0, -150.0);
    comp.injectPointerSwipeEnd(512, false);
    pumpWayland(comp, client.display);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    QCOMPARE(client.swipeBegins, 1);
    QCOMPARE(client.swipeUpdates, 1);
    QCOMPARE(client.swipeEnds, 1);
}

void TestInputTriggers::hotCornersMultiOutputHysteresisAndSuppression()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    std::vector<OutputSpec> specs{
        OutputSpec{.name = "DP-1",
                   .width = 1920,
                   .height = 1080,
                   .x = 0,
                   .y = 0,
                   .scale = 1.0,
                   .hasExplicitPosition = true},
        OutputSpec{.name = "DP-2",
                   .width = 1920,
                   .height = 1080,
                   .x = 1920,
                   .y = 0,
                   .scale = 1.0,
                   .hasExplicitPosition = true},
    };
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-input-triggers-corners"));
    auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });

    WorkspaceConfig config{};
    config.wrap = true;
    comp.setWorkspaceConfig(config);
    (void)comp.createWorkspace("ws-2");
    (void)comp.createWorkspace("ws-3");

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    GestureConfig gcfg;
    gcfg.topLeft = HotCornerAction::Overview;
    gcfg.topRight = HotCornerAction::WorkspaceNext;
    gcfg.hotCornerBarrierPx = 8;
    gcfg.hotCornerDelayMs = 100;
    gcfg.hotCornerCooldownMs = 300;
    comp.setGestureConfig(gcfg);

    std::uint64_t t = 10'000'000'000ULL;
    comp.setClockOverrideNs(t);

    // 1. Outer top-left corner (DP-1) fires once after 100ms dwell.
    comp.injectPointerMotionAbsolute(10, 2.0, 2.0);
    QVERIFY(comp.hasPendingInputTimers());
    QCOMPARE(comp.isWorkspaceOverview(), false);
    t += 60'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    t += 50'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), true);
    QVERIFY(!comp.hasPendingInputTimers());

    // 2. Hysteresis prevents re-trigger on jitter within exit margin (8 + 16 = 24px).
    comp.setWorkspaceOverview(false);
    t += 500'000'000ULL; // Beyond 300ms cooldown so only hysteresis protects against re-trigger.
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(20, 16.0, 16.0); // Outside 8px trigger, inside 24px hysteresis zone
    comp.injectPointerMotionAbsolute(25, 2.0, 2.0);
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    // 3. Leaving hysteresis zone (>24px) re-arms, and cooldown suppresses immediate re-trigger.
    comp.injectPointerMotionAbsolute(30, 80.0, 80.0);
    comp.injectPointerMotionAbsolute(35, 2.0, 2.0);
    t += 120'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), true);

    // Reset overview, leave hysteresis, re-enter within 300ms cooldown -> suppressed.
    comp.setWorkspaceOverview(false);
    t += 50'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(40, 80.0, 80.0);
    comp.injectPointerMotionAbsolute(45, 2.0, 2.0);
    t += 120'000'000ULL; // Only 170ms since last fire (< 300ms cooldown)
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    // Move away, wait past 300ms cooldown, re-enter -> fires cleanly.
    t += 400'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(50, 80.0, 80.0);
    comp.injectPointerMotionAbsolute(55, 2.0, 2.0);
    t += 120'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), true);
    comp.setWorkspaceOverview(false);

    // 4. Multi-output interior corners (DP-1 top-right at x=1918, DP-2 top-left at x=1922) NEVER fire.
    t += 500'000'000ULL;
    comp.setClockOverrideNs(t);
    const WorkspaceId wsBefore = comp.activeWorkspace();
    comp.injectPointerMotionAbsolute(60, 1918.0, 2.0); // Interior top-right of DP-1
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.activeWorkspace(), wsBefore);

    comp.injectPointerMotionAbsolute(65, 1922.0, 2.0); // Interior top-left of DP-2
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    // Outer top-right of DP-2 (x=3838, y=2) DOES fire WorkspaceNext.
    comp.injectPointerMotionAbsolute(70, 3838.0, 2.0);
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QVERIFY(comp.activeWorkspace() != wsBefore);

    // 5. Suppressed while a fullscreen view is active on the output, during interactive grab, and during lock.
    TriggerClientState client;
    QVERIFY(connectAndMapWindow(comp, client, 800, 600));
    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    const OutputId dp1 = comp.outputByName("DP-1");
    QVERIFY(dp1.isValid());
    comp.setViewFullscreen(vid, true, /*forceConfigure=*/true, dp1);
    pumpWayland(comp, client.display);

    t += 500'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(80, 200.0, 200.0);
    comp.injectPointerMotionAbsolute(85, 2.0, 2.0);
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    comp.setViewFullscreen(vid, false, /*forceConfigure=*/true, dp1);
    pumpWayland(comp, client.display);

    // Shortcut inhibitor also suppresses hot corners.
    QVERIFY(client.inhibitMgr != nullptr);
    client.inhibitorActiveCount = 0;
    client.inhibitor =
        zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(client.inhibitMgr, client.surf, client.seat);
    zwp_keyboard_shortcuts_inhibitor_v1_add_listener(client.inhibitor, &kInhibitorListener, &client);
    pumpWayland(comp, client.display);
    QCOMPARE(client.inhibitorActiveCount, 1);
    t += 500'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(90, 200.0, 200.0);
    comp.injectPointerMotionAbsolute(95, 2.0, 2.0);
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    zwp_keyboard_shortcuts_inhibitor_v1_destroy(client.inhibitor);
    client.inhibitor = nullptr;
    pumpWayland(comp, client.display);

    // Interactive move grab suppresses hot corners.
    t += 500'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(100, 200.0, 200.0);
    QVERIFY(comp.beginInteractiveMove(vid, 0));
    comp.injectPointerMotionAbsolute(105, 2.0, 2.0);
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    comp.endInteractiveGrab(/*cancelled=*/true);

    // Session lock suppresses hot corners.
    t += 500'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(110, 200.0, 200.0);
    comp.setSessionLocked(true);
    comp.injectPointerMotionAbsolute(115, 2.0, 2.0);
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    comp.setSessionLocked(false);

    // Post-suppression positive control: hot corner fires again cleanly once unlocked.
    t += 500'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(120, 200.0, 200.0);
    comp.injectPointerMotionAbsolute(125, 2.0, 2.0);
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), true);
    comp.setWorkspaceOverview(false);

    comp.setClockOverrideNs(std::nullopt);
}

void TestInputTriggers::playerKeysCallLambent_data()
{
    QTest::addColumn<std::uint32_t>("key");
    QTest::addColumn<QString>("combo");
    QTest::addColumn<QString>("function");
    QTest::newRow("play") << std::uint32_t{KEY_PLAYPAUSE} << "XF86AudioPlay" << "media.playPause";
    QTest::newRow("pause") << std::uint32_t{KEY_PAUSECD} << "XF86AudioPause" << "media.pause";
    QTest::newRow("next") << std::uint32_t{KEY_NEXTSONG} << "XF86AudioNext" << "media.next";
    QTest::newRow("previous") << std::uint32_t{KEY_PREVIOUSSONG} << "XF86AudioPrev" << "media.previous";
    QTest::newRow("stop") << std::uint32_t{KEY_STOPCD} << "XF86AudioStop" << "media.stop";
}

void TestInputTriggers::playerKeysCallLambent()
{
    QFETCH(std::uint32_t, key);
    QFETCH(QString, combo);
    QFETCH(QString, function);
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{OutputSpec{.name = "OUT-1"}}),
                      "phosphor-input-triggers-player"));
    const auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });
    using Commands = std::vector<std::vector<std::string>>;
    Commands ran;
    comp.input().setCommandRunner(
        [](void* data, const std::vector<std::string>& command) {
            static_cast<Commands*>(data)->push_back(command);
        },
        &ran);
    const auto tap = [&comp, key]() {
        comp.injectKey(1, key, true);
        comp.injectKey(1, key, false);
    };
    const std::vector<std::string> call{"lambentctl", "call", function.toStdString()};

    const QString path = env.dir.filePath(QStringLiteral("config.json"));
    PhosphorConfigManager config(path);
    QVERIFY(config.reload());
    config.applyTo(comp);
    tap();
    QCOMPARE(ran, (Commands{call}));
    comp.setSessionLocked(true);
    tap();
    comp.setSessionLocked(false);
    QCOMPARE(ran, (Commands{call, call}));

    // A bind of the user on the key is the only one that runs.
    ran.clear();
    const QString own = QStringLiteral(R"({"useDefaultBinds": true, "binds": [{"combo": "%1", "command": ["own"]}]})");
    QVERIFY(writeTextFile(path, own.arg(combo).toUtf8()));
    QVERIFY(config.reload());
    config.applyTo(comp);
    tap();
    QCOMPARE(ran, (Commands{{"own"}}));

    // A bind of the command line does not run while the session is locked, and the default does not run for it.
    ran.clear();
    QVERIFY(writeTextFile(path, "{}"));
    QVERIFY(config.reload());
    const std::vector<ConfigBindEntry> defaults = PhosphorConfigManager::defaultSessionBinds();
    const auto entry = std::ranges::find(defaults, combo.toStdString(), &ConfigBindEntry::combo);
    QVERIFY(entry != defaults.end());
    ConfigBindEntry cli = *entry;
    cli.id = "cli";
    cli.flags = BindFlagNone;
    cli.command = {"cli"};
    config.setCliBinds({cli});
    config.applyTo(comp);
    comp.setSessionLocked(true);
    tap();
    comp.setSessionLocked(false);
    QCOMPARE(ran.size(), std::size_t{0});
    tap();
    QCOMPARE(ran, (Commands{{"cli"}}));
}

void TestInputTriggers::mediaKeysChangeTheValueOnce_data()
{
    QTest::addColumn<QString>("id");
    QTest::addColumn<QString>("lambent"); // the script of the fake lambentctl, or empty for none
    QTest::addColumn<QString>("changedBy"); // the calls that change the value

    struct Key
    {
        const char* id;
        const char* call;
        const char* otherwise;
    };
    const Key keys[] = {
        {"default-volume-up", "audio.changeVolume --arg delta=5", "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ 5%+"},
        {"default-volume-down", "audio.changeVolume --arg delta=-5", "wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%-"},
        {"default-volume-mute", "audio.toggleMuted", "wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle"},
        {"default-mic-mute", "audio.toggleInputMuted", "wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle"},
        {"default-brightness-up", "brightness.change --arg delta=5", "brightnessctl set +5% -q"},
        {"default-brightness-down", "brightness.change --arg delta=-5", "brightnessctl set 5%- -q"},
    };
    struct Answer
    {
        const char* name;
        const char* script;
        bool changes; // Lambent makes the change
        bool falls; // the other program makes it
    };
    const Answer answers[] = {
        {"Lambent", "echo '{}'", true, false},
        {"too late", "echo 'lambentctl call: timed out' >&2; exit 4", true, false},
        {"lost after the call", "echo 'lambentctl call: the server closed the connection' >&2; exit 1", true, false},
        {"an error", "echo 'lambentctl call: UNAVAILABLE: No sound.' >&2; exit 1", false, false},
        {"no Lambent", "echo 'lambentctl call: connect to x failed' >&2; exit 3", false, true},
        {"no Lambent, old program", "echo 'lambentctl call: connect to x failed' >&2; exit 1", false, true},
        {"no Lambent, oldest program", "echo 'lambentctl call: connect to x failed' >&2; exit 2", false, true},
        {"Lambent without the target", "echo 'lambentctl call: NO_SUCH_TARGET: audio' >&2; exit 1", false, true},
        {"Lambent without the function", "echo 'lambentctl call: NO_SUCH_FN: audio' >&2; exit 1", false, true},
        {"not installed", "", false, true},
    };
    for (const Key& key : keys) {
        for (const Answer& answer : answers) {
            const QString call = QStringLiteral("lambentctl call ") + QLatin1String(key.call);
            const QString script = QLatin1String(answer.script);
            QTest::addRow("%s, %s", key.id, answer.name)
                << QString::fromLatin1(key.id)
                << (answer.changes ? QStringLiteral("echo \"lambentctl $*\" >> \"$CHANGES\"; ") + script : script)
                << (answer.changes     ? call
                        : answer.falls ? QString::fromLatin1(key.otherwise)
                                       : QString());
        }
    }
}

// The commands run with fake programs only: PATH has no other folder.
void TestInputTriggers::mediaKeysChangeTheValueOnce()
{
    QFETCH(QString, id);
    QFETCH(QString, lambent);
    QFETCH(QString, changedBy);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto addProgram = [&dir](const QString& name, const QString& script) {
        QFile file(dir.filePath(name));
        return file.open(QIODevice::WriteOnly) && file.write("#!/bin/sh\n" + script.toUtf8() + '\n') > 0
            && file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    };
    for (const char* name : {"wpctl", "brightnessctl"}) {
        QVERIFY(addProgram(QString::fromLatin1(name),
                           QStringLiteral("echo \"%1 $*\" >> \"$CHANGES\"").arg(QLatin1String(name))));
    }
    if (!lambent.isEmpty()) {
        QVERIFY(addProgram(QStringLiteral("lambentctl"), lambent));
    }

    const std::vector<ConfigBindEntry> binds = PhosphorConfigManager::defaultSessionBinds();
    const auto bind = std::ranges::find(binds, id.toStdString(), &ConfigBindEntry::id);
    QVERIFY(bind != binds.end());
    QCOMPARE(bind->command.size(), std::size_t{3});
    QCOMPARE(bind->command.front(), std::string("sh"));

    QProcessEnvironment environment;
    environment.insert(QStringLiteral("PATH"), dir.path());
    environment.insert(QStringLiteral("CHANGES"), dir.filePath(QStringLiteral("changes")));
    QProcess key;
    key.setProcessEnvironment(environment);
    key.start(QStringLiteral("/bin/sh"),
              {QString::fromStdString(bind->command[1]), QString::fromStdString(bind->command[2])});
    QVERIFY(key.waitForFinished());

    QFile changes(dir.filePath(QStringLiteral("changes")));
    const QString made = changes.open(QIODevice::ReadOnly) ? QString::fromUtf8(changes.readAll()).trimmed() : QString();
    QCOMPARE(made, changedBy);
}

void TestInputTriggers::shiftTellsTheKeyOfTheDesktopFromTheKeyOfTheDashboard()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{OutputSpec{.name = "OUT-1"}}),
                      "phosphor-input-triggers-desktop"));
    const auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });
    PhosphorConfigManager config(env.dir.filePath(QStringLiteral("missing.json")));
    QVERIFY(config.reload());
    config.applyTo(comp);

    std::vector<std::string> ran;
    comp.input().setCommandRunner(
        [](void* data, const std::vector<std::string>& command) {
            static_cast<std::vector<std::string>*>(data)->push_back(command.back());
        },
        &ran);
    comp.input().setActionRunner(
        [](void* data, std::string_view action) {
            static_cast<std::vector<std::string>*>(data)->emplace_back(action);
        },
        &ran);
    const auto tapD = [&comp]() {
        comp.injectKey(1, KEY_D, true);
        comp.injectKey(1, KEY_D, false);
    };
    comp.injectKey(1, KEY_LEFTMETA, true);
    tapD();
    QCOMPARE(ran, (std::vector<std::string>{"dashboard.toggle"}));
    comp.injectKey(1, KEY_LEFTSHIFT, true);
    tapD();
    comp.injectKey(1, KEY_LEFTSHIFT, false);
    comp.injectKey(1, KEY_LEFTMETA, false);
    QCOMPARE(ran, (std::vector<std::string>{"dashboard.toggle", "focus-desktop"}));
}

void TestInputTriggers::defaultSessionKeybindsAndConfigOverride()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1920, .height = 1080, .scale = 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-input-triggers-defaults"));
    auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    std::vector<std::vector<std::string>> ranCommands;
    comp.input().setCommandRunner(
        [](void* ud, const std::vector<std::string>& cmd) {
            static_cast<std::vector<std::vector<std::string>>*>(ud)->push_back(cmd);
        },
        &ranCommands);

    // 1. Missing config.json loads all default session keybinds and exposes them in binds.list.
    const QString missingCfg = env.dir.filePath(QStringLiteral("missing.json"));
    PhosphorConfigManager cfgMgr(missingCfg);
    QVERIFY(cfgMgr.reload());
    QVERIFY(cfgMgr.usingDefaults());
    QCOMPARE(cfgMgr.data().binds.size(), PhosphorConfigManager::defaultSessionBinds().size());
    cfgMgr.applyTo(comp);
    const auto defaults = static_cast<qsizetype>(PhosphorConfigManager::defaultSessionBinds().size());

    BindsIpcTarget bindsTarget(&comp, nullptr);
    const QVariantList listed = bindsTarget.list();
    QCOMPARE(listed.size(), defaults);

    auto findBindById = [](const QVariantList& list, const QString& id) -> QVariantMap {
        for (const QVariant& item : list) {
            const QVariantMap m = item.toMap();
            if (m.value(QStringLiteral("id")).toString() == id) {
                return m;
            }
        }
        return {};
    };

    const QVariantMap ovBind = findBindById(listed, QStringLiteral("default-overview"));
    QCOMPARE(ovBind.value(QStringLiteral("combo")).toString(), QStringLiteral("Super"));
    QCOMPARE(ovBind.value(QStringLiteral("trigger")).toString(), QStringLiteral("modifier-tap"));
    QCOMPARE(ovBind.value(QStringLiteral("action")).toString(), QStringLiteral("overview"));

    const QVariantMap launcherBind = findBindById(listed, QStringLiteral("default-launcher"));
    QCOMPARE(launcherBind.value(QStringLiteral("combo")).toString(), QStringLiteral("Super+space"));
    QCOMPARE(launcherBind.value(QStringLiteral("command")).toStringList(),
             (QStringList{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("launcher.toggle")}));

    const QVariantMap dashBind = findBindById(listed, QStringLiteral("default-dashboard"));
    QCOMPARE(dashBind.value(QStringLiteral("command")).toStringList(),
             (QStringList{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("dashboard.toggle")}));

    const QVariantMap lockBind = findBindById(listed, QStringLiteral("default-lock"));
    QCOMPARE(lockBind.value(QStringLiteral("command")).toStringList(),
             (QStringList{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("lock.lock")}));

    const QVariantMap ccBind = findBindById(listed, QStringLiteral("default-control-center"));
    QCOMPARE(ccBind.value(QStringLiteral("command")).toStringList(),
             (QStringList{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("panels.toggle"),
                          QStringLiteral("quick-settings")}));

    const QVariantMap powerBind = findBindById(listed, QStringLiteral("default-power"));
    QCOMPARE(powerBind.value(QStringLiteral("combo")).toString(), QStringLiteral("Super+Escape"));
    QCOMPARE(powerBind.value(QStringLiteral("command")).toStringList(),
             (QStringList{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("panels.toggle"),
                          QStringLiteral("power")}));

    const QVariantMap cheatBind = findBindById(listed, QStringLiteral("default-cheatsheet"));
    QCOMPARE(cheatBind.value(QStringLiteral("command")).toStringList(),
             (QStringList{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("cheatsheet.toggle")}));

    for (const QString& mediaId :
         {QStringLiteral("default-volume-up"), QStringLiteral("default-volume-down"),
          QStringLiteral("default-volume-mute"), QStringLiteral("default-mic-mute"),
          QStringLiteral("default-brightness-up"), QStringLiteral("default-brightness-down")}) {
        const QVariantMap m = findBindById(listed, mediaId);
        QVERIFY2(!m.isEmpty(), qPrintable(mediaId));
        QCOMPARE(m.value(QStringLiteral("allowWhenLocked")).toBool(), true);
        const QStringList cmd = m.value(QStringLiteral("command")).toStringList();
        QVERIFY(cmd.size() == 3);
        QCOMPARE(m.value(QStringLiteral("repeat")).toBool(), !mediaId.endsWith(QLatin1String("mute")));
    }

    // 2. Firing default binds live: Super tap toggles overview, Super+Space calls launcher.toggle.
    QCOMPARE(comp.isWorkspaceOverview(), false);
    comp.injectKey(10, KEY_LEFTMETA, true);
    comp.injectKey(20, KEY_LEFTMETA, false);
    QCOMPARE(comp.isWorkspaceOverview(), true);
    comp.injectKey(30, KEY_LEFTMETA, true);
    comp.injectKey(40, KEY_LEFTMETA, false);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    ranCommands.clear();
    comp.injectKey(50, KEY_LEFTMETA, true);
    comp.injectKey(55, KEY_SPACE, true);
    comp.injectKey(60, KEY_SPACE, false);
    comp.injectKey(65, KEY_LEFTMETA, false);
    QCOMPARE(comp.isWorkspaceOverview(), false); // Super+Space must NOT trigger Super tap overview
    QCOMPARE(ranCommands.size(), std::size_t{1});
    QCOMPARE(ranCommands[0], (std::vector<std::string>{"lambentctl", "call", "launcher.toggle"}));

    // 3. Existing config file omitting "binds" preserves all default session keybinds.
    const QString cfgPath = env.dir.filePath(QStringLiteral("override.json"));
    QVERIFY(writeTextFile(cfgPath, R"json({
        "gestures": {
            "pinchThreshold": 0.30
        }
    })json"));
    cfgMgr.setConfigPath(cfgPath);
    QVERIFY(cfgMgr.reload());
    QCOMPARE(cfgMgr.data().useDefaultBinds, true);
    QCOMPARE(cfgMgr.data().binds.size(), static_cast<std::size_t>(defaults));
    cfgMgr.applyTo(comp);
    QCOMPARE(bindsTarget.list().size(), defaults);

    // 4. Setting "useDefaultBinds": false without "binds" disables all default session keybinds.
    QVERIFY(writeTextFile(cfgPath, R"json({ "useDefaultBinds": false })json"));
    QVERIFY(cfgMgr.reload());
    QCOMPARE(cfgMgr.data().useDefaultBinds, false);
    QCOMPARE(cfgMgr.data().binds.size(), std::size_t{0});
    cfgMgr.applyTo(comp);
    QCOMPARE(bindsTarget.list().size(), 0);

    // 5. Setting "useDefaultBinds": true merges selective overrides, supports "disabled": true,
    // and erases duplicates when rebinding by id to another default's combo.
    QVERIFY(writeTextFile(cfgPath, R"json({
        "useDefaultBinds": true,
        "binds": [
            { "combo": "Super+space", "command": ["custom-launcher"] }
        ],
        "gestures": {
            "pinchThreshold": 0.30,
            "hotCornerCooldownMs": 250,
            "bindings": [
                { "gesture": "pinch:3:in", "action": "overview" }
            ]
        }
    })json"));
    const QVariantMap valRes = PhosphorConfigManager::validateJsonBytes(
        [&]() {
            QFile f(cfgPath);
            (void)f.open(QIODevice::ReadOnly);
            return f.readAll();
        }(),
        cfgPath);
    QCOMPARE(valRes.value(QStringLiteral("valid")).toBool(), true);
    QCOMPARE(valRes.value(QStringLiteral("warnings")).toList().size(), 0);

    QVERIFY(cfgMgr.reload());
    cfgMgr.applyTo(comp);
    const QVariantList merged = bindsTarget.list();
    QCOMPARE(merged.size(), defaults);
    bool foundCustomLauncher = false;
    for (const QVariant& item : merged) {
        const QVariantMap m = item.toMap();
        if (m.value(QStringLiteral("combo")).toString() == QLatin1String("Super+space")) {
            QCOMPARE(m.value(QStringLiteral("command")).toStringList(), QStringList{QStringLiteral("custom-launcher")});
            foundCustomLauncher = true;
        }
    }
    QVERIFY(foundCustomLauncher);

    // "disabled": true removes a single default bind without replacing it and passes validation.
    const QByteArray disableJson = R"json({
        "useDefaultBinds": true,
        "binds": [
            { "combo": "Super", "disabled": true }
        ]
    })json";
    const QVariantMap disableVal = PhosphorConfigManager::validateJsonBytes(disableJson, QStringLiteral("disable"));
    QCOMPARE(disableVal.value(QStringLiteral("valid")).toBool(), true);
    QVERIFY(writeTextFile(cfgPath, disableJson));
    QVERIFY(cfgMgr.reload());
    cfgMgr.applyTo(comp);
    const QVariantList afterDisable = bindsTarget.list();
    QCOMPARE(afterDisable.size(), defaults - 1);
    QVERIFY(findBindById(afterDisable, QStringLiteral("default-overview")).isEmpty());
    QVERIFY(!findBindById(afterDisable, QStringLiteral("default-launcher")).isEmpty());

    // Rebinding by id to another default's combo erases the shadowed duplicate.
    QVERIFY(writeTextFile(cfgPath, R"json({
        "useDefaultBinds": true,
        "binds": [
            { "id": "default-dashboard", "combo": "Super+space", "command": ["custom-dash"] }
        ]
    })json"));
    QVERIFY(cfgMgr.reload());
    cfgMgr.applyTo(comp);
    const QVariantList afterRebind = bindsTarget.list();
    QCOMPARE(afterRebind.size(), defaults - 1);
    int spaceMatches = 0;
    for (const QVariant& item : afterRebind) {
        const QVariantMap m = item.toMap();
        if (m.value(QStringLiteral("combo")).toString() == QLatin1String("Super+space")) {
            ++spaceMatches;
            QCOMPARE(m.value(QStringLiteral("id")).toString(), QStringLiteral("default-dashboard"));
            QCOMPARE(m.value(QStringLiteral("command")).toStringList(), QStringList{QStringLiteral("custom-dash")});
        }
    }
    QCOMPARE(spaceMatches, 1);

    // 6. Explicit empty "binds": [] disables default binds cleanly.
    QVERIFY(writeTextFile(cfgPath, R"json({ "binds": [] })json"));
    QVERIFY(cfgMgr.reload());
    cfgMgr.applyTo(comp);
    QCOMPARE(bindsTarget.list().size(), 0);

    // 7. Invalid gestures.bindings entry is reported by validateJsonBytes.
    const QVariantMap badVal = PhosphorConfigManager::validateJsonBytes(
        R"json({"useDefaultBinds":"yes","gestures":{"pinchThreshold":"bad","bindings":[{"gesture":"bogus:3:up","action":"overview"}]}})json",
        QStringLiteral("bad"));
    QCOMPARE(badVal.value(QStringLiteral("valid")).toBool(), false);
    QVERIFY(badVal.value(QStringLiteral("errors")).toList().size() >= 3);
}

QTEST_GUILESS_MAIN(TestInputTriggers)
#include "test_input_triggers.moc"
