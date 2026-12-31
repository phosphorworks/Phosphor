// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>

#include "xdg-shell-client-protocol.h"

#include <QStringList>
#include <QTemporaryDir>
#include <QTest>

#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Phosphor;

namespace {

constexpr std::uint32_t Copy = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
constexpr std::uint32_t Move = WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;

/// A program with one window. It writes down what it hears of the keyboard and of a drag, in the order of the events.
class Program
{
public:
    Program() = default;
    Program(const Program&) = delete;
    Program& operator=(const Program&) = delete;

    ~Program()
    {
        disconnect();
    }

    bool open(Compositor& comp, const char* appId, const RectI& place, bool hasKeyboard = true)
    {
        m_hasKeyboard = hasKeyboard;
        m_display = wl_display_connect(comp.display().socketName().c_str());
        if (!m_display) {
            return false;
        }
        static const wl_registry_listener kRegistry = {
            .global =
                [](void* d, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t) {
                    static_cast<Program*>(d)->bind(registry, name, interface);
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        m_registry = wl_display_get_registry(m_display);
        wl_registry_add_listener(m_registry, &kRegistry, this);
        pump(comp);
        if (!m_compositor || !m_shm || !m_seat || !m_wmBase || !m_dataManager) {
            return false;
        }
        m_device = wl_data_device_manager_get_data_device(m_dataManager, m_seat);
        wl_data_device_add_listener(m_device, &DeviceListener, this);
        return openWindow(comp, appId, place);
    }

    void pump(Compositor& comp)
    {
        for (int i = 0; i < 4 && m_display; ++i) {
            wl_display_flush(m_display);
            comp.display().dispatchPending(0);
            comp.display().flushClients();
            wl_display_dispatch_pending(m_display);
            if (wl_display_prepare_read(m_display) == 0) {
                pollfd ready{.fd = wl_display_get_fd(m_display), .events = POLLIN, .revents = 0};
                if (::poll(&ready, 1, 0) > 0) {
                    wl_display_read_events(m_display);
                } else {
                    wl_display_cancel_read(m_display);
                }
                wl_display_dispatch_pending(m_display);
            }
        }
    }

    /// Starts a drag of the last press.
    void startDrag(std::uint32_t actions)
    {
        static const wl_data_source_listener kSource = {
            .target = [](void*, wl_data_source*, const char*) { },
            .send =
                [](void*, wl_data_source*, const char*, std::int32_t fd) {
                    ::close(fd);
                },
            .cancelled =
                [](void* d, wl_data_source*) {
                    static_cast<Program*>(d)->events.append(QStringLiteral("source cancelled"));
                },
            .dnd_drop_performed = [](void*, wl_data_source*) { },
            .dnd_finished = [](void*, wl_data_source*) { },
            .action =
                [](void* d, wl_data_source*, std::uint32_t action) {
                    static_cast<Program*>(d)->events.append(QStringLiteral("source action %1").arg(action));
                },
        };
        m_source = wl_data_device_manager_create_data_source(m_dataManager);
        wl_data_source_add_listener(m_source, &kSource, this);
        wl_data_source_offer(m_source, "text/uri-list");
        wl_data_source_set_actions(m_source, actions);
        wl_data_device_start_drag(m_device, m_source, m_surface, nullptr, m_buttonSerial);
    }

    void endSource()
    {
        wl_data_source_destroy(std::exchange(m_source, nullptr));
    }

    void releaseDevice()
    {
        wl_data_device_release(std::exchange(m_device, nullptr));
    }

    void closeWindow()
    {
        xdg_toplevel_destroy(std::exchange(m_toplevel, nullptr));
        xdg_surface_destroy(std::exchange(m_xdgSurface, nullptr));
        wl_surface_destroy(std::exchange(m_surface, nullptr));
    }

    void disconnect()
    {
        if (!m_display) {
            return;
        }
        const auto drop = [](auto*& proxy, auto destroy) {
            if (proxy) {
                destroy(std::exchange(proxy, nullptr));
            }
        };
        for (wl_data_offer* const offer : m_offers) {
            wl_data_offer_destroy(offer);
        }
        m_offers.clear();
        drop(m_source, wl_data_source_destroy);
        drop(m_device, wl_data_device_release);
        drop(m_toplevel, xdg_toplevel_destroy);
        drop(m_xdgSurface, xdg_surface_destroy);
        drop(m_surface, wl_surface_destroy);
        drop(m_buffer, wl_buffer_destroy);
        drop(m_dataManager, wl_data_device_manager_destroy);
        drop(m_wmBase, xdg_wm_base_destroy);
        drop(m_keyboard, wl_keyboard_destroy);
        drop(m_pointer, wl_pointer_destroy);
        drop(m_seat, wl_seat_destroy);
        drop(m_shm, wl_shm_destroy);
        drop(m_compositor, wl_compositor_destroy);
        drop(m_registry, wl_registry_destroy);
        wl_display_disconnect(std::exchange(m_display, nullptr));
    }

    QStringList events;
    ViewId view;

private:
    static const wl_data_device_listener DeviceListener;

    bool openWindow(Compositor& comp, const char* appId, const RectI& place)
    {
        m_surface = wl_compositor_create_surface(m_compositor);
        m_xdgSurface = xdg_wm_base_get_xdg_surface(m_wmBase, m_surface);
        static const xdg_surface_listener kSurface = {
            .configure = [](void*, xdg_surface* surface, std::uint32_t serial) {
                xdg_surface_ack_configure(surface, serial);
            }};
        xdg_surface_add_listener(m_xdgSurface, &kSurface, nullptr);
        m_toplevel = xdg_surface_get_toplevel(m_xdgSurface);
        xdg_toplevel_set_app_id(m_toplevel, appId);
        wl_surface_commit(m_surface);
        pump(comp);
        const int size = place.width * place.height * 4;
        const int fd = ::memfd_create("phosphor-drag-modifiers", MFD_CLOEXEC);
        if (fd < 0 || ::ftruncate(fd, size) != 0) {
            return false;
        }
        wl_shm_pool* const pool = wl_shm_create_pool(m_shm, fd, size);
        ::close(fd);
        m_buffer =
            wl_shm_pool_create_buffer(pool, 0, place.width, place.height, place.width * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        wl_surface_attach(m_surface, m_buffer, 0, 0);
        wl_surface_commit(m_surface);
        pump(comp);
        for (const ViewId id : comp.views().ids()) {
            if (const ViewCold* const cold = comp.views().cold(id); cold && cold->appId == appId) {
                view = id;
            }
        }
        return view.isValid() && comp.setViewGeometry(view, place);
    }

    void bind(wl_registry* registry, std::uint32_t name, std::string_view interface)
    {
        const auto take = [&](auto*& proxy, const wl_interface& wanted, std::uint32_t version) {
            if (interface == wanted.name) {
                proxy = static_cast<std::remove_reference_t<decltype(proxy)>>(
                    wl_registry_bind(registry, name, &wanted, version));
            }
        };
        take(m_compositor, wl_compositor_interface, 4);
        take(m_shm, wl_shm_interface, 1);
        take(m_wmBase, xdg_wm_base_interface, 3);
        take(m_dataManager, wl_data_device_manager_interface, 3);
        take(m_seat, wl_seat_interface, 5);
        if (interface == wl_seat_interface.name) {
            listenToSeat();
        }
    }

    void listenToSeat()
    {
        static const wl_pointer_listener kPointer = []() {
            wl_pointer_listener l{};
            l.enter = [](void*, wl_pointer*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) { };
            l.leave = [](void*, wl_pointer*, std::uint32_t, wl_surface*) { };
            l.motion = [](void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) { };
            l.button = [](void* d, wl_pointer*, std::uint32_t serial, std::uint32_t, std::uint32_t, std::uint32_t) {
                static_cast<Program*>(d)->m_buttonSerial = serial;
            };
            l.axis = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) { };
            l.frame = [](void*, wl_pointer*) { };
            l.axis_source = [](void*, wl_pointer*, std::uint32_t) { };
            l.axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
            l.axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
            return l;
        }();
        m_pointer = wl_seat_get_pointer(m_seat);
        wl_pointer_add_listener(m_pointer, &kPointer, this);
        if (!m_hasKeyboard) {
            return;
        }
        static const wl_keyboard_listener kKeyboard = {
            .keymap =
                [](void*, wl_keyboard*, std::uint32_t, std::int32_t fd, std::uint32_t) {
                    ::close(fd);
                },
            .enter =
                [](void* d, wl_keyboard*, std::uint32_t, wl_surface*, wl_array*) {
                    static_cast<Program*>(d)->events.append(QStringLiteral("keyboard enter"));
                },
            .leave =
                [](void* d, wl_keyboard*, std::uint32_t, wl_surface*) {
                    static_cast<Program*>(d)->events.append(QStringLiteral("keyboard leave"));
                },
            .key =
                [](void* d, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t key, std::uint32_t state) {
                    static_cast<Program*>(d)->events.append(QStringLiteral("key %1 %2").arg(key).arg(state));
                },
            .modifiers =
                [](void* d, wl_keyboard*, std::uint32_t, std::uint32_t depressed, std::uint32_t latched,
                   std::uint32_t locked, std::uint32_t group) {
                    QString event = QStringLiteral("modifiers %1 %2 %3").arg(depressed).arg(latched).arg(locked);
                    if (group != 0) {
                        event += QStringLiteral(" group %1").arg(group);
                    }
                    static_cast<Program*>(d)->events.append(event);
                },
            .repeat_info = [](void*, wl_keyboard*, std::int32_t, std::int32_t) { },
        };
        m_keyboard = wl_seat_get_keyboard(m_seat);
        wl_keyboard_add_listener(m_keyboard, &kKeyboard, this);
    }

    bool m_hasKeyboard = true;
    std::uint32_t m_buttonSerial = 0;
    wl_display* m_display = nullptr;
    wl_registry* m_registry = nullptr;
    wl_compositor* m_compositor = nullptr;
    wl_shm* m_shm = nullptr;
    wl_seat* m_seat = nullptr;
    wl_keyboard* m_keyboard = nullptr;
    wl_pointer* m_pointer = nullptr;
    xdg_wm_base* m_wmBase = nullptr;
    wl_data_device_manager* m_dataManager = nullptr;
    wl_data_device* m_device = nullptr;
    wl_data_source* m_source = nullptr;
    std::vector<wl_data_offer*> m_offers;
    wl_surface* m_surface = nullptr;
    xdg_surface* m_xdgSurface = nullptr;
    xdg_toplevel* m_toplevel = nullptr;
    wl_buffer* m_buffer = nullptr;
};

// The target takes both actions and prefers "copy", as a file manager does it.
const wl_data_device_listener Program::DeviceListener = {
    .data_offer =
        [](void* d, wl_data_device*, wl_data_offer* offer) {
            static const wl_data_offer_listener kOffer = {
                .offer = [](void*, wl_data_offer*, const char*) { },
                .source_actions = [](void*, wl_data_offer*, std::uint32_t) { },
                .action = [](void*, wl_data_offer*, std::uint32_t) { },
            };
            wl_data_offer_add_listener(offer, &kOffer, nullptr);
            static_cast<Program*>(d)->m_offers.push_back(offer);
        },
    .enter =
        [](void* d, wl_data_device*, std::uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer* offer) {
            static_cast<Program*>(d)->events.append(QStringLiteral("enter"));
            if (offer) {
                wl_data_offer_accept(offer, serial, "text/uri-list");
                wl_data_offer_set_actions(offer, Copy | Move, Copy);
            }
        },
    .leave =
        [](void* d, wl_data_device*) {
            static_cast<Program*>(d)->events.append(QStringLiteral("leave"));
        },
    .motion =
        [](void* d, wl_data_device*, std::uint32_t, wl_fixed_t x, wl_fixed_t y) {
            static_cast<Program*>(d)->events.append(
                QStringLiteral("motion %1 %2").arg(wl_fixed_to_double(x)).arg(wl_fixed_to_double(y)));
        },
    .drop =
        [](void* d, wl_data_device*) {
            static_cast<Program*>(d)->events.append(QStringLiteral("drop"));
        },
    .selection = [](void*, wl_data_device*, wl_data_offer*) { },
};

/// Three programs side by side. The first one has the keyboard and starts the drag.
struct Desktop
{
    // The path of a build directory can be too long for the name of a socket.
    QTemporaryDir runtimeDir;
    const QByteArray oldRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
    Compositor comp;
    Program source;
    Program target;
    Program other;
    std::uint32_t time = 0;

    Desktop()
    {
        qputenv("XDG_RUNTIME_DIR", runtimeDir.path().toUtf8());
    }

    ~Desktop()
    {
        qputenv("XDG_RUNTIME_DIR", oldRuntimeDir);
    }

    Desktop(const Desktop&) = delete;
    Desktop& operator=(const Desktop&) = delete;

    bool init(bool targetHasKeyboard = true)
    {
        OutputSpec output;
        output.name = "HEADLESS-1";
        output.width = 1000;
        output.height = 600;
        if (!comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{output}))
            || !target.open(comp, "target", RectI{400, 100, 200, 200}, targetHasKeyboard)
            || !other.open(comp, "other", RectI{700, 100, 200, 200})
            || !source.open(comp, "source", RectI{100, 100, 200, 200})) {
            return false;
        }
        focus(source);
        return true;
    }

    void pump()
    {
        for (Program* const program : {&source, &target, &other}) {
            program->pump(comp);
        }
    }

    void clear()
    {
        pump();
        for (Program* const program : {&source, &target, &other}) {
            program->events.clear();
        }
    }

    void focus(const Program& program)
    {
        comp.focusView(program.view);
        pump();
    }

    void moveTo(double x, double y)
    {
        comp.injectPointerMotionAbsolute(++time, x, y);
        pump();
    }

    void key(std::uint32_t code, bool pressed)
    {
        comp.injectKey(++time, code, pressed);
        pump();
    }

    void press(std::uint32_t code)
    {
        key(code, true);
    }

    void release(std::uint32_t code)
    {
        key(code, false);
    }

    void drop()
    {
        comp.injectPointerButton(++time, BTN_LEFT, false);
        pump();
    }

    /// Starts a drag in the first program, and clears what the programs heard until then.
    bool drag(std::uint32_t actions = Copy | Move)
    {
        moveTo(150.0, 150.0);
        comp.injectPointerButton(++time, BTN_LEFT, true);
        pump();
        source.startDrag(actions);
        clear();
        return comp.dataDevice().isDragActive();
    }

    bool dragToTarget(std::uint32_t actions = Copy | Move)
    {
        if (!drag(actions)) {
            return false;
        }
        moveTo(450.0, 150.0);
        clear();
        return true;
    }
};

QString modifiers(std::uint32_t depressed, std::uint32_t locked = 0)
{
    return QStringLiteral("modifiers %1 0 %2").arg(depressed).arg(locked);
}

const QString SamePlace = QStringLiteral("motion 50 50");
const QString None = modifiers(0);
constexpr std::uint32_t Shift = 1;
constexpr std::uint32_t Lock = 2;
constexpr std::uint32_t Ctrl = 4;

} // namespace

/// The program below a drag knows Shift, Ctrl and the other modifiers, also when it does not have the keyboard.
class TestDragModifiers : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testTheEnterComesWithTheKeysThatAreDown_data()
    {
        QTest::addColumn<std::uint32_t>("key");
        QTest::addColumn<std::uint32_t>("mask");
        QTest::newRow("Shift") << std::uint32_t(KEY_LEFTSHIFT) << Shift;
        QTest::newRow("Ctrl") << std::uint32_t(KEY_LEFTCTRL) << Ctrl;
    }

    void testTheEnterComesWithTheKeysThatAreDown()
    {
        QFETCH(const std::uint32_t, key);
        QFETCH(const std::uint32_t, mask);
        Desktop d;
        QVERIFY(d.init());
        d.press(key);
        QVERIFY(d.drag());
        d.moveTo(450.0, 150.0);
        // Before the enter, because a program asks for the modifiers when it handles that one.
        QCOMPARE(d.target.events, QStringList({modifiers(mask), QStringLiteral("enter")}));
        d.moveTo(451.0, 150.0);
        QCOMPARE(d.target.events.mid(2), QStringList(QStringLiteral("motion 51 50")));
        QCOMPARE(d.other.events, QStringList());
    }

    /// The pointer rests, and a program changes its answer only in a motion.
    void testAKeyInTheDrag_data()
    {
        testTheEnterComesWithTheKeysThatAreDown_data();
    }

    void testAKeyInTheDrag()
    {
        QFETCH(const std::uint32_t, key);
        QFETCH(const std::uint32_t, mask);
        Desktop d;
        QVERIFY(d.init());
        QVERIFY(d.dragToTarget());
        d.press(key);
        QCOMPARE(d.target.events, QStringList({modifiers(mask), SamePlace}));
        d.clear();
        d.release(key);
        QCOMPARE(d.target.events, QStringList({None, SamePlace}));
        d.clear();
        // A letter is only for the program that has the keyboard.
        d.press(KEY_A);
        d.release(KEY_A);
        QCOMPARE(d.target.events, QStringList());
        QCOMPARE(d.source.events.size(), 2);
        QCOMPARE(d.other.events, QStringList());
    }

    /// A virtual keyboard changes the same modifiers.
    void testAKeyOfAVirtualKeyboard()
    {
        Desktop d;
        QVERIFY(d.init());
        QVERIFY(d.dragToTarget());
        d.comp.injectKey(++d.time, KEY_LEFTSHIFT, true, /*fromVirtualKeyboard=*/true);
        d.pump();
        QCOMPARE(d.target.events, QStringList({modifiers(Shift), SamePlace}));
        d.clear();
        d.comp.injectKey(++d.time, KEY_LEFTSHIFT, false, /*fromVirtualKeyboard=*/true);
        d.pump();
        QCOMPARE(d.target.events, QStringList({None, SamePlace}));
    }

    /// Other virtual keyboards, and an input method that has the keyboard, send no key but the modifiers.
    void testTheModifiersOfAVirtualKeyboard()
    {
        Desktop d;
        QVERIFY(d.init());
        QVERIFY(d.dragToTarget());
        const auto change = [&d](std::uint32_t mask, bool isVirtual) {
            d.comp.injectModifiers(mask, 0, 0, 0, isVirtual);
            d.pump();
        };
        change(Ctrl, true);
        QCOMPARE(d.target.events, QStringList({modifiers(Ctrl), SamePlace}));
        // The next target hears of them too.
        d.clear();
        d.moveTo(750.0, 150.0);
        QCOMPARE(d.target.events, QStringList({QStringLiteral("leave"), None}));
        QCOMPARE(d.other.events, QStringList({modifiers(Ctrl), QStringLiteral("enter")}));
        d.clear();
        change(0, true);
        QCOMPARE(d.other.events, QStringList({None, SamePlace}));
        d.clear();
        change(Shift, false);
        QCOMPARE(d.other.events, QStringList({modifiers(Shift), SamePlace}));
        d.clear();
        // A keymap of a virtual keyboard starts with no modifiers, and the next target does not hear the old ones.
        XkbKeymapState& keymap = d.comp.input().keymap();
        std::string text(keymap.keymapSize(), '\0');
        QCOMPARE(::pread(keymap.keymapFd(), text.data(), text.size(), 0), ssize_t(text.size()));
        QVERIFY(keymap.setKeymapFromString(text.c_str()));
        d.comp.seat().broadcastKeymap();
        d.clear();
        d.moveTo(450.0, 150.0);
        QCOMPARE(d.target.events, QStringList({None, QStringLiteral("enter")}));
        d.moveTo(750.0, 150.0);
        // The program with the keyboard has them first, and once.
        d.focus(d.other);
        d.clear();
        change(Ctrl, true);
        QCOMPARE(d.other.events, QStringList({modifiers(Ctrl), SamePlace}));
    }

    /// The program that has the keyboard and starts the drag knows them already.
    void testTheModifiersOfAVirtualKeyboardBeforeTheDrag()
    {
        Desktop d;
        QVERIFY(d.init());
        d.comp.injectModifiers(Ctrl, 0, 0, 0, /*fromVirtualKeyboard=*/true);
        QVERIFY(d.drag());
        d.moveTo(450.0, 150.0);
        QCOMPARE(d.target.events, QStringList({modifiers(Ctrl), QStringLiteral("enter")}));
    }

    /// The release of Alt gives the keyboard to another program, and that one gets it with the enter.
    void testAWindowSwitchInTheDrag_data()
    {
        QTest::addColumn<bool>("isTargetFocused");
        QTest::newRow("the target has no keyboard") << false;
        QTest::newRow("the target loses the keyboard") << true;
    }

    void testAWindowSwitchInTheDrag()
    {
        QFETCH(const bool, isTargetFocused);
        Desktop d;
        QVERIFY(d.init());
        QVERIFY(d.dragToTarget());
        if (isTargetFocused) {
            d.focus(d.target);
        }
        const SurfaceId before = d.comp.input().keyboardFocus();
        d.press(KEY_LEFTALT);
        QVERIFY(d.comp.stepWindowSwitch(1, false));
        d.clear();
        d.release(KEY_LEFTALT);
        QVERIFY(d.comp.input().keyboardFocus() != before);
        const QStringList heard = d.target.events.filter(QStringLiteral("modifiers"));
        QVERIFY(!heard.isEmpty());
        QCOMPARE(heard.last(), None);
        QCOMPARE(d.target.events.last(), SamePlace);
    }

    /// A new keymap makes a program forget its modifiers, so it hears of them again.
    void testAnotherLayoutInTheDrag()
    {
        Desktop d;
        QVERIFY(d.init());
        d.press(KEY_LEFTSHIFT);
        QVERIFY(d.dragToTarget());
        KeyboardConfig config = d.comp.input().keyboardConfig();
        config.layout = "us,de";
        QVERIFY(d.comp.setKeyboardConfig(config));
        d.pump();
        QCOMPARE(d.target.events.size(), 2);
        QVERIFY2(d.target.events.first().startsWith(QStringLiteral("modifiers")), qPrintable(d.target.events.first()));
        QCOMPARE(d.target.events.last(), SamePlace);
        d.clear();
        QVERIFY(d.comp.setKeyboardLayout(1));
        d.pump();
        QCOMPARE(d.target.events.size(), 2);
        QVERIFY2(d.target.events.first().endsWith(QStringLiteral(" group 1")), qPrintable(d.target.events.first()));
        QCOMPARE(d.target.events.last(), SamePlace);
    }

    /// A drag that comes from an X11 program.
    void testADragFromOutside()
    {
        Desktop d;
        QVERIFY(d.init());
        d.moveTo(350.0, 150.0);
        d.comp.dataDevice().startExternalDrag({"text/uri-list"}, Copy | Move);
        d.clear();
        d.moveTo(450.0, 150.0);
        QCOMPARE(d.target.events, QStringList({None, QStringLiteral("enter")}));
        d.clear();
        d.press(KEY_LEFTSHIFT);
        QCOMPARE(d.target.events, QStringList({modifiers(Shift), SamePlace}));
        d.clear();
        d.comp.dataDevice().cancelActiveDrag();
        d.pump();
        QCOMPARE(d.target.events, QStringList({QStringLiteral("leave"), None}));
    }

    /// The compositor chooses no action from the keys: the source hears only what the target asked for.
    void testTheSourceKeepsItsAction_data()
    {
        QTest::addColumn<std::uint32_t>("actions");
        QTest::newRow("copy") << Copy;
        QTest::newRow("copy and move") << (Copy | Move);
    }

    void testTheSourceKeepsItsAction()
    {
        QFETCH(const std::uint32_t, actions);
        Desktop d;
        QVERIFY(d.init());
        d.press(KEY_LEFTSHIFT);
        QVERIFY(d.drag(actions));
        d.moveTo(450.0, 150.0);
        d.pump(); // the source hears of it after the target answered
        QCOMPARE(d.source.events.filter(QStringLiteral("source")),
                 QStringList(QStringLiteral("source action %1").arg(Copy)));
        d.clear();
        d.release(KEY_LEFTSHIFT);
        d.press(KEY_LEFTSHIFT);
        QCOMPARE(d.target.events, QStringList({None, SamePlace, modifiers(Shift), SamePlace}));
        d.drop();
        QCOMPARE(d.source.events.filter(QStringLiteral("source")), QStringList());
    }

    /// After the drag no modifier stays with a program that does not have the keyboard.
    void testTheEndTakesTheKeysAway_data()
    {
        QTest::addColumn<QString>("end");
        for (const char* const end :
             {"leaves", "drops", "source ends", "source window closes", "lock", "device goes"}) {
            QTest::newRow(end) << QString::fromLatin1(end);
        }
    }

    void testTheEndTakesTheKeysAway()
    {
        QFETCH(const QString, end);
        Desktop d;
        QVERIFY(d.init());
        d.press(KEY_CAPSLOCK);
        d.release(KEY_CAPSLOCK);
        d.press(KEY_LEFTSHIFT);
        QVERIFY(d.drag());
        d.moveTo(450.0, 150.0);
        QCOMPARE(d.target.events.first(), modifiers(Shift, Lock));
        d.clear();
        QStringList expected{QStringLiteral("leave"), None};
        if (end == QLatin1String("leaves")) {
            d.moveTo(350.0, 150.0);
        } else if (end == QLatin1String("drops")) {
            d.drop();
            expected.first() = QStringLiteral("drop");
        } else if (end == QLatin1String("source ends")) {
            d.source.endSource();
        } else if (end == QLatin1String("source window closes")) {
            d.source.closeWindow();
        } else if (end == QLatin1String("lock")) {
            d.comp.setSessionLocked(true);
        } else {
            d.target.releaseDevice();
            expected.removeFirst();
        }
        d.pump();
        // A window that closes can give the keyboard to the target.
        QStringList heard = d.target.events;
        if (const qsizetype keyboard = heard.indexOf(QStringLiteral("keyboard enter")); keyboard >= 0) {
            QCOMPARE(end, QStringLiteral("source window closes"));
            heard = heard.first(keyboard);
        }
        QCOMPARE(heard, expected);
        d.clear();
        if (end != QLatin1String("source window closes")) {
            d.release(KEY_LEFTSHIFT);
            QCOMPARE(d.target.events, QStringList());
        }
        d.comp.setSessionLocked(false);
        d.drop();
    }

    void testTheSecondWindowGetsTheKeysToo()
    {
        Desktop d;
        QVERIFY(d.init());
        d.press(KEY_LEFTSHIFT);
        QVERIFY(d.dragToTarget());
        d.moveTo(750.0, 150.0);
        QCOMPARE(d.target.events, QStringList({QStringLiteral("leave"), None}));
        QCOMPARE(d.other.events, QStringList({modifiers(Shift), QStringLiteral("enter")}));
        d.clear();
        d.release(KEY_LEFTSHIFT);
        QCOMPARE(d.target.events, QStringList());
        QCOMPARE(d.other.events, QStringList({None, SamePlace}));
    }

    /// The keyboard already tells the modifiers to the program that has it: no event comes twice, and no reset takes
    /// away what is true.
    void testATargetWithTheKeyboard()
    {
        Desktop d;
        QVERIFY(d.init());
        QVERIFY(d.drag());
        d.focus(d.target);
        d.press(KEY_LEFTSHIFT);
        d.clear();
        d.moveTo(450.0, 150.0);
        QCOMPARE(d.target.events, QStringList(QStringLiteral("enter")));
        d.clear();
        d.press(KEY_LEFTCTRL);
        QCOMPARE(d.target.events, QStringList({QStringLiteral("key 29 1"), modifiers(Shift | Ctrl), SamePlace}));
        d.clear();
        d.moveTo(350.0, 150.0);
        QCOMPARE(d.target.events, QStringList(QStringLiteral("leave")));
        d.moveTo(450.0, 150.0);
        d.clear();
        d.drop();
        QCOMPARE(d.target.events, QStringList(QStringLiteral("drop")));
    }

    void testTheTargetGetsTheKeyboardInTheDrag()
    {
        Desktop d;
        QVERIFY(d.init());
        d.press(KEY_LEFTSHIFT);
        QVERIFY(d.dragToTarget());
        d.focus(d.target);
        QCOMPARE(d.target.events, QStringList({QStringLiteral("keyboard enter"), modifiers(Shift)}));
        d.clear();
        d.moveTo(350.0, 150.0);
        QCOMPARE(d.target.events, QStringList(QStringLiteral("leave")));
    }

    void testTheTargetLosesTheKeyboardInTheDrag()
    {
        Desktop d;
        QVERIFY(d.init());
        d.press(KEY_LEFTSHIFT);
        QVERIFY(d.drag());
        d.focus(d.target);
        d.moveTo(450.0, 150.0);
        d.clear();
        d.focus(d.other);
        QCOMPARE(d.target.events, QStringList({QStringLiteral("keyboard leave"), modifiers(Shift)}));
        d.clear();
        d.moveTo(350.0, 150.0);
        QCOMPARE(d.target.events, QStringList({QStringLiteral("leave"), None}));
    }

    void testNothingWithoutADrag()
    {
        Desktop d;
        QVERIFY(d.init());
        d.moveTo(450.0, 150.0);
        d.clear();
        d.press(KEY_LEFTSHIFT);
        d.release(KEY_LEFTSHIFT);
        QCOMPARE(d.target.events, QStringList());
        QCOMPARE(d.other.events, QStringList());
        QCOMPARE(d.source.events.filter(QStringLiteral("modifiers")), QStringList({modifiers(Shift), None}));
    }

    void testNothingWhileTheSessionIsLocked()
    {
        Desktop d;
        QVERIFY(d.init());
        QVERIFY(d.dragToTarget());
        d.comp.setSessionLocked(true);
        d.pump();
        QVERIFY(!d.comp.dataDevice().isDragActive());
        d.clear();
        d.press(KEY_LEFTSHIFT);
        d.moveTo(451.0, 150.0);
        d.release(KEY_LEFTSHIFT);
        QCOMPARE(d.target.events, QStringList());
        QCOMPARE(d.other.events, QStringList());
    }

    void testATargetWithoutAKeyboard()
    {
        Desktop d;
        QVERIFY(d.init(/*targetHasKeyboard=*/false));
        QVERIFY(d.dragToTarget());
        d.press(KEY_LEFTSHIFT);
        QCOMPARE(d.target.events, QStringList(SamePlace));
        d.drop();
        QCOMPARE(d.target.events.last(), QStringLiteral("drop"));
    }

    void testTheTargetEndsInTheDrag()
    {
        Desktop d;
        QVERIFY(d.init());
        d.press(KEY_LEFTSHIFT);
        QVERIFY(d.dragToTarget());
        d.target.disconnect();
        d.pump();
        d.release(KEY_LEFTSHIFT);
        d.moveTo(451.0, 150.0);
        QVERIFY(d.comp.dataDevice().isDragActive());
        d.moveTo(750.0, 150.0);
        QCOMPARE(d.other.events, QStringList({None, QStringLiteral("enter")}));
        d.drop();
        QVERIFY(!d.comp.dataDevice().isDragActive());
    }
};

QTEST_GUILESS_MAIN(TestDragModifiers)
#include "test_drag_modifiers.moc"
