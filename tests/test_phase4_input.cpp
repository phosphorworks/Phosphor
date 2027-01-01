// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <backend/WaylandBackend.h>
#include <core/Compositor.h>
#include <core/Input.h>
#include <input/PhosphorShortcutBackend.h>

#include "cursor-shape-v1-client-protocol.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
#include "pointer-warp-v1-client-protocol.h"
#endif
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-shell-server-protocol.h"
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include <QElapsedTimer>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace Phosphor;

namespace {

struct ScopedEnvUnset
{
    const char* name = nullptr;
    QByteArray prev;
    bool hadPrev = false;

    explicit ScopedEnvUnset(const char* varName)
        : name(varName)
    {
        hadPrev = qEnvironmentVariableIsSet(name);
        if (hadPrev) {
            prev = qgetenv(name);
            qunsetenv(name);
        }
    }
    ~ScopedEnvUnset()
    {
        if (hadPrev) {
            qputenv(name, prev);
        } else {
            qunsetenv(name);
        }
    }
};

struct ScopedRuntimeDir
{
    QTemporaryDir dir;
    QByteArray prev;
    bool hadPrev = false;
    ScopedEnvUnset unsetRules{"XKB_DEFAULT_RULES"};
    ScopedEnvUnset unsetModel{"XKB_DEFAULT_MODEL"};
    ScopedEnvUnset unsetLayout{"XKB_DEFAULT_LAYOUT"};
    ScopedEnvUnset unsetVariant{"XKB_DEFAULT_VARIANT"};
    ScopedEnvUnset unsetOptions{"XKB_DEFAULT_OPTIONS"};

    ScopedRuntimeDir()
    {
        dir.setAutoRemove(true);
        if (dir.isValid()) {
            ::chmod(dir.path().toUtf8().constData(), 0700);
            hadPrev = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
            prev = qgetenv("XDG_RUNTIME_DIR");
            qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        }
    }
    ~ScopedRuntimeDir()
    {
        if (hadPrev) {
            qputenv("XDG_RUNTIME_DIR", prev);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }
};

struct TestShmBuffer
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    std::int32_t width = 0;
    std::int32_t height = 0;

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h)
    {
        width = w;
        height = h;
        const std::size_t size = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        int fd = ::memfd_create("phosphor-test-shm", MFD_CLOEXEC);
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

    ~TestShmBuffer()
    {
        reset();
    }
};

struct InputTestClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;
    zwp_relative_pointer_manager_v1* relPtrMgr = nullptr;
    zwp_relative_pointer_v1* relPtr = nullptr;
    zwp_pointer_constraints_v1* constraints = nullptr;
    zwp_locked_pointer_v1* lockedPtr = nullptr;
    zwp_confined_pointer_v1* confinedPtr = nullptr;
    wp_cursor_shape_manager_v1* cursorShapeMgr = nullptr;
    wp_cursor_shape_device_v1* cursorShapeDev = nullptr;
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
    wp_pointer_warp_v1* warpMgr = nullptr;
#endif
    zwp_keyboard_shortcuts_inhibit_manager_v1* inhibitMgr = nullptr;
    zwp_keyboard_shortcuts_inhibitor_v1* inhibitor = nullptr;

    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    TestShmBuffer shmBuf;

    xkb_context* xkbCtx = nullptr;
    xkb_keymap* xkbMap = nullptr;
    xkb_state* xkbState = nullptr;

    bool configured = false;
    bool activated = false;
    bool pointerEntered = false;
    bool keyboardEntered = false;
    std::uint32_t pointerEnterSerial = 0;
    double pointerX = 0.0;
    double pointerY = 0.0;
    double relDxSum = 0.0;
    double relDySum = 0.0;
    int relEvents = 0;
    int lockedCount = 0;
    int unlockedCount = 0;
    int confinedCount = 0;
    int unconfinedCount = 0;
    int inhibitorActiveCount = 0;
    int inhibitorInactiveCount = 0;
    int keymapCount = 0;
    std::int32_t repeatRate = -1;
    std::int32_t repeatDelay = -1;
    int axisEvents = 0;
    int axisSourceEvents = 0;
    int axisValue120Sum = 0;
    int pointerFrames = 0;
    std::vector<std::pair<std::uint32_t, bool>> buttonEvents;
    std::vector<std::pair<std::uint32_t, bool>> keyEvents;
    std::vector<std::string> wireEventLog;
    std::string typedText;

    static void onKeymap(void* data, wl_keyboard*, std::uint32_t format, std::int32_t fd, std::uint32_t size)
    {
        auto* c = static_cast<InputTestClient*>(data);
        if (fd < 0) {
            return;
        }
        std::string text(size, '\0');
        std::size_t off = 0;
        while (off < size) {
            const ssize_t rc = ::pread(fd, text.data() + off, size - off, static_cast<off_t>(off));
            if (rc <= 0) {
                break;
            }
            off += static_cast<std::size_t>(rc);
        }
        ::close(fd);
        if (!c || format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || off == 0) {
            return;
        }
        while (off > 0 && text[off - 1] == '\0') {
            --off;
        }
        if (!c->xkbCtx) {
            c->xkbCtx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        }
        xkb_keymap* km = xkb_keymap_new_from_buffer(c->xkbCtx, text.data(), off, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                    XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (km) {
            if (c->xkbState) {
                xkb_state_unref(c->xkbState);
            }
            if (c->xkbMap) {
                xkb_keymap_unref(c->xkbMap);
            }
            c->xkbMap = km;
            c->xkbState = xkb_state_new(km);
            ++c->keymapCount;
        }
    }
    static void onKbEnter(void* data, wl_keyboard*, std::uint32_t, wl_surface*, wl_array*)
    {
        static_cast<InputTestClient*>(data)->keyboardEntered = true;
    }
    static void onKbLeave(void* data, wl_keyboard*, std::uint32_t, wl_surface*)
    {
        static_cast<InputTestClient*>(data)->keyboardEntered = false;
    }
    static void onKbKey(void* data, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t key, std::uint32_t state)
    {
        auto* c = static_cast<InputTestClient*>(data);
        const bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
        c->keyEvents.emplace_back(key, pressed);
        if (pressed && c->xkbState) {
            char buf[32]{};
            const int n = xkb_state_key_get_utf8(c->xkbState, key + 8u, buf, sizeof(buf));
            if (n > 0) {
                c->typedText.append(buf, static_cast<std::size_t>(n));
            }
        }
    }
    static void onKbMods(void* data, wl_keyboard*, std::uint32_t, std::uint32_t dep, std::uint32_t lat,
                         std::uint32_t loc, std::uint32_t grp)
    {
        auto* c = static_cast<InputTestClient*>(data);
        if (c->xkbState) {
            xkb_state_update_mask(c->xkbState, dep, lat, loc, 0, 0, grp);
        }
    }
    static void onKbRepeat(void* data, wl_keyboard*, std::int32_t rate, std::int32_t delay)
    {
        auto* c = static_cast<InputTestClient*>(data);
        c->repeatRate = rate;
        c->repeatDelay = delay;
    }
    static constexpr wl_keyboard_listener kKbListener = {
        .keymap = onKeymap,
        .enter = onKbEnter,
        .leave = onKbLeave,
        .key = onKbKey,
        .modifiers = onKbMods,
        .repeat_info = onKbRepeat,
    };

    static void onPtrEnter(void* data, wl_pointer*, std::uint32_t serial, wl_surface*, wl_fixed_t sx, wl_fixed_t sy)
    {
        auto* c = static_cast<InputTestClient*>(data);
        c->pointerEntered = true;
        c->pointerEnterSerial = serial;
        c->pointerX = wl_fixed_to_double(sx);
        c->pointerY = wl_fixed_to_double(sy);
        c->wireEventLog.emplace_back("ptr_enter");
    }
    static void onPtrLeave(void* data, wl_pointer*, std::uint32_t, wl_surface*)
    {
        static_cast<InputTestClient*>(data)->pointerEntered = false;
    }
    static void onPtrMotion(void* data, wl_pointer*, std::uint32_t, wl_fixed_t sx, wl_fixed_t sy)
    {
        auto* c = static_cast<InputTestClient*>(data);
        c->pointerX = wl_fixed_to_double(sx);
        c->pointerY = wl_fixed_to_double(sy);
    }
    static void onPtrButton(void* data, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t btn,
                            std::uint32_t state)
    {
        static_cast<InputTestClient*>(data)->buttonEvents.emplace_back(btn, state == WL_POINTER_BUTTON_STATE_PRESSED);
    }
    static void onPtrAxis(void* data, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t)
    {
        ++static_cast<InputTestClient*>(data)->axisEvents;
    }
    static void onPtrFrame(void* data, wl_pointer*)
    {
        ++static_cast<InputTestClient*>(data)->pointerFrames;
    }
    static void onPtrAxisSource(void* data, wl_pointer*, std::uint32_t)
    {
        ++static_cast<InputTestClient*>(data)->axisSourceEvents;
    }
    static void onPtrAxisStop(void*, wl_pointer*, std::uint32_t, std::uint32_t)
    {
    }
    static void onPtrAxisDiscrete(void*, wl_pointer*, std::uint32_t, std::int32_t)
    {
    }
    static void onPtrAxisValue120(void* data, wl_pointer*, std::uint32_t, std::int32_t v120)
    {
        static_cast<InputTestClient*>(data)->axisValue120Sum += v120;
    }
    static void onPtrAxisRelDir(void*, wl_pointer*, std::uint32_t, std::uint32_t)
    {
    }
    static const wl_pointer_listener& ptrListener() noexcept
    {
        static const wl_pointer_listener listener = []() {
            wl_pointer_listener v{};
            v.enter = onPtrEnter;
            v.leave = onPtrLeave;
            v.motion = onPtrMotion;
            v.button = onPtrButton;
            v.axis = onPtrAxis;
            v.frame = onPtrFrame;
            v.axis_source = onPtrAxisSource;
            v.axis_stop = onPtrAxisStop;
            v.axis_discrete = onPtrAxisDiscrete;
            v.axis_value120 = onPtrAxisValue120;
            v.axis_relative_direction = onPtrAxisRelDir;
            return v;
        }();
        return listener;
    }

    static void onRelMotion(void* data, zwp_relative_pointer_v1*, std::uint32_t, std::uint32_t, wl_fixed_t dx,
                            wl_fixed_t dy, wl_fixed_t, wl_fixed_t)
    {
        auto* c = static_cast<InputTestClient*>(data);
        c->relDxSum += wl_fixed_to_double(dx);
        c->relDySum += wl_fixed_to_double(dy);
        ++c->relEvents;
    }
    static constexpr zwp_relative_pointer_v1_listener kRelListener = {.relative_motion = onRelMotion};

    static void onLocked(void* data, zwp_locked_pointer_v1*)
    {
        auto* c = static_cast<InputTestClient*>(data);
        ++c->lockedCount;
        c->wireEventLog.emplace_back("locked");
    }
    static void onUnlocked(void* data, zwp_locked_pointer_v1*)
    {
        ++static_cast<InputTestClient*>(data)->unlockedCount;
    }
    static constexpr zwp_locked_pointer_v1_listener kLockListener = {.locked = onLocked, .unlocked = onUnlocked};

    static void onConfined(void* data, zwp_confined_pointer_v1*)
    {
        ++static_cast<InputTestClient*>(data)->confinedCount;
    }
    static void onUnconfined(void* data, zwp_confined_pointer_v1*)
    {
        ++static_cast<InputTestClient*>(data)->unconfinedCount;
    }
    static constexpr zwp_confined_pointer_v1_listener kConfineListener = {
        .confined = onConfined,
        .unconfined = onUnconfined,
    };

    static void onInhActive(void* data, zwp_keyboard_shortcuts_inhibitor_v1*)
    {
        ++static_cast<InputTestClient*>(data)->inhibitorActiveCount;
    }
    static void onInhInactive(void* data, zwp_keyboard_shortcuts_inhibitor_v1*)
    {
        ++static_cast<InputTestClient*>(data)->inhibitorInactiveCount;
    }
    static constexpr zwp_keyboard_shortcuts_inhibitor_v1_listener kInhListener = {
        .active = onInhActive,
        .inactive = onInhInactive,
    };

    static void onSeatCaps(void* data, wl_seat* s, std::uint32_t caps)
    {
        auto* c = static_cast<InputTestClient*>(data);
        if ((caps & WL_SEAT_CAPABILITY_POINTER) && !c->pointer) {
            c->pointer = wl_seat_get_pointer(s);
            wl_pointer_add_listener(c->pointer, &ptrListener(), c);
        }
        if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !c->keyboard) {
            c->keyboard = wl_seat_get_keyboard(s);
            wl_keyboard_add_listener(c->keyboard, &kKbListener, c);
        }
    }
    static void onSeatName(void*, wl_seat*, const char*)
    {
    }
    static constexpr wl_seat_listener kSeatListener = {.capabilities = onSeatCaps, .name = onSeatName};

    static void onWmPing(void*, xdg_wm_base* wm, std::uint32_t serial)
    {
        xdg_wm_base_pong(wm, serial);
    }
    static constexpr xdg_wm_base_listener kWmListener = {.ping = onWmPing};

    static void onXdgConfigure(void* data, xdg_surface* xs, std::uint32_t serial)
    {
        auto* c = static_cast<InputTestClient*>(data);
        xdg_surface_ack_configure(xs, serial);
        c->configured = true;
    }
    static constexpr xdg_surface_listener kXdgSurfListener = {.configure = onXdgConfigure};

    static void onTlConfigure(void* data, xdg_toplevel*, std::int32_t, std::int32_t, wl_array* states)
    {
        auto* c = static_cast<InputTestClient*>(data);
        bool act = false;
        if (states && states->data) {
            const std::size_t n = states->size / sizeof(std::uint32_t);
            const auto* s = static_cast<const std::uint32_t*>(states->data);
            for (std::size_t i = 0; i < n; ++i) {
                if (s[i] == XDG_TOPLEVEL_STATE_ACTIVATED) {
                    act = true;
                    break;
                }
            }
        }
        c->activated = act;
    }
    static void onTlClose(void*, xdg_toplevel*)
    {
    }
    static void onTlBounds(void*, xdg_toplevel*, std::int32_t, std::int32_t)
    {
    }
    static void onTlCaps(void*, xdg_toplevel*, wl_array*)
    {
    }
    static constexpr xdg_toplevel_listener kTlListener = {
        .configure = onTlConfigure,
        .close = onTlClose,
        .configure_bounds = onTlBounds,
        .wm_capabilities = onTlCaps,
    };

    static void onGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver)
    {
        auto* c = static_cast<InputTestClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            c->compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 6));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            c->wmBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 6u)));
            xdg_wm_base_add_listener(c->wmBase, &kWmListener, c);
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            c->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(ver, 9u)));
            wl_seat_add_listener(c->seat, &kSeatListener, c);
        } else if (std::strcmp(iface, zwp_relative_pointer_manager_v1_interface.name) == 0) {
            c->relPtrMgr = static_cast<zwp_relative_pointer_manager_v1*>(
                wl_registry_bind(reg, name, &zwp_relative_pointer_manager_v1_interface, 1));
        } else if (std::strcmp(iface, zwp_pointer_constraints_v1_interface.name) == 0) {
            c->constraints = static_cast<zwp_pointer_constraints_v1*>(
                wl_registry_bind(reg, name, &zwp_pointer_constraints_v1_interface, 1));
        } else if (std::strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
            c->cursorShapeMgr = static_cast<wp_cursor_shape_manager_v1*>(
                wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1));
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
        } else if (std::strcmp(iface, wp_pointer_warp_v1_interface.name) == 0) {
            c->warpMgr =
                static_cast<wp_pointer_warp_v1*>(wl_registry_bind(reg, name, &wp_pointer_warp_v1_interface, 1));
#endif
        } else if (std::strcmp(iface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0) {
            c->inhibitMgr = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1*>(
                wl_registry_bind(reg, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1));
        }
    }
    static void onGlobalRemove(void*, wl_registry*, std::uint32_t)
    {
    }
    static constexpr wl_registry_listener kRegListener = {.global = onGlobal, .global_remove = onGlobalRemove};

    bool connectAndMap(const std::string& socketName, Compositor& comp, std::int32_t w, std::int32_t h)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &kRegListener, this);
        pump(comp);
        pump(comp);
        if (!compositor || !shm || !wmBase || !seat) {
            return false;
        }
        surface = wl_compositor_create_surface(compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(wmBase, surface);
        xdg_surface_add_listener(xdgSurface, &kXdgSurfListener, this);
        toplevel = xdg_surface_get_toplevel(xdgSurface);
        xdg_toplevel_add_listener(toplevel, &kTlListener, this);
        wl_surface_commit(surface);
        pump(comp);
        if (!configured) {
            return false;
        }
        if (!shmBuf.create(shm, w, h)) {
            return false;
        }
        wl_surface_attach(surface, shmBuf.buffer, 0, 0);
        wl_surface_commit(surface);
        pump(comp);
        return true;
    }

    void pump(Compositor& comp)
    {
        if (!display) {
            return;
        }
        wl_display_flush(display);
        comp.display().dispatchPending(5);
        comp.applyCommits();
        comp.display().flushClients();
        wl_display_dispatch_pending(display);
        if (wl_display_prepare_read(display) == 0) {
            struct pollfd pfd{wl_display_get_fd(display), POLLIN, 0};
            if (::poll(&pfd, 1, 20) > 0 && (pfd.revents & POLLIN) != 0) {
                wl_display_read_events(display);
            } else {
                wl_display_cancel_read(display);
            }
            wl_display_dispatch_pending(display);
        }
    }

    ~InputTestClient()
    {
        if (inhibitor) {
            zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhibitor);
        }
        if (cursorShapeDev) {
            wp_cursor_shape_device_v1_destroy(cursorShapeDev);
        }
        if (lockedPtr) {
            zwp_locked_pointer_v1_destroy(lockedPtr);
        }
        if (confinedPtr) {
            zwp_confined_pointer_v1_destroy(confinedPtr);
        }
        if (relPtr) {
            zwp_relative_pointer_v1_destroy(relPtr);
        }
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
        }
        if (xdgSurface) {
            xdg_surface_destroy(xdgSurface);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
        shmBuf.reset();
        if (pointer) {
            wl_pointer_release(pointer);
        }
        if (keyboard) {
            wl_keyboard_release(keyboard);
        }
        if (seat) {
            wl_seat_release(seat);
        }
        if (inhibitMgr) {
            zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(inhibitMgr);
        }
        if (cursorShapeMgr) {
            wp_cursor_shape_manager_v1_destroy(cursorShapeMgr);
        }
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
        if (warpMgr) {
            wp_pointer_warp_v1_destroy(warpMgr);
        }
#endif
        if (constraints) {
            zwp_pointer_constraints_v1_destroy(constraints);
        }
        if (relPtrMgr) {
            zwp_relative_pointer_manager_v1_destroy(relPtrMgr);
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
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
        if (xkbState) {
            xkb_state_unref(xkbState);
        }
        if (xkbMap) {
            xkb_keymap_unref(xkbMap);
        }
        if (xkbCtx) {
            xkb_context_unref(xkbCtx);
        }
    }
};

struct VirtualInputClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_seat* seat = nullptr;
    zwp_virtual_keyboard_manager_v1* vkbMgr = nullptr;
    zwp_virtual_keyboard_v1* vkb = nullptr;
    zwlr_virtual_pointer_manager_v1* vptrMgr = nullptr;
    zwlr_virtual_pointer_v1* vptr = nullptr;

    static void onGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver)
    {
        auto* c = static_cast<VirtualInputClient*>(data);
        if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            c->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(ver, 9u)));
        } else if (std::strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
            c->vkbMgr = static_cast<zwp_virtual_keyboard_manager_v1*>(
                wl_registry_bind(reg, name, &zwp_virtual_keyboard_manager_v1_interface, 1));
        } else if (std::strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name) == 0) {
            c->vptrMgr = static_cast<zwlr_virtual_pointer_manager_v1*>(
                wl_registry_bind(reg, name, &zwlr_virtual_pointer_manager_v1_interface, std::min(ver, 2u)));
        }
    }
    static void onGlobalRemove(void*, wl_registry*, std::uint32_t)
    {
    }
    static constexpr wl_registry_listener kRegListener = {.global = onGlobal, .global_remove = onGlobalRemove};

    bool connect(const std::string& socketName, Compositor& comp)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &kRegListener, this);
        pump(comp);
        pump(comp);
        if (!seat || !vkbMgr || !vptrMgr) {
            return false;
        }
        vkb = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkbMgr, seat);
        vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vptrMgr, seat);
        if (!vkb || !vptr) {
            return false;
        }
        // Per virtual-keyboard-unstable-v1, send keymap before any key/modifiers requests.
        const XkbKeymapState& km = comp.input().keymap();
        if (km.isValid()) {
            zwp_virtual_keyboard_v1_keymap(vkb, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, km.keymapFd(), km.keymapSize());
        }
        pump(comp);
        return true;
    }

    void pump(Compositor& comp)
    {
        if (!display) {
            return;
        }
        wl_display_flush(display);
        comp.display().dispatchPending(5);
        comp.display().flushClients();
        wl_display_dispatch_pending(display);
        if (wl_display_prepare_read(display) == 0) {
            struct pollfd pfd{wl_display_get_fd(display), POLLIN, 0};
            if (::poll(&pfd, 1, 20) > 0 && (pfd.revents & POLLIN) != 0) {
                wl_display_read_events(display);
            } else {
                wl_display_cancel_read(display);
            }
            wl_display_dispatch_pending(display);
        }
    }

    ~VirtualInputClient()
    {
        if (vptr) {
            zwlr_virtual_pointer_v1_destroy(vptr);
        }
        if (vkb) {
            zwp_virtual_keyboard_v1_destroy(vkb);
        }
        if (vptrMgr) {
            zwlr_virtual_pointer_manager_v1_destroy(vptrMgr);
        }
        if (vkbMgr) {
            zwp_virtual_keyboard_manager_v1_destroy(vkbMgr);
        }
        if (seat) {
            wl_seat_release(seat);
        }
        if (registry) {
            wl_registry_destroy(registry);
        }
        if (display) {
            wl_display_disconnect(display);
        }
    }
};

/// Minimal mock host Wayland server with wl_seat for nested input forwarding tests.
struct MockHostWithSeat
{
    struct SurfState
    {
        MockHostWithSeat* host = nullptr;
        wl_resource* surfRes = nullptr;
        wl_resource* xdgRes = nullptr;
        wl_resource* tlRes = nullptr;
        bool configured = false;
    };

    wl_display* display = nullptr;
    std::string socketName;
    int wakeFd = -1;
    wl_event_source* wakeSource = nullptr;
    std::atomic<bool> running{false};
    std::thread thread;

    std::mutex mutex;
    wl_resource* activeSurface = nullptr;
    wl_resource* activePointer = nullptr;
    wl_resource* activeKeyboard = nullptr;
    bool pendingSendInput = false;
    std::uint32_t nextSerial = 1;

    static void noopRes(wl_client*, wl_resource* r)
    {
        wl_resource_destroy(r);
    }
    static void noopAttach(wl_client*, wl_resource*, wl_resource*, std::int32_t, std::int32_t)
    {
    }
    static void noopDmg(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t)
    {
    }
    static void noopFrame(wl_client* c, wl_resource*, std::uint32_t id)
    {
        wl_resource* cb = wl_resource_create(c, &wl_callback_interface, 1, id);
        wl_callback_send_done(cb, 16);
        wl_resource_destroy(cb);
    }
    static void noopReg(wl_client*, wl_resource*, wl_resource*)
    {
    }
    static void noopInt(wl_client*, wl_resource*, std::int32_t)
    {
    }
    static void noopOff(wl_client*, wl_resource*, std::int32_t, std::int32_t)
    {
    }
    static void surfCommit(wl_client*, wl_resource* res)
    {
        auto* ss = static_cast<SurfState*>(wl_resource_get_user_data(res));
        if (ss && ss->xdgRes && ss->tlRes && !ss->configured) {
            ss->configured = true;
            wl_array states;
            wl_array_init(&states);
            xdg_toplevel_send_configure(ss->tlRes, 320, 240, &states);
            wl_array_release(&states);
            xdg_surface_send_configure(ss->xdgRes, ss->host->nextSerial++);
        }
    }
    static const struct wl_surface_interface& surfIface() noexcept
    {
        static const struct wl_surface_interface v = []() {
            struct wl_surface_interface i{};
            i.destroy = noopRes;
            i.attach = noopAttach;
            i.damage = noopDmg;
            i.frame = noopFrame;
            i.set_opaque_region = noopReg;
            i.set_input_region = noopReg;
            i.commit = surfCommit;
            i.set_buffer_transform = noopInt;
            i.set_buffer_scale = noopInt;
            i.damage_buffer = noopDmg;
            i.offset = noopOff;
            return i;
        }();
        return v;
    }
    static void compCreateSurf(wl_client* client, wl_resource* res, std::uint32_t id)
    {
        auto* host = static_cast<MockHostWithSeat*>(wl_resource_get_user_data(res));
        wl_resource* sr = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(res), id);
        auto* ss = new SurfState();
        ss->host = host;
        ss->surfRes = sr;
        {
            std::lock_guard<std::mutex> lk(host->mutex);
            host->activeSurface = sr;
        }
        wl_resource_set_implementation(sr, &surfIface(), ss, [](wl_resource* r) {
            auto* s = static_cast<SurfState*>(wl_resource_get_user_data(r));
            if (s) {
                if (s->tlRes) {
                    wl_resource_set_user_data(s->tlRes, nullptr);
                }
                if (s->xdgRes) {
                    wl_resource_set_user_data(s->xdgRes, nullptr);
                }
                {
                    std::lock_guard<std::mutex> lk(s->host->mutex);
                    if (s->host->activeSurface == r) {
                        s->host->activeSurface = nullptr;
                    }
                }
                delete s;
            }
        });
    }
    static void compCreateReg(wl_client* c, wl_resource*, std::uint32_t id)
    {
        wl_resource* rr = wl_resource_create(c, &wl_region_interface, 1, id);
        static constexpr struct wl_region_interface kReg = {
            .destroy = noopRes,
            .add = noopDmg,
            .subtract = noopDmg,
        };
        wl_resource_set_implementation(rr, &kReg, nullptr, nullptr);
    }
    static const struct wl_compositor_interface& compIface() noexcept
    {
        static const struct wl_compositor_interface v = []() {
            struct wl_compositor_interface i{};
            i.create_surface = compCreateSurf;
            i.create_region = compCreateReg;
            return i;
        }();
        return v;
    }
    static void bindComp(wl_client* c, void* data, std::uint32_t ver, std::uint32_t id)
    {
        wl_resource* r = wl_resource_create(c, &wl_compositor_interface, std::min(ver, 6u), id);
        wl_resource_set_implementation(r, &compIface(), data, nullptr);
    }

    static void shmPoolCreateBuf(wl_client* c, wl_resource*, std::uint32_t id, std::int32_t, std::int32_t, std::int32_t,
                                 std::int32_t, std::uint32_t)
    {
        wl_resource* br = wl_resource_create(c, &wl_buffer_interface, 1, id);
        static constexpr struct wl_buffer_interface kBuf = {.destroy = noopRes};
        wl_resource_set_implementation(br, &kBuf, nullptr, nullptr);
    }
    static void shmPoolResize(wl_client*, wl_resource*, std::int32_t)
    {
    }
    static void shmCreatePool(wl_client* c, wl_resource*, std::uint32_t id, std::int32_t fd, std::int32_t)
    {
        if (fd >= 0) {
            ::close(fd);
        }
        wl_resource* pr = wl_resource_create(c, &wl_shm_pool_interface, 1, id);
        static constexpr struct wl_shm_pool_interface kPool = {
            .create_buffer = shmPoolCreateBuf,
            .destroy = noopRes,
            .resize = shmPoolResize,
        };
        wl_resource_set_implementation(pr, &kPool, nullptr, nullptr);
    }
    static void bindShm(wl_client* c, void*, std::uint32_t ver, std::uint32_t id)
    {
        wl_resource* r = wl_resource_create(c, &wl_shm_interface, std::min(ver, 2u), id);
        static constexpr struct wl_shm_interface kShm = {.create_pool = shmCreatePool, .release = noopRes};
        wl_resource_set_implementation(r, &kShm, nullptr, nullptr);
        wl_shm_send_format(r, WL_SHM_FORMAT_XRGB8888);
    }

    static void tlNoopStr(wl_client*, wl_resource*, const char*)
    {
    }
    static void tlNoopMenu(wl_client*, wl_resource*, wl_resource*, std::uint32_t, std::int32_t, std::int32_t)
    {
    }
    static void tlNoopMove(wl_client*, wl_resource*, wl_resource*, std::uint32_t)
    {
    }
    static void tlNoopResize(wl_client*, wl_resource*, wl_resource*, std::uint32_t, std::uint32_t)
    {
    }
    static void tlNoopVoid(wl_client*, wl_resource*)
    {
    }
    static void xsGetToplevel(wl_client* c, wl_resource* res, std::uint32_t id)
    {
        auto* ss = static_cast<SurfState*>(wl_resource_get_user_data(res));
        wl_resource* tl = wl_resource_create(c, &xdg_toplevel_interface, wl_resource_get_version(res), id);
        static constexpr struct xdg_toplevel_interface kTl = {
            .destroy = noopRes,
            .set_parent = noopReg,
            .set_title = tlNoopStr,
            .set_app_id = tlNoopStr,
            .show_window_menu = tlNoopMenu,
            .move = tlNoopMove,
            .resize = tlNoopResize,
            .set_max_size = noopOff,
            .set_min_size = noopOff,
            .set_maximized = tlNoopVoid,
            .unset_maximized = tlNoopVoid,
            .set_fullscreen = noopReg,
            .unset_fullscreen = tlNoopVoid,
            .set_minimized = tlNoopVoid,
        };
        wl_resource_set_implementation(tl, &kTl, ss, [](wl_resource* r) {
            auto* s = static_cast<SurfState*>(wl_resource_get_user_data(r));
            if (s && s->tlRes == r) {
                s->tlRes = nullptr;
            }
        });
        if (ss) {
            ss->tlRes = tl;
        }
    }
    static void xsGetPopup(wl_client*, wl_resource*, std::uint32_t, wl_resource*, wl_resource*)
    {
    }
    static void xsAck(wl_client*, wl_resource*, std::uint32_t)
    {
    }
    static void wmCreatePos(wl_client*, wl_resource*, std::uint32_t)
    {
    }
    static void wmGetXdgSurf(wl_client* c, wl_resource* res, std::uint32_t id, wl_resource* sr)
    {
        auto* ss = static_cast<SurfState*>(wl_resource_get_user_data(sr));
        wl_resource* xs = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(res), id);
        static constexpr struct xdg_surface_interface kXs = {
            .destroy = noopRes,
            .get_toplevel = xsGetToplevel,
            .get_popup = xsGetPopup,
            .set_window_geometry = noopDmg,
            .ack_configure = xsAck,
        };
        wl_resource_set_implementation(xs, &kXs, ss, [](wl_resource* r) {
            auto* s = static_cast<SurfState*>(wl_resource_get_user_data(r));
            if (s && s->xdgRes == r) {
                s->xdgRes = nullptr;
            }
        });
        if (ss) {
            ss->xdgRes = xs;
        }
    }
    static void wmPong(wl_client*, wl_resource*, std::uint32_t)
    {
    }
    static void bindWm(wl_client* c, void* data, std::uint32_t ver, std::uint32_t id)
    {
        wl_resource* r = wl_resource_create(c, &xdg_wm_base_interface, std::min(ver, 6u), id);
        static constexpr struct xdg_wm_base_interface kWm = {
            .destroy = noopRes,
            .create_positioner = wmCreatePos,
            .get_xdg_surface = wmGetXdgSurf,
            .pong = wmPong,
        };
        wl_resource_set_implementation(r, &kWm, data, nullptr);
    }

    static void ptrSetCursor(wl_client*, wl_resource*, std::uint32_t, wl_resource*, std::int32_t, std::int32_t)
    {
    }
    static void seatGetPtr(wl_client* c, wl_resource* res, std::uint32_t id)
    {
        auto* host = static_cast<MockHostWithSeat*>(wl_resource_get_user_data(res));
        wl_resource* pr = wl_resource_create(c, &wl_pointer_interface, wl_resource_get_version(res), id);
        static constexpr struct wl_pointer_interface kPtr = {.set_cursor = ptrSetCursor, .release = noopRes};
        {
            std::lock_guard<std::mutex> lk(host->mutex);
            host->activePointer = pr;
        }
        wl_resource_set_implementation(pr, &kPtr, host, [](wl_resource* r) {
            auto* h = static_cast<MockHostWithSeat*>(wl_resource_get_user_data(r));
            if (h) {
                std::lock_guard<std::mutex> lk(h->mutex);
                if (h->activePointer == r) {
                    h->activePointer = nullptr;
                }
            }
        });
    }
    static void seatGetKb(wl_client* c, wl_resource* res, std::uint32_t id)
    {
        auto* host = static_cast<MockHostWithSeat*>(wl_resource_get_user_data(res));
        wl_resource* kr = wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(res), id);
        static constexpr struct wl_keyboard_interface kKb = {.release = noopRes};
        {
            std::lock_guard<std::mutex> lk(host->mutex);
            host->activeKeyboard = kr;
        }
        wl_resource_set_implementation(kr, &kKb, host, [](wl_resource* r) {
            auto* h = static_cast<MockHostWithSeat*>(wl_resource_get_user_data(r));
            if (h) {
                std::lock_guard<std::mutex> lk(h->mutex);
                if (h->activeKeyboard == r) {
                    h->activeKeyboard = nullptr;
                }
            }
        });
    }
    static void seatGetTouch(wl_client*, wl_resource*, std::uint32_t)
    {
    }
    static void bindSeat(wl_client* c, void* data, std::uint32_t ver, std::uint32_t id)
    {
        wl_resource* r = wl_resource_create(c, &wl_seat_interface, std::min(ver, 9u), id);
        static constexpr struct wl_seat_interface kSeat = {
            .get_pointer = seatGetPtr,
            .get_keyboard = seatGetKb,
            .get_touch = seatGetTouch,
            .release = noopRes,
        };
        wl_resource_set_implementation(r, &kSeat, data, nullptr);
        wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
        wl_seat_send_name(r, "host-seat");
    }

    static int onWake(int fd, std::uint32_t, void* data)
    {
        std::uint64_t v = 0;
        (void)::read(fd, &v, sizeof(v));
        auto* host = static_cast<MockHostWithSeat*>(data);
        wl_resource* surf = nullptr;
        wl_resource* ptr = nullptr;
        wl_resource* kb = nullptr;
        bool send = false;
        {
            std::lock_guard<std::mutex> lk(host->mutex);
            send = host->pendingSendInput;
            host->pendingSendInput = false;
            surf = host->activeSurface;
            ptr = host->activePointer;
            kb = host->activeKeyboard;
        }
        if (send && surf && ptr && kb) {
            wl_pointer_send_enter(ptr, host->nextSerial++, surf, wl_fixed_from_int(50), wl_fixed_from_int(50));
            wl_pointer_send_motion(ptr, 10, wl_fixed_from_int(60), wl_fixed_from_int(60));
            wl_pointer_send_button(ptr, host->nextSerial++, 12, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
            wl_pointer_send_button(ptr, host->nextSerial++, 14, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
            wl_pointer_send_frame(ptr);

            wl_array keys;
            wl_array_init(&keys);
            wl_keyboard_send_enter(kb, host->nextSerial++, surf, &keys);
            wl_array_release(&keys);
            wl_keyboard_send_key(kb, host->nextSerial++, 20, KEY_A, WL_KEYBOARD_KEY_STATE_PRESSED);
            wl_keyboard_send_key(kb, host->nextSerial++, 22, KEY_A, WL_KEYBOARD_KEY_STATE_RELEASED);
            // Hold KEY_B across host wl_keyboard.leave, then re-enter and press KEY_B again
            // to verify WaylandBackend synthesizes release on leave instead of stranding KEY_B.
            wl_keyboard_send_key(kb, host->nextSerial++, 24, KEY_B, WL_KEYBOARD_KEY_STATE_PRESSED);
            wl_keyboard_send_leave(kb, host->nextSerial++, surf);
            wl_array keys2;
            wl_array_init(&keys2);
            wl_keyboard_send_enter(kb, host->nextSerial++, surf, &keys2);
            wl_array_release(&keys2);
            wl_keyboard_send_key(kb, host->nextSerial++, 30, KEY_B, WL_KEYBOARD_KEY_STATE_PRESSED);
            wl_keyboard_send_key(kb, host->nextSerial++, 32, KEY_B, WL_KEYBOARD_KEY_STATE_RELEASED);
            wl_display_flush_clients(host->display);
        }
        return 0;
    }

    bool start()
    {
        display = wl_display_create();
        if (!display) {
            return false;
        }
        const char* sock = wl_display_add_socket_auto(display);
        if (!sock) {
            wl_display_destroy(display);
            display = nullptr;
            return false;
        }
        socketName = sock;
        wl_global_create(display, &wl_compositor_interface, 6, this, bindComp);
        wl_global_create(display, &wl_shm_interface, 2, this, bindShm);
        wl_global_create(display, &xdg_wm_base_interface, 6, this, bindWm);
        wl_global_create(display, &wl_seat_interface, 9, this, bindSeat);
        wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        wakeSource = wl_event_loop_add_fd(wl_display_get_event_loop(display), wakeFd, WL_EVENT_READABLE, onWake, this);
        running.store(true, std::memory_order_release);
        thread = std::thread([this]() {
            wl_event_loop* loop = wl_display_get_event_loop(display);
            while (running.load(std::memory_order_acquire)) {
                wl_display_flush_clients(display);
                wl_event_loop_dispatch(loop, 10);
            }
            wl_display_flush_clients(display);
        });
        return true;
    }

    void triggerHostInput()
    {
        {
            std::lock_guard<std::mutex> lk(mutex);
            pendingSendInput = true;
        }
        const std::uint64_t one = 1;
        (void)::write(wakeFd, &one, sizeof(one));
    }

    ~MockHostWithSeat()
    {
        running.store(false, std::memory_order_release);
        if (wakeFd >= 0) {
            const std::uint64_t one = 1;
            (void)::write(wakeFd, &one, sizeof(one));
        }
        if (thread.joinable()) {
            thread.join();
        }
        if (wakeSource) {
            wl_event_source_remove(wakeSource);
            wakeSource = nullptr;
        }
        if (display) {
            wl_display_destroy(display);
        }
        if (wakeFd >= 0) {
            ::close(wakeFd);
        }
    }
};

} // namespace

class TestPhase4Input : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    void virtualKeyboardTypesTextIntoClient();
    void virtualPointerAndFocusModels();
    void pointerConstraintsRelativePointerAndCursorShape();
    void constraintsKeepThePointerOnTheShownPart();
    void shortcutsBackendUserBindsInhibitAndConfigReload();
    void nestedHostSeatForwardsInput();

private:
    std::unique_ptr<ScopedRuntimeDir> m_runtimeDir;
};

void TestPhase4Input::initTestCase()
{
    m_runtimeDir = std::make_unique<ScopedRuntimeDir>();
    QVERIFY(m_runtimeDir->dir.isValid());
}

void TestPhase4Input::cleanupTestCase()
{
    m_runtimeDir.reset();
}

void TestPhase4Input::virtualKeyboardTypesTextIntoClient()
{
    Compositor comp;
    comp.setTestMode(true);
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 800, 600, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    InputTestClient client;
    QVERIFY(client.connectAndMap(comp.display().socketName(), comp, 200, 150));
    QVERIFY(client.keymapCount >= 1);
    QCOMPARE(client.repeatRate, 25);
    QCOMPARE(client.repeatDelay, 600);
    QVERIFY(client.keyboardEntered);
    QVERIFY(client.activated);

    VirtualInputClient vinput;
    QVERIFY(vinput.connect(comp.display().socketName(), comp));

    // Type "helloA" via zwp_virtual_keyboard_v1 (evdev keycodes).
    const auto tapKey = [&](std::uint32_t code, std::uint32_t t) {
        zwp_virtual_keyboard_v1_key(vinput.vkb, t, code, WL_KEYBOARD_KEY_STATE_PRESSED);
        zwp_virtual_keyboard_v1_key(vinput.vkb, t + 1, code, WL_KEYBOARD_KEY_STATE_RELEASED);
    };
    tapKey(KEY_H, 10);
    tapKey(KEY_E, 20);
    tapKey(KEY_L, 30);
    tapKey(KEY_L, 40);
    tapKey(KEY_O, 50);
    zwp_virtual_keyboard_v1_key(vinput.vkb, 60, KEY_LEFTSHIFT, WL_KEYBOARD_KEY_STATE_PRESSED);
    tapKey(KEY_A, 62);
    zwp_virtual_keyboard_v1_key(vinput.vkb, 64, KEY_LEFTSHIFT, WL_KEYBOARD_KEY_STATE_RELEASED);

    vinput.pump(comp);
    client.pump(comp);
    client.pump(comp);

    QCOMPARE(QString::fromStdString(client.typedText), QStringLiteral("helloA"));
}

void TestPhase4Input::virtualPointerAndFocusModels()
{
    Compositor comp;
    comp.setTestMode(true);
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 800, 600, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    InputTestClient clientA;
    QVERIFY(clientA.connectAndMap(comp.display().socketName(), comp, 200, 200));
    InputTestClient clientB;
    QVERIFY(clientB.connectAndMap(comp.display().socketName(), comp, 200, 200));

    // Place view A at (0, 0) and view B at (300, 0).
    QCOMPARE(comp.stackingOrder().size(), std::size_t{2});
    const ViewId viewA = comp.stackingOrder()[0];
    const ViewId viewB = comp.stackingOrder()[1];
    comp.scene().setPosition(comp.views().hot(viewA)->viewRootNode, 0, 0);
    comp.scene().setPosition(comp.views().hot(viewB)->viewRootNode, 300, 0);
    comp.focusView(viewA);
    comp.raiseView(viewA);
    clientA.pump(comp);
    clientB.pump(comp);
    QCOMPARE(comp.input().activeView(), viewA);
    QVERIFY(clientA.keyboardEntered);
    QVERIFY(!clientB.keyboardEntered);

    VirtualInputClient vinput;
    QVERIFY(vinput.connect(comp.display().socketName(), comp));

    // 1. FocusPolicy::Click. Hover over B does not focus B. Click focuses and raises B.
    comp.setFocusPolicy(FocusPolicy::Click);
    zwlr_virtual_pointer_v1_motion_absolute(vinput.vptr, 10, 400, 100, 800, 600);
    zwlr_virtual_pointer_v1_frame(vinput.vptr);
    vinput.pump(comp);
    clientA.pump(comp);
    clientB.pump(comp);
    QVERIFY(clientB.pointerEntered);
    QCOMPARE(comp.input().activeView(), viewA);

    zwlr_virtual_pointer_v1_button(vinput.vptr, 20, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    zwlr_virtual_pointer_v1_button(vinput.vptr, 22, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_axis_source(vinput.vptr, WL_POINTER_AXIS_SOURCE_WHEEL);
    zwlr_virtual_pointer_v1_axis_discrete(vinput.vptr, 24, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_int(15), 1);
    zwlr_virtual_pointer_v1_frame(vinput.vptr);
    vinput.pump(comp);
    clientA.pump(comp);
    clientB.pump(comp);
    QCOMPARE(comp.input().activeView(), viewB);
    QCOMPARE(comp.stackingOrder().back(), viewB);
    QVERIFY(clientB.keyboardEntered);
    QVERIFY(clientB.activated);
    QVERIFY(!clientA.activated);
    QVERIFY(clientB.axisEvents >= 1);
    QVERIFY(clientB.axisSourceEvents >= 1);
    QCOMPARE(clientB.axisValue120Sum, 120);

    // 2. FocusPolicy::FollowMouse. Hover over A focuses A. Moving to empty background clears focus.
    comp.setFocusPolicy(FocusPolicy::FollowMouse);
    zwlr_virtual_pointer_v1_motion_absolute(vinput.vptr, 30, 100, 100, 800, 600);
    zwlr_virtual_pointer_v1_frame(vinput.vptr);
    vinput.pump(comp);
    clientA.pump(comp);
    clientB.pump(comp);
    QCOMPARE(comp.input().activeView(), viewA);

    zwlr_virtual_pointer_v1_motion_absolute(vinput.vptr, 40, 650, 450, 800, 600);
    zwlr_virtual_pointer_v1_frame(vinput.vptr);
    vinput.pump(comp);
    clientA.pump(comp);
    QVERIFY(!comp.input().activeView().isValid());

    // 3. FocusPolicy::Sloppy. Hover over B focuses B. Moving to empty background keeps B focused.
    comp.setFocusPolicy(FocusPolicy::Sloppy);
    zwlr_virtual_pointer_v1_motion_absolute(vinput.vptr, 50, 400, 100, 800, 600);
    zwlr_virtual_pointer_v1_frame(vinput.vptr);
    vinput.pump(comp);
    clientB.pump(comp);
    QCOMPARE(comp.input().activeView(), viewB);

    zwlr_virtual_pointer_v1_motion_absolute(vinput.vptr, 60, 650, 450, 800, 600);
    zwlr_virtual_pointer_v1_frame(vinput.vptr);
    vinput.pump(comp);
    clientB.pump(comp);
    QCOMPARE(comp.input().activeView(), viewB);
}

/// The pointer of a confined window and the place that a lock asks for stay on the part of the window that shows.
void TestPhase4Input::constraintsKeepThePointerOnTheShownPart()
{
    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 800, 600, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    RectI crop{0, 0, 120, 600};
    const auto guard = qScopeGuard([&]() {
        comp.setPlacementObserver(PlacementObserver{});
        comp.shutdown();
    });
    InputTestClient client;
    QVERIFY(client.connectAndMap(comp.display().socketName(), comp, 200, 200));
    const ViewId view = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(view, RectI{0, 0, 200, 200}));
    comp.setPlacementObserver(PlacementObserver{
        .userData = &crop,
        .viewCrop =
            [](void* data, ViewId) {
                return *static_cast<const RectI*>(data);
            },
    });
    comp.applyCommits();
    comp.injectPointerMotionAbsolute(10, 50.0, 50.0);
    comp.injectPointerFrame();
    client.pump(comp);
    QVERIFY(client.pointerEntered);

    client.confinedPtr = zwp_pointer_constraints_v1_confine_pointer(
        client.constraints, client.surface, client.pointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_confined_pointer_v1_add_listener(client.confinedPtr, &InputTestClient::kConfineListener, &client);
    client.pump(comp);
    QCOMPARE(client.confinedCount, 1);
    comp.injectPointerMotionRelative(20, 100.0, 0.0);
    client.pump(comp);
    QCOMPARE(comp.input().pointerX(), 119.0);

    // A region of the client that the edge cuts.
    wl_region* const region = wl_compositor_create_region(client.compositor);
    wl_region_add(region, 40, 0, 140, 200);
    zwp_confined_pointer_v1_set_region(client.confinedPtr, region);
    wl_region_destroy(region);
    wl_surface_commit(client.surface);
    client.pump(comp);
    comp.injectPointerMotionRelative(30, -30.0, 0.0);
    comp.injectPointerMotionRelative(40, 100.0, 0.0);
    client.pump(comp);
    QCOMPARE(comp.input().pointerX(), 119.0);
    zwp_confined_pointer_v1_destroy(client.confinedPtr);
    client.confinedPtr = nullptr;

    // The column scrolled, and the pointer is over the part that does not show.
    crop.width = 100;
    comp.applyCommits();
    client.lockedPtr = zwp_pointer_constraints_v1_lock_pointer(client.constraints, client.surface, client.pointer,
                                                               nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    zwp_locked_pointer_v1_add_listener(client.lockedPtr, &InputTestClient::kLockListener, &client);
    client.pump(comp);
    QCOMPARE(client.lockedCount, 0);
    zwp_locked_pointer_v1_destroy(client.lockedPtr);
    crop.width = 120;
    comp.applyCommits();

    client.lockedPtr = zwp_pointer_constraints_v1_lock_pointer(client.constraints, client.surface, client.pointer,
                                                               nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    zwp_locked_pointer_v1_add_listener(client.lockedPtr, &InputTestClient::kLockListener, &client);
    client.pump(comp);
    QCOMPARE(client.lockedCount, 1);
    zwp_locked_pointer_v1_set_cursor_position_hint(client.lockedPtr, wl_fixed_from_int(180), wl_fixed_from_int(58));
    wl_surface_commit(client.surface);
    client.pump(comp);
    zwp_locked_pointer_v1_destroy(client.lockedPtr);
    client.lockedPtr = nullptr;
    client.pump(comp);
    QCOMPARE(comp.input().pointerX(), 119.0);
    QCOMPARE(comp.input().pointerY(), 58.0);
}

void TestPhase4Input::pointerConstraintsRelativePointerAndCursorShape()
{
    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 800, 600, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    InputTestClient client;
    QVERIFY(client.connectAndMap(comp.display().socketName(), comp, 200, 200));
    const ViewId view = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(view, RectI{0, 0, 200, 200}));
    QVERIFY(client.relPtrMgr != nullptr);
    QVERIFY(client.constraints != nullptr);
    QVERIFY(client.cursorShapeMgr != nullptr);

    client.relPtr = zwp_relative_pointer_manager_v1_get_relative_pointer(client.relPtrMgr, client.pointer);
    zwp_relative_pointer_v1_add_listener(client.relPtr, &InputTestClient::kRelListener, &client);
    client.cursorShapeDev = wp_cursor_shape_manager_v1_get_pointer(client.cursorShapeMgr, client.pointer);
    client.pump(comp);

    // Verify wl_pointer.enter precedes locked when a constraint already exists before focus enters.
    client.wireEventLog.clear();
    client.lockedPtr = zwp_pointer_constraints_v1_lock_pointer(client.constraints, client.surface, client.pointer,
                                                               nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    zwp_locked_pointer_v1_add_listener(client.lockedPtr, &InputTestClient::kLockListener, &client);
    client.pump(comp);
    QCOMPARE(client.lockedCount, 0);

    // Move pointer into client surface (50, 50).
    comp.injectPointerMotionAbsolute(10, 50.0, 50.0);
    comp.injectPointerFrame();
    client.pump(comp);
    QVERIFY(client.pointerEntered);
    QCOMPARE(client.lockedCount, 1);
    QVERIFY(client.wireEventLog.size() >= 2);
    QCOMPARE(client.wireEventLog[0], std::string("ptr_enter"));
    QCOMPARE(client.wireEventLog[1], std::string("locked"));

    // Cursor shape request supports full v1 shape range (including zoom_out = 34) and rejects bad serial.
    wp_cursor_shape_device_v1_set_shape(client.cursorShapeDev, client.pointerEnterSerial,
                                        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT);
    client.pump(comp);
    QCOMPARE(comp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT});
    wp_cursor_shape_device_v1_set_shape(client.cursorShapeDev, 0, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
    client.pump(comp);
    QCOMPARE(comp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT});

    client.relDxSum = 0.0;
    client.relDySum = 0.0;
    comp.injectPointerMotionRelative(20, 15.0, -7.0);
    client.pump(comp);
    QCOMPARE(comp.input().pointerX(), 50.0);
    QCOMPARE(comp.input().pointerY(), 50.0);
    QCOMPARE(client.relDxSum, 15.0);
    QCOMPARE(client.relDySum, -7.0);

#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
    // wp_pointer_warp_v1 is rejected cleanly while a zwp_locked_pointer_v1 lock is active.
    QVERIFY(client.warpMgr != nullptr);
    wp_pointer_warp_v1_warp_pointer(client.warpMgr, client.surface, client.pointer, wl_fixed_from_int(80),
                                    wl_fixed_from_int(80), client.pointerEnterSerial);
    client.pump(comp);
    QCOMPARE(wl_display_get_error(client.display), 0);
    QCOMPARE(comp.input().pointerX(), 50.0);
    QCOMPARE(comp.input().pointerY(), 50.0);
    QCOMPARE(client.unlockedCount, 0);
#endif

    // Set double-buffered cursor position hint, commit surface, and destroy lock to warp to (42, 58).
    zwp_locked_pointer_v1_set_cursor_position_hint(client.lockedPtr, wl_fixed_from_int(42), wl_fixed_from_int(58));
    wl_surface_commit(client.surface);
    client.pump(comp);
    zwp_locked_pointer_v1_destroy(client.lockedPtr);
    client.lockedPtr = nullptr;
    client.pump(comp);
    QCOMPARE(comp.input().pointerX(), 42.0);
    QCOMPARE(comp.input().pointerY(), 58.0);

#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
    // Unlocked wp_pointer_warp_v1 moves the pointer without emitting zwp_relative_pointer_v1 events.
    client.relEvents = 0;
    client.relDxSum = 0.0;
    client.relDySum = 0.0;
    wp_pointer_warp_v1_warp_pointer(client.warpMgr, client.surface, client.pointer, wl_fixed_from_int(35),
                                    wl_fixed_from_int(45), client.pointerEnterSerial);
    client.pump(comp);
    QCOMPARE(wl_display_get_error(client.display), 0);
    QCOMPARE(comp.input().pointerX(), 35.0);
    QCOMPARE(comp.input().pointerY(), 45.0);
    QCOMPARE(client.relEvents, 0);
    QCOMPARE(client.relDxSum, 0.0);
    QCOMPARE(client.relDySum, 0.0);
#endif

    // Confine pointer to sub-region [10, 60) x [10, 60).
    wl_region* reg = wl_compositor_create_region(client.compositor);
    wl_region_add(reg, 10, 10, 50, 50);
    client.confinedPtr = zwp_pointer_constraints_v1_confine_pointer(
        client.constraints, client.surface, client.pointer, reg, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    wl_region_destroy(reg);
    zwp_confined_pointer_v1_add_listener(client.confinedPtr, &InputTestClient::kConfineListener, &client);
    client.pump(comp);
    QCOMPARE(client.confinedCount, 1);

#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
    // Confined wp_pointer_warp_v1 clamps to the confined region without emitting relative_motion.
    client.relEvents = 0;
    client.relDxSum = 0.0;
    client.relDySum = 0.0;
    wp_pointer_warp_v1_warp_pointer(client.warpMgr, client.surface, client.pointer, wl_fixed_from_int(150),
                                    wl_fixed_from_int(150), client.pointerEnterSerial);
    client.pump(comp);
    QCOMPARE(wl_display_get_error(client.display), 0);
    QCOMPARE(comp.input().pointerX(), 59.0);
    QCOMPARE(comp.input().pointerY(), 59.0);
    QCOMPARE(client.relEvents, 0);

    // Move view partially off-output to (-50, 0):
    // 1) A confined region straddling the output edge ([30, 90) -> global [-20, 40)) clamps warps to the
    //    intersection with output bounds ([0, 40)).
    // 2) A confined region completely off-output ([0, 40) -> global [-50, -10)) rejects the warp cleanly.
    const std::vector<ViewId> allViews = comp.views().ids();
    QCOMPARE(allViews.size(), std::size_t{1});
    const ViewId mainView = allViews[0];
    comp.setViewGeometry(mainView, RectI{-50, 0, 200, 200});
    wl_region* straddleConfine = wl_compositor_create_region(client.compositor);
    wl_region_add(straddleConfine, 30, 10, 60, 50);
    zwp_confined_pointer_v1_set_region(client.confinedPtr, straddleConfine);
    wl_region_destroy(straddleConfine);
    wl_surface_commit(client.surface);
    client.pump(comp);
    wp_pointer_warp_v1_warp_pointer(client.warpMgr, client.surface, client.pointer, wl_fixed_from_int(35),
                                    wl_fixed_from_int(30), client.pointerEnterSerial);
    client.pump(comp);
    QCOMPARE(wl_display_get_error(client.display), 0);
    QCOMPARE(comp.input().pointerX(), 0.0);
    QCOMPARE(comp.input().pointerY(), 30.0);

    wl_region* offscreenConfine = wl_compositor_create_region(client.compositor);
    wl_region_add(offscreenConfine, 0, 10, 40, 50);
    zwp_confined_pointer_v1_set_region(client.confinedPtr, offscreenConfine);
    wl_region_destroy(offscreenConfine);
    wl_surface_commit(client.surface);
    client.pump(comp);
    const double preOffscreenX = comp.input().pointerX();
    const double preOffscreenY = comp.input().pointerY();
    wp_pointer_warp_v1_warp_pointer(client.warpMgr, client.surface, client.pointer, wl_fixed_from_int(20),
                                    wl_fixed_from_int(30), client.pointerEnterSerial);
    client.pump(comp);
    QCOMPARE(wl_display_get_error(client.display), 0);
    QCOMPARE(comp.input().pointerX(), preOffscreenX);
    QCOMPARE(comp.input().pointerY(), preOffscreenY);

    // Restore view position and [10, 60) x [10, 60) confinement for subsequent assertions.
    comp.setViewGeometry(mainView, RectI{0, 0, 200, 200});
    wl_region* restoreReg = wl_compositor_create_region(client.compositor);
    wl_region_add(restoreReg, 10, 10, 50, 50);
    zwp_confined_pointer_v1_set_region(client.confinedPtr, restoreReg);
    wl_region_destroy(restoreReg);
    wl_surface_commit(client.surface);
    client.pump(comp);
#endif

    comp.injectPointerMotionAbsolute(30, 500.0, 500.0);
    comp.injectPointerFrame();
    client.pump(comp);
    QCOMPARE(comp.input().pointerX(), 59.0);
    QCOMPARE(comp.input().pointerY(), 59.0);

    // Shrinking the confined region excludes (59, 59) and warps the pointer inside [10, 30) x [10, 30)
    // without emitting relative_motion.
    client.relDxSum = 0.0;
    client.relDySum = 0.0;
    wl_region* smallerReg = wl_compositor_create_region(client.compositor);
    wl_region_add(smallerReg, 10, 10, 20, 20);
    zwp_confined_pointer_v1_set_region(client.confinedPtr, smallerReg);
    wl_region_destroy(smallerReg);
    wl_surface_commit(client.surface);
    client.pump(comp);
    QCOMPARE(comp.input().pointerX(), 29.0);
    QCOMPARE(comp.input().pointerY(), 29.0);
    QCOMPARE(client.relDxSum, 0.0);
    QCOMPARE(client.relDySum, 0.0);

    // Client cursor surface updates software cursor geometry and stays disabled in the scene tree
    // so it is never rendered twice (once at (0, 0) and once at the pointer position).
    wl_surface* cursorSurf = wl_compositor_create_surface(client.compositor);
    TestShmBuffer cursorBuf;
    QVERIFY(cursorBuf.create(client.shm, 24, 24));
    wl_pointer_set_cursor(client.pointer, client.pointerEnterSerial, cursorSurf, 4, 5);
    wl_surface_attach(cursorSurf, cursorBuf.buffer, 0, 0);
    wl_surface_damage_buffer(cursorSurf, 0, 0, 24, 24);
    wl_surface_commit(cursorSurf);
    client.pump(comp);

    const SoftwareCursorState swCursor = comp.softwareCursor();
    QVERIFY(swCursor.visible);
    QVERIFY(swCursor.surface.isValid());
    QCOMPARE(swCursor.width, 24);
    QCOMPARE(swCursor.height, 24);
    QCOMPARE(swCursor.hotspotX, 4);
    QCOMPARE(swCursor.hotspotY, 5);
    const SurfaceHot* const cursorSh = comp.surfaces().hot(swCursor.surface);
    QVERIFY(cursorSh != nullptr);
    QCOMPARE(cursorSh->role, SurfaceRole::Cursor);
    const NodeHot* const cursorContainer = comp.scene().hot(cursorSh->containerNode);
    const NodeHot* const cursorContent = comp.scene().hot(cursorSh->contentNode);
    QVERIFY(cursorContainer != nullptr);
    QVERIFY(cursorContent != nullptr);
    QVERIFY(!hasNodeFlag(cursorContainer->flags, NodeFlags::Enabled));
    QVERIFY(!hasNodeFlag(cursorContent->flags, NodeFlags::Enabled));

    wl_surface_destroy(cursorSurf);
    cursorBuf.reset();
    client.pump(comp);
}

void TestPhase4Input::shortcutsBackendUserBindsInhibitAndConfigReload()
{
    std::vector<std::vector<std::string>> spawnedCommands;
    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 800, 600, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.input().setCommandRunner(nullptr, nullptr);
        comp.shutdown();
    });

    InputTestClient client;
    QVERIFY(client.connectAndMap(comp.display().socketName(), comp, 200, 150));
    QVERIFY(client.inhibitMgr != nullptr);

    PhosphorShortcutBackend shortcuts(&comp);
    QSignalSpy readySpy(&shortcuts, &PhosphorShortcuts::IBackend::ready);
    QSignalSpy actSpy(&shortcuts, &PhosphorShortcuts::IBackend::activated);

    const QKeySequence superTab(Qt::META | Qt::Key_Tab);
    shortcuts.registerShortcut(QStringLiteral("open_switcher"), superTab, superTab, QStringLiteral("Open switcher"));
    // Multi-chord sequences are unsupported and must report unbound (empty trigger list).
    const QKeySequence multiChord(QStringLiteral("Ctrl+K, Ctrl+C"));
    shortcuts.registerShortcut(QStringLiteral("multi_chord"), multiChord, multiChord, QStringLiteral("Multi chord"));
    shortcuts.flush();
    QCOMPARE(readySpy.count(), 1);
    const auto trig = shortcuts.currentTriggers(QStringLiteral("open_switcher"));
    QVERIFY(trig.has_value());
    QCOMPARE(trig->size(), 1);
    const auto multiTrig = shortcuts.currentTriggers(QStringLiteral("multi_chord"));
    QVERIFY(multiTrig.has_value());
    QVERIFY(multiTrig->isEmpty());
    QVERIFY(!shortcuts.currentTriggers(QStringLiteral("unknown_id")).has_value());

    comp.input().setCommandRunner(
        [](void* ud, const std::vector<std::string>& cmd) {
            static_cast<std::vector<std::vector<std::string>>*>(ud)->push_back(cmd);
        },
        &spawnedCommands);
    std::uint32_t bindMods = 0;
    std::uint32_t bindSym = 0;
    QVERIFY(parseKeyCombo("Super+Return", bindMods, bindSym));
    comp.input().addUserCommandBind("launch_term", bindMods, bindSym, {"foot", "--maximized"});

    // Trigger Super+Tab shortcut: activated emits and KEY_TAB press+release are suppressed from client.
    client.keyEvents.clear();
    comp.injectKey(10, KEY_LEFTMETA, true);
    comp.injectKey(12, KEY_TAB, true);
    comp.injectKey(14, KEY_TAB, false);
    comp.injectKey(16, KEY_LEFTMETA, false);
    client.pump(comp);
    QCOMPARE(actSpy.count(), 1);
    QCOMPARE(actSpy.at(0).at(0).toString(), QStringLiteral("open_switcher"));
    QVERIFY(!client.keyEvents.empty());
    bool sawMeta1 = false;
    for (const auto& [k, _] : client.keyEvents) {
        if (k == KEY_LEFTMETA) {
            sawMeta1 = true;
        }
        QVERIFY2(k != KEY_TAB, "Suppressed shortcut key leaked to focused client");
    }
    QVERIFY(sawMeta1);

    // Trigger Super+Return user command bind.
    client.keyEvents.clear();
    comp.injectKey(20, KEY_LEFTMETA, true);
    comp.injectKey(22, KEY_ENTER, true);
    comp.injectKey(24, KEY_ENTER, false);
    comp.injectKey(26, KEY_LEFTMETA, false);
    client.pump(comp);
    QCOMPARE(spawnedCommands.size(), std::size_t{1});
    QCOMPARE(spawnedCommands[0][0], std::string("foot"));
    QVERIFY(!client.keyEvents.empty());
    bool sawMeta2 = false;
    for (const auto& [k, _] : client.keyEvents) {
        if (k == KEY_LEFTMETA) {
            sawMeta2 = true;
        }
        QVERIFY2(k != KEY_ENTER, "Suppressed user-bind key leaked to focused client");
    }
    QVERIFY(sawMeta2);

    // Inhibit shortcuts for the focused client: Super+Tab now passes through to client.
    client.inhibitor =
        zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(client.inhibitMgr, client.surface, client.seat);
    zwp_keyboard_shortcuts_inhibitor_v1_add_listener(client.inhibitor, &InputTestClient::kInhListener, &client);
    client.pump(comp);
    QCOMPARE(client.inhibitorActiveCount, 1);

    client.keyEvents.clear();
    comp.injectKey(30, KEY_LEFTMETA, true);
    comp.injectKey(32, KEY_TAB, true);
    comp.injectKey(34, KEY_TAB, false);
    comp.injectKey(36, KEY_LEFTMETA, false);
    client.pump(comp);
    QCOMPARE(actSpy.count(), 1); // Did NOT fire while inhibited.
    bool sawTab = false;
    for (const auto& [k, pressed] : client.keyEvents) {
        if (k == KEY_TAB && pressed) {
            sawTab = true;
        }
    }
    QVERIFY2(sawTab, "Inhibited client did not receive shortcut key");

    // Destroy inhibitor -> shortcut interception resumes.
    zwp_keyboard_shortcuts_inhibitor_v1_destroy(client.inhibitor);
    client.inhibitor = nullptr;
    client.pump(comp);
    comp.injectKey(40, KEY_LEFTMETA, true);
    comp.injectKey(42, KEY_TAB, true);
    comp.injectKey(44, KEY_TAB, false);
    comp.injectKey(46, KEY_LEFTMETA, false);
    client.pump(comp);
    QCOMPARE(actSpy.count(), 2);

    // Keyboard layout + repeat reload broadcasts updated keymap and repeat_info.
    const int prevKeymaps = client.keymapCount;
    KeyboardConfig deCfg;
    deCfg.layout = "de";
    deCfg.repeatRate = 40;
    deCfg.repeatDelayMs = 250;
    QVERIFY(comp.setKeyboardConfig(deCfg));
    client.pump(comp);
    QVERIFY(client.keymapCount > prevKeymaps);
    QCOMPARE(client.repeatRate, 40);
    QCOMPARE(client.repeatDelay, 250);
}

void TestPhase4Input::nestedHostSeatForwardsInput()
{
    MockHostWithSeat host;
    QVERIFY(host.start());

    std::vector<OutputSpec> specs{OutputSpec{"WL-1", 320, 240, 60000, 0, 0, 1.0}};
    auto backendPtr = std::make_unique<WaylandBackend>(std::move(specs), host.socketName, /*forceShmPresent=*/true);
    WaylandBackend* const waylandBackend = backendPtr.get();

    Compositor comp;
    QVERIFY(comp.init(std::move(backendPtr)));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    InputTestClient nestedClient;
    QVERIFY(nestedClient.connectAndMap(comp.display().socketName(), comp, 200, 200));

    // Wait for mock host to see the bound host pointer and keyboard resources.
    QElapsedTimer deadline;
    deadline.start();
    bool ready = false;
    while (deadline.elapsed() < 2000) {
        (void)waylandBackend->dispatchEvents();
        {
            std::lock_guard<std::mutex> lk(host.mutex);
            ready = (host.activeSurface && host.activePointer && host.activeKeyboard);
        }
        if (ready) {
            break;
        }
        QTest::qWait(5);
    }
    QVERIFY2(ready, "Mock host did not receive bound surface, pointer, and keyboard");

    host.triggerHostInput();
    deadline.restart();
    int keyBPressCount = 0;
    while (deadline.elapsed() < 2000) {
        (void)waylandBackend->dispatchEvents();
        nestedClient.pump(comp);
        keyBPressCount = 0;
        for (const auto& [k, pressed] : nestedClient.keyEvents) {
            if (k == KEY_B && pressed) {
                ++keyBPressCount;
            }
        }
        if (!nestedClient.buttonEvents.empty() && keyBPressCount >= 2) {
            break;
        }
        QTest::qWait(5);
    }

    QVERIFY(nestedClient.pointerEntered);
    QVERIFY(!nestedClient.buttonEvents.empty());
    QCOMPARE(nestedClient.buttonEvents[0].first, std::uint32_t{BTN_LEFT});
    QCOMPARE(nestedClient.buttonEvents[0].second, true);
    QVERIFY(!nestedClient.keyEvents.empty());
    QCOMPARE(nestedClient.keyEvents[0].first, std::uint32_t{KEY_A});
    QCOMPARE(nestedClient.keyEvents[0].second, true);
    QCOMPARE(keyBPressCount, 2);
}

QTEST_GUILESS_MAIN(TestPhase4Input)
#include "test_phase4_input.moc"
