// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A private environment, a client with a window and the observer of the platform plugin, for the tests of the overlays.

#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QString>
#include <QTemporaryDir>

#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace Phosphor::OverlayTest {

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

    void setVar(const char* name, const QByteArray& val)
    {
        SavedVar s;
        s.name = name;
        s.wasSet = qEnvironmentVariableIsSet(name);
        if (s.wasSet) {
            s.value = qgetenv(name);
        }
        saved.push_back(std::move(s));
        qputenv(name, val);
    }

    void unsetVar(const char* name)
    {
        SavedVar s;
        s.name = name;
        s.wasSet = qEnvironmentVariableIsSet(name);
        if (s.wasSet) {
            s.value = qgetenv(name);
        }
        saved.push_back(std::move(s));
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
            const QString data = base + QStringLiteral("/data");
            const QString cache = base + QStringLiteral("/cache");
            const QString state = base + QStringLiteral("/state");
            QDir().mkpath(runtime);
            (void)::chmod(runtime.toUtf8().constData(), 0700);
            QDir().mkpath(home);
            QDir().mkpath(config);
            QDir().mkpath(data);
            QDir().mkpath(cache);
            QDir().mkpath(state);
            setVar("XDG_RUNTIME_DIR", runtime.toUtf8());
            setVar("HOME", home.toUtf8());
            setVar("XDG_CONFIG_HOME", config.toUtf8());
            setVar("XDG_DATA_HOME", data.toUtf8());
            setVar("XDG_CACHE_HOME", cache.toUtf8());
            setVar("XDG_STATE_HOME", state.toUtf8());
            unsetVar("DBUS_SESSION_BUS_ADDRESS");
            unsetVar("WAYLAND_DISPLAY");
            unsetVar("DISPLAY");
            unsetVar("QT_QPA_PLATFORMTHEME");
            unsetVar("QSG_RHI_BACKEND");
            unsetVar("PHOSPHOR_PLACEMENT_ENGINE_PLUGIN_DIR");
            unsetVar("PHOSPHOR_WORKS_PLUGIN_PATH");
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

struct QpaSyncObserverCtx
{
    Renderer* renderer = nullptr;
};

inline void syncQpaOutputAdded(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    if (auto* qpa = PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputAdded(id, hot, cold);
    }
    if (auto* ctx = static_cast<QpaSyncObserverCtx*>(userData);
        ctx && ctx->renderer && ctx->renderer->isInitialized()) {
        ctx->renderer->onOutputAdded(id, hot.pixelWidth, hot.pixelHeight);
    }
}

inline void syncQpaOutputUpdated(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    if (auto* qpa = PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputUpdated(id, hot, cold);
    }
    if (auto* ctx = static_cast<QpaSyncObserverCtx*>(userData);
        ctx && ctx->renderer && ctx->renderer->isInitialized()) {
        ctx->renderer->onOutputUpdated(id, hot.pixelWidth, hot.pixelHeight);
    }
}

inline void syncQpaOutputRemoved(void* userData, OutputId id)
{
    if (auto* qpa = PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputRemoved(id);
    }
    if (auto* ctx = static_cast<QpaSyncObserverCtx*>(userData);
        ctx && ctx->renderer && ctx->renderer->isInitialized()) {
        ctx->renderer->onOutputRemoved(id);
    }
}

inline void syncQpaSurfaceDestroyed(void* userData, SurfaceId id)
{
    if (auto* ctx = static_cast<QpaSyncObserverCtx*>(userData);
        ctx && ctx->renderer && ctx->renderer->isInitialized()) {
        ctx->renderer->onSurfaceDestroyed(id);
    }
}

struct SimpleClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;

    /// The objects of one window.
    struct Window
    {
        wl_surface* surface = nullptr;
        xdg_surface* xdgSurf = nullptr;
        xdg_toplevel* toplevel = nullptr;
        wl_buffer* buffer = nullptr;
    };
    /// The windows that mapToplevel() mapped before the last one. They stay open.
    std::vector<Window> earlierWindows;

    wl_surface* surface = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_buffer* buffer = nullptr;
    std::uint32_t configureSerial = 0;
    bool configured = false;

    int pointerEnterCount = 0;
    int pointerLeaveCount = 0;
    int pointerButtonCount = 0;
    int pointerAxisCount = 0;
    int keyPressCount = 0;
    bool hasKeyboardFocus = false;

    ~SimpleClient()
    {
        disconnect();
    }

    /// The next window gets new objects, and the last one stays open.
    void keepWindow()
    {
        earlierWindows.push_back({.surface = std::exchange(surface, nullptr),
                                  .xdgSurf = std::exchange(xdgSurf, nullptr),
                                  .toplevel = std::exchange(toplevel, nullptr),
                                  .buffer = std::exchange(buffer, nullptr)});
    }

    void disconnect()
    {
        keepWindow();
        for (const Window& window : earlierWindows) {
            if (window.buffer) {
                wl_buffer_destroy(window.buffer);
            }
            if (window.toplevel) {
                xdg_toplevel_destroy(window.toplevel);
            }
            if (window.xdgSurf) {
                xdg_surface_destroy(window.xdgSurf);
            }
            if (window.surface) {
                wl_surface_destroy(window.surface);
            }
        }
        earlierWindows.clear();
        if (pointer) {
            wl_pointer_destroy(pointer);
            pointer = nullptr;
        }
        if (keyboard) {
            wl_keyboard_destroy(keyboard);
            keyboard = nullptr;
        }
        if (seat) {
            wl_seat_destroy(seat);
            seat = nullptr;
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

    bool connect(const std::string& socketName)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static const wl_registry_listener kRegL = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver) {
                    auto* c = static_cast<SimpleClient*>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        c->compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 4u)));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        c->wmBase = static_cast<xdg_wm_base*>(
                            wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 2u)));
                        static const xdg_wm_base_listener kWmL = {
                            .ping =
                                [](void*, xdg_wm_base* base, std::uint32_t serial) {
                                    xdg_wm_base_pong(base, serial);
                                },
                        };
                        xdg_wm_base_add_listener(c->wmBase, &kWmL, c);
                    } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
                        c->seat =
                            static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(ver, 7u)));
                        static const wl_seat_listener kSeatL = {
                            .capabilities =
                                [](void* d, wl_seat* s, std::uint32_t caps) {
                                    auto* cl = static_cast<SimpleClient*>(d);
                                    if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0 && !cl->pointer) {
                                        cl->pointer = wl_seat_get_pointer(s);
                                        static const wl_pointer_listener kPtrL = {
                                            .enter =
                                                [](void* pd, wl_pointer*, std::uint32_t, wl_surface*, wl_fixed_t,
                                                   wl_fixed_t) {
                                                    ++static_cast<SimpleClient*>(pd)->pointerEnterCount;
                                                },
                                            .leave =
                                                [](void* pd, wl_pointer*, std::uint32_t, wl_surface*) {
                                                    ++static_cast<SimpleClient*>(pd)->pointerLeaveCount;
                                                },
                                            .motion = [](void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) { },
                                            .button =
                                                [](void* pd, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t,
                                                   std::uint32_t) {
                                                    ++static_cast<SimpleClient*>(pd)->pointerButtonCount;
                                                },
                                            .axis =
                                                [](void* pd, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) {
                                                    ++static_cast<SimpleClient*>(pd)->pointerAxisCount;
                                                },
                                            .frame = [](void*, wl_pointer*) { },
                                            .axis_source = [](void*, wl_pointer*, std::uint32_t) { },
                                            .axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { },
                                            .axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { },
                                            .axis_value120 = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { },
                                            .axis_relative_direction = [](void*, wl_pointer*, std::uint32_t,
                                                                          std::uint32_t) { },
#ifdef WL_POINTER_WARP_SINCE_VERSION
                                            .warp = nullptr,
#endif
                                        };
                                        wl_pointer_add_listener(cl->pointer, &kPtrL, cl);
                                    }
                                    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0 && !cl->keyboard) {
                                        cl->keyboard = wl_seat_get_keyboard(s);
                                        static const wl_keyboard_listener kKbL = {
                                            .keymap =
                                                [](void*, wl_keyboard*, std::uint32_t, std::int32_t fd, std::uint32_t) {
                                                    if (fd >= 0) {
                                                        ::close(fd);
                                                    }
                                                },
                                            .enter =
                                                [](void* kd, wl_keyboard*, std::uint32_t, wl_surface*, wl_array*) {
                                                    static_cast<SimpleClient*>(kd)->hasKeyboardFocus = true;
                                                },
                                            .leave =
                                                [](void* kd, wl_keyboard*, std::uint32_t, wl_surface*) {
                                                    static_cast<SimpleClient*>(kd)->hasKeyboardFocus = false;
                                                },
                                            .key =
                                                [](void* kd, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t,
                                                   std::uint32_t state) {
                                                    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
                                                        ++static_cast<SimpleClient*>(kd)->keyPressCount;
                                                    }
                                                },
                                            .modifiers = [](void*, wl_keyboard*, std::uint32_t, std::uint32_t,
                                                            std::uint32_t, std::uint32_t, std::uint32_t) { },
                                            .repeat_info = [](void*, wl_keyboard*, std::int32_t, std::int32_t) { },
                                        };
                                        wl_keyboard_add_listener(cl->keyboard, &kKbL, cl);
                                    }
                                },
                            .name = [](void*, wl_seat*, const char*) { },
                        };
                        wl_seat_add_listener(c->seat, &kSeatL, c);
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegL, this);
        return true;
    }

    void flushAndDispatch()
    {
        if (!display || wl_display_get_error(display) != 0) {
            return;
        }
        wl_display_flush(display);
        wl_display_dispatch_pending(display);
        if (wl_display_prepare_read(display) == 0) {
            pollfd pfd{};
            pfd.fd = wl_display_get_fd(display);
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN) != 0) {
                wl_display_read_events(display);
                wl_display_dispatch_pending(display);
            } else {
                wl_display_cancel_read(display);
            }
        }
    }

    bool createShmBuffer(std::int32_t w, std::int32_t h, std::uint32_t argb)
    {
        if (!shm) {
            return false;
        }
        const std::size_t stride = static_cast<std::size_t>(w) * 4u;
        const std::size_t total = stride * static_cast<std::size_t>(h);
        const int fd = ::memfd_create("phosphor-p7c-shm", MFD_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        if (::ftruncate(fd, static_cast<off_t>(total)) != 0) {
            ::close(fd);
            return false;
        }
        void* mem = ::mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem == MAP_FAILED) {
            ::close(fd);
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(mem);
        for (std::size_t i = 0; i < static_cast<std::size_t>(w) * static_cast<std::size_t>(h); ++i) {
            px[i] = argb;
        }
        ::munmap(mem, total);
        wl_shm_pool* pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(total));
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, static_cast<std::int32_t>(stride), WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        ::close(fd);
        return buffer != nullptr;
    }
};

/// Renders the damaged outputs when the renderer has finished the frames before. While the GPU is busy, renderFrame()
/// renders nothing and keeps the damage for a later frame, so a slow software renderer would show no new frame.
inline std::uint32_t renderNextFrame(GpuDevice& gpu, Renderer& renderer, Compositor& comp, std::uint32_t timeMs)
{
    QElapsedTimer waited;
    waited.start();
    while (!gpu.canStartNextFrame() && waited.elapsed() < 10000) {
        ::usleep(500);
    }
    return renderer.renderFrame(comp, timeMs, /*forceRenderAll=*/false);
}

inline void pump(Compositor& comp, const std::vector<SimpleClient*>& clients, int rounds = 6)
{
    for (int i = 0; i < rounds; ++i) {
        for (SimpleClient* c : clients) {
            if (c && c->display) {
                wl_display_flush(c->display);
            }
        }
        comp.display().dispatchPending(0);
        comp.applyCommits();
        comp.display().flushClients();
        for (SimpleClient* c : clients) {
            if (c) {
                c->flushAndDispatch();
            }
        }
        QCoreApplication::processEvents();
    }
}

[[nodiscard]] inline bool mapToplevel(Compositor& comp, SimpleClient& c, std::int32_t w, std::int32_t h,
                                      std::uint32_t argb, const char* appId)
{
    if (!c.compositor || !c.wmBase) {
        return false;
    }
    if (c.surface) {
        c.keepWindow();
    }
    c.surface = wl_compositor_create_surface(c.compositor);
    c.xdgSurf = xdg_wm_base_get_xdg_surface(c.wmBase, c.surface);
    static const xdg_surface_listener kXdgL = {
        .configure =
            [](void* d, xdg_surface* xs, std::uint32_t serial) {
                auto* cl = static_cast<SimpleClient*>(d);
                cl->configureSerial = serial;
                cl->configured = true;
                xdg_surface_ack_configure(xs, serial);
            },
    };
    xdg_surface_add_listener(c.xdgSurf, &kXdgL, &c);
    c.toplevel = xdg_surface_get_toplevel(c.xdgSurf);
    xdg_toplevel_set_app_id(c.toplevel, appId);
    wl_surface_commit(c.surface);
    pump(comp, {&c});

    if (!c.configured || !c.createShmBuffer(w, h, argb)) {
        return false;
    }
    wl_surface_attach(c.surface, c.buffer, 0, 0);
    wl_surface_damage_buffer(c.surface, 0, 0, w, h);
    wl_surface_commit(c.surface);
    pump(comp, {&c});
    return true;
}

} // namespace Phosphor::OverlayTest
