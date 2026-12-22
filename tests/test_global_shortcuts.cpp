// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/GlobalShortcuts.h>
#include <core/Input.h>
#include <input/PhosphorShortcutBackend.h>
#include <ipc/ShortcutsIpcTarget.h>

#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <PhosphorIpc/IpcClient.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonObject>
#include <QKeySequence>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <linux/input-event-codes.h>
#include <memory>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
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
            const QString runtime = dir.path() + QStringLiteral("/runtime");
            QDir().mkpath(runtime);
            ::chmod(runtime.toUtf8().constData(), 0700);
            setVar("XDG_RUNTIME_DIR", runtime.toUtf8());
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

struct ShortcutTestClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_keyboard* keyboard = nullptr;
    xdg_wm_base* xdgWmBase = nullptr;
    zwp_keyboard_shortcuts_inhibit_manager_v1* inhibitMgr = nullptr;
    zwp_keyboard_shortcuts_inhibitor_v1* inhibitor = nullptr;

    wl_surface* surf = nullptr;
    xdg_surface* xSurf = nullptr;
    xdg_toplevel* xTop = nullptr;
    wl_buffer* shmBuf = nullptr;

    bool keyboardEntered = false;
    int inhibitorActiveCount = 0;
    int inhibitorInactiveCount = 0;
    std::vector<std::pair<std::uint32_t, bool>> keyEvents;

    ~ShortcutTestClient()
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
        if (keyboard) {
            wl_keyboard_destroy(keyboard);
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
    auto* c = static_cast<ShortcutTestClient*>(data);
    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 4));
    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
    } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
        c->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min<uint32_t>(ver, 7)));
    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdgWmBase = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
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
    .configure_bounds = [](void*, xdg_toplevel*, int32_t, int32_t) { },
    .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
};

const wl_keyboard_listener kKeyboardListener = {
    .keymap =
        [](void*, wl_keyboard*, uint32_t, int32_t fd, uint32_t) {
            if (fd >= 0) {
                ::close(fd);
            }
        },
    .enter =
        [](void* data, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {
            static_cast<ShortcutTestClient*>(data)->keyboardEntered = true;
        },
    .leave =
        [](void* data, wl_keyboard*, uint32_t, wl_surface*) {
            static_cast<ShortcutTestClient*>(data)->keyboardEntered = false;
        },
    .key =
        [](void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
            auto* c = static_cast<ShortcutTestClient*>(data);
            c->keyEvents.emplace_back(key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
        },
    .modifiers = [](void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { },
    .repeat_info = [](void*, wl_keyboard*, int32_t, int32_t) { },
};

const zwp_keyboard_shortcuts_inhibitor_v1_listener kInhibitorListener = {
    .active =
        [](void* data, zwp_keyboard_shortcuts_inhibitor_v1*) {
            ++static_cast<ShortcutTestClient*>(data)->inhibitorActiveCount;
        },
    .inactive =
        [](void* data, zwp_keyboard_shortcuts_inhibitor_v1*) {
            ++static_cast<ShortcutTestClient*>(data)->inhibitorInactiveCount;
        },
};

void pumpWayland(Compositor& comp, wl_display* clientDpy, int rounds = 6)
{
    for (int i = 0; i < rounds; ++i) {
        if (clientDpy) {
            wl_display_flush(clientDpy);
        }
        comp.display().dispatchPending(5);
        comp.applyCommits();
        comp.display().flushClients();
        if (clientDpy) {
            while (wl_display_prepare_read(clientDpy) != 0) {
                wl_display_dispatch_pending(clientDpy);
            }
            pollfd pfd{};
            pfd.fd = wl_display_get_fd(clientDpy);
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 5) > 0) {
                wl_display_read_events(clientDpy);
            } else {
                wl_display_cancel_read(clientDpy);
            }
            wl_display_dispatch_pending(clientDpy);
        }
    }
}

wl_buffer* createShmBuffer(wl_shm* shm, int32_t width, int32_t height)
{
    const int32_t stride = width * 4;
    const std::size_t size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
    const int fd = ::memfd_create("phosphor-gs-test-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return nullptr;
    }
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
        ::close(fd);
        return nullptr;
    }
    wl_shm_pool* pool = wl_shm_create_pool(shm, fd, static_cast<int32_t>(size));
    ::close(fd);
    if (!pool) {
        return nullptr;
    }
    wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    return buf;
}

bool connectAndMapClient(Compositor& comp, ShortcutTestClient& client)
{
    client.display = wl_display_connect(comp.display().socketName().c_str());
    if (!client.display) {
        return false;
    }
    client.registry = wl_display_get_registry(client.display);
    wl_registry_add_listener(client.registry, &kRegListener, &client);
    pumpWayland(comp, client.display, 6);
    if (!client.compositor || !client.shm || !client.seat || !client.xdgWmBase) {
        return false;
    }
    xdg_wm_base_add_listener(client.xdgWmBase, &kWmBaseListener, &client);
    client.keyboard = wl_seat_get_keyboard(client.seat);
    wl_keyboard_add_listener(client.keyboard, &kKeyboardListener, &client);

    client.surf = wl_compositor_create_surface(client.compositor);
    client.xSurf = xdg_wm_base_get_xdg_surface(client.xdgWmBase, client.surf);
    xdg_surface_add_listener(client.xSurf, &kXdgSurfListener, &client);
    client.xTop = xdg_surface_get_toplevel(client.xSurf);
    xdg_toplevel_add_listener(client.xTop, &kXdgTopListener, &client);
    wl_surface_commit(client.surf);
    pumpWayland(comp, client.display, 6);

    client.shmBuf = createShmBuffer(client.shm, 160, 120);
    if (!client.shmBuf) {
        return false;
    }
    wl_surface_attach(client.surf, client.shmBuf, 0, 0);
    wl_surface_commit(client.surf);
    pumpWayland(comp, client.display, 6);
    return client.keyboardEntered;
}

struct RecordedEvent
{
    std::string kind;
    std::string sessionId;
    std::string shortcutId;
    std::uint64_t timestampMs = 0;
    std::vector<GlobalShortcutEntry> shortcuts;
};

std::unique_ptr<HeadlessBackend> makeHeadlessBackend()
{
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 640;
    spec.height = 480;
    return std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{std::move(spec)});
}

struct ObserverRecorder
{
    std::vector<RecordedEvent> events;

    GlobalShortcutObserver makeObserver() noexcept
    {
        GlobalShortcutObserver obs;
        obs.userData = this;
        obs.onActivated = [](void* data, std::string_view sid, std::string_view id, std::uint64_t ts) {
            auto* self = static_cast<ObserverRecorder*>(data);
            self->events.push_back(RecordedEvent{"activated", std::string(sid), std::string(id), ts, {}});
        };
        obs.onDeactivated = [](void* data, std::string_view sid, std::string_view id, std::uint64_t ts) {
            auto* self = static_cast<ObserverRecorder*>(data);
            self->events.push_back(RecordedEvent{"deactivated", std::string(sid), std::string(id), ts, {}});
        };
        obs.onShortcutsChanged = [](void* data, std::string_view sid, const std::vector<GlobalShortcutEntry>& list) {
            auto* self = static_cast<ObserverRecorder*>(data);
            self->events.push_back(RecordedEvent{"changed", std::string(sid), {}, 0, list});
        };
        return obs;
    }
};

} // namespace

class TestGlobalShortcuts final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testTriggerParsingAndFormatting()
    {
        std::uint32_t mods = ModNone;
        std::uint32_t sym = 0;

        // XDG Shortcuts Specification triggers.
        QVERIFY(parsePortalShortcutTrigger("CTRL+ALT+p", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModCtrl | ModAlt));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_p));
        QCOMPARE(formatPortalShortcutTrigger(mods, sym), std::string("Ctrl+Alt+P"));

        QVERIFY(parsePortalShortcutTrigger("LOGO+SHIFT+F1", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModSuper | ModShift));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_F1));
        QCOMPARE(formatPortalShortcutTrigger(mods, sym), std::string("Super+Shift+F1"));

        QVERIFY(parsePortalShortcutTrigger("SUPER+m", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModSuper));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_m));
        QCOMPARE(formatPortalShortcutTrigger(mods, sym), std::string("Super+M"));

        QVERIFY(parsePortalShortcutTrigger("ALT+space", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModAlt));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_space));
        QCOMPARE(formatPortalShortcutTrigger(mods, sym), std::string("Alt+Space"));

        QVERIFY(parsePortalShortcutTrigger("Control+Mod1+Return", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModCtrl | ModAlt));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_Return));
        QCOMPARE(formatPortalShortcutTrigger(mods, sym), std::string("Ctrl+Alt+Return"));

        QVERIFY(parsePortalShortcutTrigger("Meta+Shift+plus", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModSuper | ModShift));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_plus));

        // Dedicated hardware/function keys are allowed without a non-Shift modifier.
        QVERIFY(parsePortalShortcutTrigger("F13", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModNone));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_F13));
        QCOMPARE(formatPortalShortcutTrigger(mods, sym), std::string("F13"));

        QVERIFY(parsePortalShortcutTrigger("XF86AudioMicMute", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModNone));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_XF86AudioMicMute));

        // GTK accelerator triggers.
        QVERIFY(parsePortalShortcutTrigger("<Control><Alt>p", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModCtrl | ModAlt));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_p));

        QVERIFY(parsePortalShortcutTrigger("<Primary><Shift>F5", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModCtrl | ModShift));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_F5));

        QVERIFY(parsePortalShortcutTrigger("<Super>space", mods, sym));
        QCOMPARE(mods, static_cast<std::uint32_t>(ModSuper));
        QCOMPARE(sym, static_cast<std::uint32_t>(XKB_KEY_space));

        // Invalid, bare-letter, modifier-only, and malformed triggers must be rejected.
        const std::vector<std::string> invalidTriggers = {
            "",
            "   ",
            "p",
            "P",
            "1",
            "space",
            "Return",
            "Escape",
            "Tab",
            "SHIFT+p",
            "SHIFT+1",
            "SHIFT+space",
            "SUPER",
            "CTRL",
            "CTRL+ALT",
            "CTRL+Super_L",
            "CTRL++p",
            "+p",
            "CTRL+",
            "CTRL+ +p",
            "CTRL+CTRL+p",
            "CTRL+CONTROL+p",
            "FOO+p",
            "CAPS+p",
            "<Control>",
            "<Control>Shift",
            "<Control><Ctrl>p",
            "<Control>+p",
            "<Control>p<Alt>",
            "<Controlp",
            "<>p",
            "<Control>a b",
            "CTRL+NotARealKey999",
            "CTRL+ALT+p\n",
            std::string(GlobalShortcutLimits::kMaxTriggerLen + 1, 'a'),
        };
        for (const std::string& bad : invalidTriggers) {
            mods = ModSuper;
            sym = XKB_KEY_a;
            QVERIFY2(!parsePortalShortcutTrigger(bad, mods, sym), bad.c_str());
            QCOMPARE(mods, static_cast<std::uint32_t>(ModNone));
            QCOMPARE(sym, 0u);
        }
    }

    void testRegistryConflictsAndCaps()
    {
        GlobalShortcutRegistry reg;
        ObserverRecorder rec;
        reg.setObserver(rec.makeObserver());

        // Session ID & app ID validation.
        QVERIFY(!reg.createSession("", "org.example.App"));
        QVERIFY(!reg.createSession("bad id", "org.example.App"));
        QVERIFY(!reg.createSession("bad\nid", "org.example.App"));
        QVERIFY(!reg.createSession(std::string(GlobalShortcutLimits::kMaxSessionIdLen + 1, 's'), "app"));
        QVERIFY(!reg.createSession("s1", "bad\napp"));
        QVERIFY(reg.createSession("s1", "")); // Empty appId is allowed for host apps.
        QVERIFY(!reg.createSession("s1", "org.example.Dup")); // Duplicate session ID rejected.
        QVERIFY(reg.createSession("s2", "org.example.Two"));

        // Invalid/empty triggers stay unbound without crashing or failing bindShortcuts.
        std::vector<GlobalShortcutEntry> out;
        QVERIFY(reg.bindShortcuts("s1",
                                  {
                                      GlobalShortcutRequest{"mute", "Mute microphone", "CTRL+ALT+p"},
                                      GlobalShortcutRequest{"bare", "Invalid bare letter", "p"},
                                      GlobalShortcutRequest{"empty", "No preferred trigger", ""},
                                      GlobalShortcutRequest{"dup-trigger", "Same trigger as mute", "<Control><Alt>p"},
                                  },
                                  100, &out));
        QCOMPARE(out.size(), std::size_t{4});
        QVERIFY(out[0].bound);
        QCOMPARE(out[0].triggerDescription, std::string("Ctrl+Alt+P"));
        QVERIFY(!out[1].bound);
        QCOMPARE(out[1].triggerDescription, std::string(""));
        QVERIFY(!out[2].bound);
        QCOMPARE(out[2].triggerDescription, std::string(""));
        QVERIFY(!out[3].bound);
        QCOMPARE(out[3].triggerDescription, std::string(""));

        // Second portal session cannot steal an already-bound trigger.
        std::vector<GlobalShortcutEntry> s2Out;
        QVERIFY(reg.bindShortcuts("s2",
                                  {
                                      GlobalShortcutRequest{"steal", "Try steal", "CTRL+ALT+p"},
                                      GlobalShortcutRequest{"own", "Distinct trigger", "LOGO+SHIFT+F1"},
                                  },
                                  200, &s2Out));
        QCOMPARE(s2Out.size(), std::size_t{2});
        QVERIFY(!s2Out[0].bound);
        QCOMPARE(s2Out[0].triggerDescription, std::string(""));
        QVERIFY(s2Out[1].bound);
        QCOMPARE(s2Out[1].triggerDescription, std::string("Super+Shift+F1"));

        // Duplicate shortcut IDs or over-cap shortcut counts fail atomically.
        QVERIFY(!reg.bindShortcuts("s1",
                                   {
                                       GlobalShortcutRequest{"dup", "One", "ALT+space"},
                                       GlobalShortcutRequest{"dup", "Two", "SUPER+m"},
                                   },
                                   250));
        std::vector<GlobalShortcutEntry> s1Listed;
        QVERIFY(reg.listShortcuts("s1", s1Listed));
        QCOMPARE(s1Listed.size(), std::size_t{4});
        QVERIFY(s1Listed[0].bound);

        std::vector<GlobalShortcutRequest> tooMany;
        tooMany.reserve(GlobalShortcutLimits::kMaxShortcutsPerSession + 1);
        for (std::size_t i = 0; i <= GlobalShortcutLimits::kMaxShortcutsPerSession; ++i) {
            tooMany.push_back(GlobalShortcutRequest{"id-" + std::to_string(i), "Desc", ""});
        }
        QVERIFY(!reg.bindShortcuts("s1", tooMany, 260));

        // Closing s1 frees CTRL+ALT+p so s2 can now claim it on rebind.
        QVERIFY(reg.closeSession("s1", 300));
        QVERIFY(!reg.closeSession("s1", 301));
        QVERIFY(reg.bindShortcuts("s2", {GlobalShortcutRequest{"steal", "Now free", "CTRL+ALT+p"}}, 310, &s2Out));
        QCOMPARE(s2Out.size(), std::size_t{1});
        QVERIFY(s2Out[0].bound);
        QCOMPARE(s2Out[0].triggerDescription, std::string("Ctrl+Alt+P"));

        // Re-binding the same session with the same trigger does not self-conflict.
        QVERIFY(reg.bindShortcuts("s2", {GlobalShortcutRequest{"steal", "Updated desc", "CTRL+ALT+p"}}, 320, &s2Out));
        QCOMPARE(s2Out.size(), std::size_t{1});
        QVERIFY(s2Out[0].bound);
        QCOMPARE(s2Out[0].description, std::string("Updated desc"));

        // Enforce kMaxSessions cap cleanly.
        reg.clearAll(400);
        for (std::size_t i = 0; i < GlobalShortcutLimits::kMaxSessions; ++i) {
            QVERIFY(reg.createSession("cap-" + std::to_string(i), "org.example.Cap"));
        }
        QVERIFY(!reg.createSession("cap-overflow", "org.example.Cap"));
        QCOMPARE(reg.sessionCount(), GlobalShortcutLimits::kMaxSessions);
    }

    void testUserCompositorBindPrecedenceAndReconcile()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        int userBindFired = 0;
        ObserverRecorder rec;
        auto backend = makeHeadlessBackend();
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));

        comp.input().setCommandRunner(
            [](void* data, const std::vector<std::string>&) {
                ++(*static_cast<int*>(data));
            },
            &userBindFired);

        // User compositor bind on Ctrl+Alt+P registered BEFORE portal session binds.
        comp.input().addUserCommandBind("user-ctrl-alt-p", ModCtrl | ModAlt, XKB_KEY_p, {"/bin/true"});
        // Internal compositor shortcut on Super+K.
        comp.input().registerShortcutBind("internal-super-k", ModSuper, XKB_KEY_k);

        comp.globalShortcuts().setObserver(rec.makeObserver());

        QVERIFY(comp.globalShortcuts().createSession("portal-1", "org.example.Portal"));
        std::vector<GlobalShortcutEntry> bound;
        QVERIFY(comp.globalShortcuts().bindShortcuts(
            "portal-1",
            {
                GlobalShortcutRequest{"conflict-user", "Conflicts with user", "CTRL+ALT+p"},
                GlobalShortcutRequest{"conflict-internal", "Conflicts with internal", "SUPER+k"},
                GlobalShortcutRequest{"ok-super-m", "Free trigger", "SUPER+m"},
            },
            10, &bound));
        QCOMPARE(bound.size(), std::size_t{3});
        QVERIFY(!bound[0].bound);
        QCOMPARE(bound[0].triggerDescription, std::string(""));
        QVERIFY(!bound[1].bound);
        QCOMPARE(bound[1].triggerDescription, std::string(""));
        QVERIFY(bound[2].bound);
        QCOMPARE(bound[2].triggerDescription, std::string("Super+M"));

        rec.events.clear();
        // Pressing Ctrl+Alt+P fires the user compositor bind and never activates the portal shortcut.
        comp.injectKey(100, KEY_LEFTCTRL, true);
        comp.injectKey(101, KEY_LEFTALT, true);
        comp.injectKey(102, KEY_P, true);
        comp.injectKey(103, KEY_P, false);
        comp.injectKey(104, KEY_LEFTALT, false);
        comp.injectKey(105, KEY_LEFTCTRL, false);
        QCOMPARE(userBindFired, 1);
        QVERIFY(rec.events.empty());

        // Adding a user bind AFTER the portal bound Super+M still takes precedence at runtime.
        comp.input().addUserCommandBind("user-super-m", ModSuper, XKB_KEY_m, {"/bin/true"});
        comp.injectKey(200, KEY_LEFTMETA, true);
        comp.injectKey(201, KEY_M, true);
        comp.injectKey(202, KEY_M, false);
        comp.injectKey(203, KEY_LEFTMETA, false);
        QCOMPARE(userBindFired, 2);
        QVERIFY(rec.events.empty());

        // Reconciling after config reload unbinds the newly conflicting portal shortcut and notifies.
        comp.reconcileGlobalShortcutConflicts();
        QCOMPARE(rec.events.size(), std::size_t{1});
        QCOMPARE(rec.events[0].kind, std::string("changed"));
        QCOMPARE(rec.events[0].sessionId, std::string("portal-1"));
        QCOMPARE(rec.events[0].shortcuts.size(), std::size_t{3});
        QVERIFY(!rec.events[0].shortcuts[2].bound);
        QCOMPARE(rec.events[0].shortcuts[2].triggerDescription, std::string(""));

        // Registering a conflicting internal shortcut through PhosphorShortcutBackend reconciles immediately.
        QVERIFY(comp.globalShortcuts().bindShortcuts(
            "portal-1", {GlobalShortcutRequest{"ok-alt-space", "Free trigger", "ALT+space"}}, 300, &bound));
        QCOMPARE(bound.size(), std::size_t{1});
        QVERIFY(bound[0].bound);
        rec.events.clear();

        comp.injectKey(310, KEY_LEFTALT, true);
        comp.injectKey(311, KEY_SPACE, true);
        QCOMPARE(rec.events.size(), std::size_t{1});
        QCOMPARE(rec.events[0].kind, std::string("activated"));

        PhosphorShortcutBackend shortcutBackend(&comp);
        const QKeySequence altSpace(Qt::ALT | Qt::Key_Space);
        shortcutBackend.registerShortcut(QStringLiteral("host.alt_space"), altSpace, altSpace,
                                         QStringLiteral("Host Alt+Space"));

        QCOMPARE(rec.events.size(), std::size_t{3});
        QCOMPARE(rec.events[1].kind, std::string("deactivated"));
        QCOMPARE(rec.events[1].shortcutId, std::string("ok-alt-space"));
        QCOMPARE(rec.events[2].kind, std::string("changed"));
        QCOMPARE(rec.events[2].shortcuts.size(), std::size_t{1});
        QVERIFY(!rec.events[2].shortcuts[0].bound);
        QCOMPARE(rec.events[2].shortcuts[0].triggerDescription, std::string(""));

        comp.injectKey(315, KEY_SPACE, false);
        comp.injectKey(316, KEY_LEFTALT, false);
        shortcutBackend.detach();
        comp.shutdown();
    }

    void testEndToEndPressReleaseAndKeyConsumption()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        ObserverRecorder rec;
        auto backend = makeHeadlessBackend();
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));

        ShortcutTestClient client;
        QVERIFY(connectAndMapClient(comp, client));
        client.keyEvents.clear();

        comp.globalShortcuts().setObserver(rec.makeObserver());
        QVERIFY(comp.globalShortcuts().createSession("app-sess", "org.example.Voice"));
        QVERIFY(comp.globalShortcuts().bindShortcuts("app-sess",
                                                     {GlobalShortcutRequest{"ptt", "Push to talk", "CTRL+ALT+p"}}, 10));
        rec.events.clear();

        // Press Ctrl+Alt+P and release P. Portal fires activated and deactivated, and client never sees KEY_P.
        comp.injectKey(1000, KEY_LEFTCTRL, true);
        comp.injectKey(1001, KEY_LEFTALT, true);
        comp.injectKey(1002, KEY_P, true);
        // Duplicate pressed key event (key repeat) must not double-activate.
        comp.injectKey(1020, KEY_P, true);
        comp.injectKey(1050, KEY_P, false);
        comp.injectKey(1051, KEY_LEFTALT, false);
        comp.injectKey(1052, KEY_LEFTCTRL, false);
        pumpWayland(comp, client.display, 4);

        QCOMPARE(rec.events.size(), std::size_t{2});
        QCOMPARE(rec.events[0].kind, std::string("activated"));
        QCOMPARE(rec.events[0].sessionId, std::string("app-sess"));
        QCOMPARE(rec.events[0].shortcutId, std::string("ptt"));
        QCOMPARE(rec.events[0].timestampMs, std::uint64_t{1002});
        QCOMPARE(rec.events[1].kind, std::string("deactivated"));
        QCOMPARE(rec.events[1].sessionId, std::string("app-sess"));
        QCOMPARE(rec.events[1].shortcutId, std::string("ptt"));
        QCOMPARE(rec.events[1].timestampMs, std::uint64_t{1050});

        for (const auto& [code, pressed] : client.keyEvents) {
            QVERIFY2(code != KEY_P, "Portal shortcut keystroke leaked to focused Wayland client");
        }

        // Releasing modifiers or switching XKB layout before key release still matches by evdevKeycode.
        rec.events.clear();
        client.keyEvents.clear();
        KeyboardConfig dualLayout = comp.input().keyboardConfig();
        dualLayout.layout = "us,ru";
        QVERIFY(comp.setKeyboardConfig(dualLayout));
        comp.injectKey(2000, KEY_LEFTCTRL, true);
        comp.injectKey(2001, KEY_LEFTALT, true);
        comp.injectKey(2002, KEY_P, true);
        comp.injectKey(2010, KEY_LEFTCTRL, false);
        comp.injectKey(2011, KEY_LEFTALT, false);
        (void)comp.input().keymap().setActiveGroup(1);
        QCOMPARE(rec.events.size(), std::size_t{1});
        QCOMPARE(rec.events[0].kind, std::string("activated"));
        comp.injectKey(2020, KEY_P, false);
        pumpWayland(comp, client.display, 4);
        QCOMPARE(rec.events.size(), std::size_t{2});
        QCOMPARE(rec.events[1].kind, std::string("deactivated"));
        QCOMPARE(rec.events[1].timestampMs, std::uint64_t{2020});
        for (const auto& [code, pressed] : client.keyEvents) {
            QVERIFY(code != KEY_P);
        }
        (void)comp.input().keymap().setActiveGroup(0);

        // Normal unbound keys still reach the focused Wayland client.
        client.keyEvents.clear();
        comp.injectKey(3000, KEY_A, true);
        comp.injectKey(3010, KEY_A, false);
        pumpWayland(comp, client.display, 4);
        QCOMPARE(client.keyEvents.size(), std::size_t{2});
        QCOMPARE(client.keyEvents[0].first, static_cast<std::uint32_t>(KEY_A));
        QCOMPARE(client.keyEvents[0].second, true);
        QCOMPARE(client.keyEvents[1].first, static_cast<std::uint32_t>(KEY_A));
        QCOMPARE(client.keyEvents[1].second, false);

        comp.shutdown();
    }

    void testSessionLockSubmapInhibitAndCloseWhileHeld()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        ObserverRecorder rec;
        auto backend = makeHeadlessBackend();
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));

        ShortcutTestClient client;
        QVERIFY(connectAndMapClient(comp, client));

        comp.globalShortcuts().setObserver(rec.makeObserver());
        QVERIFY(comp.globalShortcuts().createSession("sess-lock", "org.example.LockTest"));
        QVERIFY(comp.globalShortcuts().bindShortcuts("sess-lock",
                                                     {GlobalShortcutRequest{"ptt", "Push to talk", "CTRL+ALT+p"}}, 10));
        rec.events.clear();

        // 1. Session lock while shortcut is held deactivates immediately and suppresses presses while locked.
        comp.injectKey(100, KEY_LEFTCTRL, true);
        comp.injectKey(101, KEY_LEFTALT, true);
        comp.injectKey(102, KEY_P, true);
        QCOMPARE(rec.events.size(), std::size_t{1});
        QCOMPARE(rec.events[0].kind, std::string("activated"));
        QCOMPARE(comp.globalShortcuts().activeHeldCount(), std::size_t{1});

        comp.setSessionLocked(true);
        QCOMPARE(comp.globalShortcuts().activeHeldCount(), std::size_t{0});
        QCOMPARE(rec.events.size(), std::size_t{2});
        QCOMPARE(rec.events[1].kind, std::string("deactivated"));

        // Releasing P while locked must not double-deactivate or leak to client.
        client.keyEvents.clear();
        comp.injectKey(110, KEY_P, false);
        comp.injectKey(111, KEY_LEFTALT, false);
        comp.injectKey(112, KEY_LEFTCTRL, false);
        pumpWayland(comp, client.display, 4);
        QCOMPARE(rec.events.size(), std::size_t{2});
        for (const auto& [code, pressed] : client.keyEvents) {
            QVERIFY2(code != KEY_P, "Suppressed key release leaked while session locked");
        }

        // Pressing Ctrl+Alt+P while locked must not fire portal shortcut.
        comp.injectKey(120, KEY_LEFTCTRL, true);
        comp.injectKey(121, KEY_LEFTALT, true);
        comp.injectKey(122, KEY_P, true);
        comp.injectKey(123, KEY_P, false);
        comp.injectKey(124, KEY_LEFTALT, false);
        comp.injectKey(125, KEY_LEFTCTRL, false);
        QCOMPARE(rec.events.size(), std::size_t{2});

        comp.setSessionLocked(false);

        // 2. Active named submap blocks portal shortcuts.
        rec.events.clear();
        comp.input().setActiveSubmap("resize");
        comp.injectKey(200, KEY_LEFTCTRL, true);
        comp.injectKey(201, KEY_LEFTALT, true);
        comp.injectKey(202, KEY_P, true);
        comp.injectKey(203, KEY_P, false);
        comp.injectKey(204, KEY_LEFTALT, false);
        comp.injectKey(205, KEY_LEFTCTRL, false);
        QVERIFY(rec.events.empty());
        comp.input().setActiveSubmap({});

        // 3. Exclusive overlay keyboard grab blocks portal shortcuts.
        bool overlayExclusive = true;
        OverlayInputHooks overlayHooks;
        overlayHooks.userData = &overlayExclusive;
        overlayHooks.hasExclusiveKeyboard = [](void* data) -> bool {
            return *static_cast<bool*>(data);
        };
        overlayHooks.onKey = [](void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::string_view,
                                bool) -> bool {
            return true;
        };
        comp.setOverlayInputHooks(overlayHooks);
        comp.injectKey(250, KEY_LEFTCTRL, true);
        comp.injectKey(251, KEY_LEFTALT, true);
        comp.injectKey(252, KEY_P, true);
        comp.injectKey(253, KEY_P, false);
        comp.injectKey(254, KEY_LEFTALT, false);
        comp.injectKey(255, KEY_LEFTCTRL, false);
        QVERIFY(rec.events.empty());
        comp.setOverlayInputHooks(OverlayInputHooks{});

        // 4. Wayland keyboard shortcuts inhibitor blocks portal shortcuts and delivers key to client.
        QVERIFY(client.inhibitMgr != nullptr);
        client.inhibitor =
            zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(client.inhibitMgr, client.surf, client.seat);
        zwp_keyboard_shortcuts_inhibitor_v1_add_listener(client.inhibitor, &kInhibitorListener, &client);
        pumpWayland(comp, client.display, 6);
        QVERIFY(client.inhibitorActiveCount >= 1);

        client.keyEvents.clear();
        comp.injectKey(300, KEY_LEFTCTRL, true);
        comp.injectKey(301, KEY_LEFTALT, true);
        comp.injectKey(302, KEY_P, true);
        comp.injectKey(303, KEY_P, false);
        comp.injectKey(304, KEY_LEFTALT, false);
        comp.injectKey(305, KEY_LEFTCTRL, false);
        pumpWayland(comp, client.display, 4);
        QVERIFY(rec.events.empty());
        bool clientSawP = false;
        for (const auto& [code, pressed] : client.keyEvents) {
            if (code == KEY_P && pressed) {
                clientSawP = true;
            }
        }
        QVERIFY(clientSawP);

        zwp_keyboard_shortcuts_inhibitor_v1_destroy(client.inhibitor);
        client.inhibitor = nullptr;
        pumpWayland(comp, client.display, 6);

        // 5. Re-binding a session while held deactivates first, then emits shortcutsChanged.
        rec.events.clear();
        comp.injectKey(400, KEY_LEFTCTRL, true);
        comp.injectKey(401, KEY_LEFTALT, true);
        comp.injectKey(402, KEY_P, true);
        QCOMPARE(rec.events.size(), std::size_t{1});
        QCOMPARE(rec.events[0].kind, std::string("activated"));

        QVERIFY(comp.globalShortcuts().bindShortcuts("sess-lock",
                                                     {GlobalShortcutRequest{"ptt2", "Rebound", "ALT+space"}}, 405));
        QCOMPARE(rec.events.size(), std::size_t{3});
        QCOMPARE(rec.events[1].kind, std::string("deactivated"));
        QCOMPARE(rec.events[1].shortcutId, std::string("ptt"));
        QCOMPARE(rec.events[2].kind, std::string("changed"));
        comp.injectKey(406, KEY_P, false);
        comp.injectKey(407, KEY_LEFTALT, false);
        comp.injectKey(408, KEY_LEFTCTRL, false);
        QCOMPARE(rec.events.size(), std::size_t{3});

        // 6. Closing a session while its shortcut is held immediately emits deactivated and suppresses key release.
        rec.events.clear();
        client.keyEvents.clear();
        comp.injectKey(500, KEY_LEFTALT, true);
        comp.injectKey(501, KEY_SPACE, true);
        QCOMPARE(rec.events.size(), std::size_t{1});
        QCOMPARE(rec.events[0].kind, std::string("activated"));

        QVERIFY(comp.globalShortcuts().closeSession("sess-lock", 505));
        QCOMPARE(rec.events.size(), std::size_t{2});
        QCOMPARE(rec.events[1].kind, std::string("deactivated"));
        QCOMPARE(rec.events[1].shortcutId, std::string("ptt2"));
        QCOMPARE(rec.events[1].timestampMs, std::uint64_t{505});

        comp.injectKey(510, KEY_SPACE, false);
        comp.injectKey(511, KEY_LEFTALT, false);
        pumpWayland(comp, client.display, 4);
        QCOMPARE(rec.events.size(), std::size_t{2});
        for (const auto& [code, pressed] : client.keyEvents) {
            QVERIFY2(code != KEY_SPACE, "Suppressed key release leaked after session close");
        }

        // 7. releaseAllPressedInput() cleanly deactivates held portal shortcuts.
        QVERIFY(comp.globalShortcuts().createSession("sess-vt", "org.example.Vt"));
        QVERIFY(comp.globalShortcuts().bindShortcuts("sess-vt", {GlobalShortcutRequest{"hold", "Hold test", "SUPER+m"}},
                                                     550));
        rec.events.clear();
        comp.injectKey(600, KEY_LEFTMETA, true);
        comp.injectKey(601, KEY_M, true);
        QCOMPARE(rec.events.size(), std::size_t{1});
        QCOMPARE(comp.globalShortcuts().activeHeldCount(), std::size_t{1});
        comp.releaseAllPressedInput(610);
        QCOMPARE(comp.globalShortcuts().activeHeldCount(), std::size_t{0});
        QCOMPARE(rec.events.size(), std::size_t{2});
        QCOMPARE(rec.events[1].kind, std::string("deactivated"));
        QCOMPARE(rec.events[1].timestampMs, std::uint64_t{610});

        comp.shutdown();
    }

    void testIpcRoundTripAndBroadcastEvents()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        auto backend = makeHeadlessBackend();
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));

        PhosphorIpc::IpcRouter router;
        ShortcutsIpcTarget target(&comp, &router);
        QVERIFY(router.registerTarget(QStringLiteral("shortcuts"), &target));

        const QString sockPath = env.dir.filePath(QStringLiteral("phosphor-shortcuts.sock"));
        QVERIFY(router.start(sockPath));

        struct WireEvent
        {
            QString target;
            QString signalName;
            QJsonArray args;
        };
        std::vector<WireEvent> wireEvents;

        PhosphorIpc::IpcClient client;
        QSignalSpy connectedSpy(&client, &PhosphorIpc::IpcClient::connected);
        QVERIFY(client.connectToServer(sockPath));
        QTRY_COMPARE_WITH_TIMEOUT(connectedSpy.count(), 1, 2000);

        QObject::connect(&client, &PhosphorIpc::IpcClient::eventReceived, &client,
                         [&](qint64, const QString& tgt, const QString& sig, const QJsonArray& args) {
                             wireEvents.push_back(WireEvent{tgt, sig, args});
                         });

        auto call = [&](const QString& verb, const QJsonArray& args = {}) -> std::optional<PhosphorIpc::IpcReply> {
            PhosphorIpc::IpcReply reply;
            bool done = false;
            QEventLoop loop;
            QTimer timer;
            timer.setSingleShot(true);
            QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
            timer.start(2000);
            client.call(QStringLiteral("shortcuts"), verb, args, [&](const PhosphorIpc::IpcReply& r) {
                reply = r;
                done = true;
                loop.quit();
            });
            if (!done) {
                loop.exec();
            }
            if (!done) {
                return std::nullopt;
            }
            return reply;
        };

        auto subscribe = [&](const QString& signalName) -> bool {
            bool ok = false;
            bool done = false;
            QEventLoop loop;
            QTimer timer;
            timer.setSingleShot(true);
            QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
            timer.start(2000);
            client.subscribe(QStringLiteral("shortcuts"), signalName, [&](const PhosphorIpc::IpcReply& r) {
                ok = !r.isError();
                done = true;
                loop.quit();
            });
            if (!done) {
                loop.exec();
            }
            return done && ok;
        };

        QVERIFY(subscribe(QStringLiteral("activated")));
        QVERIFY(subscribe(QStringLiteral("deactivated")));
        QVERIFY(subscribe(QStringLiteral("shortcutsChanged")));

        // createSession
        const auto createRes =
            call(QStringLiteral("createSession"), QJsonArray{QStringLiteral("sess-ipc-1"), QStringLiteral("org.demo")});
        QVERIFY(createRes.has_value());
        QVERIFY2(!createRes->isError(), qPrintable(createRes->errorMessage));
        QCOMPARE(createRes->result.toBool(), true);

        // sessions()
        const auto sessionsRes = call(QStringLiteral("sessions"));
        QVERIFY(sessionsRes.has_value());
        QVERIFY(!sessionsRes->isError());
        const QJsonArray sessionsArr = sessionsRes->result.toArray();
        QCOMPARE(sessionsArr.size(), 1);
        QCOMPARE(sessionsArr[0].toObject().value(QLatin1String("sessionId")).toString(), QStringLiteral("sess-ipc-1"));
        QCOMPARE(sessionsArr[0].toObject().value(QLatin1String("appId")).toString(), QStringLiteral("org.demo"));

        // bind()
        const QJsonArray reqShortcuts{
            QJsonObject{
                {QStringLiteral("id"), QStringLiteral("ptt")},
                {QStringLiteral("description"), QStringLiteral("Push to Talk")},
                {QStringLiteral("preferredTrigger"), QStringLiteral("CTRL+ALT+p")},
            },
            QJsonObject{
                {QStringLiteral("id"), QStringLiteral("invalid-bare")},
                {QStringLiteral("description"), QStringLiteral("Bare key")},
                {QStringLiteral("preferredTrigger"), QStringLiteral("p")},
            },
        };
        const auto bindRes = call(QStringLiteral("bind"), QJsonArray{QStringLiteral("sess-ipc-1"), reqShortcuts});
        QVERIFY(bindRes.has_value());
        QVERIFY2(!bindRes->isError(), qPrintable(bindRes->errorMessage));
        const QJsonArray boundArr = bindRes->result.toArray();
        QCOMPARE(boundArr.size(), 2);
        QCOMPARE(boundArr[0].toObject().value(QLatin1String("id")).toString(), QStringLiteral("ptt"));
        QCOMPARE(boundArr[0].toObject().value(QLatin1String("description")).toString(), QStringLiteral("Push to Talk"));
        QCOMPARE(boundArr[0].toObject().value(QLatin1String("triggerDescription")).toString(),
                 QStringLiteral("Ctrl+Alt+P"));
        QCOMPARE(boundArr[0].toObject().value(QLatin1String("preferredTrigger")).toString(),
                 QStringLiteral("CTRL+ALT+p"));
        QCOMPARE(boundArr[0].toObject().value(QLatin1String("bound")).toBool(), true);
        QCOMPARE(boundArr[1].toObject().value(QLatin1String("bound")).toBool(), false);
        QCOMPARE(boundArr[1].toObject().value(QLatin1String("triggerDescription")).toString(), QString());

        // shortcutsChanged broadcast arrives on the client.
        QTRY_VERIFY_WITH_TIMEOUT(wireEvents.size() >= 1, 2000);
        QCOMPARE(wireEvents[0].target, QStringLiteral("shortcuts"));
        QCOMPARE(wireEvents[0].signalName, QStringLiteral("shortcutsChanged"));
        QCOMPARE(wireEvents[0].args.size(), 1);
        const QJsonObject changedObj = wireEvents[0].args[0].toObject();
        QCOMPARE(changedObj.value(QLatin1String("sessionId")).toString(), QStringLiteral("sess-ipc-1"));
        QCOMPARE(changedObj.value(QLatin1String("shortcuts")).toArray().size(), 2);

        // list()
        const auto listRes = call(QStringLiteral("list"), QJsonArray{QStringLiteral("sess-ipc-1")});
        QVERIFY(listRes.has_value());
        QVERIFY(!listRes->isError());
        QCOMPARE(listRes->result.toArray().size(), 2);

        // Trigger press + release fires shortcuts.activated and shortcuts.deactivated over IPC.
        wireEvents.clear();
        comp.injectKey(7000, KEY_LEFTCTRL, true);
        comp.injectKey(7001, KEY_LEFTALT, true);
        comp.injectKey(7002, KEY_P, true);
        comp.injectKey(7055, KEY_P, false);
        comp.injectKey(7056, KEY_LEFTALT, false);
        comp.injectKey(7057, KEY_LEFTCTRL, false);

        QTRY_COMPARE_WITH_TIMEOUT(wireEvents.size(), std::size_t{2}, 2000);
        QCOMPARE(wireEvents[0].signalName, QStringLiteral("activated"));
        QCOMPARE(wireEvents[0].args.size(), 1);
        QCOMPARE(wireEvents[0].args[0].toObject().value(QLatin1String("sessionId")).toString(),
                 QStringLiteral("sess-ipc-1"));
        QCOMPARE(wireEvents[0].args[0].toObject().value(QLatin1String("shortcutId")).toString(), QStringLiteral("ptt"));
        QCOMPARE(wireEvents[0].args[0].toObject().value(QLatin1String("timestamp")).toInteger(), qint64{7002});

        QCOMPARE(wireEvents[1].signalName, QStringLiteral("deactivated"));
        QCOMPARE(wireEvents[1].args.size(), 1);
        QCOMPARE(wireEvents[1].args[0].toObject().value(QLatin1String("sessionId")).toString(),
                 QStringLiteral("sess-ipc-1"));
        QCOMPARE(wireEvents[1].args[0].toObject().value(QLatin1String("shortcutId")).toString(), QStringLiteral("ptt"));
        QCOMPARE(wireEvents[1].args[0].toObject().value(QLatin1String("timestamp")).toInteger(), qint64{7055});

        // 1-arg createSession and preferred_trigger snake_case alias work over IPC.
        const auto oneArgCreate = call(QStringLiteral("createSession"), QJsonArray{QStringLiteral("sess-ipc-snake")});
        QVERIFY(oneArgCreate.has_value());
        QVERIFY2(!oneArgCreate->isError(), qPrintable(oneArgCreate->errorMessage));
        QCOMPARE(oneArgCreate->result.toBool(), true);
        const auto snakeBind =
            call(QStringLiteral("bind"),
                 QJsonArray{QStringLiteral("sess-ipc-snake"),
                            QJsonArray{QJsonObject{
                                {QStringLiteral("id"), QStringLiteral("mute")},
                                {QStringLiteral("description"), QStringLiteral("Mute")},
                                {QStringLiteral("preferred_trigger"), QStringLiteral("LOGO+SHIFT+F1")},
                            }}});
        QVERIFY(snakeBind.has_value());
        QVERIFY2(!snakeBind->isError(), qPrintable(snakeBind->errorMessage));
        const QJsonArray snakeArr = snakeBind->result.toArray();
        QCOMPARE(snakeArr.size(), 1);
        QCOMPARE(snakeArr[0].toObject().value(QLatin1String("bound")).toBool(), true);
        QCOMPARE(snakeArr[0].toObject().value(QLatin1String("triggerDescription")).toString(),
                 QStringLiteral("Super+Shift+F1"));
        const auto closeSnake = call(QStringLiteral("closeSession"), QJsonArray{QStringLiteral("sess-ipc-snake")});
        QVERIFY(closeSnake.has_value());
        QVERIFY(!closeSnake->isError());

        // Validation and error replies on malformed, unknown, or over-cap calls.
        auto expectError = [&](const QString& verb, const QJsonArray& args) {
            const auto res = call(verb, args);
            QVERIFY2(res.has_value(), qPrintable(verb));
            QVERIFY2(res->isError(), qPrintable(verb));
        };
        expectError(QStringLiteral("createSession"), QJsonArray{QStringLiteral(""), QStringLiteral("app")});
        expectError(QStringLiteral("createSession"), QJsonArray{QStringLiteral("has space"), QStringLiteral("app")});
        expectError(QStringLiteral("createSession"), QJsonArray{QStringLiteral("sess-ipc-1"), QStringLiteral("dup")});
        expectError(QStringLiteral("closeSession"), QJsonArray{QStringLiteral("no-such-session")});
        expectError(QStringLiteral("list"), QJsonArray{QStringLiteral("no-such-session")});
        expectError(QStringLiteral("bind"), QJsonArray{QStringLiteral("no-such-session"), QJsonArray{}});
        expectError(QStringLiteral("bind"), QJsonArray{QStringLiteral("sess-ipc-1"), QJsonArray{QStringLiteral("x")}});
        expectError(QStringLiteral("bind"),
                    QJsonArray{QStringLiteral("sess-ipc-1"),
                               QJsonArray{QJsonObject{{QStringLiteral("description"), QStringLiteral("missing id")}}}});
        expectError(QStringLiteral("bind"),
                    QJsonArray{QStringLiteral("sess-ipc-1"),
                               QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("x")},
                                                      {QStringLiteral("description"), 123}}}});
        expectError(QStringLiteral("bind"),
                    QJsonArray{QStringLiteral("sess-ipc-1"),
                               QJsonArray{
                                   QJsonObject{{QStringLiteral("id"), QStringLiteral("dup")}},
                                   QJsonObject{{QStringLiteral("id"), QStringLiteral("dup")}},
                               }});

        // Over-cap shortcuts list fails with error reply.
        QJsonArray overCapShortcuts;
        for (std::size_t i = 0; i <= GlobalShortcutLimits::kMaxShortcutsPerSession; ++i) {
            overCapShortcuts.append(QJsonObject{{QStringLiteral("id"), QStringLiteral("s-%1").arg(i)}});
        }
        expectError(QStringLiteral("bind"), QJsonArray{QStringLiteral("sess-ipc-1"), overCapShortcuts});

        // closeSession removes session.
        const auto closeRes = call(QStringLiteral("closeSession"), QJsonArray{QStringLiteral("sess-ipc-1")});
        QVERIFY(closeRes.has_value());
        QVERIFY(!closeRes->isError());
        QCOMPARE(closeRes->result.toBool(), true);
        const auto afterCloseSessions = call(QStringLiteral("sessions"));
        QVERIFY(afterCloseSessions.has_value());
        QVERIFY(!afterCloseSessions->isError());
        QCOMPARE(afterCloseSessions->result.toArray().size(), 0);

        // Over-cap sessions fails with error reply.
        for (std::size_t i = 0; i < GlobalShortcutLimits::kMaxSessions; ++i) {
            const auto r = call(QStringLiteral("createSession"),
                                QJsonArray{QStringLiteral("cap-%1").arg(i), QStringLiteral("app")});
            QVERIFY(r.has_value());
            QVERIFY(!r->isError());
        }
        const auto overflowRes =
            call(QStringLiteral("createSession"), QJsonArray{QStringLiteral("cap-extra"), QStringLiteral("app")});
        QVERIFY(overflowRes.has_value());
        QVERIFY(overflowRes->isError());

        // Free one slot so peerClient can create a session while client is still connected,
        // then verify disconnecting client closes only client's sessions and keeps peer-sess intact.
        const auto freeSlot = call(QStringLiteral("closeSession"), QJsonArray{QStringLiteral("cap-0")});
        QVERIFY(freeSlot.has_value());
        QVERIFY(!freeSlot->isError());
        QCOMPARE(comp.globalShortcuts().sessionCount(), GlobalShortcutLimits::kMaxSessions - 1);

        PhosphorIpc::IpcClient peerClient;
        QSignalSpy peerConnected(&peerClient, &PhosphorIpc::IpcClient::connected);
        QVERIFY(peerClient.connectToServer(sockPath));
        QTRY_COMPARE_WITH_TIMEOUT(peerConnected.count(), 1, 2000);

        {
            PhosphorIpc::IpcReply peerCreate;
            bool done = false;
            QEventLoop loop;
            peerClient.call(QStringLiteral("shortcuts"), QStringLiteral("createSession"),
                            QJsonArray{QStringLiteral("peer-sess"), QStringLiteral("org.peer")},
                            [&](const PhosphorIpc::IpcReply& r) {
                                peerCreate = r;
                                done = true;
                                loop.quit();
                            });
            if (!done) {
                QTimer::singleShot(2000, &loop, &QEventLoop::quit);
                loop.exec();
            }
            QVERIFY(done);
            QVERIFY(!peerCreate.isError());
            QCOMPARE(comp.globalShortcuts().sessionCount(), GlobalShortcutLimits::kMaxSessions);
        }

        client.close();
        QTRY_COMPARE_WITH_TIMEOUT(comp.globalShortcuts().sessionCount(), std::size_t{1}, 2000);
        QVERIFY(comp.globalShortcuts().hasSession("peer-sess"));

        peerClient.close();
        QTRY_COMPARE_WITH_TIMEOUT(comp.globalShortcuts().sessionCount(), std::size_t{0}, 2000);

        router.stop();
        router.unregisterTarget(QStringLiteral("shortcuts"), &target);
        comp.shutdown();
    }

    void testReentrantObserverCallbacks()
    {
        // 1. Clearing the observer mid-batch inside onDeactivated stops remaining callbacks safely.
        {
            GlobalShortcutRegistry reg;
            struct ClearDeactCtx
            {
                GlobalShortcutRegistry* reg = nullptr;
                int count = 0;
            } ctx{&reg, 0};

            GlobalShortcutObserver obs;
            obs.userData = &ctx;
            obs.onDeactivated = [](void* data, std::string_view, std::string_view, std::uint64_t) {
                auto* c = static_cast<ClearDeactCtx*>(data);
                ++c->count;
                c->reg->setObserver(GlobalShortcutObserver{});
            };
            reg.setObserver(obs);

            QVERIFY(reg.createSession("s1", "app1"));
            QVERIFY(reg.bindShortcuts("s1",
                                      {
                                          GlobalShortcutRequest{"a", "A", "CTRL+ALT+a"},
                                          GlobalShortcutRequest{"b", "B", "CTRL+ALT+b"},
                                      },
                                      10));
            QVERIFY(reg.handleKeyPress(KEY_A, ModCtrl | ModAlt, XKB_KEY_a, XKB_KEY_a, 20));
            QVERIFY(reg.handleKeyPress(KEY_B, ModCtrl | ModAlt, XKB_KEY_b, XKB_KEY_b, 21));
            QCOMPARE(reg.activeHeldCount(), std::size_t{2});

            reg.deactivateAllHeld(30);
            QCOMPARE(ctx.count, 1);
            QCOMPARE(reg.activeHeldCount(), std::size_t{0});
        }

        // 2. Clearing the observer mid-batch inside onShortcutsChanged during reconcileCompositorConflicts stops
        // safely.
        {
            GlobalShortcutRegistry reg;
            bool conflictAll = false;
            reg.setConflictChecker(
                [](void* data, std::uint32_t, std::uint32_t) -> bool {
                    return *static_cast<bool*>(data);
                },
                &conflictAll);

            struct ClearChangedCtx
            {
                GlobalShortcutRegistry* reg = nullptr;
                int changedCount = 0;
            } ctx{&reg, 0};

            GlobalShortcutObserver obs;
            obs.userData = &ctx;
            obs.onShortcutsChanged = [](void* data, std::string_view, const std::vector<GlobalShortcutEntry>&) {
                auto* c = static_cast<ClearChangedCtx*>(data);
                ++c->changedCount;
                c->reg->setObserver(GlobalShortcutObserver{});
            };
            reg.setObserver(obs);

            QVERIFY(reg.createSession("s1", "app1"));
            QVERIFY(reg.createSession("s2", "app2"));
            QVERIFY(reg.bindShortcuts("s1", {GlobalShortcutRequest{"a", "A", "CTRL+ALT+a"}}, 10));
            QVERIFY(reg.bindShortcuts("s2", {GlobalShortcutRequest{"b", "B", "CTRL+ALT+b"}}, 11));
            ctx.changedCount = 0;
            reg.setObserver(obs);

            conflictAll = true;
            reg.reconcileCompositorConflicts(40);
            QCOMPARE(ctx.changedCount, 1);
        }

        // 3. Re-entrant session mutation during closeSession and bindShortcuts onDeactivated leaves state consistent.
        {
            GlobalShortcutRegistry reg;
            struct MutateCtx
            {
                GlobalShortcutRegistry* reg = nullptr;
                bool recreateOnClose = false;
                bool closeOnRebind = false;
                int deactivatedCount = 0;
                int changedCount = 0;
            } ctx{&reg, false, false, 0, 0};

            GlobalShortcutObserver obs;
            obs.userData = &ctx;
            obs.onDeactivated = [](void* data, std::string_view sid, std::string_view, std::uint64_t ts) {
                auto* c = static_cast<MutateCtx*>(data);
                ++c->deactivatedCount;
                if (c->recreateOnClose) {
                    c->recreateOnClose = false;
                    // Session was already erased before onDeactivated, so re-creating it succeeds and stays intact.
                    (void)c->reg->createSession(sid, "recreated");
                }
                if (c->closeOnRebind) {
                    c->closeOnRebind = false;
                    (void)c->reg->closeSession(sid, ts);
                }
            };
            obs.onShortcutsChanged = [](void* data, std::string_view, const std::vector<GlobalShortcutEntry>&) {
                ++static_cast<MutateCtx*>(data)->changedCount;
            };
            reg.setObserver(obs);

            QVERIFY(reg.createSession("re-sess", "orig"));
            QVERIFY(reg.bindShortcuts("re-sess", {GlobalShortcutRequest{"a", "A", "CTRL+ALT+a"}}, 10));
            QVERIFY(reg.handleKeyPress(KEY_A, ModCtrl | ModAlt, XKB_KEY_a, XKB_KEY_a, 15));

            ctx.recreateOnClose = true;
            QVERIFY(reg.closeSession("re-sess", 20));
            QCOMPARE(ctx.deactivatedCount, 1);
            // Recreated session must still exist and not be erased by closeSession returning.
            QVERIFY(reg.hasSession("re-sess"));
            const auto infos = reg.sessions();
            QCOMPARE(infos.size(), std::size_t{1});
            QCOMPARE(infos[0].appId, std::string("recreated"));

            QVERIFY(reg.bindShortcuts("re-sess", {GlobalShortcutRequest{"b", "B", "CTRL+ALT+b"}}, 25));
            QVERIFY(reg.handleKeyPress(KEY_B, ModCtrl | ModAlt, XKB_KEY_b, XKB_KEY_b, 30));
            ctx.changedCount = 0;
            ctx.closeOnRebind = true;
            std::vector<GlobalShortcutEntry> out;
            QVERIFY(reg.bindShortcuts("re-sess", {GlobalShortcutRequest{"c", "C", "SUPER+m"}}, 35, &out));
            QCOMPARE(out.size(), std::size_t{1});
            QCOMPARE(out[0].id, std::string("c"));
            QCOMPARE(ctx.deactivatedCount, 2);
            QCOMPARE(ctx.changedCount, 1);
            QVERIFY(!reg.hasSession("re-sess"));
        }
    }
};

QTEST_GUILESS_MAIN(TestGlobalShortcuts)

#include "test_global_shortcuts.moc"
