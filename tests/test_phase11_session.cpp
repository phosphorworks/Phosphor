// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/ConfigFileWatcher.h>
#include <config/ConfigKeys.h>
#include <config/PhosphorConfig.h>
#include <config/SurfacePackTheme.h>
#include <core/Compositor.h>
#include <core/DecorationStyle.h>
#include <core/FramePlan.h>
#include <core/Visibility.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <gpu/SsdChromeCache.h>
#include <ipc/BindsIpcTarget.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/OutputsIpcTarget.h>
#include <ipc/SessionIpcTarget.h>
#include <qpa/PhosphorPlatformIntegration.h>
#include <session/SessionManager.h>

#include <PhosphorIpc/IpcClient.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <wayland-client.h>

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
#include "ext-session-lock-v1-client-protocol.h"
#ifdef PHOSPHOR_HAVE_FIFO_V1
#include "fifo-v1-client-protocol.h"
#endif
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
#include "xdg-system-bell-v1-client-protocol.h"
#endif

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <set>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

struct ScopedEnvVar
{
    QByteArray name;
    bool hadPrev = false;
    QByteArray prevVal;

    ScopedEnvVar(const char* key, const QByteArray& val, bool unset = false)
        : name(key)
        , hadPrev(qEnvironmentVariableIsSet(key))
        , prevVal(hadPrev ? qgetenv(key) : QByteArray{})
    {
        if (unset) {
            qunsetenv(key);
        } else {
            qputenv(key, val);
        }
    }

    ~ScopedEnvVar()
    {
        if (hadPrev) {
            qputenv(name.constData(), prevVal);
        } else {
            qunsetenv(name.constData());
        }
    }
};

class PresentingMockBackend final : public IBackend
{
public:
    explicit PresentingMockBackend(std::vector<OutputSpec> specs)
        : m_inner(std::move(specs))
    {
    }

    std::string_view name() const noexcept override
    {
        return "mock-drm";
    }

    bool start(Compositor& compositor) override
    {
        return m_inner.start(compositor);
    }

    void stop(Compositor& compositor) override
    {
        m_inner.stop(compositor);
    }

private:
    HeadlessBackend m_inner;
};

struct ScopedTestEnv
{
    QTemporaryDir dir;
    std::vector<std::unique_ptr<ScopedEnvVar>> vars;

    ScopedTestEnv()
    {
        if (!dir.isValid()) {
            return;
        }
        const QString root = dir.path();
        const QString runtime = root + QStringLiteral("/runtime");
        const QString home = root + QStringLiteral("/home");
        const QString config = root + QStringLiteral("/config");
        const QString data = root + QStringLiteral("/data");
        QDir().mkpath(runtime);
        QDir().mkpath(home);
        QDir().mkpath(config);
        QDir().mkpath(data);
        ::chmod(runtime.toUtf8().constData(), 0700);
        // Preserve Vulkan ICD discovery while keeping XDG_DATA_DIRS isolated from host phosphor-works packs.
        if (QDir(QStringLiteral("/usr/share/vulkan")).exists()) {
            (void)QFile::link(QStringLiteral("/usr/share/vulkan"), data + QStringLiteral("/vulkan"));
        }

        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_RUNTIME_DIR", runtime.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("HOME", home.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_CONFIG_HOME", config.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_CONFIG_DIRS", config.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_DATA_HOME", data.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_DATA_DIRS", data.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("DBUS_SESSION_BUS_ADDRESS", QByteArray{}, /*unset=*/true));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_SESSION_ID", QByteArray{}, /*unset=*/true));
    }

    [[nodiscard]] QString runtimePath(const QString& rel) const
    {
        return dir.path() + QStringLiteral("/runtime/") + rel;
    }
};

int createShmFd(std::size_t size)
{
    int fd = ::memfd_create("phosphor-p11-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (::ftruncate(fd, static_cast<off_t>(size)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void pumpWayland(wl_display* clientDisplay, Compositor& comp, int rounds = 6)
{
    for (int i = 0; i < rounds; ++i) {
        if (clientDisplay) {
            wl_display_flush(clientDisplay);
        }
        comp.display().dispatchPending(0);
        comp.display().flushClients();
        if (clientDisplay) {
            wl_display_dispatch_pending(clientDisplay);
            if (wl_display_prepare_read(clientDisplay) == 0) {
                pollfd pfd{};
                pfd.fd = wl_display_get_fd(clientDisplay);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 5) > 0 && (pfd.revents & POLLIN)) {
                    wl_display_read_events(clientDisplay);
                    wl_display_dispatch_pending(clientDisplay);
                } else {
                    wl_display_cancel_read(clientDisplay);
                }
            }
        }
    }
}

struct ClientShmBuf
{
    wl_buffer* buffer = nullptr;
    wl_shm_pool* pool = nullptr;
    void* data = nullptr;
    std::size_t size = 0;
    int fd = -1;

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h, std::uint32_t argb)
    {
        const std::int32_t stride = w * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        fd = createShmFd(size);
        if (fd < 0) {
            return false;
        }
        data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) {
            data = nullptr;
            ::close(fd);
            fd = -1;
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(data);
        for (std::size_t i = 0; i < size / 4; ++i) {
            px[i] = argb;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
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
            ::munmap(data, size);
            data = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    ~ClientShmBuf()
    {
        destroy();
    }
};

struct DecoTestClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    xdg_wm_base* wmBase = nullptr;
    zxdg_decoration_manager_v1* decoMgr = nullptr;
    zwlr_layer_shell_v1* layerShell = nullptr;
    ext_session_lock_manager_v1* sessionLockMgr = nullptr;
    zwp_idle_inhibit_manager_v1* idleInhibitMgr = nullptr;
#ifdef PHOSPHOR_HAVE_FIFO_V1
    wp_fifo_manager_v1* fifoMgr = nullptr;
#endif

    int pointerButtonPressCount = 0;
    int pointerButtonReleaseCount = 0;

    static void onRegistryGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface,
                                 std::uint32_t version)
    {
        auto* self = static_cast<DecoTestClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 6u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            self->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 5u)));
            static constexpr wl_seat_listener seatListener{
                [](void* d, wl_seat* s, std::uint32_t caps) {
                    auto* c = static_cast<DecoTestClient*>(d);
                    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !c->pointer) {
                        c->pointer = wl_seat_get_pointer(s);
                        static const wl_pointer_listener ptrListener = []() {
                            wl_pointer_listener l{};
                            l.enter = [](void*, wl_pointer*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) { };
                            l.leave = [](void*, wl_pointer*, std::uint32_t, wl_surface*) { };
                            l.motion = [](void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) { };
                            l.button = [](void* pd, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t,
                                          std::uint32_t state) {
                                auto* cli = static_cast<DecoTestClient*>(pd);
                                if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
                                    ++cli->pointerButtonPressCount;
                                } else if (state == WL_POINTER_BUTTON_STATE_RELEASED) {
                                    ++cli->pointerButtonReleaseCount;
                                }
                            };
                            l.axis = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) { };
                            l.frame = [](void*, wl_pointer*) { };
                            l.axis_source = [](void*, wl_pointer*, std::uint32_t) { };
                            l.axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
                            l.axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
                            return l;
                        }();
                        wl_pointer_add_listener(c->pointer, &ptrListener, c);
                    }
                },
                [](void*, wl_seat*, const char*) { },
            };
            wl_seat_add_listener(self->seat, &seatListener, self);
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->wmBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 6u)));
            static constexpr xdg_wm_base_listener wmListener{
                [](void*, xdg_wm_base* base, std::uint32_t serial) {
                    xdg_wm_base_pong(base, serial);
                },
            };
            xdg_wm_base_add_listener(self->wmBase, &wmListener, self);
        } else if (std::strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
            self->decoMgr = static_cast<zxdg_decoration_manager_v1*>(
                wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1));
        } else if (std::strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
            self->layerShell = static_cast<zwlr_layer_shell_v1*>(
                wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, std::min(version, 4u)));
        } else if (std::strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
            self->sessionLockMgr = static_cast<ext_session_lock_manager_v1*>(
                wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1));
        } else if (std::strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
            self->idleInhibitMgr = static_cast<zwp_idle_inhibit_manager_v1*>(
                wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1));
        }
#ifdef PHOSPHOR_HAVE_FIFO_V1
        if (std::strcmp(iface, wp_fifo_manager_v1_interface.name) == 0) {
            self->fifoMgr =
                static_cast<wp_fifo_manager_v1*>(wl_registry_bind(reg, name, &wp_fifo_manager_v1_interface, 1));
        }
#endif
    }

    static void onRegistryRemove(void*, wl_registry*, std::uint32_t)
    {
    }

    bool connect(const std::string& socketName, Compositor& comp)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static constexpr wl_registry_listener regListener{&onRegistryGlobal, &onRegistryRemove};
        wl_registry_add_listener(registry, &regListener, this);
        pumpWayland(display, comp, 12);
        return compositor && shm && wmBase && decoMgr && seat && pointer && layerShell;
    }

    ~DecoTestClient()
    {
#ifdef PHOSPHOR_HAVE_FIFO_V1
        if (fifoMgr) {
            wp_fifo_manager_v1_destroy(fifoMgr);
        }
#endif
        if (pointer) {
            wl_pointer_destroy(pointer);
        }
        if (seat) {
            wl_seat_destroy(seat);
        }
        if (idleInhibitMgr) {
            zwp_idle_inhibit_manager_v1_destroy(idleInhibitMgr);
        }
        if (sessionLockMgr) {
            ext_session_lock_manager_v1_destroy(sessionLockMgr);
        }
        if (layerShell) {
            zwlr_layer_shell_v1_destroy(layerShell);
        }
        if (decoMgr) {
            zxdg_decoration_manager_v1_destroy(decoMgr);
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
    }
};

struct BackgroundLayerSurface
{
    wl_surface* surface = nullptr;
    zwlr_layer_surface_v1* layerSurf = nullptr;
    ClientShmBuf shmBuf;
    std::uint32_t configureSerial = 0;

    bool create(DecoTestClient& client, Compositor& comp, std::int32_t w, std::int32_t h,
                std::uint32_t layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
                std::uint32_t anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
                    | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                std::uint32_t keyboard = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE)
    {
        surface = wl_compositor_create_surface(client.compositor);
        layerSurf = zwlr_layer_shell_v1_get_layer_surface(client.layerShell, surface, nullptr, layer, "wallpaper");
        zwlr_layer_surface_v1_set_size(layerSurf, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
        zwlr_layer_surface_v1_set_anchor(layerSurf, anchor);
        zwlr_layer_surface_v1_set_keyboard_interactivity(layerSurf, keyboard);
        static constexpr zwlr_layer_surface_v1_listener listener{
            [](void* data, zwlr_layer_surface_v1* ls, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                auto* self = static_cast<BackgroundLayerSurface*>(data);
                self->configureSerial = serial;
                zwlr_layer_surface_v1_ack_configure(ls, serial);
            },
            [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(layerSurf, &listener, this);
        wl_surface_commit(surface);
        pumpWayland(client.display, comp, 10);
        if (!shmBuf.create(client.shm, w, h, 0xFF101820u)) {
            return false;
        }
        wl_surface_attach(surface, shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        pumpWayland(client.display, comp, 10);
        comp.tickFrame(16);
        return true;
    }

    ~BackgroundLayerSurface()
    {
        if (layerSurf) {
            zwlr_layer_surface_v1_destroy(layerSurf);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
    }
};

struct DecoWindow
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    zxdg_toplevel_decoration_v1* decoration = nullptr;
    ClientShmBuf shmBuf;
    std::uint32_t lastConfigureSerial = 0;
    std::uint32_t configuredDecoMode = 0;
    int decoConfigureCount = 0;
    int closeCount = 0;
    bool autoAckConfigure = true;
    std::int32_t cfgWidth = -1; ///< Size and states of the last xdg_toplevel.configure
    std::int32_t cfgHeight = -1;
    bool cfgFullscreen = false;
    bool cfgMaximized = false;
    bool cfgActivated = false;
    int toplevelConfigureCount = 0;

    bool create(DecoTestClient& client, Compositor& comp, std::int32_t w, std::int32_t h)
    {
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurf = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        static constexpr xdg_surface_listener xdgSurfListener{
            [](void* data, xdg_surface* xs, std::uint32_t serial) {
                auto* self = static_cast<DecoWindow*>(data);
                self->lastConfigureSerial = serial;
                if (self->autoAckConfigure) {
                    xdg_surface_ack_configure(xs, serial);
                }
            },
        };
        xdg_surface_add_listener(xdgSurf, &xdgSurfListener, this);

        toplevel = xdg_surface_get_toplevel(xdgSurf);
        static constexpr xdg_toplevel_listener tlListener{
            [](void* data, xdg_toplevel*, std::int32_t w, std::int32_t h, wl_array* states) {
                auto* self = static_cast<DecoWindow*>(data);
                self->cfgWidth = w;
                self->cfgHeight = h;
                self->cfgFullscreen = false;
                self->cfgMaximized = false;
                self->cfgActivated = false;
                const auto* const first = static_cast<const std::uint32_t*>(states->data);
                for (std::size_t i = 0; i < states->size / sizeof(std::uint32_t); ++i) {
                    self->cfgFullscreen = self->cfgFullscreen || first[i] == XDG_TOPLEVEL_STATE_FULLSCREEN;
                    self->cfgMaximized = self->cfgMaximized || first[i] == XDG_TOPLEVEL_STATE_MAXIMIZED;
                    self->cfgActivated = self->cfgActivated || first[i] == XDG_TOPLEVEL_STATE_ACTIVATED;
                }
                self->toplevelConfigureCount++;
            },
            [](void* data, xdg_toplevel*) {
                static_cast<DecoWindow*>(data)->closeCount++;
            },
            [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_toplevel_add_listener(toplevel, &tlListener, this);

        decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(client.decoMgr, toplevel);
        static constexpr zxdg_toplevel_decoration_v1_listener decoListener{
            [](void* data, zxdg_toplevel_decoration_v1*, std::uint32_t mode) {
                auto* self = static_cast<DecoWindow*>(data);
                self->configuredDecoMode = mode;
                self->decoConfigureCount++;
            },
        };
        zxdg_toplevel_decoration_v1_add_listener(decoration, &decoListener, this);

        wl_surface_commit(surface);
        pumpWayland(client.display, comp, 10);
        if (!shmBuf.create(client.shm, w, h, 0xFF336699u)) {
            return false;
        }
        wl_surface_attach(surface, shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        pumpWayland(client.display, comp, 10);
        comp.tickFrame(16);
        pumpWayland(client.display, comp, 6);
        return true;
    }

    void destroyDecoration()
    {
        if (decoration) {
            zxdg_toplevel_decoration_v1_destroy(decoration);
            decoration = nullptr;
        }
    }

    ~DecoWindow()
    {
        destroyDecoration();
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
};

bool writeTextFile(const QString& path, const QByteArray& content)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    return f.write(content) == content.size();
}

NodeId createSolidNode(Scene& scene, NodeId parent, const RectI& geom, const std::array<float, 4>& rgba,
                       const std::array<std::uint16_t, 4>& radii, bool opaque = true)
{
    const NodeId id = scene.createNode(NodeKind::Rect, parent, "test-solid");
    scene.setGeometry(id, geom);
    scene.setColor(id, rgba);
    scene.setCornerRadii(id, radii);
    scene.setOpaque(id, opaque);
    return id;
}

bool isNodeEnabled(const Scene& scene, NodeId id)
{
    const NodeHot* nh = scene.hot(id);
    return nh && hasNodeFlag(nh->flags, NodeFlags::Enabled);
}

OutputSpec makeOutputSpec(std::int32_t w, std::int32_t h, double scale = 1.0, std::int32_t x = 0, std::int32_t y = 0)
{
    OutputSpec os;
    os.width = w;
    os.height = h;
    os.scale = scale;
    os.x = x;
    os.y = y;
    return os;
}

} // namespace

/// A toplevel, a popup or a layer surface that answers a configure only when the test asks for it.
struct SilentSurface
{
    enum class Kind {
        Toplevel,
        Popup,
        Layer,
    };

    Kind kind = Kind::Toplevel;
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    xdg_popup* popup = nullptr;
    xdg_positioner* positioner = nullptr;
    zwlr_layer_surface_v1* layer = nullptr;
    ClientShmBuf shmBuf;
    std::uint32_t serial = 0; ///< Of the last configure
    int configures = 0;
    RectI popupPlace; ///< Of the last configure of a popup
    std::uint32_t token = 0; ///< Of the last answer to a reposition

    bool create(DecoTestClient& client, Compositor& comp, Kind surfaceKind, xdg_surface* parent)
    {
        kind = surfaceKind;
        surface = wl_compositor_create_surface(client.compositor);
        if (kind == Kind::Layer) {
            layer = zwlr_layer_shell_v1_get_layer_surface(client.layerShell, surface, nullptr,
                                                          ZWLR_LAYER_SHELL_V1_LAYER_TOP, "silent");
            static constexpr zwlr_layer_surface_v1_listener listener{
                [](void* data, zwlr_layer_surface_v1*, std::uint32_t next, std::uint32_t, std::uint32_t) {
                    static_cast<SilentSurface*>(data)->note(next);
                },
                [](void*, zwlr_layer_surface_v1*) { },
            };
            zwlr_layer_surface_v1_add_listener(layer, &listener, this);
            zwlr_layer_surface_v1_set_size(layer, 80, 60);
        } else {
            xdgSurf = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
            static constexpr xdg_surface_listener listener{
                [](void* data, xdg_surface*, std::uint32_t next) {
                    static_cast<SilentSurface*>(data)->note(next);
                },
            };
            xdg_surface_add_listener(xdgSurf, &listener, this);
            if (kind == Kind::Toplevel) {
                toplevel = xdg_surface_get_toplevel(xdgSurf);
            } else {
                positioner = xdg_wm_base_create_positioner(client.wmBase);
                xdg_positioner_set_size(positioner, 80, 60);
                xdg_positioner_set_anchor_rect(positioner, 10, 10, 10, 10);
                popup = xdg_surface_get_popup(xdgSurf, parent, positioner);
                static constexpr xdg_popup_listener popupListener{
                    [](void* data, xdg_popup*, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h) {
                        static_cast<SilentSurface*>(data)->popupPlace = RectI{x, y, w, h};
                    },
                    [](void*, xdg_popup*) { },
                    [](void* data, xdg_popup*, std::uint32_t given) {
                        static_cast<SilentSurface*>(data)->token = given;
                    },
                };
                xdg_popup_add_listener(popup, &popupListener, this);
            }
        }
        wl_surface_commit(surface);
        pumpWayland(client.display, comp, 8);
        return configures == 1 && shmBuf.create(client.shm, 80, 60, 0xFF101820u);
    }

    void note(std::uint32_t next)
    {
        serial = next;
        ++configures;
    }

    void acknowledge(std::uint32_t given)
    {
        if (layer) {
            zwlr_layer_surface_v1_ack_configure(layer, given);
        } else {
            xdg_surface_ack_configure(xdgSurf, given);
        }
    }

    void commitBuffer()
    {
        wl_surface_attach(surface, shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, 80, 60);
        wl_surface_commit(surface);
    }

    void unmap()
    {
        wl_surface_attach(surface, nullptr, 0, 0);
        wl_surface_commit(surface);
    }

    /// Makes the compositor send one more configure.
    void causeConfigure(Compositor& comp)
    {
        if (kind == Kind::Toplevel) {
            const ViewId vid = comp.views().ids().back();
            (void)comp.setViewGeometry(vid, RectI{40, 40, 200, 150});
        } else if (kind == Kind::Popup) {
            xdg_positioner_set_offset(positioner, 5, 5);
            xdg_popup_reposition(popup, positioner, 1);
        } else {
            zwlr_layer_surface_v1_set_size(layer, 120, 60);
            wl_surface_commit(surface);
        }
    }

    ~SilentSurface()
    {
        if (popup) {
            xdg_popup_destroy(popup);
        }
        if (positioner) {
            xdg_positioner_destroy(positioner);
        }
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
        }
        if (layer) {
            zwlr_layer_surface_v1_destroy(layer);
        }
        if (xdgSurf) {
            xdg_surface_destroy(xdgSurf);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
    }
};

class TestPhase11Session : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        m_env = std::make_unique<ScopedTestEnv>();
        QVERIFY(m_env->dir.isValid());
    }

    void cleanupTestCase()
    {
        m_env.reset();
    }

    void testCornerRadiiRotationAndOpaqueRegion()
    {
        const std::array<std::uint16_t, 4> base{10, 20, 30, 40}; // TL, TR, BR, BL
        // Wayland WL_OUTPUT_TRANSFORM_90 is 90 degrees counter-clockwise.
        QCOMPARE(rotateCornerRadii(base, 0), (std::array<std::uint16_t, 4>{10, 20, 30, 40}));
        QCOMPARE(rotateCornerRadii(base, 1), (std::array<std::uint16_t, 4>{20, 30, 40, 10}));
        QCOMPARE(rotateCornerRadii(base, 2), (std::array<std::uint16_t, 4>{30, 40, 10, 20}));
        QCOMPARE(rotateCornerRadii(base, 3), (std::array<std::uint16_t, 4>{40, 10, 20, 30}));
        QCOMPARE(rotateCornerRadii(base, 4), (std::array<std::uint16_t, 4>{20, 10, 40, 30}));
        QCOMPARE(rotateCornerRadii(base, 5), (std::array<std::uint16_t, 4>{10, 40, 30, 20}));
        QCOMPARE(rotateCornerRadii(base, 6), (std::array<std::uint16_t, 4>{40, 30, 20, 10}));
        QCOMPARE(rotateCornerRadii(base, 7), (std::array<std::uint16_t, 4>{30, 20, 10, 40}));

        // Inscribed cutout interior picks the larger of horizontal/vertical guaranteed-interior strips.
        const RectI cutout{100, 100, 200, 150};
        const RectI inner = inscribedCutoutInterior(cutout, {12, 8, 16, 4});
        QCOMPARE(inner, (RectI{113, 101, 170, 148}));

        // Verify FramePlan keeps cornerRadiiPx aligned with unrotated dstPixels/cutoutPixels,
        // preserves background clear in rounded corners, and keeps partially off-screen cutout unclamped.
        Compositor comp;
        std::vector<OutputSpec> specs{makeOutputSpec(200, 100)};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        const OutputId outId = comp.outputs().ids().front();
        comp.outputs().hot(outId)->transform = 1; // 90 deg

        const NodeId solid = createSolidNode(comp.scene(), comp.layerRoot(2), RectI{-40, 0, 200, 100},
                                             {1.0f, 0.0f, 0.0f, 1.0f}, {16, 0, 8, 4}, true);
        comp.scene().setCutout(solid, RectI{10, 10, 180, 80}, {12, 12, 12, 12});
        QVERIFY(solid.isValid());

        comp.runVisibilityAndDamage();
        OutputFramePlan plan(comp.frameArena().resource());
        comp.buildOutputPlan(outId, 1, plan);
        QVERIFY(plan.needsBackgroundClear);
        QCOMPARE(plan.draws.size(), std::size_t{1});
        // Corner radii stay in the same unrotated logical-oriented pixel space as dstPixels.
        QCOMPARE(plan.draws[0].cornerRadiiPx, (std::array<std::uint16_t, 4>{16, 0, 8, 4}));
        // Cutout stays unclamped at x = -30 (matching unclamped dstPixels x = -40).
        QCOMPARE(plan.draws[0].dstPixels, (RectI{-40, 0, 200, 100}));
        QCOMPARE(plan.draws[0].cutoutPixels, (RectI{-30, 10, 180, 80}));
    }

    void testRoundedCornersAndCutoutShadowPixels()
    {
        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/false, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        auto gpuGuard = qScopeGuard([&gpu]() {
            gpu.shutdown();
        });

        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        auto rendGuard = qScopeGuard([&renderer]() {
            renderer.shutdown();
        });

        Compositor comp;
        comp.setBackgroundColor({0.10f, 0.20f, 0.80f, 1.0f});
        std::vector<OutputSpec> specs{makeOutputSpec(320, 240)};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        auto compGuard = qScopeGuard([&comp, &renderer]() {
            renderer.detachCompositor(comp);
            comp.shutdown();
        });

        const OutputId outId = comp.outputs().ids().front();
        renderer.onOutputAdded(outId, 320, 240);
        renderer.attachCompositor(comp);

        // Part A: Per-corner rounded solid quad (TL=24, TR=0, BR=24, BL=0).
        const NodeId rounded = createSolidNode(comp.scene(), comp.layerRoot(2), RectI{40, 40, 120, 100},
                                               {0.90f, 0.10f, 0.10f, 1.0f}, {24, 0, 24, 0}, true);
        QVERIFY(rounded.isValid());
        QVERIFY(renderer.renderFrame(comp, 16, /*forceRenderAll=*/true));

        QImage img;
        QVERIFY(renderer.captureOutput(comp, outId, img));
        QCOMPARE(img.size(), QSize(320, 240));

        const QColor center = img.pixelColor(100, 90);
        const QColor tlOutside = img.pixelColor(42, 42);
        const QColor trSquare = img.pixelColor(158, 42);
        const QColor brOutside = img.pixelColor(158, 138);

        QVERIFY2(center.red() > 200 && center.blue() < 50, qPrintable(center.name()));
        QVERIFY2(tlOutside.blue() > 170 && tlOutside.red() < 50,
                 qPrintable(QStringLiteral("TL rounded corner should show background, got ") + tlOutside.name()));
        QVERIFY2(trSquare.red() > 200 && trSquare.blue() < 50,
                 qPrintable(QStringLiteral("TR radius=0 corner should stay red, got ") + trSquare.name()));
        QVERIFY2(brOutside.blue() > 170 && brOutside.red() < 50,
                 qPrintable(QStringLiteral("BR rounded corner should show background, got ") + brOutside.name()));

        // Part B: Cutout-clipped drop shadow with vertical offset (shadowOffsetY = 8) under a transparent interior.
        comp.scene().destroyNode(rounded);
        // Cutout global rect: (50, 50, 140, 100). Shadow quad shifted by (0, +8) with radius 16 -> (34, 42, 172, 132).
        const NodeId shadow = createSolidNode(comp.scene(), comp.layerRoot(2), RectI{34, 42, 172, 132},
                                              {0.0f, 0.0f, 0.0f, 0.85f}, {12, 12, 12, 12}, false);
        comp.scene().setCutout(shadow, RectI{16, 8, 140, 100}, {12, 12, 12, 12});
        comp.scene().setShadowParams(shadow, 16.0f, 0.0f, 8.0f);

        QVERIFY(renderer.renderFrame(comp, 32, /*forceRenderAll=*/true));
        QImage shadowImg;
        QVERIFY(renderer.captureOutput(comp, outId, shadowImg));

        const QColor bgRef = shadowImg.pixelColor(10, 10);
        const QColor insideCutout = shadowImg.pixelColor(120, 100);
        const QColor belowCutout = shadowImg.pixelColor(120, 158); // 8px below cutout bottom (y=150), peak of +8 offset
        const QColor topBoundary = shadowImg.pixelColor(120, 42); // top boundary of shadow quad (y=42)

        QVERIFY2(
            std::abs(insideCutout.red() - bgRef.red()) <= 2 && std::abs(insideCutout.green() - bgRef.green()) <= 2
                && std::abs(insideCutout.blue() - bgRef.blue()) <= 2,
            qPrintable(
                QStringLiteral("Shadow bled inside cutout: inside=%1 bg=%2").arg(insideCutout.name(), bgRef.name())));
        QVERIFY2(belowCutout.blue() < bgRef.blue() - 60,
                 qPrintable(QStringLiteral("Expected strong downward offset shadow: below=%1 bg=%2")
                                .arg(belowCutout.name(), bgRef.name())));
        QVERIFY2(std::abs(topBoundary.blue() - bgRef.blue()) <= 4,
                 qPrintable(QStringLiteral("Shadow top edge should fade cleanly to 0, not hard-clip: top=%1 bg=%2")
                                .arg(topBoundary.name(), bgRef.name())));

        // Part C: Partially off-screen cutout (x = -40) and wholly off-screen cutout shadow (bottom = -2).
        comp.scene().destroyNode(shadow);
        const NodeId offscreenBorder = createSolidNode(comp.scene(), comp.layerRoot(2), RectI{-44, 60, 128, 88},
                                                       {0.95f, 0.95f, 0.95f, 1.0f}, {10, 10, 10, 10}, false);
        comp.scene().setCutout(offscreenBorder, RectI{4, 4, 120, 80}, {8, 8, 8, 8});
        // Wholly off-screen cutout above top of output while its shadow extends onto y=[0..12].
        const NodeId topShadow = createSolidNode(comp.scene(), comp.layerRoot(2), RectI{180, -118, 120, 130},
                                                 {0.0f, 0.0f, 0.0f, 0.85f}, {8, 8, 8, 8}, false);
        comp.scene().setCutout(topShadow, RectI{16, 16, 88, 98}, {8, 8, 8, 8});
        comp.scene().setShadowParams(topShadow, 16.0f, 0.0f, 0.0f);

        QVERIFY(renderer.renderFrame(comp, 48, /*forceRenderAll=*/true));
        QImage edgeImg;
        QVERIFY(renderer.captureOutput(comp, outId, edgeImg));
        // x=2, y=100 is INSIDE the partially off-screen cutout (global x=-40..80) -> must show background blue, NOT
        // white border!
        const QColor insideOffscreenCutout = edgeImg.pixelColor(2, 100);
        QVERIFY2(std::abs(insideOffscreenCutout.blue() - bgRef.blue()) <= 2,
                 qPrintable(QStringLiteral("Clamped cutout painted false border at x=2: got=%1 bg=%2")
                                .arg(insideOffscreenCutout.name(), bgRef.name())));
        // y=10 under the wholly off-screen cutout shadow should be softly shadowed, NOT a flat opaque black bar!
        const QColor topEdgeShadow = edgeImg.pixelColor(220, 10);
        QVERIFY2(topEdgeShadow.blue() > 80 && topEdgeShadow.blue() < bgRef.blue(),
                 qPrintable(QStringLiteral("Expected soft shadow penumbra, not flat solid fill: got=%1 bg=%2")
                                .arg(topEdgeShadow.name(), bgRef.name())));
    }

    void testServerSideDecorationsAndXdgDecoration()
    {
        Compositor comp;
        std::vector<OutputSpec> specs{makeOutputSpec(1280, 720)};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        QCOMPARE(comp.decorationMode(), DecorationMode::ServerSide);

        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        // Map a fullscreen BACKGROUND layer-shell wallpaper to verify it NEVER blocks SSD clicks or hovers.
        BackgroundLayerSurface wallpaper;
        QVERIFY(wallpaper.create(client, comp, 1280, 720));

        DecoWindow win;
        QVERIFY(win.create(client, comp, 400, 300));
        QCOMPARE(win.configuredDecoMode, static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE));

        QCOMPARE(comp.views().ids().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{200, 150, 400, 300}));

        const ViewHot* vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        QVERIFY(vh->serverDecorations);
        QVERIFY(vh->ssdTitleBarNode.isValid());
        QVERIFY(isNodeEnabled(comp.scene(), vh->ssdTitleBarNode));
        // Formal Phosphor Window Chrome defaults: floating windows enable elevation shadows by default
        // and shrink ssdBounds when shadowEnabled is disabled or when tiled/maximized.
        const RectI boundsWithDefaultShadow = vh->ssdBounds;
        {
            DecorationStyle noShadow = comp.decorationStyle();
            QVERIFY(noShadow.shadowEnabled);
            noShadow.shadowEnabled = false;
            comp.setDecorationStyle(noShadow);
            const RectI boundsWithoutShadow = comp.views().hot(vid)->ssdBounds;
            QVERIFY(boundsWithDefaultShadow.width > boundsWithoutShadow.width);
            QVERIFY(boundsWithDefaultShadow.height > boundsWithoutShadow.height);
            noShadow.shadowEnabled = true;
            comp.setDecorationStyle(noShadow);
            QCOMPARE(comp.views().hot(vid)->ssdBounds, boundsWithDefaultShadow);
            // Switching workspace to Autotile disables floating shadows on non-floating tiled panes.
            QVERIFY(comp.setWorkspaceLayoutMode(vh->workspace, WorkspaceLayoutMode::Autotile));
            QCOMPARE(comp.views().hot(vid)->ssdBounds.width, vh->geometry.width + 2 * 2);
            QVERIFY(comp.setWorkspaceLayoutMode(vh->workspace, WorkspaceLayoutMode::Default));
            QCOMPARE(comp.views().hot(vid)->ssdBounds, boundsWithDefaultShadow);
            // Keep shadows off for subsequent geometry assertions in this test.
            noShadow.shadowEnabled = false;
            comp.setDecorationStyle(noShadow);
        }

        // Verify client surface containerNode sits LAST (topmost) inside viewRootNode so xdg_popups draw above SSDs.
        const SurfaceHot* sh = comp.surfaces().hot(vh->surface);
        QVERIFY(sh != nullptr);
        QCOMPARE(comp.scene().hot(vh->viewRootNode)->lastChild, sh->containerNode);

        // Active vs inactive titlebar color.
        comp.focusView(vid);
        const auto activeTitleColor = comp.scene().hot(vh->ssdTitleBarNode)->colorRgba;
        comp.focusView(ViewId{});
        const auto inactiveTitleColor = comp.scene().hot(vh->ssdTitleBarNode)->colorRgba;
        QVERIFY(activeTitleColor != inactiveTitleColor);
        comp.focusView(vid);

        // Hovering over SSD titlebar over the wallpaper clears client pointer focus (wallpaper does NOT get motion).
        const DecorationStyle style = comp.decorationStyle();
        const double titleX = 200.0 + 80.0;
        const double titleY = 150.0 - static_cast<double>(style.titleBarHeight) * 0.5;
        ViewId hitView;
        QCOMPARE(comp.hitTestDecoration(titleX, titleY, hitView), DecorationHitPart::TitleBar);
        QCOMPARE(hitView, vid);

        comp.injectPointerMotionAbsolute(100, titleX, titleY);
        QVERIFY(!comp.input().pointerFocus().isValid());

        // Drag-move via titlebar updates geometry AND ssdBounds.
        const RectI oldSsdBounds = comp.views().hot(vid)->ssdBounds;
        comp.injectPointerButton(101, BTN_LEFT, true);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        comp.injectPointerMotionAbsolute(102, titleX + 40.0, titleY + 25.0);
        comp.injectPointerButton(103, BTN_LEFT, false);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QCOMPARE(comp.views().hot(vid)->geometry.x, 240);
        QCOMPARE(comp.views().hot(vid)->geometry.y, 175);
        QCOMPARE(comp.views().hot(vid)->ssdBounds.x, oldSsdBounds.x + 40);
        QCOMPARE(comp.views().hot(vid)->ssdBounds.y, oldSsdBounds.y + 25);

        // Border right-edge drag starts interactive resize.
        const double rightEdgeX = static_cast<double>(comp.views().hot(vid)->geometry.right64() + 1);
        const double rightEdgeY = static_cast<double>(comp.views().hot(vid)->geometry.y + 100);
        QCOMPARE(comp.hitTestDecoration(rightEdgeX, rightEdgeY, hitView), DecorationHitPart::ResizeRight);
        comp.injectPointerMotionAbsolute(104, rightEdgeX, rightEdgeY);
        comp.injectPointerButton(105, BTN_LEFT, true);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Resize);
        comp.injectPointerButton(106, BTN_LEFT, false);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);

        // applyTransactionViewGeometry with cropLateClient=true clips containerNode (NOT viewRootNode) and updates
        // SSDs.
        comp.applyTransactionViewGeometry(vid, RectI{240, 175, 450, 320}, /*cropLateClient=*/true, 1);
        QVERIFY(!hasNodeFlag(comp.scene().hot(comp.views().hot(vid)->viewRootNode)->flags, NodeFlags::ClipChildren));
        QVERIFY(hasNodeFlag(comp.scene().hot(sh->containerNode)->flags, NodeFlags::ClipChildren));
        QCOMPARE(comp.scene().hot(comp.views().hot(vid)->ssdTitleBarNode)->localGeometry.width, 450);
        comp.applyTransactionViewGeometry(vid, RectI{240, 175, 400, 300}, /*cropLateClient=*/false, 0);

        // Clicking maximize toggles maximized state and keeps the title bar on screen.
        // Maximizing also removes shadow expansion from ssdBounds and sends zero unpaired pointer button events.
        RectI unmaxShadowBounds;
        {
            DecorationStyle withShadow = comp.decorationStyle();
            withShadow.shadowEnabled = true;
            comp.setDecorationStyle(withShadow);
            unmaxShadowBounds = comp.views().hot(vid)->ssdBounds;
            QVERIFY(unmaxShadowBounds.width > comp.views().hot(vid)->geometry.width + style.borderWidth * 2);
        }
        const int pressBefore = client.pointerButtonPressCount;
        const int releaseBefore = client.pointerButtonReleaseCount;
        const RectI maxRect = comp.scene().hot(comp.views().hot(vid)->ssdBtnMaxNode)->localGeometry;
        const double maxX = static_cast<double>(comp.views().hot(vid)->geometry.x + maxRect.x + maxRect.width / 2);
        const double maxY = static_cast<double>(comp.views().hot(vid)->geometry.y + maxRect.y + maxRect.height / 2);
        QCOMPARE(comp.hitTestDecoration(maxX, maxY, hitView), DecorationHitPart::ButtonMaximize);
        comp.injectPointerMotionAbsolute(110, maxX, maxY);
        comp.injectPointerButton(111, BTN_LEFT, true);
        comp.injectPointerButton(112, BTN_LEFT, false);
        pumpWayland(client.display, comp, 6);
        QVERIFY(comp.isViewMaximized(vid));
        QCOMPARE(comp.views().hot(vid)->geometry.y, style.titleBarHeight);
        QCOMPARE(comp.views().hot(vid)->geometry.height, 720 - style.titleBarHeight);
        QCOMPARE(comp.views().hot(vid)->ssdBounds.width, comp.views().hot(vid)->geometry.width);
        {
            DecorationStyle noShadow = comp.decorationStyle();
            noShadow.shadowEnabled = false;
            comp.setDecorationStyle(noShadow);
        }
        QCOMPARE(comp.scene().hot(comp.views().hot(vid)->ssdTitleBarNode)->cornerRadii,
                 (std::array<std::uint16_t, 4>{0, 0, 0, 0}));
        QCOMPARE(client.pointerButtonPressCount, pressBefore);
        QCOMPARE(client.pointerButtonReleaseCount, releaseBefore);

        // Clicking minimize button minimizes the view (while maximized, titlebar is on-screen at y=[0..tbH)!).
        const RectI minRect = comp.scene().hot(comp.views().hot(vid)->ssdBtnMinNode)->localGeometry;
        const double minX = static_cast<double>(comp.views().hot(vid)->geometry.x + minRect.x + minRect.width / 2);
        const double minY = static_cast<double>(comp.views().hot(vid)->geometry.y + minRect.y + minRect.height / 2);
        QVERIFY(minY >= 0.0);
        QCOMPARE(comp.hitTestDecoration(minX, minY, hitView), DecorationHitPart::ButtonMinimize);
        comp.injectPointerMotionAbsolute(114, minX, minY);
        comp.injectPointerButton(115, BTN_LEFT, true);
        comp.injectPointerButton(116, BTN_LEFT, false);
        pumpWayland(client.display, comp, 6);
        QVERIFY(comp.views().hot(vid)->minimized);
        QCOMPARE(client.pointerButtonReleaseCount, releaseBefore);
        QVERIFY(comp.setViewMinimized(vid, false));

        // Unmaximize, then verify fullscreen and noBorder hide SSDs.
        QVERIFY(comp.setViewMaximized(vid, false));
        QVERIFY(comp.setViewFullscreen(vid, true));
        QVERIFY(!isNodeEnabled(comp.scene(), comp.views().hot(vid)->ssdTitleBarNode));
        QVERIFY(comp.setViewFullscreen(vid, false));
        QVERIFY(isNodeEnabled(comp.scene(), comp.views().hot(vid)->ssdTitleBarNode));

        QVERIFY(comp.setViewNoBorder(vid, true));
        QVERIFY(!isNodeEnabled(comp.scene(), comp.views().hot(vid)->ssdTitleBarNode));
        QVERIFY(comp.setViewNoBorder(vid, false));
        QVERIFY(isNodeEnabled(comp.scene(), comp.views().hot(vid)->ssdTitleBarNode));

        // Clicking close button sends xdg_toplevel.close without leaking a button release event.
        const RectI closeRect = comp.scene().hot(comp.views().hot(vid)->ssdBtnCloseNode)->localGeometry;
        const double closeX =
            static_cast<double>(comp.views().hot(vid)->geometry.x + closeRect.x + closeRect.width / 2);
        const double closeY =
            static_cast<double>(comp.views().hot(vid)->geometry.y + closeRect.y + closeRect.height / 2);
        QCOMPARE(comp.hitTestDecoration(closeX, closeY, hitView), DecorationHitPart::ButtonClose);
        comp.injectPointerMotionAbsolute(120, closeX, closeY);
        comp.injectPointerButton(121, BTN_LEFT, true);
        comp.injectPointerButton(122, BTN_LEFT, false);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(win.closeCount, 1);
        QCOMPARE(client.pointerButtonReleaseCount, releaseBefore);

        // DecorationMode::Auto honors client set_mode(CLIENT_SIDE) and unset_mode() -> SERVER_SIDE.
        comp.setDecorationMode(DecorationMode::Auto);
        pumpWayland(client.display, comp, 8);
        zxdg_toplevel_decoration_v1_set_mode(win.decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(win.configuredDecoMode, static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE));
        QVERIFY(!comp.views().hot(vid)->serverDecorations);

        zxdg_toplevel_decoration_v1_unset_mode(win.decoration);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(win.configuredDecoMode, static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE));
        QVERIFY(comp.views().hot(vid)->serverDecorations);

        // Disabling style.enabled forces CLIENT_SIDE; palette-only changes do NOT send redundant configures.
        const int cfgCountBeforePalette = win.decoConfigureCount;
        DecorationStyle recolored = comp.decorationStyle();
        recolored.borderWidth = 4;
        comp.setDecorationStyle(recolored);
        pumpWayland(client.display, comp, 6);
        QCOMPARE(win.decoConfigureCount, cfgCountBeforePalette);

        recolored.enabled = false;
        comp.setDecorationStyle(recolored);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(win.configuredDecoMode, static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE));
        QVERIFY(!comp.views().hot(vid)->serverDecorations);

        recolored.enabled = true;
        comp.setDecorationStyle(recolored);
        pumpWayland(client.display, comp, 8);
        QVERIFY(comp.views().hot(vid)->serverDecorations);

        // Destroying zxdg_toplevel_decoration_v1 while toplevel stays mapped disables SSD cleanly.
        win.destroyDecoration();
        pumpWayland(client.display, comp, 8);
        QVERIFY(!comp.views().hot(vid)->serverDecorations);
        QVERIFY(!isNodeEnabled(comp.scene(), comp.views().hot(vid)->ssdTitleBarNode));
    }

    void testCommitWithoutChangeCausesNoDecorationDamage()
    {
        Compositor comp;
        std::vector<OutputSpec> specs{makeOutputSpec(1280, 720)};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        DecoWindow win;
        QVERIFY(win.create(client, comp, 400, 300));
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{200, 150, 400, 300}));
        comp.focusView(vid);
        const ViewHot* const vh = comp.views().hot(vid);
        QVERIFY(vh && vh->serverDecorations && !vh->ssdBounds.isEmpty());

        const OutputId outId = comp.outputs().ids().front();
        OutputDamageRing* const ring = comp.outputDamageRing(outId);
        QVERIFY(ring != nullptr);
        const auto settle = [&]() {
            pumpWayland(client.display, comp, 6);
            comp.tickFrame(16);
            comp.commitOutputFrame(outId, 7, 1000);
        };
        settle();
        QVERIFY(!ring->hasCurrentDamage());

        // A commit that changes nothing: the second, empty commit that a FIFO swapchain sends for each frame.
        for (int i = 0; i < 3; ++i) {
            wl_surface_commit(win.surface);
            pumpWayland(client.display, comp, 6);
            comp.applyCommits();
            comp.runVisibilityAndDamage();
            QVERIFY2(!ring->hasCurrentDamage(), "an empty commit damaged the decoration");
        }

        // The same with the dim of unfocused windows on, for an unfocused view.
        {
            WindowBehaviorConfig behavior = comp.windowBehaviorConfig();
            behavior.inactiveDimStrength = 0.4f;
            comp.setWindowBehaviorConfig(behavior);
            comp.focusView(ViewId{});
            for (int i = 0; i < 12; ++i) { // let the focus fade end
                comp.setClockOverrideNs(comp.currentMonotonicNs() + 100'000'000ULL);
                (void)comp.advanceEffects(comp.currentMonotonicNs());
            }
            settle();
            const NodeId dimNode = comp.views().hot(vid)->ssdDimOverlayNode;
            QVERIFY(dimNode.isValid() && isNodeEnabled(comp.scene(), dimNode));
            QVERIFY(!ring->hasCurrentDamage());
            for (int i = 0; i < 3; ++i) {
                wl_surface_commit(win.surface);
                pumpWayland(client.display, comp, 6);
                comp.applyCommits();
                comp.runVisibilityAndDamage();
                QVERIFY2(!ring->hasCurrentDamage(), "an empty commit damaged a dimmed view");
            }
            comp.focusView(vid);
            for (int i = 0; i < 12; ++i) {
                comp.setClockOverrideNs(comp.currentMonotonicNs() + 100'000'000ULL);
                (void)comp.advanceEffects(comp.currentMonotonicNs());
            }
            settle();
            for (int i = 0; i < 3; ++i) { // the dim node exists and is off
                wl_surface_commit(win.surface);
                pumpWayland(client.display, comp, 6);
                comp.applyCommits();
                comp.runVisibilityAndDamage();
                QVERIFY2(!ring->hasCurrentDamage(), "an empty commit damaged a view after its dim ended");
            }
            behavior.inactiveDimStrength = 0.0f;
            comp.setWindowBehaviorConfig(behavior);
            comp.setClockOverrideNs(std::nullopt);
            settle();
        }

        // A change of what the decoration draws still damages its bounds.
        comp.focusView(ViewId{});
        comp.applyCommits();
        comp.runVisibilityAndDamage();
        QVERIFY(ring->hasCurrentDamage());
        settle();
        QVERIFY(!ring->hasCurrentDamage());

        QVERIFY(comp.setViewUrgent(vid, true));
        comp.applyCommits();
        comp.runVisibilityAndDamage();
        QVERIFY(ring->hasCurrentDamage());
        settle();

        // A commit with new content damages the surface only, not the title bar above it.
        wl_surface_attach(win.surface, win.shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(win.surface, 10, 10, 20, 20);
        wl_surface_commit(win.surface);
        pumpWayland(client.display, comp, 6);
        comp.applyCommits();
        comp.runVisibilityAndDamage();
        QVERIFY(ring->hasCurrentDamage());
        OutputDamageRing::DamageList acquired;
        ring->acquireBufferDamage(7, acquired);
        QVERIFY(!acquired.isEmpty());
        for (const RectI& r : acquired) {
            QVERIFY2(r.y >= 150, "content damage reached the title bar");
            QVERIFY2(r.width <= 400 && r.height <= 300, "content damage covered the whole decoration");
        }
    }

    void testTopLayerHidesUnderFullscreenView()
    {
        Compositor comp;
        std::vector<OutputSpec> specs{makeOutputSpec(1280, 720), makeOutputSpec(1280, 720, 1.0, 1280, 0)};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        constexpr std::uint32_t kTopEdge = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
        BackgroundLayerSurface wallpaper;
        QVERIFY(wallpaper.create(client, comp, 1280, 720));
        BackgroundLayerSurface bar;
        QVERIFY(bar.create(client, comp, 1280, 40, ZWLR_LAYER_SHELL_V1_LAYER_TOP, kTopEdge));
        BackgroundLayerSurface launcher;
        QVERIFY(launcher.create(client, comp, 300, 200, ZWLR_LAYER_SHELL_V1_LAYER_TOP, kTopEdge,
                                ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE));
        BackgroundLayerSurface osd;
        QVERIFY(osd.create(client, comp, 200, 60, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, kTopEdge));

        // The four layer surfaces in creation order, all on the first output.
        const std::vector<LayerSurfaceId> layerIds = comp.layerSurfaces().ids();
        QCOMPARE(layerIds.size(), std::size_t{4});
        const OutputId firstOut = comp.layerSurfaces().hot(layerIds[0])->output;
        OutputId secondOut;
        for (const OutputId oid : comp.outputs().ids()) {
            if (oid != firstOut) {
                secondOut = oid;
            }
        }
        QVERIFY(secondOut.isValid());
        const auto shown = [&](std::size_t index) {
            const LayerSurfaceHot* const lh = comp.layerSurfaces().hot(layerIds[index]);
            const SurfaceHot* const sh = lh ? comp.surfaces().hot(lh->surface) : nullptr;
            return sh && isNodeEnabled(comp.scene(), sh->containerNode);
        };
        const auto visibleToClient = [&](std::size_t index) {
            const LayerSurfaceHot* const lh = comp.layerSurfaces().hot(layerIds[index]);
            const SurfaceHot* const sh = lh ? comp.surfaces().hot(lh->surface) : nullptr;
            return sh && sh->committed.visible;
        };
        for (std::size_t i = 0; i < 4; ++i) {
            QCOMPARE(comp.layerSurfaces().hot(layerIds[i])->output, firstOut);
            QVERIFY(shown(i));
        }

        DecoWindow win;
        QVERIFY(win.create(client, comp, 400, 300));
        const ViewId vid = comp.views().ids().front();

        // A popup of the bar, and the pointer on the bar.
        xdg_positioner* const positioner = xdg_wm_base_create_positioner(client.wmBase);
        xdg_positioner_set_size(positioner, 80, 60);
        xdg_positioner_set_anchor_rect(positioner, 900, 0, 10, 40);
        wl_surface* const popupSurface = wl_compositor_create_surface(client.compositor);
        xdg_surface* const popupXdg = xdg_wm_base_get_xdg_surface(client.wmBase, popupSurface);
        static constexpr xdg_surface_listener popupXdgListener{
            [](void*, xdg_surface* xs, std::uint32_t serial) {
                xdg_surface_ack_configure(xs, serial);
            },
        };
        xdg_surface_add_listener(popupXdg, &popupXdgListener, nullptr);
        xdg_popup* const popup = xdg_surface_get_popup(popupXdg, nullptr, positioner);
        int popupDoneCount = 0;
        static constexpr xdg_popup_listener popupListener{
            [](void*, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { },
            [](void* data, xdg_popup*) {
                ++*static_cast<int*>(data);
            },
            [](void*, xdg_popup*, std::uint32_t) { },
        };
        xdg_popup_add_listener(popup, &popupListener, &popupDoneCount);
        zwlr_layer_surface_v1_get_popup(bar.layerSurf, popup);
        wl_surface_commit(popupSurface);
        const auto popupGuard = qScopeGuard([&]() {
            xdg_popup_destroy(popup);
            xdg_surface_destroy(popupXdg);
            wl_surface_destroy(popupSurface);
            xdg_positioner_destroy(positioner);
        });
        pumpWayland(client.display, comp, 8);
        const SurfaceId barSurface = comp.layerSurfaces().hot(layerIds[1])->surface;
        comp.injectPointerMotionAbsolute(50, 1200.0, 20.0);
        QCOMPARE(comp.input().pointerFocus(), barSurface);
        QCOMPARE(popupDoneCount, 0);

        QVERIFY(comp.setViewFullscreen(vid, true, /*forceConfigure=*/false, firstOut));
        pumpWayland(client.display, comp, 6);
        comp.tickFrame(32);
        pumpWayland(client.display, comp, 6);

        // The popup of the hidden bar is dismissed, and the pointer is on what shows under it now.
        QVERIFY2(popupDoneCount >= 1, "the popup of a hidden top-layer surface was not dismissed");
        QVERIFY2(comp.input().pointerFocus() != barSurface, "the pointer focus stayed on a hidden top-layer surface");
        QVERIFY(comp.input().pointerFocus().isValid()); // picked again with no pointer motion

        QVERIFY(shown(0)); // background
        QVERIFY2(!shown(1), "the top-layer bar draws over a fullscreen view");
        QVERIFY(!visibleToClient(1)); // so the bar gets no frame callbacks and stops its render loop
        QVERIFY2(shown(2), "a top-layer surface that holds the keyboard must stay visible");
        QVERIFY2(shown(3), "the overlay layer draws over a fullscreen view");

        // A commit of the hidden bar does not show it again.
        wl_surface_attach(bar.surface, bar.shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(bar.surface, 0, 0, 1280, 40);
        wl_surface_commit(bar.surface);
        pumpWayland(client.display, comp, 6);
        comp.tickFrame(48);
        QVERIFY(!shown(1));

        // And it damages nothing: a bar that updates its clock must not render the output.
        OutputDamageRing* const ring = comp.outputDamageRing(firstOut);
        QVERIFY(ring != nullptr);
        comp.commitOutputFrame(firstOut, 9, 1000);
        QVERIFY(!ring->hasCurrentDamage());
        wl_surface_attach(bar.surface, bar.shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(bar.surface, 0, 0, 1280, 40);
        wl_surface_commit(bar.surface);
        pumpWayland(client.display, comp, 6);
        comp.applyCommits();
        comp.runVisibilityAndDamage();
        QVERIFY2(!ring->hasCurrentDamage(), "a commit of a hidden top-layer surface damaged the output");

        // The view moves to the other output: the bar of the first output shows again.
        QVERIFY(comp.setViewFullscreen(vid, true, /*forceConfigure=*/false, secondOut));
        pumpWayland(client.display, comp, 6);
        comp.tickFrame(64);
        QVERIFY2(shown(1), "a fullscreen view on another output hid the bar");
        QVERIFY(comp.setViewFullscreen(vid, true, /*forceConfigure=*/false, firstOut));
        pumpWayland(client.display, comp, 6);
        comp.tickFrame(80);
        QVERIFY(!shown(1));

        QVERIFY(comp.setViewFullscreen(vid, false));
        pumpWayland(client.display, comp, 6);
        comp.tickFrame(96);
        QVERIFY2(shown(1), "the bar stayed hidden after the view left fullscreen");
        QVERIFY(visibleToClient(1));
    }

    void testStateOnlyConfigureKeepsPendingSize()
    {
        Compositor comp;
        std::vector<OutputSpec> specs{makeOutputSpec(1600, 900)};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        DecoWindow win;
        QVERIFY(win.create(client, comp, 640, 420));
        const ViewId vid = comp.views().ids().back();
        DecoWindow other;
        QVERIFY(other.create(client, comp, 320, 200));
        const ViewId otherVid = comp.views().ids().back();
        QVERIFY(vid != otherVid);

        // The client commits one more frame of the old size after each resize request, as a video
        // player does. The view geometry then holds the old size while the resize is pending.
        win.autoAckConfigure = false;
        const auto commitOldSize = [&]() {
            wl_surface_attach(win.surface, win.shmBuf.buffer, 0, 0);
            wl_surface_damage_buffer(win.surface, 0, 0, 640, 420);
            wl_surface_commit(win.surface);
            pumpWayland(client.display, comp, 6);
            comp.tickFrame(16);
            pumpWayland(client.display, comp, 6);
        };

        // Fullscreen, then activation.
        comp.focusView(otherVid);
        pumpWayland(client.display, comp, 6);
        QVERIFY(comp.setViewFullscreen(vid, true));
        pumpWayland(client.display, comp, 6);
        QVERIFY(win.cfgFullscreen);
        QCOMPARE(win.cfgWidth, 1600);
        QCOMPARE(win.cfgHeight, 900);
        commitOldSize();
        QCOMPARE(comp.views().hot(vid)->geometry.width, 640);
        const int beforeActivation = win.toplevelConfigureCount;
        comp.focusView(vid);
        pumpWayland(client.display, comp, 6);
        QVERIFY(win.toplevelConfigureCount > beforeActivation);
        QVERIFY(win.cfgFullscreen);
        QVERIFY(win.cfgActivated);
        QCOMPARE(win.cfgWidth, 1600);
        QCOMPARE(win.cfgHeight, 900);

        // Deactivation while the fullscreen size is still pending.
        comp.focusView(otherVid);
        pumpWayland(client.display, comp, 6);
        QVERIFY(win.cfgFullscreen && !win.cfgActivated);
        QCOMPARE(win.cfgWidth, 1600);
        QCOMPARE(win.cfgHeight, 900);

        // Back to the windowed size, then maximize with the same late client.
        QVERIFY(comp.setViewFullscreen(vid, false));
        pumpWayland(client.display, comp, 6);
        QVERIFY(!win.cfgFullscreen);
        QVERIFY(comp.setViewMaximized(vid, true));
        pumpWayland(client.display, comp, 6);
        QVERIFY(win.cfgMaximized);
        const std::int32_t maxW = win.cfgWidth;
        const std::int32_t maxH = win.cfgHeight;
        QVERIFY(maxW > 640 && maxH > 420);
        commitOldSize();
        comp.focusView(vid);
        pumpWayland(client.display, comp, 6);
        QVERIFY(win.cfgMaximized && win.cfgActivated);
        QCOMPARE(win.cfgWidth, maxW);
        QCOMPARE(win.cfgHeight, maxH);

        // A forced configure with no state change repeats the pending size too.
        QVERIFY(comp.setViewMaximized(vid, true, /*forceConfigure=*/true));
        pumpWayland(client.display, comp, 6);
        QCOMPARE(win.cfgWidth, maxW);
        QCOMPARE(win.cfgHeight, maxH);

        // No resize is pending: the client matched the last configure, and later set a size of its own.
        // A state-only configure then carries the size that the client has, so the client keeps it.
        QVERIFY(comp.setViewMaximized(vid, false));
        pumpWayland(client.display, comp, 6);
        QVERIFY(!win.cfgMaximized);
        QVERIFY(comp.setViewGeometry(vid, RectI{100, 100, 500, 300}, /*interactive=*/false, /*forceConfigure=*/true));
        pumpWayland(client.display, comp, 6);
        QCOMPARE(win.cfgWidth, 500);
        std::uint32_t ackedSerial = 0;
        const auto commitSize = [&](ClientShmBuf& buf, std::int32_t w, std::int32_t h) {
            if (win.lastConfigureSerial != ackedSerial) {
                ackedSerial = win.lastConfigureSerial;
                xdg_surface_ack_configure(win.xdgSurf, ackedSerial);
            }
            wl_surface_attach(win.surface, buf.buffer, 0, 0);
            wl_surface_damage_buffer(win.surface, 0, 0, w, h);
            wl_surface_commit(win.surface);
            pumpWayland(client.display, comp, 6);
            comp.tickFrame(16);
            pumpWayland(client.display, comp, 6);
        };
        ClientShmBuf matched;
        ClientShmBuf own;
        QVERIFY(matched.create(client.shm, 500, 300, 0xFF445566u));
        QVERIFY(own.create(client.shm, 560, 340, 0xFF665544u));
        commitSize(matched, 500, 300);
        commitSize(own, 560, 340);
        QCOMPARE(comp.views().hot(vid)->geometry.width, 560);
        comp.focusView(otherVid);
        pumpWayland(client.display, comp, 6);
        QVERIFY(!win.cfgActivated);
        QVERIFY2(win.cfgWidth == 560 && win.cfgHeight == 340, "a focus change sent a client back to an old size");
    }

    void testSurfacePackThemeLoading()
    {
        QTemporaryDir packRoot;
        QVERIFY(packRoot.isValid());
        const QString sysDir = packRoot.filePath(QStringLiteral("sys"));
        const QString userDir = packRoot.filePath(QStringLiteral("user"));
        QVERIFY(QDir().mkpath(sysDir + QStringLiteral("/border")));
        QVERIFY(QDir().mkpath(userDir + QStringLiteral("/border")));
        QVERIFY(QDir().mkpath(userDir + QStringLiteral("/shadow")));

        const QByteArray sysBorderMeta = R"json({
            "id": "border",
            "name": "SysBorder",
            "author": "Test",
            "version": "1.0",
            "description": "System border pack",
            "fragmentShader": "effect.frag",
            "parameters": [
                { "id": "borderWidth", "name": "Border width", "type": "float", "default": 1.0, "min": 0.0, "max": 24.0 },
                { "id": "cornerRadius", "name": "Corner radius", "type": "float", "default": 2.0, "min": 0.0, "max": 48.0 }
            ]
        })json";
        const QByteArray userBorderMeta = R"json({
            "id": "border",
            "name": "Border",
            "author": "Test",
            "version": "1.0",
            "description": "User border pack",
            "fragmentShader": "effect.frag",
            "parameters": [
                { "id": "borderWidth", "name": "Border width", "type": "float", "default": 4.0, "min": 0.0, "max": 24.0 },
                { "id": "cornerRadius", "name": "Corner radius", "type": "float", "default": 14.0, "min": 0.0, "max": 48.0 },
                { "id": "roundBottomCorners", "name": "Round bottom", "type": "bool", "default": false },
                { "id": "activeColor", "name": "Active", "type": "color", "default": "#ff2288ee" },
                { "id": "inactiveColor", "name": "Inactive", "type": "color", "default": "#ff334455" }
            ]
        })json";
        const QByteArray shadowMeta = R"json({
            "id": "shadow",
            "name": "Shadow",
            "author": "Test",
            "version": "1.0",
            "description": "Test shadow pack",
            "fragmentShader": "effect.frag",
            "parameters": [
                { "id": "shadowSize", "name": "Shadow size", "type": "float", "default": 22.0, "min": 0.0, "max": 96.0 },
                { "id": "shadowStrength", "name": "Strength", "type": "float", "default": 1.0, "min": 0.0, "max": 2.0 },
                { "id": "offsetX", "name": "Offset X", "type": "float", "default": 2.0, "min": -32.0, "max": 32.0 },
                { "id": "offsetY", "name": "Offset Y", "type": "float", "default": 8.0, "min": -32.0, "max": 32.0 },
                { "id": "shadowColor", "name": "Color", "type": "color", "default": "#ff000000" }
            ]
        })json";

        QVERIFY(writeTextFile(sysDir + QStringLiteral("/border/metadata.json"), sysBorderMeta));
        QVERIFY(writeTextFile(sysDir + QStringLiteral("/border/effect.frag"), QByteArrayLiteral("// stub\n")));
        QVERIFY(writeTextFile(userDir + QStringLiteral("/border/metadata.json"), userBorderMeta));
        QVERIFY(writeTextFile(userDir + QStringLiteral("/border/effect.frag"), QByteArrayLiteral("// stub\n")));
        QVERIFY(writeTextFile(userDir + QStringLiteral("/shadow/metadata.json"), shadowMeta));
        QVERIFY(writeTextFile(userDir + QStringLiteral("/shadow/effect.frag"), QByteArrayLiteral("// stub\n")));

        QVariantMap overrides;
        overrides.insert(QStringLiteral("borderWidth"), 5);
        // Verify QColor with alpha preserves alpha when passed as QVariant(QColor).
        overrides.insert(QStringLiteral("shadowColor"), QVariant::fromValue(QColor(0, 0, 0, 128)));

        // Pass sysDir before userDir (LowestPriorityFirst) -> userDir wins over sysDir!
        const auto res = resolveDecorationStyleFromSurfacePacks(QStringList{sysDir, userDir}, QStringLiteral("border"),
                                                                QStringLiteral("shadow"), overrides);
        QVERIFY(res.loadedPacks.contains(QStringLiteral("border")));
        QVERIFY(res.loadedPacks.contains(QStringLiteral("shadow")));
        QCOMPARE(res.style.borderWidth, 5);
        QCOMPARE(res.style.cornerRadii, (std::array<std::uint16_t, 4>{14, 14, 0, 0}));
        QCOMPARE(res.style.shadowRadius, 22);
        QCOMPARE(res.style.shadowOffsetX, 2);
        QCOMPARE(res.style.shadowOffsetY, 8);
        // shadowStrength=1.0 -> strength=0.5; shadowColor alpha=128/255 (~0.502) -> combined alpha ~0.251.
        QVERIFY(std::abs(res.style.shadowColor[3] - 0.251f) < 0.02f);

        // Verify PhosphorConfigManager precedence:
        // "phosphor" default preset < surface pack theme < explicit decorations.* config overrides.
        const QString cfgPath = packRoot.filePath(QStringLiteral("precedence.json"));
        const QByteArray packWithOverrides = QStringLiteral(R"json({
            "decorations": {
                "decorationTheme": "phosphor",
                "surfacePackPaths": ["%1"],
                "packParameters": { "border": { "borderWidth": 5 } },
                "borderWidth": 3,
                "titleBarHeight": 34
            }
        })json")
                                                 .arg(userDir)
                                                 .toUtf8();
        QVERIFY(writeTextFile(cfgPath, packWithOverrides));
        PhosphorConfigManager cfgMgr(cfgPath);
        QVERIFY(cfgMgr.reload());
        QVERIFY(cfgMgr.loadedSurfacePacks().contains(QStringLiteral("border")));
        // Explicit decorations.borderWidth (3) wins over packParameters borderWidth (5).
        QCOMPARE(cfgMgr.data().decorationStyle.borderWidth, 3);
        // Surface pack cornerRadii ({14, 14, 0, 0}) still applies because cornerRadius was not explicitly overridden.
        QCOMPARE(cfgMgr.data().decorationStyle.cornerRadii, (std::array<std::uint16_t, 4>{14, 14, 0, 0}));
        // Explicit titleBarHeight (34) wins over "phosphor" preset (36).
        QCOMPARE(cfgMgr.data().decorationStyle.titleBarHeight, 34);
        QCOMPARE(QString::fromStdString(cfgMgr.data().decorationStyle.decorationTheme), QStringLiteral("phosphor"));

        // Empty or mistyped borderPack/shadowPack values must NOT trigger surface pack overrides,
        // and mistyped numeric fields must NOT clobber preset values.
        const QString badTypesPath = packRoot.filePath(QStringLiteral("bad-types.json"));
        QVERIFY(writeTextFile(badTypesPath, QByteArrayLiteral(R"json({
            "decorations": {
                "borderPack": "",
                "shadowPack": 123,
                "titleBarHeight": "invalid",
                "borderWidth": null,
                "inactiveBorderWidth": false,
                "cornerRadius": "wide",
                "shadowRadius": "big",
                "shadowOffsetX": "left",
                "shadowOffsetY": null
            }
        })json")));
        PhosphorConfigManager badMgr(badTypesPath);
        QVERIFY(badMgr.reload());
        QVERIFY(badMgr.loadedSurfacePacks().isEmpty());
        QCOMPARE(badMgr.data().decorationStyle.titleBarHeight, 36);
        QCOMPARE(badMgr.data().decorationStyle.borderWidth, 1);
        QCOMPARE(badMgr.data().decorationStyle.inactiveBorderWidth, 1);
        QCOMPARE(badMgr.data().decorationStyle.cornerRadii, (std::array<std::uint16_t, 4>{14, 14, 14, 14}));
        QCOMPARE(badMgr.data().decorationStyle.shadowRadius, 16);
        QCOMPARE(badMgr.data().decorationStyle.shadowOffsetX, 0);
        QCOMPARE(badMgr.data().decorationStyle.shadowOffsetY, 4);

        // Single-side borderPack-only config (with XDG_DATA_HOME packs) preserves "phosphor" shadows,
        // and shadowPack-only config preserves "phosphor" borders and radii.
        const QString xdgRoot = packRoot.filePath(QStringLiteral("xdg-data"));
        const QString xdgSurf = xdgRoot + QStringLiteral("/phosphor-works/shaders/surface");
        QVERIFY(QDir().mkpath(xdgSurf + QStringLiteral("/border")));
        QVERIFY(QDir().mkpath(xdgSurf + QStringLiteral("/shadow")));
        QVERIFY(writeTextFile(xdgSurf + QStringLiteral("/border/metadata.json"), userBorderMeta));
        QVERIFY(writeTextFile(xdgSurf + QStringLiteral("/border/effect.frag"), QByteArrayLiteral("// stub\n")));
        QVERIFY(writeTextFile(xdgSurf + QStringLiteral("/shadow/metadata.json"), shadowMeta));
        QVERIFY(writeTextFile(xdgSurf + QStringLiteral("/shadow/effect.frag"), QByteArrayLiteral("// stub\n")));

        const QByteArray prevXdgDataHome = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", xdgRoot.toUtf8());
        auto restoreXdg = qScopeGuard([&]() {
            if (prevXdgDataHome.isEmpty()) {
                qunsetenv("XDG_DATA_HOME");
            } else {
                qputenv("XDG_DATA_HOME", prevXdgDataHome);
            }
        });

        const QString borderOnlyPath = packRoot.filePath(QStringLiteral("border-only.json"));
        QVERIFY(writeTextFile(borderOnlyPath, QByteArrayLiteral(R"json({
            "decorations": { "borderPack": "border", "borderWidth": "not-a-number" }
        })json")));
        PhosphorConfigManager borderOnlyMgr(borderOnlyPath);
        QVERIFY(borderOnlyMgr.reload());
        QCOMPARE(borderOnlyMgr.loadedSurfacePacks(), QStringList{QStringLiteral("border")});
        // Mistyped borderWidth must not clobber the border pack's default borderWidth (4).
        QCOMPARE(borderOnlyMgr.data().decorationStyle.borderWidth, 4);
        // Unconfigured shadow side keeps "phosphor" preset shadow defaults (16, offsetY 4), not shadowMeta (22, 8).
        QCOMPARE(borderOnlyMgr.data().decorationStyle.shadowRadius, 16);
        QCOMPARE(borderOnlyMgr.data().decorationStyle.shadowOffsetY, 4);

        const QString shadowOnlyPath = packRoot.filePath(QStringLiteral("shadow-only.json"));
        QVERIFY(writeTextFile(shadowOnlyPath, QByteArrayLiteral(R"json({
            "decorations": { "shadowPack": "shadow" }
        })json")));
        PhosphorConfigManager shadowOnlyMgr(shadowOnlyPath);
        QVERIFY(shadowOnlyMgr.reload());
        QCOMPARE(shadowOnlyMgr.loadedSurfacePacks(), QStringList{QStringLiteral("shadow")});
        QCOMPARE(shadowOnlyMgr.data().decorationStyle.shadowRadius, 22);
        QCOMPARE(shadowOnlyMgr.data().decorationStyle.shadowOffsetY, 8);
        // Unconfigured border side keeps "phosphor" preset borders and radii (1 px, 14 px all around).
        QCOMPARE(shadowOnlyMgr.data().decorationStyle.borderWidth, 1);
        QCOMPARE(shadowOnlyMgr.data().decorationStyle.cornerRadii, (std::array<std::uint16_t, 4>{14, 14, 14, 14}));

        // Explicit empty borderPack alongside surfacePackPaths opts out of border pack loading while loading shadow.
        const QString optOutPath = packRoot.filePath(QStringLiteral("border-opt-out.json"));
        QVERIFY(writeTextFile(optOutPath,
                              QStringLiteral(R"json({
            "decorations": {
                "borderPack": "",
                "surfacePackPaths": ["%1"]
            }
        })json")
                                  .arg(xdgSurf)
                                  .toUtf8()));
        PhosphorConfigManager optOutMgr(optOutPath);
        QVERIFY(optOutMgr.reload());
        QCOMPARE(optOutMgr.loadedSurfacePacks(), QStringList{QStringLiteral("shadow")});
        QCOMPARE(optOutMgr.data().decorationStyle.borderWidth, 1);
        QCOMPARE(optOutMgr.data().decorationStyle.cornerRadii, (std::array<std::uint16_t, 4>{14, 14, 14, 14}));
        QCOMPARE(optOutMgr.data().decorationStyle.shadowRadius, 22);
        QCOMPARE(optOutMgr.data().decorationStyle.shadowOffsetY, 8);
    }

    void testConfigReloadAndIpcTargets()
    {
        QTemporaryDir cfgDir;
        QVERIFY(cfgDir.isValid());
        const QString cfgPath = cfgDir.filePath(QStringLiteral("config.json"));

        Compositor comp;
        std::vector<OutputSpec> specs{makeOutputSpec(1280, 720)};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        PhosphorConfigManager cfgMgr(cfgPath);
        ConfigBindEntry cliBind;
        cliBind.id = "cli-bind-0";
        cliBind.mods = ModSuper;
        cliBind.keysym = XKB_KEY_Return;
        cliBind.command = {"foot"};
        cfgMgr.setCliBinds({cliBind});

        // 1. Missing file falls back cleanly to formal "phosphor" chrome defaults.
        QVERIFY(cfgMgr.reload());
        QVERIFY(cfgMgr.usingDefaults());
        QCOMPARE(cfgMgr.data().decorationStyle.titleBarHeight, 36);
        QCOMPARE(cfgMgr.data().decorationStyle.borderWidth, 1);
        QCOMPARE(cfgMgr.data().decorationStyle.inactiveBorderWidth, 1);
        QCOMPARE(cfgMgr.data().decorationStyle.cornerRadii, (std::array<std::uint16_t, 4>{14, 14, 14, 14}));
        QVERIFY(cfgMgr.data().decorationStyle.shadowEnabled);
        QVERIFY(isBuiltinPhosphorTheme(cfgMgr.data().decorationStyle.decorationTheme));
        QVERIFY(isBuiltinPhosphorTheme("phosphor"));
        QVERIFY(isBuiltinPhosphorTheme("Phosphor"));
        QVERIFY(!isBuiltinPhosphorTheme("aurora-svg"));

        // 2. Corrupt JSON on initial load fails reload() and keeps safe defaults active.
        QVERIFY(writeTextFile(cfgPath, QByteArrayLiteral("{ not valid json")));
        QVERIFY(!cfgMgr.reload());
        QVERIFY(cfgMgr.usingDefaults());
        QVERIFY(!cfgMgr.lastError().isEmpty());

        // 3. Valid JSON applies cleanly and preserves CLI binds (and quoted command args).
        const QByteArray validCfg =
            "{\n"
            "  \"decorations\": {\n"
            "    \"mode\": \"server\",\n"
            "    \"titleBarHeight\": 32,\n"
            "    \"borderWidth\": 3,\n"
            "    \"cornerRadii\": [12, 12, 6, 6],\n"
            "    \"shadowRadius\": 20\n"
            "  },\n"
            "  \"input\": {\n"
            "    \"focusPolicy\": \"sloppy\",\n"
            "    \"repeatRate\": 35,\n"
            "    \"repeatDelayMs\": 400\n"
            "  },\n"
            "  \"binds\": [\n"
            "    { \"id\": \"launch-term\", \"combo\": \"Super+t\", \"command\": \"sh -c \\\"echo hello world\\\"\" }\n"
            "  ],\n"
            "  \"session\": {\n"
            "    \"lockCommand\": [\"custom-locker\", \"--now\"],\n"
            "    \"lockBeforeSleep\": true\n"
            "  }\n"
            "}\n";
        QVERIFY(writeTextFile(cfgPath, validCfg));
        QVERIFY(cfgMgr.reload());
        QVERIFY(!cfgMgr.usingDefaults());
        QCOMPARE(cfgMgr.data().binds.size(), std::size_t{1});
        QCOMPARE(cfgMgr.data().binds[0].command, (std::vector<std::string>{"sh", "-c", "echo hello world"}));

        // 4. Corrupt JSON on live reload preserves last-known-good configuration!
        QVERIFY(writeTextFile(cfgPath, QByteArrayLiteral("{ broken live edit")));
        QVERIFY(!cfgMgr.reload());
        QVERIFY(!cfgMgr.usingDefaults());
        QCOMPARE(cfgMgr.data().decorationStyle.titleBarHeight, 32);
        QVERIFY(writeTextFile(cfgPath, validCfg));
        QVERIFY(cfgMgr.reload());

        QStringList launchedLockArgs;
        QProcessEnvironment launchedLockEnv;
        int quitCalls = 0;

        SessionManagerOptions sessOpts;
        sessOpts.waylandDisplay = QString::fromStdString(comp.display().socketName());
        sessOpts.ipcSocketPath = m_env->runtimePath(QStringLiteral("p11-ipc.sock"));
        sessOpts.processLauncher = [&](const QStringList& args, const QProcessEnvironment& env, const QString&) {
            launchedLockArgs = args;
            launchedLockEnv = env;
            return true;
        };
        sessOpts.quitCallback = [&]() {
            ++quitCalls;
        };

        SessionManager sessionMgr(&comp, std::move(sessOpts));
        QVERIFY(sessionMgr.start());
        auto sessGuard = qScopeGuard([&sessionMgr]() {
            sessionMgr.stop();
        });

        cfgMgr.applyTo(comp, nullptr, &sessionMgr);
        QCOMPARE(comp.decorationStyle().titleBarHeight, 32);
        QCOMPARE(comp.decorationStyle().borderWidth, 3);
        QCOMPARE(comp.decorationStyle().cornerRadii, (std::array<std::uint16_t, 4>{12, 12, 6, 6}));
        QCOMPARE(comp.input().focusPolicy(), FocusPolicy::Sloppy);
        QCOMPARE(comp.input().keyboardConfig().repeatRate, 35);
        QCOMPARE(sessionMgr.lockCommand(), (QStringList{QStringLiteral("custom-locker"), QStringLiteral("--now")}));

        // 5. Register session, config, and binds IPC targets on IpcRouter.
        PhosphorIpc::IpcRouter router;
        SessionIpcTarget sessionTarget(&comp, &sessionMgr, &router);
        ConfigIpcTarget configTarget(&cfgMgr, &comp, nullptr, &sessionMgr, &router);
        BindsIpcTarget bindsTarget(&comp, &cfgMgr, nullptr, &sessionMgr, &router);
        configTarget.setOnReloadedCallback([&bindsTarget]() {
            bindsTarget.emitReloaded();
        });
        bindsTarget.setOnReloadedCallback([&configTarget](bool ok) {
            configTarget.emitReloaded(ok);
        });

        QVERIFY(router.registerTarget(QStringLiteral("session"), &sessionTarget));
        QVERIFY(router.registerTarget(QStringLiteral("config"), &configTarget));
        QVERIFY(router.registerTarget(QStringLiteral("binds"), &bindsTarget));
        const QString sockPath = m_env->runtimePath(QStringLiteral("p11-ipc.sock"));
        QVERIFY(router.start(sockPath));
        auto routerGuard = qScopeGuard([&]() {
            router.stop();
            router.unregisterTarget(QStringLiteral("binds"), &bindsTarget);
            router.unregisterTarget(QStringLiteral("config"), &configTarget);
            router.unregisterTarget(QStringLiteral("session"), &sessionTarget);
        });

        QLocalSocket sub;
        sub.connectToServer(sockPath);
        QVERIFY(sub.waitForConnected(2000));
        sub.write("{\"id\":1,\"type\":\"subscribe\",\"target\":\"config\",\"signal\":\"reloaded\"}\n");
        sub.write("{\"id\":2,\"type\":\"subscribe\",\"target\":\"binds\",\"signal\":\"reloaded\"}\n");
        sub.write("{\"id\":3,\"type\":\"subscribe\",\"target\":\"session\",\"signal\":\"lockedChanged\"}\n");
        QVERIFY(sub.waitForBytesWritten(2000));
        QTRY_VERIFY(router.hasSubscribers(QStringLiteral("config"), QStringLiteral("reloaded")));
        QTRY_VERIFY(router.hasSubscribers(QStringLiteral("binds"), QStringLiteral("reloaded")));
        QTRY_VERIFY(router.hasSubscribers(QStringLiteral("session"), QStringLiteral("lockedChanged")));

        // Verify config.list and binds.list.
        const QVariantMap listedCfg = router.invoke(QStringLiteral("config"), QStringLiteral("list"), {}).toMap();
        QCOMPARE(listedCfg.value(QStringLiteral("decorations")).toMap().value(QStringLiteral("titleBarHeight")).toInt(),
                 32);
        QCOMPARE(router.invoke(QStringLiteral("binds"), QStringLiteral("list"), {}).toList().size(), 2);

        // Update config on disk and invoke config.reload.
        const QByteArray updatedCfg = R"json({
            "decorations": { "titleBarHeight": 40, "borderWidth": 4 },
            "binds": [
                { "id": "b1", "combo": "Super+a", "command": ["app-a"] },
                { "id": "b2", "combo": "Super+b", "command": ["app-b"] }
            ]
        })json";
        QVERIFY(writeTextFile(cfgPath, updatedCfg));
        const QVariantMap reloadRes = router.invoke(QStringLiteral("config"), QStringLiteral("reload"), {}).toMap();
        QVERIFY(reloadRes.value(QStringLiteral("ok")).toBool());
        QCOMPARE(comp.decorationStyle().titleBarHeight, 40);
        QCOMPARE(router.invoke(QStringLiteral("binds"), QStringLiteral("list"), {}).toList().size(), 3);

        // Invoke binds.reload directly too.
        const QVariantMap bindsReloadRes = router.invoke(QStringLiteral("binds"), QStringLiteral("reload"), {}).toMap();
        QVERIFY(bindsReloadRes.value(QStringLiteral("ok")).toBool());
        QCOMPARE(bindsReloadRes.value(QStringLiteral("count")).toInt(), 3);

        // Invoke session.status, session.lock, session.quit, and lock state broadcast.
        const QVariantMap status = router.invoke(QStringLiteral("session"), QStringLiteral("status"), {}).toMap();
        QVERIFY(status.value(QStringLiteral("running")).toBool());
        QVERIFY(!status.value(QStringLiteral("locked")).toBool());

        QVERIFY(router.invoke(QStringLiteral("session"), QStringLiteral("lock"), {}).toBool());
        QCOMPARE(launchedLockArgs,
                 (QStringList{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("lock.lock")}));
        QCOMPARE(launchedLockEnv.value(QStringLiteral("WAYLAND_DISPLAY")),
                 QString::fromStdString(comp.display().socketName()));

        comp.setSessionLocked(true);
        QVERIFY(router.invoke(QStringLiteral("session"), QStringLiteral("quit"), {}).toBool());
        QCOMPARE(quitCalls, 1);

        // Verify subscriber received all three distinct events (subscriptionId 1=config.reloaded,
        // 2=binds.reloaded, 3=session.lockedChanged).
        QByteArray payload;
        std::set<int> seenSubscriptionIds;
        QTRY_VERIFY_WITH_TIMEOUT(
            [&]() {
                if (sub.bytesAvailable() > 0 || sub.waitForReadyRead(20)) {
                    payload.append(sub.readAll());
                }
                for (const QByteArray& line : payload.split('\n')) {
                    if (line.trimmed().isEmpty()) {
                        continue;
                    }
                    const QJsonObject obj = QJsonDocument::fromJson(line).object();
                    if (obj.value(QStringLiteral("type")).toString() == QLatin1String("event")) {
                        const int subId = obj.value(QStringLiteral("subscriptionId")).toInt(0);
                        if (subId > 0) {
                            seenSubscriptionIds.insert(subId);
                        }
                    }
                }
                return seenSubscriptionIds.count(1) == 1 && seenSubscriptionIds.count(2) == 1
                    && seenSubscriptionIds.count(3) == 1;
            }(),
            2000);
    }

    void testSessionManagerLifecycleAutostartSleepAndScreenSaver()
    {
        // 1. XDG autostart discovery rules.
        QTemporaryDir autostartRoot;
        QVERIFY(autostartRoot.isValid());
        const QString userDir = autostartRoot.filePath(QStringLiteral("user"));
        const QString sysDir = autostartRoot.filePath(QStringLiteral("sys"));
        QVERIFY(QDir().mkpath(userDir));
        QVERIFY(QDir().mkpath(sysDir));

        QVERIFY(writeTextFile(userDir + QStringLiteral("/app-ok.desktop"),
                              "[Desktop Entry]\nType=Application\nName=OkApp\n"
                              "Exec=sh -c \"echo hi\" %u\nOnlyShowIn=Phosphor;KDE;\n"));
        QVERIFY(writeTextFile(userDir + QStringLiteral("/app-hidden.desktop"),
                              "[Desktop Entry]\nType=Application\nName=Hidden\nExec=sh\nHidden=true\n"));
        QVERIFY(writeTextFile(userDir + QStringLiteral("/app-gnome-off.desktop"),
                              "[Desktop Entry]\nType=Application\nName=GnomeOff\nExec=sh\n"
                              "X-GNOME-Autostart-enabled=false\n"));
        QVERIFY(writeTextFile(userDir + QStringLiteral("/app-other-de.desktop"),
                              "[Desktop Entry]\nType=Application\nName=OtherDe\nExec=sh\nOnlyShowIn=GNOME;\n"));
        QVERIFY(writeTextFile(userDir + QStringLiteral("/app-not-phosphor.desktop"),
                              "[Desktop Entry]\nType=Application\nName=NotP\nExec=sh\nNotShowIn=Phosphor;\n"));
        QVERIFY(writeTextFile(userDir + QStringLiteral("/app-masked.desktop"),
                              "[Desktop Entry]\nType=Application\nName=Masked\nExec=sh\nHidden=true\n"));
        QVERIFY(writeTextFile(sysDir + QStringLiteral("/app-masked.desktop"),
                              "[Desktop Entry]\nType=Application\nName=Masked\nExec=sh\n"));
        QVERIFY(writeTextFile(sysDir + QStringLiteral("/app-missing-tryexec.desktop"),
                              "[Desktop Entry]\nType=Application\nName=Missing\n"
                              "TryExec=/nonexistent/phosphor-missing-binary\nExec=sh\n"));
        QVERIFY(writeTextFile(sysDir + QStringLiteral("/app-sys-ok.desktop"),
                              "[Desktop Entry]\nType=Application\nName=SysOk\nExec=/bin/sh -c true\n"));

        const auto discovered =
            SessionManager::discoverAutostartEntries(QStringList{userDir, sysDir}, QStringLiteral("Phosphor"));
        QCOMPARE(discovered.size(), std::size_t{2});
        QCOMPARE(discovered[0].id, QStringLiteral("app-ok.desktop"));
        QCOMPARE(discovered[0].execArgs,
                 (QStringList{QStringLiteral("sh"), QStringLiteral("-c"), QStringLiteral("echo hi")}));
        QCOMPARE(discovered[1].id, QStringLiteral("app-sys-ok.desktop"));

        // 2. Startup LockedHint + ordered env export/unset + PrepareForSleep delay inhibitor + ScreenSaver bridge.
        Compositor comp;
        std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        int lockLaunchCount = 0;
        int inhibitorAcquireCount = 0;
        int pipeReadEnd = -1;
        std::vector<QStringList> spawnedCommands;
        auto closeReadPipe = qScopeGuard([&]() {
            if (pipeReadEnd >= 0) {
                ::close(pipeReadEnd);
            }
        });

        SessionManagerOptions opts;
        opts.waylandDisplay = QString::fromStdString(comp.display().socketName());
        opts.ipcSocketPath = m_env->runtimePath(QStringLiteral("p11-sess.sock"));
        opts.lockCommand = QStringList{QStringLiteral("mock-lock")};
        opts.lockBeforeSleep = true;
        opts.sleepLockTimeoutMs = 150;
        opts.exportEnvironment = true;
        opts.lockedHintReader = []() {
            return true;
        };
        opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
            spawnedCommands.push_back(args);
            if (!args.isEmpty() && args.first() == QLatin1String("mock-lock")) {
                ++lockLaunchCount;
            }
            return true;
        };
        opts.sleepInhibitorAcquirer = [&]() -> int {
            int fds[2]{-1, -1};
            if (::pipe2(fds, O_CLOEXEC) != 0) {
                return -1;
            }
            if (pipeReadEnd >= 0) {
                ::close(pipeReadEnd);
            }
            pipeReadEnd = fds[0];
            ++inhibitorAcquireCount;
            return fds[1];
        };

        const auto restoreSocket = qScopeGuard([old = qgetenv("PHOSPHOR_PLACEMENT_SOCKET")]() {
            old.isNull() ? qunsetenv("PHOSPHOR_PLACEMENT_SOCKET") : qputenv("PHOSPHOR_PLACEMENT_SOCKET", old);
        });
        qputenv("PHOSPHOR_PLACEMENT_SOCKET", "/run/outer/placement.sock");
        SessionManager mgr(&comp, std::move(opts));
        // The programs of this session never reach the placement engine of the outer one.
        const QString placementVariable = QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET");
        QVERIFY(!mgr.childProcessEnvironment().contains(placementVariable));
        const QString placementSocket = m_env->runtimePath(QStringLiteral("p11-placement.sock"));
        mgr.setPlacementSocketPath(placementSocket);
        QCOMPARE(mgr.childProcessEnvironment().value(placementVariable), placementSocket);
        QSignalSpy lockedSpy(&mgr, &SessionManager::lockedChanged);
        QSignalSpy inhibitCountSpy(&mgr, &SessionManager::screenSaverInhibitCountChanged);
        QVERIFY(mgr.start());

        // The names of fonts from a session that crashed go away first.
        QVERIFY(spawnedCommands.size() >= 5);
        QVERIFY(spawnedCommands[0].contains(QStringLiteral("unset-environment")));
        QVERIFY(spawnedCommands[0].contains(QStringLiteral("PHOSPHOR_FIXED_FONT")));
        QVERIFY(!spawnedCommands[0].contains(placementVariable));
        spawnedCommands.erase(spawnedCommands.begin());

        // Verify ordered env export: dbus-update-activation-environment -> import-environment -> start target.
        QCOMPARE(spawnedCommands[0].first(), QStringLiteral("dbus-update-activation-environment"));
        QCOMPARE(spawnedCommands[1].first(), QStringLiteral("systemctl"));
        QVERIFY(spawnedCommands[1].contains(QStringLiteral("import-environment")));
        QVERIFY(spawnedCommands[0].contains(placementVariable) && spawnedCommands[1].contains(placementVariable));
        QCOMPARE(spawnedCommands[2].first(), QStringLiteral("systemctl"));
        QVERIFY(spawnedCommands[2].contains(QStringLiteral("start")));
        QVERIFY(spawnedCommands[2].contains(QStringLiteral("phosphor-session.target")));

        // Verify updateX11Environment exports DISPLAY/XAUTHORITY and unsets on empty.
        spawnedCommands.clear();
        mgr.updateX11Environment(QStringLiteral(":7"), QStringLiteral("/tmp/xauth"));
        QCOMPARE(spawnedCommands.size(), std::size_t{2});
        QVERIFY(spawnedCommands[0].contains(QStringLiteral("DISPLAY")));
        QVERIFY(spawnedCommands[0].contains(QStringLiteral("XAUTHORITY")));
        spawnedCommands.clear();
        mgr.updateX11Environment({}, {});
        QCOMPARE(spawnedCommands.size(), std::size_t{1});
        QVERIFY(spawnedCommands[0].contains(QStringLiteral("unset-environment")));
        QVERIFY(spawnedCommands[0].contains(QStringLiteral("DISPLAY")));

        // Startup LockedHint triggered an immediate lock request, and sleep inhibitor was acquired.
        QCOMPARE(lockLaunchCount, 1);
        QCOMPARE(inhibitorAcquireCount, 1);
        QVERIFY(mgr.isSleepInhibitorHeld());

        // PrepareForSleep(true) spawns lock and holds inhibitor until session locks.
        mgr.handlePrepareForSleep(true);
        QCOMPARE(lockLaunchCount, 2);
        QVERIFY(mgr.isWaitingForSleepLock());
        QVERIFY(mgr.isSleepInhibitorHeld());

        // Locking the session immediately releases the delay inhibitor FD (observable via pipe EOF).
        comp.setSessionLocked(true);
        QVERIFY(!mgr.isWaitingForSleepLock());
        QVERIFY(!mgr.isSleepInhibitorHeld());
        QCOMPARE(lockedSpy.count(), 1);
        char eofByte = 0;
        QCOMPARE(::read(pipeReadEnd, &eofByte, 1), ssize_t{0});

        // Turn output off, then PrepareForSleep(false) wakes output and re-acquires sleep inhibitor.
        const OutputId outId = comp.outputs().ids().front();
        QVERIFY(comp.setOutputPowerMode(outId, false));
        QVERIFY(!comp.outputs().hot(outId)->powerOn);
        comp.setSessionLocked(false);
        mgr.handlePrepareForSleep(false);
        QVERIFY(comp.outputs().hot(outId)->powerOn);
        QCOMPARE(inhibitorAcquireCount, 2);
        QVERIFY(mgr.isSleepInhibitorHeld());

        // PrepareForSleep(true) timeout safety fallback releases inhibitor if lock never arrives.
        mgr.handlePrepareForSleep(true);
        QVERIFY(mgr.isWaitingForSleepLock());
        QTRY_VERIFY_WITH_TIMEOUT(!mgr.isSleepInhibitorHeld(), 1000);
        QVERIFY(!mgr.isWaitingForSleepLock());

        // org.freedesktop.ScreenSaver bridge updates ExtIdleGlobal::isInhibited(), enforces per-owner cap,
        // deduplicates count signals, and cleans up on owner disconnect.
        QVERIFY(!comp.idle().isInhibited());
        const quint32 cookie =
            mgr.inhibitScreenSaver(QStringLiteral(":1.42"), QStringLiteral("mpv"), QStringLiteral("Playing video"));
        QVERIFY(cookie != 0);
        QCOMPARE(mgr.screenSaverInhibitCount(), 1u);
        QCOMPARE(inhibitCountSpy.count(), 1);
        QVERIFY(comp.idle().isInhibited());

        // Wrong peer cannot uninhibit another peer's cookie.
        QVERIFY(!mgr.uninhibitScreenSaver(cookie, QStringLiteral(":1.99")));
        QCOMPARE(mgr.screenSaverInhibitCount(), 1u);

        // Per-owner cap rejects inhibit #33.
        for (std::size_t i = 1; i < SessionManager::MaxScreenSaverInhibitsPerOwner; ++i) {
            QVERIFY(mgr.inhibitScreenSaver(QStringLiteral(":1.42"), QStringLiteral("mpv"), QStringLiteral("r")) != 0);
        }
        QCOMPARE(mgr.inhibitScreenSaver(QStringLiteral(":1.42"), QStringLiteral("mpv"), QStringLiteral("cap")),
                 quint32{0});

        // Peer disconnect automatically clears all of its inhibits.
        mgr.removeScreenSaverInhibitsForOwner(QStringLiteral(":1.42"));
        QCOMPARE(mgr.screenSaverInhibitCount(), 0u);
        QVERIFY(!comp.idle().isInhibited());

        // stop() stops phosphor-session.target and unsets exported vars without redundant count signals.
        const int countSpiesBeforeStop = inhibitCountSpy.count();
        spawnedCommands.clear();
        mgr.stop();
        QCOMPARE(inhibitCountSpy.count(), countSpiesBeforeStop);
        QCOMPARE(spawnedCommands.size(), std::size_t{2});
        QCOMPARE(spawnedCommands[0].contains(QStringLiteral("stop")), true);
        QVERIFY(spawnedCommands[1].contains(QStringLiteral("unset-environment")));
        QVERIFY(spawnedCommands[1].contains(placementVariable));
    }

    /// The real load path with a write at two chosen moments: after the first load and before the watcher starts, and
    /// inside config.reload, after it read the file and before it reports the end of the load.
    void configWriteDuringALoadIsNotLost()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("config.json"));
        const auto writeHeight = [&path](int height) {
            // The padding gives each version a size of its own.
            return writeTextFile(path,
                                 "{\"decorations\":{\"titleBarHeight\":" + QByteArray::number(height) + "}"
                                     + QByteArray(height - 30, ' ') + "}");
        };
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(640, 480)}),
                          "phosphor-p11-load-race"));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        PhosphorConfigManager config(path);
        QVERIFY(writeHeight(32));
        QVERIFY(config.reload());
        QVERIFY(writeHeight(34));

        ConfigIpcTarget target(&config, &comp, nullptr, nullptr, nullptr);
        ConfigFileWatcherHooks hooks;
        hooks.enabled = []() {
            return true;
        };
        hooks.lock = []() {
            return ConfigWatchLock::Unlocked;
        };
        hooks.loaded = [&config]() {
            return config.loadedFingerprint();
        };
        hooks.reload = [&target]() {
            (void)target.reload();
        };
        ConfigFileWatcher watcher(path, std::move(hooks));
        target.setOnReloadedCallback([&watcher]() {
            watcher.onLoaded();
        });
        QSignalSpy reloads(&target, &ConfigIpcTarget::reloaded);
        QTRY_COMPARE(comp.decorationStyle().titleBarHeight, 34);
        QCOMPARE(reloads.size(), 1);

        bool written = false;
        QObject::connect(
            &target, &ConfigIpcTarget::reloaded, &target,
            [&]() {
                written = writeHeight(38);
            },
            Qt::SingleShotConnection);
        QVERIFY(writeHeight(36));
        QTRY_COMPARE(comp.decorationStyle().titleBarHeight, 38);
        QVERIFY(written);
        // One reload for each version, and no loop.
        QTest::qWait(500);
        QCOMPARE(reloads.size(), 3);
        QCOMPARE(comp.decorationStyle().titleBarHeight, 38);
    }

    void reloadCommandsRunAfterALockThatFails()
    {
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<PresentingMockBackend>(std::vector<OutputSpec>{makeOutputSpec(800, 600)}),
                          "phosphor-p11-failed-lock"));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        int launches = 0;
        SessionManagerOptions opts;
        opts.enableStartupCommands = true;
        opts.processLauncher = [&launches](const QStringList&, const QProcessEnvironment&, const QString&) {
            ++launches;
            return true;
        };
        SessionManager mgr(&comp, std::move(opts));
        QVERIFY(mgr.start());
        auto sessGuard = qScopeGuard([&mgr]() {
            mgr.stop();
        });
        mgr.setStartupCommands({}, {{QStringLiteral("my-hook")}});
        QSignalSpy lockedSpy(&mgr, &SessionManager::lockedChanged);

        // The second round is the unlock with a changed config file: a reload comes after the failed lock, but later
        // than the delay that began while the session was locked. It replaces the run that waits.
        for (const bool reloadAfterwards : {false, true}) {
            launches = 0;
            DecoTestClient lockClient;
            QVERIFY(lockClient.connect(comp.display().socketName(), comp));
            QVERIFY(lockClient.sessionLockMgr != nullptr);
            ext_session_lock_v1* const lock = ext_session_lock_manager_v1_lock(lockClient.sessionLockMgr);
            pumpWayland(lockClient.display, comp, 6);
            QVERIFY(comp.isSessionLocked());
            QVERIFY(comp.sessionLock().hasPendingLockedOutputs());
            mgr.runReloadCommands();
            QTest::qWait(SessionManager::PendingReloadCommandsDelay - std::chrono::milliseconds(50));
            QCOMPARE(launches, 0);
            // No output showed the locked frame, so the client can still give up the lock.
            ext_session_lock_v1_destroy(lock);
            pumpWayland(lockClient.display, comp, 6);
            QVERIFY(!comp.isSessionLocked());
            QCOMPARE(lockedSpy.size(), 0);
            if (reloadAfterwards) {
                QTest::qWait(150);
                QCOMPARE(launches, 0);
                mgr.runReloadCommands();
                QCOMPARE(launches, 1);
            }
            QTest::qWait(2 * SessionManager::PendingReloadCommandsDelay + std::chrono::milliseconds(200));
            QCOMPARE(launches, 1);
        }
    }

    void testTier1PerOutputEdidPersistenceAndIdleTimeouts()
    {
        Compositor comp;
        OutputSpec spec;
        spec.name = "DP-2";
        spec.make = "AcmeDisplays";
        spec.model = "Pro32";
        spec.serial = "ACME-999";
        spec.width = 1920;
        spec.height = 1080;
        spec.scale = 1.0;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        const OutputId oid = comp.outputs().ids().front();
        QVERIFY(oid.isValid());

        // Write a config.json whose output entry was originally on DP-1 but matches DP-2 via EDID serial.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(R"({
                "outputs": [
                    {
                        "name": "DP-1",
                        "make": "AcmeDisplays",
                        "model": "Pro32",
                        "serial": "ACME-999",
                        "scale": 1.75,
                        "transform": "90",
                        "x": 100,
                        "y": 50
                    }
                ],
                "session": {
                    "lockCommand": ["fake-lock"],
                    "idleLockTimeoutSec": 2,
                    "idleDpmsTimeoutSec": 4
                }
            })");
        }

        int lockLaunches = 0;
        SessionManagerOptions opts;
        opts.lockCommand = {QStringLiteral("fake-lock")};
        opts.idleLockTimeoutSec = 0;
        opts.idleDpmsTimeoutSec = 0;
        opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
            if (!args.isEmpty() && args.first() == QLatin1String("fake-lock")) {
                ++lockLaunches;
            }
            return true;
        };
        SessionManager mgr(&comp, std::move(opts));
        QVERIFY(mgr.start());

        // XWayland hears of the outputs once per apply, with the applied scale.
        struct OutputReports
        {
            Compositor* comp = nullptr;
            std::vector<double> scales;
        } reports;
        reports.comp = &comp;
        XwaylandHooks hooks{};
        hooks.userData = &reports;
        hooks.onOutputsChanged = [](void* d) {
            auto* const self = static_cast<OutputReports*>(d);
            self->scales.push_back(self->comp->outputs().hot(self->comp->outputs().ids().front())->fractionalScale);
        };
        comp.setXwaylandHooks(hooks);
        auto clearHooks = qScopeGuard([&]() {
            comp.setXwaylandHooks(XwaylandHooks{});
        });

        PhosphorConfigManager cfg(cfgPath);
        QVERIFY(cfg.reload());
        cfg.applyTo(comp, nullptr, &mgr);

        // EDID serial matched DP-2 even though entry.name was DP-1.
        QVERIFY(std::abs(comp.outputs().hot(oid)->fractionalScale - 1.75) < 1e-3);
        QCOMPARE(comp.outputs().hot(oid)->transform, 1);
        QCOMPARE(comp.outputs().hot(oid)->logicalGeometry.x, 100);
        QCOMPARE(comp.outputs().hot(oid)->logicalGeometry.y, 50);
        QCOMPARE(reports.scales.size(), std::size_t{1});
        QVERIFY(std::abs(reports.scales.front() - 1.75) < 1e-3);

        // The entry of one output (a hotplug) applies as one change too.
        QVERIFY(comp.setOutputScale(oid, 1.0));
        QVERIFY(comp.setOutputPosition(oid, 0, 0));
        reports.scales.clear();
        QVERIFY(cfg.applyOutputConfig(comp, oid));
        QCOMPARE(reports.scales.size(), std::size_t{1});
        QVERIFY(std::abs(reports.scales.front() - 1.75) < 1e-3);
        QCOMPARE(comp.outputs().hot(oid)->logicalGeometry.x, 100);

        // Idle lock triggers after 2 seconds and idle DPMS triggers after 4 seconds.
        const std::uint64_t t0 = comp.currentMonotonicNs();
        comp.idle().notifyUserActivity(t0);
        comp.idle().advanceTimers(t0 + 2'500'000'000ULL);
        QCOMPARE(lockLaunches, 1);
        QCOMPARE(comp.outputs().hot(oid)->powerOn, true);

        comp.idle().advanceTimers(t0 + 4'500'000'000ULL);
        QCOMPARE(comp.outputs().hot(oid)->powerOn, false);

        // User activity wakes displays back up.
        comp.idle().notifyUserActivity(t0 + 5'000'000'000ULL);
        QCOMPARE(comp.outputs().hot(oid)->powerOn, true);

        // Changing idleLockTimeoutSec must not reset the idleDpmsTimeoutSec countdown.
        const std::uint64_t t1 = t0 + 5'000'000'000ULL;
        comp.idle().advanceTimers(t1 + 3'000'000'000ULL);
        QCOMPARE(comp.outputs().hot(oid)->powerOn, true);
        mgr.setIdleLockTimeoutSec(10);
        comp.idle().advanceTimers(t1 + 4'500'000'000ULL);
        QCOMPARE(comp.outputs().hot(oid)->powerOn, false);

        // An EDID-pinned output entry for DP-2 (serial ACME-999) must NOT match a different monitor on DP-2.
        Compositor comp2;
        OutputSpec specOther;
        specOther.name = "DP-2";
        specOther.make = "OtherCorp";
        specOther.model = "Basic24";
        specOther.serial = "OTHER-111";
        specOther.width = 1920;
        specOther.height = 1080;
        specOther.scale = 1.0;
        QVERIFY(comp2.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{specOther})));
        const OutputId oid2 = comp2.outputs().ids().front();
        QVERIFY(!cfg.applyOutputConfig(comp2, oid2));
        QVERIFY(std::abs(comp2.outputs().hot(oid2)->fractionalScale - 1.0) < 1e-3);

        // Extended Tier 2 input & cursor config + SessionManager XCURSOR_* environment export.
        const QString cfgPath2 = dir.filePath(QStringLiteral("tier2-input-cursor.json"));
        QVERIFY(writeTextFile(cfgPath2,
                              R"json({
            "input": {
                "focusPolicy": "sloppy",
                "warpMouseToFocus": true,
                "focusFollowsMouseDelayMs": 120,
                "middleClickPaste": false,
                "focusStealingPrevention": "high",
                "xkbLayout": "us,de",
                "numlockOnStartup": true,
                "layoutToggleShortcut": "grp:alt_shift_toggle",
                "composeKey": "compose:ralt",
                "perWindowLayout": true,
                "mouse": { "accelSpeed": -0.25, "accelProfile": "flat", "naturalScroll": true, "scrollFactor": 1.5 },
                "touchpad": { "tapToClick": false, "naturalScroll": true, "clickMethod": "clickfinger", "sendEventsMode": "disabled-on-external-mouse" },
                "trackpoint": { "accelSpeed": 0.4, "naturalScroll": true, "scrollButton": 274 },
                "tablet": { "outputName": "DP-2", "rotationDegrees": 90, "pressureMin": 0.1, "pressureMax": 0.9, "pressureGamma": 1.5 },
                "touch": { "outputName": "eDP-1" },
                "devices": [
                    { "matchName": "Logitech", "accelProfile": "flat", "naturalScroll": true }
                ]
            },
            "cursor": {
                "theme": "Adwaita",
                "size": 32,
                "hideAfterInactiveMs": 4000,
                "hideWhenTyping": true,
                "hardwarePolicy": "software",
                "shakeToFind": true
            }
        })json"));
        PhosphorConfigManager cfg2(cfgPath2);
        QVERIFY(cfg2.reload());
        cfg2.applyTo(comp, nullptr, &mgr);

        QCOMPARE(comp.input().focusConfig().warpMouseToFocus, true);
        QCOMPARE(comp.input().focusConfig().focusFollowsMouseDelayMs, 120u);
        QCOMPARE(comp.input().focusConfig().middleClickPaste, false);
        QCOMPARE(comp.dataDevice().isPrimarySelectionEnabled(), false);
        QCOMPARE(comp.input().focusConfig().focusStealingPrevention, FocusStealingPrevention::High);
        QCOMPARE(comp.input().keyboardConfig().numlockOnStartup, true);
        QCOMPARE(comp.input().keyboardConfig().perWindowLayout, true);
        QCOMPARE(comp.input().inputDeviceConfigs().mouse.accelProfile, AccelProfile::Flat);
        QCOMPARE(comp.input().inputDeviceConfigs().touchpad.clickMethod, ClickMethod::Clickfinger);
        QCOMPARE(comp.input().inputDeviceConfigs().overrides.size(), std::size_t{1});
        QCOMPARE(QString::fromStdString(comp.input().cursorConfig().theme), QStringLiteral("Adwaita"));
        QCOMPARE(comp.input().cursorConfig().size, 32);
        QCOMPARE(comp.input().cursorConfig().hardwarePolicy, HardwareCursorPolicy::ForceSoftware);
        QCOMPARE(comp.input().cursorConfig().shakeToFind, true);

        const QProcessEnvironment childEnv = mgr.childProcessEnvironment();
        QCOMPARE(childEnv.value(QStringLiteral("XCURSOR_THEME")), QStringLiteral("Adwaita"));
        QCOMPARE(childEnv.value(QStringLiteral("XCURSOR_SIZE")), QStringLiteral("32"));

        const QVariantMap serialized = cfg2.toVariantMap();
        QCOMPARE(serialized.value(QStringLiteral("cursor")).toMap().value(QStringLiteral("theme")).toString(),
                 QStringLiteral("Adwaita"));
        QCOMPARE(serialized.value(QStringLiteral("cursor")).toMap().value(QStringLiteral("size")).toInt(), 32);
        QCOMPARE(serialized.value(QStringLiteral("input")).toMap().value(QStringLiteral("devices")).toList().size(), 1);

        // Omitting cursor.size in JSON keeps sizeExplicit=false so XCURSOR_SIZE is honored across applyTo().
        {
            const bool hadEnvSize = qEnvironmentVariableIsSet("XCURSOR_SIZE");
            const QByteArray prevEnvSize = qgetenv("XCURSOR_SIZE");
            auto restoreEnv = qScopeGuard([&]() {
                if (hadEnvSize) {
                    qputenv("XCURSOR_SIZE", prevEnvSize);
                } else {
                    qunsetenv("XCURSOR_SIZE");
                }
            });
            qputenv("XCURSOR_SIZE", QByteArrayLiteral("36"));

            const QString cfgPathEnv = dir.filePath(QStringLiteral("tier2-cursor-env.json"));
            QVERIFY(writeTextFile(cfgPathEnv, R"json({"cursor": {"theme": "Adwaita"}})json"));
            PhosphorConfigManager cfgEnv(cfgPathEnv);
            QVERIFY(cfgEnv.reload());
            cfgEnv.applyTo(comp, nullptr, &mgr);
            QCOMPARE(comp.input().cursorConfig().sizeExplicit, false);
            QCOMPARE(comp.effectiveCursorBaseSize(), 36);
            QCOMPARE(mgr.childProcessEnvironment().value(QStringLiteral("XCURSOR_SIZE")), QStringLiteral("36"));

            // Explicit cursor.size=24 in JSON overrides XCURSOR_SIZE=36.
            const QString cfgPathExplicit24 = dir.filePath(QStringLiteral("tier2-cursor-24.json"));
            QVERIFY(writeTextFile(cfgPathExplicit24, R"json({"cursor": {"theme": "Adwaita", "size": 24}})json"));
            PhosphorConfigManager cfgExp24(cfgPathExplicit24);
            QVERIFY(cfgExp24.reload());
            cfgExp24.applyTo(comp, nullptr, &mgr);
            QCOMPARE(comp.input().cursorConfig().sizeExplicit, true);
            QCOMPARE(comp.effectiveCursorBaseSize(), 24);
            QCOMPARE(mgr.childProcessEnvironment().value(QStringLiteral("XCURSOR_SIZE")), QStringLiteral("24"));
        }

        // Omitting cursor.theme exports XCURSOR_THEME from env when set, else built-in "Phosphor" default.
        {
            const bool hadEnvTheme = qEnvironmentVariableIsSet("XCURSOR_THEME");
            const QByteArray prevEnvTheme = qgetenv("XCURSOR_THEME");
            auto restoreTheme = qScopeGuard([&]() {
                if (hadEnvTheme) {
                    qputenv("XCURSOR_THEME", prevEnvTheme);
                } else {
                    qunsetenv("XCURSOR_THEME");
                }
            });

            qunsetenv("XCURSOR_THEME");
            const QString cfgPathDefaultTheme = dir.filePath(QStringLiteral("tier2-cursor-default-theme.json"));
            QVERIFY(writeTextFile(cfgPathDefaultTheme, R"json({"cursor": {"size": 24}})json"));
            PhosphorConfigManager cfgDefaultTheme(cfgPathDefaultTheme);
            QVERIFY(cfgDefaultTheme.reload());
            cfgDefaultTheme.applyTo(comp, nullptr, &mgr);
            QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("Phosphor"));
            QCOMPARE(mgr.childProcessEnvironment().value(QStringLiteral("XCURSOR_THEME")), QStringLiteral("Phosphor"));

            qputenv("XCURSOR_THEME", QByteArrayLiteral("EnvCursorTheme"));
            cfgDefaultTheme.applyTo(comp, nullptr, &mgr);
            QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("EnvCursorTheme"));
            QCOMPARE(mgr.childProcessEnvironment().value(QStringLiteral("XCURSOR_THEME")),
                     QStringLiteral("EnvCursorTheme"));

            // Explicit cursor.theme overrides XCURSOR_THEME, and reverting to omitted theme restores env theme.
            const QString cfgPathExplicitTheme = dir.filePath(QStringLiteral("tier2-cursor-explicit-theme.json"));
            QVERIFY(writeTextFile(cfgPathExplicitTheme, R"json({"cursor": {"theme": "Adwaita", "size": 24}})json"));
            PhosphorConfigManager cfgExplicitTheme(cfgPathExplicitTheme);
            QVERIFY(cfgExplicitTheme.reload());
            cfgExplicitTheme.applyTo(comp, nullptr, &mgr);
            QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("Adwaita"));
            QCOMPARE(mgr.childProcessEnvironment().value(QStringLiteral("XCURSOR_THEME")), QStringLiteral("Adwaita"));

            cfgDefaultTheme.applyTo(comp, nullptr, &mgr);
            QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("EnvCursorTheme"));
            QCOMPARE(mgr.childProcessEnvironment().value(QStringLiteral("XCURSOR_THEME")),
                     QStringLiteral("EnvCursorTheme"));
        }

        // Tier 2B: binds (actions, flags, submap, mouse/wheel) + top-level switches + BindsIpcTarget submap RPC.
        const QString cfgPath3 = dir.filePath(QStringLiteral("tier2-binds.json"));
        QVERIFY(writeTextFile(cfgPath3,
                              R"json({
            "binds": [
                {
                    "id": "b-action",
                    "combo": "Super+Q",
                    "action": "close",
                    "allow_when_locked": true,
                    "onRelease": true,
                    "inhibit_bypass": true
                },
                {
                    "id": "b-submap",
                    "combo": "Super+WheelUp",
                    "action": "zoom-in",
                    "submap": "resize",
                    "repeat": true
                },
                {
                    "id": "b-precedence",
                    "combo": "Super+W",
                    "action": "close",
                    "allowWhenLocked": false,
                    "allow_when_locked": true
                },
                {
                    "id": "b-bad-submap",
                    "combo": "Super+Z",
                    "action": "close",
                    "submap": "reset"
                }
            ],
            "switches": [
                {
                    "id": "sw-lid",
                    "switch": "lid-close",
                    "action": "lock"
                },
                {
                    "id": "sw-explicit-false",
                    "switch": "lid-open",
                    "action": "zoom-reset",
                    "allowWhenLocked": false
                },
                {
                    "id": "sw-mistyped",
                    "switch": "tablet-mode-on",
                    "action": "overview",
                    "allowWhenLocked": "yes"
                }
            ]
        })json"));
        PhosphorConfigManager cfg3(cfgPath3);
        QVERIFY(cfg3.reload());
        // Without b-bad-submap and sw-mistyped, which each have a wrong value.
        QCOMPARE(cfg3.data().binds.size(), std::size_t{5});
        QCOMPARE(cfg3.data().binds[0].action, std::string("close"));
        QVERIFY((cfg3.data().binds[0].flags & BindFlagAllowWhenLocked) != 0);
        QVERIFY((cfg3.data().binds[0].flags & BindFlagOnRelease) != 0);
        QVERIFY((cfg3.data().binds[0].flags & BindFlagInhibitBypass) != 0);
        QCOMPARE(cfg3.data().binds[1].trigger, BindTriggerKind::Wheel);
        QCOMPARE(cfg3.data().binds[1].submap, std::string("resize"));
        // Canonical allowWhenLocked: false overrides snake_case allow_when_locked: true.
        QVERIFY((cfg3.data().binds[2].flags & BindFlagAllowWhenLocked) == 0);
        // Switches: default true, explicit false respected.
        QCOMPARE(cfg3.data().binds[3].trigger, BindTriggerKind::Switch);
        QCOMPARE(cfg3.data().binds[3].switchEvent, SwitchEventKind::LidClose);
        QVERIFY((cfg3.data().binds[3].flags & BindFlagAllowWhenLocked) != 0);
        QVERIFY((cfg3.data().binds[4].flags & BindFlagAllowWhenLocked) == 0);

        cfg3.applyTo(comp, nullptr, &mgr);

        BindsIpcTarget bindsTarget(&comp, &cfg3, nullptr, &mgr, nullptr);
        const QVariantList listed = bindsTarget.list();
        QVERIFY(listed.size() >= 5);
        bool sawWheel = false;
        bool sawSwitch = false;
        for (const QVariant& item : listed) {
            const QVariantMap m = item.toMap();
            if (m.value(QStringLiteral("id")).toString() == QStringLiteral("b-submap")) {
                QCOMPARE(m.value(QStringLiteral("trigger")).toString(), QStringLiteral("wheel"));
                QCOMPARE(m.value(QStringLiteral("action")).toString(), QStringLiteral("zoom-in"));
                QCOMPARE(m.value(QStringLiteral("submap")).toString(), QStringLiteral("resize"));
                QCOMPARE(m.value(QStringLiteral("repeat")).toBool(), true);
                sawWheel = true;
            } else if (m.value(QStringLiteral("id")).toString() == QStringLiteral("sw-lid")) {
                QCOMPARE(m.value(QStringLiteral("trigger")).toString(), QStringLiteral("switch"));
                QCOMPARE(m.value(QStringLiteral("allowWhenLocked")).toBool(), true);
                sawSwitch = true;
            }
        }
        QVERIFY(sawWheel);
        QVERIFY(sawSwitch);

        QSignalSpy submapSpy(&bindsTarget, &BindsIpcTarget::submapChanged);
        QVERIFY(bindsTarget.setSubmap(QStringLiteral("resize")));
        QCOMPARE(submapSpy.count(), 1);
        QCOMPARE(bindsTarget.submap(), QStringLiteral("resize"));
        QVERIFY(!bindsTarget.setSubmap(QStringLiteral("bad space")));
        QVERIFY(!bindsTarget.setSubmap(QStringLiteral("no-bind-has-it")));
        QVERIFY(!bindsTarget.setSubmap(QString::fromUtf8("résumé")));
        QCOMPARE(bindsTarget.submap(), QStringLiteral("resize"));
        QVERIFY(bindsTarget.setSubmap(QStringLiteral("reset")));
        QCOMPARE(bindsTarget.submap(), QString());

        // Tier 2C: gestures, startup, privacy, render config + SessionManager env/startup + config validate/schema.
        // Regression: nested/non-full-session SessionManager (enableAutostart=false, enableStartupCommands=false)
        // must never launch autostart entries or startup/reload commands even after applyTo() sets xdgAutostart=true.
        {
            const QString autoDir = dir.filePath(QStringLiteral("nested-autostart"));
            QVERIFY(QDir().mkpath(autoDir));
            QVERIFY(writeTextFile(QDir(autoDir).filePath(QStringLiteral("test.desktop")),
                                  "[Desktop Entry]\nType=Application\nName=Test\nExec=should-not-run\n"));
            QList<QStringList> nestedLaunched;
            SessionManagerOptions nestedOpts;
            nestedOpts.enableAutostart = false;
            nestedOpts.enableStartupCommands = false;
            nestedOpts.autostartSearchDirs = {autoDir};
            nestedOpts.processLauncher = [&nestedLaunched](const QStringList& args, const QProcessEnvironment&,
                                                           const QString&) {
                nestedLaunched.append(args);
                return true;
            };
            SessionManager nestedMgr(&comp, std::move(nestedOpts));
            nestedMgr.setXdgAutostartEnabled(true);
            nestedMgr.setStartupCommands({{QStringLiteral("once-cmd")}}, {{QStringLiteral("reload-cmd")}});
            QVERIFY(nestedMgr.start());
            nestedMgr.runStartupCommands();
            nestedMgr.runReloadCommands();
            QCOMPARE(nestedLaunched.size(), 0);
            nestedMgr.stop();
        }

        QList<QStringList> launchedStartup;
        SessionManagerOptions startupOpts;
        startupOpts.waylandDisplay = QStringLiteral("wayland-test-2c");
        startupOpts.ipcSocketPath = dir.filePath(QStringLiteral("test-2c.sock"));
        startupOpts.enableStartupCommands = true;
        startupOpts.processLauncher = [&launchedStartup](const QStringList& args, const QProcessEnvironment&,
                                                         const QString&) {
            launchedStartup.append(args);
            return true;
        };
        SessionManager startupMgr(&comp, std::move(startupOpts));
        QVERIFY(startupMgr.start());

        const QString cfgPath4 = dir.filePath(QStringLiteral("tier2c-gestures-startup-compat.json"));
        QVERIFY(writeTextFile(cfgPath4,
                              R"json({
            "gestures": {
                "swipe3Horizontal": "workspace-switch",
                "swipe3Vertical": "overview",
                "swipeDistancePx": 95,
                "invertHorizontal": true,
                "dndEdgeWorkspaceSwitch": false,
                "dndEdgeDelayMs": 600,
                "hotCorners": {
                    "topLeft": "overview",
                    "bottomRight": "lock"
                },
                "hotCornerDelayMs": 200,
                "hotCornerBarrierPx": 12
            },
            "startup": {
                "execOnce": [["my-bar", "--top"]],
                "execOnReload": ["my-hook --reload"],
                "xdgAutostart": false,
                "environment": {
                    "MY_CUSTOM_FLAG": "42",
                    "WAYLAND_DISPLAY": "hijack-ignored",
                    "LD_PRELOAD": "/tmp/evil.so"
                }
            },
            "privacy": {
                "screencastBlockAppIds": ["org.keepassxc.KeePassXC"]
            },
            "render": {
                "primaryGpu": "/dev/dri/card1",
                "directScanout": false,
                "explicitSync": false,
                "vfrIdle": true
            },
            "configWatchReload": false
        })json"));

        PhosphorConfigManager cfg4(cfgPath4);
        QVERIFY(cfg4.reload());
        cfg4.applyTo(comp, nullptr, &startupMgr);

        QCOMPARE(comp.gestureConfig().swipe3Horizontal, SwipeGestureAction::WorkspaceSwitch);
        QCOMPARE(comp.gestureConfig().swipe3Vertical, SwipeGestureAction::Overview);
        QCOMPARE(comp.gestureConfig().swipeDistancePx, 95);
        QCOMPARE(comp.gestureConfig().invertHorizontal, true);
        QCOMPARE(comp.gestureConfig().dndEdgeWorkspaceSwitch, false);
        QCOMPARE(comp.gestureConfig().topLeft, HotCornerAction::Overview);
        QCOMPARE(comp.gestureConfig().bottomRight, HotCornerAction::Lock);
        QCOMPARE(comp.screencastBlockAppIds().size(), std::size_t{1});
        QCOMPARE(comp.renderCompatibilityConfig().directScanout, false);
        QCOMPARE(comp.renderCompatibilityConfig().explicitSync, false);
        QCOMPARE(comp.renderCompatibilityConfig().vfrIdle, true);
        QCOMPARE(QString::fromStdString(comp.renderCompatibilityConfig().primaryGpu), QStringLiteral("/dev/dri/card1"));
        QCOMPARE(cfg4.data().configWatchReload, false);

        const QProcessEnvironment env2c = startupMgr.childProcessEnvironment();
        QCOMPARE(env2c.value(QStringLiteral("MY_CUSTOM_FLAG")), QStringLiteral("42"));
        QCOMPARE(env2c.value(QStringLiteral("WAYLAND_DISPLAY")), QStringLiteral("wayland-test-2c"));
        // The value of the config never gets through. A build with the address sanitizer has one of its own
        // (keep_vulkan_driver.c).
        QCOMPARE(env2c.value(QStringLiteral("LD_PRELOAD")), qEnvironmentVariable("LD_PRELOAD"));
        QVERIFY(!isValidEnvironmentName(QStringLiteral("LD_PRELOAD")));
        QVERIFY(!isValidEnvironmentName(QStringLiteral("DISPLAY")));
        QVERIFY(!isValidEnvironmentName(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET")));
        QVERIFY(!isValidEnvironmentName(QStringLiteral("BASH_ENV")));

        startupMgr.runStartupCommands();
        QCOMPARE(launchedStartup.size(), 2);
        QCOMPARE(launchedStartup.at(0), QStringList({QStringLiteral("my-bar"), QStringLiteral("--top")}));
        QCOMPARE(launchedStartup.at(1), QStringList({QStringLiteral("my-hook"), QStringLiteral("--reload")}));

        // Second runReloadCommands only re-runs execOnReload, and never execOnce.
        startupMgr.runReloadCommands();
        QCOMPARE(launchedStartup.size(), 3);
        QCOMPARE(launchedStartup.at(2), QStringList({QStringLiteral("my-hook"), QStringLiteral("--reload")}));

        // The reloads of a locked session run the commands once, after the unlock.
        comp.setSessionLocked(true);
        startupMgr.runReloadCommands();
        startupMgr.runReloadCommands();
        QCOMPARE(launchedStartup.size(), 3);
        comp.setSessionLocked(false);
        QTRY_COMPARE(launchedStartup.size(), 4);
        QCOMPARE(launchedStartup.at(3), QStringList({QStringLiteral("my-hook"), QStringLiteral("--reload")}));

        // A lock with no reload runs nothing.
        comp.setSessionLocked(true);
        comp.setSessionLocked(false);
        QTest::qWait(SessionManager::PendingReloadCommandsDelay + std::chrono::milliseconds(200));
        QCOMPARE(launchedStartup.size(), 4);

        // A reload just after the unlock, as for a changed config file, replaces the run that waits.
        comp.setSessionLocked(true);
        startupMgr.runReloadCommands();
        comp.setSessionLocked(false);
        startupMgr.runReloadCommands();
        QCOMPARE(launchedStartup.size(), 5);
        QTest::qWait(SessionManager::PendingReloadCommandsDelay + std::chrono::milliseconds(200));
        QCOMPARE(launchedStartup.size(), 5);

        // Structured config validation & schema via ConfigIpcTarget (parity with reload aliases & payload rules).
        ConfigIpcTarget configTarget(&cfg4, &comp, nullptr, &startupMgr, nullptr);
        const QVariantMap valRes = configTarget.validate(cfgPath4);
        QCOMPARE(valRes.value(QStringLiteral("valid")).toBool(), false); // WAYLAND_DISPLAY & LD_PRELOAD are reserved
        QVERIFY(valRes.value(QStringLiteral("errors")).toList().size() >= 2);

        const QVariantMap dirVal = configTarget.validate(dir.path());
        QCOMPARE(dirVal.value(QStringLiteral("valid")).toBool(), false);

        const QVariantMap cleanVal = PhosphorConfigManager::validateJsonBytes(
            R"json({
                "binds": [{"combo": "Super+T", "action": "", "command": ["afterglow"]}],
                "gestures": {"swipe3Horizontal": "overview", "topLeft": "lock"},
                "unknownKey": 1
            })json",
            QStringLiteral("mem"));
        QCOMPARE(cleanVal.value(QStringLiteral("valid")).toBool(), true);
        QCOMPARE(cleanVal.value(QStringLiteral("warnings")).toList().size(), 1);

        const QVariantMap badParityVal = PhosphorConfigManager::validateJsonBytes(
            R"json({
                "binds": [{"combo": "Super+T"}],
                "gestures": {"hotCorners": "bad", "swipeDistancePx": "oops"},
                "startup": {"env": {"LD_AUDIT": "bad"}, "xdgAutostart": "yes"},
                "privacy": {"blockOutFromScreencast": [123]},
                "render": {"directScanout": "nope", "primaryGpu": 42}
            })json",
            QStringLiteral("mem-bad"));
        QCOMPARE(badParityVal.value(QStringLiteral("valid")).toBool(), false);
        QVERIFY(badParityVal.value(QStringLiteral("errors")).toList().size() >= 7);

        const QVariantMap schema = configTarget.schema();
        QVERIFY(schema.value(QStringLiteral("properties")).toMap().contains(QStringLiteral("gestures")));
        QVERIFY(schema.value(QStringLiteral("properties")).toMap().contains(QStringLiteral("startup")));
        QVERIFY(schema.value(QStringLiteral("properties")).toMap().contains(QStringLiteral("privacy")));
        QVERIFY(schema.value(QStringLiteral("properties")).toMap().contains(QStringLiteral("render")));

        const QVariantMap diag = configTarget.diagnostics();
        QCOMPARE(diag.value(QStringLiteral("directScanout")).toBool(), false);
        QCOMPARE(diag.value(QStringLiteral("configWatchReload")).toBool(), false);

        startupMgr.stop();
        mgr.stop();
    }

    void tier2dDisplaysProfilesAndWindowBehaviorConfig()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        OutputSpec s1{};
        s1.name = "DP-1";
        s1.make = "Phosphor";
        s1.model = "Studio27";
        s1.serial = "SN-2D-1";
        s1.width = 2560;
        s1.height = 1440;
        s1.refreshMilliHz = 144000;
        s1.scale = 1.0;
        s1.x = 0;
        s1.y = 0;

        OutputSpec s2{};
        s2.name = "HDMI-A-1";
        s2.make = "Generic";
        s2.model = "Travel15";
        s2.serial = "SN-2D-2";
        s2.width = 1920;
        s2.height = 1080;
        s2.refreshMilliHz = 60000;
        s2.scale = 1.0;
        s2.x = 0;
        s2.y = 0;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{s1, s2}), "phosphor-p11-tier2d"));
        QCOMPARE(comp.outputs().size(), std::size_t{2});
        const OutputId out1 = comp.outputByName("DP-1");
        const OutputId out2 = comp.outputByName("HDMI-A-1");
        QVERIFY(out1.isValid() && out2.isValid());

        const QString cfgPath = dir.filePath(QStringLiteral("tier2d-config.json"));
        QVERIFY(writeTextFile(cfgPath, R"json({
            "display": {
                "vrr": "on-demand",
                "allowTearing": true,
                "newOutputFallback": {
                    "placement": "below",
                    "scale": 1.25,
                    "vrr": "fullscreen",
                    "hdr": false
                }
            },
            "activeDisplayProfile": "DeskDock",
            "displayProfiles": [
                {
                    "name": "DeskDock",
                    "outputs": [
                        {
                            "name": "DP-1",
                            "serial": "SN-2D-1",
                            "make": "Phosphor",
                            "model": "Studio27",
                            "primary": true,
                            "vrr": "on",
                            "directScanout": false,
                            "colorSpace": "display-p3",
                            "bitDepth": 10,
                            "iccProfile": "/tmp/studio27.icc",
                            "hdrMinLuminance": 0.05,
                            "hdrMaxLuminance": 1000.0,
                            "nightLight": false,
                            "customModes": [{"width": 1920, "height": 1200, "refreshMilliHz": 75000}]
                        }
                    ]
                }
            ],
            "decorations": {
                "leftButtons": ["pin"],
                "rightButtons": ["shade", "maximize", "close"],
                "decorationTheme": "obsidian-svg",
                "themeFollowsPalette": false,
                "themeSearchPaths": ["/tmp/custom-decorations"]
            },
            "windows": {
                "titlebarDoubleClick": "maximize",
                "titlebarMiddleClick": "minimize",
                "titlebarWheelUp": "shade",
                "titlebarWheelDown": "lower",
                "floatingPlacement": "smart",
                "resizeBorderPx": 14,
                "snapResistancePx": 20,
                "inactiveDimStrength": 0.30,
                "inactiveDimDurationMs": 220
            }
        })json"));

        // XWayland hears of the whole configuration once, after both outputs took their entries.
        int outputReports = 0;
        XwaylandHooks hooks{};
        hooks.userData = &outputReports;
        hooks.onOutputsChanged = [](void* d) {
            ++*static_cast<int*>(d);
        };
        comp.setXwaylandHooks(hooks);
        auto clearHooks = qScopeGuard([&]() {
            comp.setXwaylandHooks(XwaylandHooks{});
        });

        PhosphorConfigManager cfg(cfgPath);
        QVERIFY(cfg.reload());
        cfg.applyTo(comp);
        QCOMPARE(outputReports, 1);

        // A hotplugged output takes its configuration from the host's answer to the placement
        // notice (the outputAdded handler of main.cpp). XWayland hears of it once, configured.
        struct HotplugAnswer
        {
            Compositor* comp = nullptr;
            const PhosphorConfigManager* cfg = nullptr;
        } answer{&comp, &cfg};
        comp.setPlacementObserver(PlacementObserver{
            .userData = &answer,
            .onOutputAdded =
                [](void* d, OutputId id, const OutputHot&, const OutputCold&) {
                    const auto* const self = static_cast<HotplugAnswer*>(d);
                    (void)self->cfg->applyOutputConfig(*self->comp, id);
                },
        });
        OutputSpec s3{};
        s3.name = "DP-3";
        s3.width = 1920;
        s3.height = 1080;
        s3.scale = 1.0;
        s3.x = 6000;
        s3.y = 0;
        s3.hasExplicitPosition = true;
        outputReports = 0;
        const OutputId out3 = comp.addOutput(s3);
        comp.setPlacementObserver(PlacementObserver{});
        QVERIFY(out3.isValid());
        QVERIFY(std::abs(comp.outputs().hot(out3)->fractionalScale - 1.25) < 1e-3);
        QCOMPARE(outputReports, 1);
        QVERIFY(comp.removeOutput(out3));
        QCOMPARE(outputReports, 2);

        QCOMPARE(comp.vrrMode(), VrrMode::OnDemand);
        QCOMPARE(comp.primaryOutput(), out1);
        const OutputHot* oh1 = comp.outputs().hot(out1);
        const OutputCold* oc1 = comp.outputs().cold(out1);
        QVERIFY(oh1 && oc1);
        QVERIFY(oh1->vrrOverride.has_value() && *oh1->vrrOverride == VrrMode::On);
        QVERIFY(oh1->directScanoutOverride.has_value() && *oh1->directScanoutOverride == false);
        QCOMPARE(oh1->nightLightEnabled, false);
        bool foundCustomMode = false;
        for (const OutputModeInfo& m : oc1->modes) {
            if (m.width == 1920 && m.height == 1200 && m.refreshMilliHz == 75000) {
                foundCustomMode = true;
            }
        }
        QVERIFY(foundCustomMode);

        // Unknown 2nd output received newOutputFallback ("below" DP-1, scale 1.25, VRR fullscreen).
        const OutputHot* oh2 = comp.outputs().hot(out2);
        QVERIFY(oh2 != nullptr);
        QVERIFY(std::abs(oh2->fractionalScale - 1.25) < 1e-3);
        QVERIFY(oh2->vrrOverride.has_value() && *oh2->vrrOverride == VrrMode::Fullscreen);
        const std::int32_t initialOut2Y = oh2->logicalGeometry.y;
        QCOMPARE(initialOut2Y, oh1->logicalGeometry.y + oh1->logicalGeometry.height);

        // Reloading config must NOT leapfrog already-placed unmatched outputs.
        cfg.applyTo(comp);
        QCOMPARE(comp.outputs().hot(out2)->logicalGeometry.y, initialOut2Y);

        // toVariantMap() exposes displayProfiles, display.newOutputFallback, and decorations.themeSearchPaths.
        const QVariantMap vm = cfg.toVariantMap();
        QCOMPARE(vm.value(QStringLiteral("displayProfiles")).toList().size(), 1);
        QVERIFY(vm.value(QStringLiteral("display")).toMap().contains(QStringLiteral("newOutputFallback")));
        QCOMPARE(vm.value(QStringLiteral("decorations"))
                     .toMap()
                     .value(QStringLiteral("themeSearchPaths"))
                     .toStringList()
                     .size(),
                 1);

        // Decorations & windows behavior applied to compositor.
        QCOMPARE(comp.decorationStyle().leftButtonCount, std::uint8_t{1});
        QCOMPARE(comp.decorationStyle().leftButtons[0], SsdButton::Pin);
        QCOMPARE(comp.decorationStyle().rightButtonCount, std::uint8_t{3});
        QCOMPARE(comp.decorationStyle().rightButtons[0], SsdButton::Shade);
        QCOMPARE(QString::fromStdString(comp.decorationStyle().decorationTheme), QStringLiteral("obsidian-svg"));
        QCOMPARE(comp.decorationStyle().themeFollowsPalette, false);
        QCOMPARE(comp.windowBehaviorConfig().titlebarDoubleClick, TitlebarAction::Maximize);
        QCOMPARE(comp.windowBehaviorConfig().titlebarMiddleClick, TitlebarAction::Minimize);
        QCOMPARE(comp.windowBehaviorConfig().titlebarWheelUp, TitlebarAction::Shade);
        QCOMPARE(comp.windowBehaviorConfig().titlebarWheelDown, TitlebarAction::Lower);
        QCOMPARE(comp.windowBehaviorConfig().floatingPlacement, FloatingPlacementPolicy::Smart);
        QCOMPARE(comp.windowBehaviorConfig().resizeBorderPx, 14);
        QCOMPARE(comp.windowBehaviorConfig().snapResistancePx, 20);
        QVERIFY(std::abs(comp.windowBehaviorConfig().inactiveDimStrength - 0.30f) < 1e-3f);
        QCOMPARE(comp.windowBehaviorConfig().inactiveDimDurationMs, std::uint32_t{220});

        // OutputsIpcTarget live verbs: setPrimary, setMirror (valid + cycle/self rejection), VRR, directScanout, color,
        // custom mode.
        OutputsIpcTarget outTarget(&comp, nullptr, nullptr);
        QVERIFY(outTarget.setPrimary(QStringLiteral("HDMI-A-1")));
        QCOMPARE(comp.primaryOutput(), out2);
        QVERIFY(!outTarget.setMirror(QStringLiteral("DP-1"), QStringLiteral("DP-1")));
        QVERIFY(outTarget.setMirror(QStringLiteral("HDMI-A-1"), QStringLiteral("DP-1")));
        QCOMPARE(comp.outputs().hot(out2)->mirrorOf, out1);
        // Moving mirror source propagates position to mirroring output.
        QVERIFY(comp.setOutputPosition(out1, 120, 40));
        QCOMPARE(comp.outputs().hot(out2)->logicalGeometry.x, 120);
        QCOMPARE(comp.outputs().hot(out2)->logicalGeometry.y, 40);
        QVERIFY(!outTarget.setMirror(QStringLiteral("DP-1"), QStringLiteral("HDMI-A-1"))); // cycle rejected
        QVERIFY(outTarget.setMirror(QStringLiteral("HDMI-A-1"), QString())); // clear mirror
        QVERIFY(!comp.outputs().hot(out2)->mirrorOf.isValid());

        // An HDR minimum above the maximum is rejected by IPC.
        QVERIFY(!outTarget.setColorManagement(QStringLiteral("HDMI-A-1"), 50.0, 10.0, true));

        QVERIFY(outTarget.setOutputVrr(QStringLiteral("DP-1"), QStringLiteral("inherit")));
        QVERIFY(!comp.outputs().hot(out1)->vrrOverride.has_value());
        QVERIFY(outTarget.setOutputDirectScanout(QStringLiteral("DP-1"), QStringLiteral("on")));
        QVERIFY(comp.outputs().hot(out1)->directScanoutOverride.has_value()
                && *comp.outputs().hot(out1)->directScanoutOverride);
        QVERIFY(outTarget.setColorManagement(QStringLiteral("HDMI-A-1"), 0.1, 600.0, false));
        QVERIFY(outTarget.addCustomMode(QStringLiteral("HDMI-A-1"), 1600, 900, 72000));

        const QVariantList listed = outTarget.list();
        QCOMPARE(listed.size(), 2);
        bool sawHdmi = false;
        for (const QVariant& v : listed) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("name")).toString() == QLatin1String("HDMI-A-1")) {
                sawHdmi = true;
                QCOMPARE(m.value(QStringLiteral("primary")).toBool(), true);
                // Phosphor applies no ICC profile, color space or bit depth, so it reports none.
                QVERIFY(!m.contains(QStringLiteral("iccProfile")));
                QVERIFY(!m.contains(QStringLiteral("colorSpace")));
                QVERIFY(!m.contains(QStringLiteral("bitDepth")));
                QCOMPARE(m.value(QStringLiteral("nightLight")).toBool(), false);
            }
        }
        QVERIFY(sawHdmi);

        // Structured validation and schema parity for Tier 2D sections.
        const QVariantMap valRes = cfg.validateFile(cfgPath);
        QCOMPARE(valRes.value(QStringLiteral("valid")).toBool(), true);
        // Phosphor applies no color space, bit depth or ICC profile, so it does not know these keys.
        QStringList unknown;
        for (const QVariant& warning : valRes.value(QStringLiteral("warnings")).toList()) {
            unknown.append(warning.toMap().value(QStringLiteral("path")).toString().section(u'.', -1));
        }
        QCOMPARE(unknown,
                 (QStringList{QStringLiteral("bitDepth"), QStringLiteral("colorSpace"), QStringLiteral("iccProfile")}));
        const QVariantMap schemaProps =
            PhosphorConfigManager::configSchema().value(QStringLiteral("properties")).toMap();
        QVERIFY(schemaProps.contains(QStringLiteral("windows")));
        QVERIFY(schemaProps.contains(QStringLiteral("displayProfiles")));
        QVERIFY(schemaProps.contains(QStringLiteral("activeDisplayProfile")));
        QVERIFY(schemaProps.contains(QStringLiteral("appearance")));

        comp.shutdown();
    }

    void testWorkspace119GapClosureFeatures()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(R"json({
                "appearance": {
                    "fixedWidthFont": "Fira Code",
                    "fixedWidthFontSize": 12,
                    "subpixelRendering": "BGR",
                    "fontHinting": "Medium",
                    "iconTheme": "Papirus-Dark",
                    "portalColorScheme": "Dark"
                },
                "binds": [
                    {
                        "combo": "Super+Alt+P",
                        "action": "plugin:demo-plug:toggle-panel left"
                    }
                ],
                "gestures": {
                    "hotCornerDelayMs": 0,
                    "hotCornerBarrierPx": 8,
                    "screenEdges": {
                        "top": "overview",
                        "bottom": "lock",
                        "left": "workspace-prev",
                        "right": "workspace-next"
                    }
                },
                "render": {
                    "vfrIdle": true
                },
                "outputs": [
                    {"name": "DP-1", "vfrIdle": false, "nightLight": false},
                    {"name": "DP-2", "vfrIdle": true, "nightLight": true}
                ]
            })json");
            f.close();
        }

        PhosphorConfigManager cfg(cfgPath);
        QVERIFY(cfg.reload());
        const QVariantMap valRes = cfg.validateFile(cfgPath);
        QCOMPARE(valRes.value(QStringLiteral("valid")).toBool(), true);
        QCOMPARE(valRes.value(QStringLiteral("warnings")).toList().size(), 0);

        // Verify invalid appearance / screenEdges diagnostics are caught.
        const QVariantMap badRes = PhosphorConfigManager::validateJsonBytes(
            R"json({"appearance":{"fixedWidthFontSize":99,"subpixelRendering":"invalid","fontHinting":"bogus","portalColorScheme":"neon"},"gestures":{"screenEdges":{"top":"bogus"}}})json",
            QStringLiteral("mem"));
        QCOMPARE(badRes.value(QStringLiteral("valid")).toBool(), false);
        QVERIFY(badRes.value(QStringLiteral("errors")).toList().size() >= 5);
        // An empty font is the bundled one. An icon theme needs a name.
        const auto isValid = [](const QByteArray& json) {
            return PhosphorConfigManager::validateJsonBytes(json, QStringLiteral("mem"))
                .value(QStringLiteral("valid"))
                .toBool();
        };
        QVERIFY(isValid(R"json({"appearance":{"fixedWidthFont":""}})json"));
        QVERIFY(!isValid(R"json({"appearance":{"iconTheme":""}})json"));
        // A file from before still loads: the interface font now comes from the shell.
        QVERIFY(isValid(R"json({"appearance":{"interfaceFont":"Noto Sans","interfaceFontSize":11}})json"));

        std::vector<OutputSpec> specs;
        OutputSpec s1;
        s1.name = "DP-1";
        s1.width = 1920;
        s1.height = 1080;
        s1.x = 0;
        s1.y = 0;
        specs.push_back(s1);
        OutputSpec s2;
        s2.name = "DP-2";
        s2.width = 1920;
        s2.height = 1080;
        s2.x = 1920;
        s2.y = 0;
        specs.push_back(s2);

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p11-ws119-gaps"));
        SessionManager session(&comp);
        cfg.applyTo(comp, nullptr, &session);

        // 1. Appearance config applied + exported to child environment.
        QCOMPARE(QString::fromStdString(comp.appearanceConfig().fixedWidthFont), QStringLiteral("Fira Code"));
        QCOMPARE(comp.appearanceConfig().fixedWidthFontSize, 12);
        QCOMPARE(comp.appearanceConfig().subpixelRendering, SubpixelRendering::Bgr);
        QCOMPARE(comp.appearanceConfig().fontHinting, FontHinting::Medium);
        QCOMPARE(QString::fromStdString(comp.appearanceConfig().iconTheme), QStringLiteral("Papirus-Dark"));
        QCOMPARE(comp.appearanceConfig().portalColorScheme, PortalColorScheme::Dark);

        const QProcessEnvironment env = session.childProcessEnvironment();
        QCOMPARE(env.value(QStringLiteral("PHOSPHOR_FIXED_FONT")), QStringLiteral("Fira Code"));
        QCOMPARE(env.value(QStringLiteral("PHOSPHOR_ICON_THEME")), QStringLiteral("Papirus-Dark"));
        QCOMPARE(env.value(QStringLiteral("PHOSPHOR_COLOR_SCHEME")), QStringLiteral("dark"));

        // Other programs do not have the bundled font, so they get no name. The size stays.
        AppearanceConfig bundled = comp.appearanceConfig();
        bundled.fixedWidthFont.clear();
        comp.setAppearanceConfig(bundled);
        const QProcessEnvironment bundledEnv = session.childProcessEnvironment();
        QVERIFY(!bundledEnv.contains(QStringLiteral("PHOSPHOR_FIXED_FONT")));
        QCOMPARE(bundledEnv.value(QStringLiteral("PHOSPHOR_FIXED_FONT_SIZE")), QStringLiteral("12"));

        // 2. Per-output VFR override + OutputsIpcTarget::setOutputVfr.
        const OutputId o1 = comp.outputByName("DP-1");
        const OutputId o2 = comp.outputByName("DP-2");
        QVERIFY(o1.isValid() && o2.isValid());
        // DP-1 has vfrIdle: false -> idle VFR must be disallowed while DP-1 is enabled.
        QVERIFY(!comp.isIdleVfrAllowed());
        OutputsIpcTarget outIpc(&comp, nullptr, nullptr);
        QVERIFY(outIpc.setOutputVfr(QStringLiteral("DP-1"), QStringLiteral("inherit")));
        QVERIFY(comp.isIdleVfrAllowed());
        QVERIFY(outIpc.setOutputVfr(QStringLiteral("DP-2"), QStringLiteral("off")));
        QVERIFY(!comp.isIdleVfrAllowed());
        QVERIFY(outIpc.setOutputVfr(QStringLiteral("DP-2"), QStringLiteral("on")));
        QVERIFY(comp.isIdleVfrAllowed());

        // 3. Per-output nightLight gating gamma LUT updates and generation.
        std::vector<std::uint16_t> lutR(256, 65535);
        std::vector<std::uint16_t> lutG(256, 40000);
        std::vector<std::uint16_t> lutB(256, 20000);
        QVERIFY(!comp.outputs().hot(o1)->nightLightEnabled);
        QVERIFY(comp.setOutputGammaLut(o1, lutR, lutG, lutB));
        // Stored for later restore even while disabled.
        QCOMPARE(comp.outputs().cold(o1)->gammaRed.size(), std::size_t{256});
        const std::uint64_t genBeforeEnable = comp.outputs().hot(o1)->gammaGeneration;
        QVERIFY(comp.setOutputColorManagement(o1, 0.0f, 0.0f, /*nightLightEnabled=*/true));
        QVERIFY(comp.outputs().hot(o1)->nightLightEnabled);
        QVERIFY(comp.outputs().hot(o1)->gammaGeneration > genBeforeEnable);

        // 4. Screen-edge triggers: outer top edge fires overview; shared interior edge (x=1918 on DP-1) does NOT.
        QVERIFY(!comp.isWorkspaceOverview());
        comp.injectPointerMotionAbsolute(100, 960.0, 2.0); // Outer top edge (not corner)
        QVERIFY(comp.isWorkspaceOverview());
        // Move away then test shared interior right edge of DP-1 (adjacent to DP-2 at x=1920): must not switch ws.
        comp.setWorkspaceOverview(false);
        comp.injectPointerMotionAbsolute(101, 500.0, 500.0);
        const WorkspaceId wsBefore = comp.activeWorkspace();
        comp.injectPointerMotionAbsolute(102, 1918.0, 500.0);
        QCOMPARE(comp.activeWorkspace(), wsBefore);

        // 5. plugin:<id>:<action> bind loaded through config reload -> InputManager -> executeBindAction.
        QCOMPARE(cfg.data().binds.size(), std::size_t{1});
        QCOMPARE(QString::fromStdString(cfg.data().binds.front().action),
                 QStringLiteral("plugin:demo-plug:toggle-panel left"));
        QVERIFY(isValidCompositorAction("plugin:demo-plug:toggle-panel left"));
        QVERIFY(!isValidCompositorAction("plugin::missing"));
        QVERIFY(!isValidCompositorAction("plugin:onlyone"));

        QString invokedPlugin;
        QString invokedAction;
        QString invokedArg;
        comp.setPluginActionInvoker([&](std::string_view pid, std::string_view act, std::string_view arg) -> bool {
            invokedPlugin = QString::fromUtf8(pid.data(), static_cast<qsizetype>(pid.size()));
            invokedAction = QString::fromUtf8(act.data(), static_cast<qsizetype>(act.size()));
            invokedArg = QString::fromUtf8(arg.data(), static_cast<qsizetype>(arg.size()));
            return true;
        });
        bool foundPluginBind = false;
        for (const Keybind& kb : comp.input().binds()) {
            if (kb.action == "plugin:demo-plug:toggle-panel left") {
                foundPluginBind = true;
                break;
            }
        }
        QVERIFY(foundPluginBind);
        // Fire through real keyboard injection (Super+Alt+P -> InputManager -> executeBindAction).
        comp.injectKey(200, 125 /*KEY_LEFTMETA*/, true);
        comp.injectKey(201, 56 /*KEY_LEFTALT*/, true);
        comp.injectKey(202, 25 /*KEY_P*/, true);
        comp.injectKey(203, 25 /*KEY_P*/, false);
        comp.injectKey(204, 56 /*KEY_LEFTALT*/, false);
        comp.injectKey(205, 125 /*KEY_LEFTMETA*/, false);
        QCOMPARE(invokedPlugin, QStringLiteral("demo-plug"));
        QCOMPARE(invokedAction, QStringLiteral("toggle-panel"));
        QCOMPARE(invokedArg, QStringLiteral("left"));

        comp.shutdown();
    }

    void sessionDefaultsQtPlatformThemeAndPreservesOverride()
    {
        // 1. When QT_QPA_PLATFORMTHEME is unset, SessionManager defaults it to xdgdesktopportal,
        //    exports it to D-Bus/systemd activation env, and unsets it cleanly on stop().
        {
            ScopedEnvVar unsetTheme("QT_QPA_PLATFORMTHEME", QByteArray{}, /*unset=*/true);
            QList<QStringList> helperCalls;
            QString exportedThemeValue;
            SessionManagerOptions opts;
            opts.waylandDisplay = QStringLiteral("wayland-p11-theme");
            opts.exportEnvironment = true;
            opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment& env,
                                       const QString&) -> bool {
                if (args.contains(QStringLiteral("dbus-update-activation-environment"))) {
                    exportedThemeValue = env.value(QStringLiteral("QT_QPA_PLATFORMTHEME"));
                }
                helperCalls.append(args);
                return true;
            };
            SessionManager mgr(nullptr, std::move(opts));
            const QProcessEnvironment childEnv = mgr.childProcessEnvironment();
            QCOMPARE(childEnv.value(QStringLiteral("QT_QPA_PLATFORMTHEME")), QStringLiteral("xdgdesktopportal"));

            QVERIFY(mgr.start());
            QCOMPARE(exportedThemeValue, QStringLiteral("xdgdesktopportal"));
            bool exportedTheme = false;
            for (const QStringList& call : helperCalls) {
                if (call.contains(QStringLiteral("dbus-update-activation-environment"))
                    && call.contains(QStringLiteral("QT_QPA_PLATFORMTHEME"))) {
                    exportedTheme = true;
                }
            }
            QVERIFY(exportedTheme);

            helperCalls.clear();
            mgr.stop();
            bool unsetThemeCalled = false;
            for (const QStringList& call : helperCalls) {
                if (call.contains(QStringLiteral("unset-environment"))
                    && call.contains(QStringLiteral("QT_QPA_PLATFORMTHEME"))) {
                    unsetThemeCalled = true;
                }
            }
            QVERIFY(unsetThemeCalled);
        }

        // 2. When the user already set QT_QPA_PLATFORMTHEME in the host environment, preserve it
        //    and do not unset it on stop().
        {
            ScopedEnvVar presetTheme("QT_QPA_PLATFORMTHEME", QByteArrayLiteral("kde"));
            QList<QStringList> helperCalls;
            SessionManagerOptions opts;
            opts.waylandDisplay = QStringLiteral("wayland-p11-theme-override");
            opts.exportEnvironment = true;
            opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
                helperCalls.append(args);
                return true;
            };
            SessionManager mgr(nullptr, std::move(opts));
            QCOMPARE(mgr.childProcessEnvironment().value(QStringLiteral("QT_QPA_PLATFORMTHEME")),
                     QStringLiteral("kde"));

            QVERIFY(mgr.start());
            helperCalls.clear();
            mgr.stop();
            bool sawUnset = false;
            for (const QStringList& call : helperCalls) {
                if (call.contains(QStringLiteral("unset-environment"))) {
                    sawUnset = true;
                    QVERIFY(!call.contains(QStringLiteral("QT_QPA_PLATFORMTHEME")));
                }
            }
            QVERIFY(sawUnset);
        }

        // 3. Config startup.environment override takes precedence, and removing it on live reload
        //    restores the Phosphor-injected default and unsets QT_QPA_PLATFORMTHEME on stop().
        {
            ScopedEnvVar unsetTheme("QT_QPA_PLATFORMTHEME", QByteArray{}, /*unset=*/true);
            QList<QStringList> helperCalls;
            SessionManagerOptions opts;
            opts.waylandDisplay = QStringLiteral("wayland-p11-theme-reload");
            opts.exportEnvironment = true;
            opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
                helperCalls.append(args);
                return true;
            };
            SessionManager mgr(nullptr, std::move(opts));
            mgr.setExtraEnvironment({{QStringLiteral("QT_QPA_PLATFORMTHEME"), QStringLiteral("gtk3")}});
            QCOMPARE(mgr.childProcessEnvironment().value(QStringLiteral("QT_QPA_PLATFORMTHEME")),
                     QStringLiteral("gtk3"));
            QVERIFY(mgr.start());

            // Live reload removes the user override; Phosphor re-exports xdgdesktopportal and must unset it on stop().
            mgr.setExtraEnvironment({});
            QCOMPARE(mgr.childProcessEnvironment().value(QStringLiteral("QT_QPA_PLATFORMTHEME")),
                     QStringLiteral("xdgdesktopportal"));

            helperCalls.clear();
            mgr.stop();
            bool sawUnsetTheme = false;
            for (const QStringList& call : helperCalls) {
                if (call.contains(QStringLiteral("unset-environment"))
                    && call.contains(QStringLiteral("QT_QPA_PLATFORMTHEME"))) {
                    sawUnsetTheme = true;
                }
            }
            QVERIFY(sawUnsetTheme);
        }
    }

    // The default font has no name for other programs. A name from before goes away: from the
    // environment that Phosphor inherited, and from the activation environment.
    void clearedFontLeavesNoNameInTheEnvironment()
    {
        ScopedEnvVar inheritedFixed("PHOSPHOR_FIXED_FONT", QByteArrayLiteral("Old Mono"));
        Compositor comp;
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 800;
        spec.height = 600;
        spec.scale = 1.0;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        QList<QStringList> helperCalls;
        SessionManagerOptions opts;
        opts.waylandDisplay = QStringLiteral("wayland-p11-fonts");
        opts.exportEnvironment = true;
        opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
            helperCalls.append(args);
            return true;
        };
        SessionManager mgr(&comp, std::move(opts));
        QVERIFY(!mgr.childProcessEnvironment().contains(QStringLiteral("PHOSPHOR_FIXED_FONT")));

        AppearanceConfig named = comp.appearanceConfig();
        named.fixedWidthFont = "Fira Code";
        comp.setAppearanceConfig(named);
        QVERIFY(mgr.start());
        // Without a placement socket, the one of a session that crashed goes away before the export.
        QVERIFY(helperCalls.size() >= 2);
        QVERIFY(helperCalls.first().contains(QStringLiteral("unset-environment")));
        QVERIFY(helperCalls.first().contains(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET")));
        QVERIFY(!helperCalls.at(1).contains(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET")));

        AppearanceConfig cleared = named;
        cleared.fixedWidthFont.clear();
        comp.setAppearanceConfig(cleared);
        helperCalls.clear();
        mgr.syncAppearanceEnvironment();
        // The unset comes before the export.
        QVERIFY(helperCalls.size() >= 2);
        QVERIFY(helperCalls.first().contains(QStringLiteral("unset-environment")));
        QVERIFY(helperCalls.first().contains(QStringLiteral("PHOSPHOR_FIXED_FONT")));
        QVERIFY(helperCalls.at(1).contains(QStringLiteral("dbus-update-activation-environment")));
        QVERIFY(!helperCalls.at(1).contains(QStringLiteral("PHOSPHOR_FIXED_FONT")));

        // A cursor change in the same apply exports first. The name goes away with that export.
        comp.setAppearanceConfig(named);
        mgr.syncAppearanceEnvironment();
        comp.setAppearanceConfig(cleared);
        helperCalls.clear();
        mgr.setCursorEnvironment(QStringLiteral("Adwaita"), 48);
        mgr.syncAppearanceEnvironment();
        QVERIFY(helperCalls.first().contains(QStringLiteral("unset-environment")));
        QVERIFY(helperCalls.first().contains(QStringLiteral("PHOSPHOR_FIXED_FONT")));

        // Nothing to unset the next time.
        helperCalls.clear();
        mgr.syncAppearanceEnvironment();
        QVERIFY(!helperCalls.isEmpty());
        QVERIFY(!helperCalls.first().contains(QStringLiteral("unset-environment")));
        mgr.stop();
    }

    // A stop drops the helpers that wait. The names that they had still to unset go away with the others.
    void stopKeepsTheUnsetsThatWait()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString log = dir.filePath(QStringLiteral("log"));
        for (const char* const name : {"systemctl", "dbus-update-activation-environment"}) {
            QFile script(dir.filePath(QLatin1String(name)));
            QVERIFY(script.open(QIODevice::WriteOnly));
            script.write("#!/bin/sh\n/bin/sleep 0.1\necho \"$*\" >> '" + log.toUtf8() + "'\n");
            script.close();
            QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        }
        ScopedEnvVar path("PATH", QFile::encodeName(dir.path()) + ":/usr/bin:/bin");
        Compositor comp;
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 800;
        spec.height = 600;
        spec.scale = 1.0;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        SessionManagerOptions opts;
        opts.waylandDisplay = QStringLiteral("wayland-p11-stop");
        opts.exportEnvironment = true;
        opts.enableAutostart = false;
        SessionManager mgr(&comp, std::move(opts));
        mgr.setExtraEnvironment({{QStringLiteral("P11_REMOVED"), QStringLiteral("1")}});
        QVERIFY(mgr.start());
        mgr.setExtraEnvironment({});
        mgr.stop();
        const auto unsetLine = [&log]() {
            QFile file(log);
            const QList<QByteArray> all =
                file.open(QIODevice::ReadOnly) ? file.readAll().split('\n') : QList<QByteArray>{};
            for (const QByteArray& line : all) {
                if (line.contains("unset-environment") && line.contains("WAYLAND_DISPLAY")) {
                    return line;
                }
            }
            return QByteArray{};
        };
        QTRY_VERIFY_WITH_TIMEOUT(!unsetLine().isEmpty(), 10000);
        QVERIFY(unsetLine().contains("P11_REMOVED"));
    }

    // The family that the user selects can appear while Phosphor runs, and the next title has it.
    void titleFontFollowsTheFontDatabase()
    {
        // The registration of the fonts of the design comes first: it changes the database too.
        const QFont before = SsdChromeCache::resolveUiFont(13, SsdChromeCache::UiTextWeight::Body);
        QCOMPARE(before.families().value(0), QStringLiteral("Manrope"));
        // A font that no computer has: a copy with another name of the same length.
        QFile file(QStringLiteral(":/phosphor-design/fonts/manrope/manrope-medium.ttf"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QByteArray data = file.readAll();
        const auto utf16 = [](const char* text) {
            QByteArray out;
            for (; *text; ++text) {
                out.append('\0').append(*text);
            }
            return out;
        };
        data.replace(utf16("Manrope"), utf16("Manropz"));
        data.replace("Manrope", "Manropz");
        const QString late = QStringLiteral("Manropz");
        const auto family = [&late]() {
            return SsdChromeCache::resolveUiFont(13, SsdChromeCache::UiTextWeight::Body, late).families().value(0);
        };
        QCOMPARE(family(), QStringLiteral("Manrope"));
        const int id = QFontDatabase::addApplicationFontFromData(data);
        QVERIFY(id >= 0);
        const QString registered = QFontDatabase::applicationFontFamilies(id).value(0);
        QVERIFY2(registered.startsWith(late), qPrintable(registered));
        QCOMPARE(family(), late);
    }

    // The helper programs run one after the other. An export that still runs with the old name
    // must not set it again after the unset.
    void quickFontChangesKeepTheOrderOfTheHelpers()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString log = dir.filePath(QStringLiteral("log"));
        // Fake helpers: they write their arguments at the start and at the end, and take some time.
        for (const char* const name : {"systemctl", "dbus-update-activation-environment"}) {
            QFile script(dir.filePath(QLatin1String(name)));
            QVERIFY(script.open(QIODevice::WriteOnly));
            script.write("#!/bin/sh\necho \"begin $*\" >> '" + log.toUtf8() + "'\n/bin/sleep 0.1\necho \"end $*\" >> '"
                         + log.toUtf8() + "'\n");
            script.close();
            QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        }
        ScopedEnvVar path("PATH", QFile::encodeName(dir.path()) + ":/usr/bin:/bin");
        Compositor comp;
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 800;
        spec.height = 600;
        spec.scale = 1.0;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        AppearanceConfig named = comp.appearanceConfig();
        named.fixedWidthFont = "Fira Code";
        comp.setAppearanceConfig(named);
        SessionManagerOptions opts;
        opts.waylandDisplay = QStringLiteral("wayland-p11-font-order");
        opts.exportEnvironment = true;
        opts.enableAutostart = false;
        SessionManager mgr(&comp, std::move(opts));
        QVERIFY(mgr.start());

        AppearanceConfig cleared = named;
        cleared.fixedWidthFont.clear();
        comp.setAppearanceConfig(cleared);
        mgr.syncAppearanceEnvironment();
        // A last change, whose value marks the end of the work.
        mgr.setCursorEnvironment(QStringLiteral("Adwaita"), 48);
        mgr.setExtraEnvironment({{QStringLiteral("P11_LAST"), QStringLiteral("1")}});

        const auto lines = [&log]() {
            QFile file(log);
            return file.open(QIODevice::ReadOnly) ? file.readAll().split('\n') : QList<QByteArray>{};
        };
        const auto indexOfLast = [](const QList<QByteArray>& all, const QByteArray& first, const QByteArray& name) {
            for (qsizetype i = all.size() - 1; i >= 0; --i) {
                if (all[i].contains(first) && (all[i] + ' ').contains(' ' + name + ' ')) {
                    return i;
                }
            }
            return qsizetype{-1};
        };
        QTRY_VERIFY_WITH_TIMEOUT(indexOfLast(lines(), "end --user import-environment", "P11_LAST") >= 0, 10000);
        const QList<QByteArray> all = lines();
        const qsizetype unset = indexOfLast(all, "begin --user unset-environment", "PHOSPHOR_FIXED_FONT");
        QVERIFY(unset >= 0);
        QVERIFY(indexOfLast(all, "import-environment", "PHOSPHOR_FIXED_FONT") < unset);
        QVERIFY(indexOfLast(all, "--systemd", "PHOSPHOR_FIXED_FONT") < unset);
        // One helper at a time: each begin has its end before the next one.
        for (qsizetype i = 0; i + 1 < all.size(); i += 2) {
            QVERIFY(all[i].startsWith("begin "));
            QCOMPARE(all[i + 1], "end " + all[i].mid(6));
        }
        mgr.stop();
        // The detached helpers of stop() end before their folder goes away.
        QTRY_VERIFY_WITH_TIMEOUT(indexOfLast(lines(), "end --user unset-environment", "WAYLAND_DISPLAY") >= 0, 10000);
    }

    void testSsdPlacementAndClampingWithTopExclusiveZone()
    {
        Compositor comp;
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 1600;
        spec.height = 900;
        spec.scale = 1.0;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        DecorationStyle style = comp.decorationStyle();
        style.enabled = true;
        style.titleBarHeight = 42;
        style.borderWidth = 2;
        comp.setDecorationStyle(style);
        comp.setDecorationMode(DecorationMode::ServerSide);

        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QVERIFY(client.compositor && client.shm && client.wmBase && client.layerShell && client.decoMgr);

        const OutputId outId = comp.outputs().ids().front();
        QVERIFY(outId.isValid());

        // 1. Map an SSD toplevel BEFORE the top bar arrives (reproduces startup race).
        DecoWindow earlyWin;
        QVERIFY(earlyWin.create(client, comp, 712, 492));
        QCOMPARE(comp.views().ids().size(), std::size_t{1});
        const ViewId earlyVid = comp.views().ids().front();
        QVERIFY(comp.views().hot(earlyVid)->serverDecorations);
        const ExclusiveInsets floatInsets = comp.viewDecorationInsets(earlyVid);
        QCOMPARE(floatInsets.top, 44);
        QVERIFY(comp.viewFrameGeometry(earlyVid).y >= 0);

        // 2. Map a 76 px top bar with exclusiveZone = 76. usableArea becomes (0, 76, 1600, 824).
        wl_surface* barSurf = wl_compositor_create_surface(client.compositor);
        zwlr_layer_surface_v1* barLayer = zwlr_layer_shell_v1_get_layer_surface(
            client.layerShell, barSurf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "top-bar");
        auto cleanupBar = qScopeGuard([&]() {
            if (barLayer) {
                zwlr_layer_surface_v1_destroy(barLayer);
            }
            if (barSurf) {
                wl_surface_destroy(barSurf);
            }
        });
        zwlr_layer_surface_v1_set_size(barLayer, 0, 76);
        zwlr_layer_surface_v1_set_anchor(barLayer,
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                                             | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(barLayer, 76);
        static constexpr zwlr_layer_surface_v1_listener barListener{
            [](void*, zwlr_layer_surface_v1* ls, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                zwlr_layer_surface_v1_ack_configure(ls, serial);
            },
            [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(barLayer, &barListener, nullptr);
        wl_surface_commit(barSurf);
        pumpWayland(client.display, comp, 10);

        ClientShmBuf barBuf;
        QVERIFY(barBuf.create(client.shm, 1600, 76, 0xFF0B1730u));
        wl_surface_attach(barSurf, barBuf.buffer, 0, 0);
        wl_surface_damage_buffer(barSurf, 0, 0, 1600, 76);
        wl_surface_commit(barSurf);
        pumpWayland(client.display, comp, 10);

        const RectI usable = comp.outputs().hot(outId)->usableArea;
        QCOMPARE(usable, (RectI{0, 76, 1600, 824}));

        // Existing SSD window must be pushed below the top bar so its outer frame stays inside usableArea.
        const RectI earlyFrame = comp.viewFrameGeometry(earlyVid);
        QVERIFY2(earlyFrame.y >= usable.y,
                 qPrintable(QStringLiteral("earlyFrame.y=%1 < usable.y=%2").arg(earlyFrame.y).arg(usable.y)));
        QVERIFY(comp.views().hot(earlyVid)->geometry.y >= usable.y + floatInsets.top);
        QVERIFY(earlyFrame.bottom() <= usable.bottom());

        // 3. Newly mapped SSD window with top bar already active lands cleanly below the top bar.
        DecoWindow normalWin;
        QVERIFY(normalWin.create(client, comp, 640, 420));
        QCOMPARE(comp.views().ids().size(), std::size_t{2});
        const ViewId normalVid = comp.views().ids().back();
        const RectI normalFrame = comp.viewFrameGeometry(normalVid);
        QVERIFY(normalFrame.x >= usable.x);
        QVERIFY(normalFrame.y >= usable.y);
        QVERIFY(normalFrame.right() <= usable.right());
        QVERIFY(normalFrame.bottom() <= usable.bottom());

        // 4. Oversized SSD window whose outer frame exceeds usableArea.height is clamped to fit inside usableArea.
        DecoWindow tallWin;
        QVERIFY(tallWin.create(client, comp, 700, 860));
        QCOMPARE(comp.views().ids().size(), std::size_t{3});
        const ViewId tallVid = comp.views().ids().back();
        const RectI tallFrame = comp.viewFrameGeometry(tallVid);
        QCOMPARE(tallFrame.y, usable.y);
        QVERIFY(tallFrame.height <= usable.height);
        QCOMPARE(comp.views().hot(tallVid)->geometry.y, usable.y + floatInsets.top);
        QCOMPARE(comp.views().hot(tallVid)->geometry.height, usable.height - floatInsets.top - floatInsets.bottom);

        // 5. Maximizing an SSD window places its outer frame exactly on usableArea and adapts to work-area growth.
        QVERIFY(comp.setViewMaximized(normalVid, true));
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.views().hot(normalVid)->geometry.y, usable.y + style.resolvedTitleBarHeight());
        QCOMPARE(comp.views().hot(normalVid)->geometry.height, usable.height - style.resolvedTitleBarHeight());
        QCOMPARE(comp.viewFrameGeometry(normalVid), usable);

        // Grow exclusive zone from 76 to 96 while maximized -> maximized window re-clamps automatically.
        zwlr_layer_surface_v1_set_exclusive_zone(barLayer, 96);
        wl_surface_commit(barSurf);
        pumpWayland(client.display, comp, 10);
        const RectI grownUsable = comp.outputs().hot(outId)->usableArea;
        QCOMPARE(grownUsable, (RectI{0, 96, 1600, 804}));
        QCOMPARE(comp.viewFrameGeometry(normalVid), grownUsable);
        QCOMPARE(comp.views().hot(normalVid)->geometry.y, grownUsable.y + style.resolvedTitleBarHeight());
        QVERIFY(comp.viewFrameGeometry(earlyVid).y >= grownUsable.y);

        // Unmaximizing restores the window clamped inside the grown usableArea.
        QVERIFY(comp.setViewMaximized(normalVid, false));
        pumpWayland(client.display, comp, 6);
        QVERIFY(comp.viewFrameGeometry(normalVid).y >= grownUsable.y);
        QVERIFY(comp.viewFrameGeometry(normalVid).bottom() <= grownUsable.bottom());

        // 6. Dragging an SSD titlebar upward cannot tuck the titlebar behind the top exclusive zone.
        comp.focusView(earlyVid);
        const ViewHot* earlyVh = comp.views().hot(earlyVid);
        const double titleX = static_cast<double>(earlyVh->geometry.x + 80);
        const double titleY = static_cast<double>(earlyVh->geometry.y - style.resolvedTitleBarHeight() / 2);
        comp.injectPointerMotionAbsolute(200, titleX, titleY);
        comp.injectPointerButton(201, BTN_LEFT, true);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        comp.injectPointerMotionAbsolute(202, titleX, titleY - 300.0);
        comp.injectPointerButton(203, BTN_LEFT, false);
        QVERIFY(comp.viewFrameGeometry(earlyVid).y >= grownUsable.y);
        QVERIFY(comp.views().hot(earlyVid)->geometry.y >= grownUsable.y + floatInsets.top);
    }

    void testSsdDecorationDisableNoBorderFullscreenAndCropClamping()
    {
        Compositor comp;
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 1600;
        spec.height = 900;
        spec.scale = 1.0;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        DecorationStyle style = comp.decorationStyle();
        style.enabled = true;
        style.titleBarHeight = 42;
        style.borderWidth = 2;
        comp.setDecorationStyle(style);
        comp.setDecorationMode(DecorationMode::ServerSide);

        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        const OutputId outId = comp.outputs().ids().front();
        QVERIFY(outId.isValid());

        // Map a 76 px top exclusive zone so usableArea is (0, 76, 1600, 824).
        wl_surface* barSurf = wl_compositor_create_surface(client.compositor);
        zwlr_layer_surface_v1* barLayer = zwlr_layer_shell_v1_get_layer_surface(
            client.layerShell, barSurf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "top-bar");
        auto cleanupBar = qScopeGuard([&]() {
            if (barLayer) {
                zwlr_layer_surface_v1_destroy(barLayer);
            }
            if (barSurf) {
                wl_surface_destroy(barSurf);
            }
        });
        zwlr_layer_surface_v1_set_size(barLayer, 0, 76);
        zwlr_layer_surface_v1_set_anchor(barLayer,
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                                             | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(barLayer, 76);
        static constexpr zwlr_layer_surface_v1_listener barListener{
            [](void*, zwlr_layer_surface_v1* ls, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                zwlr_layer_surface_v1_ack_configure(ls, serial);
            },
            [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(barLayer, &barListener, nullptr);
        wl_surface_commit(barSurf);
        pumpWayland(client.display, comp, 10);

        ClientShmBuf barBuf;
        QVERIFY(barBuf.create(client.shm, 1600, 76, 0xFF0B1730u));
        wl_surface_attach(barSurf, barBuf.buffer, 0, 0);
        wl_surface_damage_buffer(barSurf, 0, 0, 1600, 76);
        wl_surface_commit(barSurf);
        pumpWayland(client.display, comp, 10);

        const RectI usable = comp.outputs().hot(outId)->usableArea;
        QCOMPARE(usable, (RectI{0, 76, 1600, 824}));

        // 1. Maximized SSD view expands to full usableArea when DecorationStyle.enabled becomes false.
        DecoWindow maxWin;
        QVERIFY(maxWin.create(client, comp, 640, 420));
        const ViewId maxVid = comp.views().ids().back();
        QVERIFY(comp.setViewMaximized(maxVid, true));
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.viewFrameGeometry(maxVid), usable);
        QCOMPARE(comp.views().hot(maxVid)->geometry.y, usable.y + style.resolvedTitleBarHeight());

        DecorationStyle disabledStyle = style;
        disabledStyle.enabled = false;
        comp.setDecorationStyle(disabledStyle);
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.views().hot(maxVid)->geometry, usable);
        QCOMPARE(comp.viewFrameGeometry(maxVid), usable);

        comp.setDecorationStyle(style);
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.views().hot(maxVid)->geometry.y, usable.y + style.resolvedTitleBarHeight());
        QCOMPARE(comp.viewFrameGeometry(maxVid), usable);

        // 2. Toggling setViewNoBorder re-clamps maximized and floating SSD views.
        QVERIFY(comp.setViewNoBorder(maxVid, true));
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.views().hot(maxVid)->geometry, usable);
        QCOMPARE(comp.viewFrameGeometry(maxVid), usable);
        QVERIFY(comp.setViewNoBorder(maxVid, false));
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.views().hot(maxVid)->geometry.y, usable.y + style.resolvedTitleBarHeight());
        QCOMPARE(comp.viewFrameGeometry(maxVid), usable);

        DecoWindow floatWin;
        QVERIFY(floatWin.create(client, comp, 500, 320));
        const ViewId floatVid = comp.views().ids().back();
        const ExclusiveInsets floatInsets = comp.viewDecorationInsets(floatVid);
        QCOMPARE(floatInsets.top, 44);
        QVERIFY(comp.setViewNoBorder(floatVid, true));
        QVERIFY(comp.setViewGeometry(floatVid, RectI{100, usable.y, 500, 320}, /*interactive=*/false));
        QCOMPARE(comp.views().hot(floatVid)->geometry.y, usable.y);
        QVERIFY(comp.setViewNoBorder(floatVid, false));
        QVERIFY(comp.viewFrameGeometry(floatVid).y >= usable.y);
        QVERIFY(comp.views().hot(floatVid)->geometry.y >= usable.y + floatInsets.top);

        // 3. Exiting fullscreen clamps floating and maximized views against grown exclusive zone.
        QVERIFY(comp.setViewGeometry(floatVid, RectI{120, usable.y + floatInsets.top, 500, 320}, false));
        QVERIFY(comp.setViewFullscreen(floatVid, true));
        QVERIFY(comp.setViewFullscreen(maxVid, true));
        pumpWayland(client.display, comp, 6);

        zwlr_layer_surface_v1_set_exclusive_zone(barLayer, 120);
        wl_surface_commit(barSurf);
        pumpWayland(client.display, comp, 10);
        const RectI grownUsable = comp.outputs().hot(outId)->usableArea;
        QCOMPARE(grownUsable, (RectI{0, 120, 1600, 780}));

        QVERIFY(comp.setViewFullscreen(floatVid, false));
        QVERIFY(comp.setViewFullscreen(maxVid, false));
        pumpWayland(client.display, comp, 6);
        QVERIFY(comp.viewFrameGeometry(floatVid).y >= grownUsable.y);
        QVERIFY(comp.views().hot(floatVid)->geometry.y >= grownUsable.y + floatInsets.top);
        QCOMPARE(comp.viewFrameGeometry(maxVid), grownUsable);
        QCOMPARE(comp.views().hot(maxVid)->geometry.y, grownUsable.y + style.resolvedTitleBarHeight());

        // 4. Oversized initial map sets croppedLateClient until the client acks the clamp configure.
        DecoWindow cropWin;
        cropWin.surface = wl_compositor_create_surface(client.compositor);
        cropWin.xdgSurf = xdg_wm_base_get_xdg_surface(client.wmBase, cropWin.surface);
        cropWin.autoAckConfigure = true;
        static constexpr xdg_surface_listener cropXdgListener{
            [](void* data, xdg_surface* xs, std::uint32_t serial) {
                auto* self = static_cast<DecoWindow*>(data);
                self->lastConfigureSerial = serial;
                if (self->autoAckConfigure) {
                    xdg_surface_ack_configure(xs, serial);
                }
            },
        };
        xdg_surface_add_listener(cropWin.xdgSurf, &cropXdgListener, &cropWin);
        cropWin.toplevel = xdg_surface_get_toplevel(cropWin.xdgSurf);
        static constexpr xdg_toplevel_listener cropTlListener{
            [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
            [](void*, xdg_toplevel*) { },
            [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_toplevel_add_listener(cropWin.toplevel, &cropTlListener, &cropWin);
        cropWin.decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(client.decoMgr, cropWin.toplevel);
        wl_surface_commit(cropWin.surface);
        pumpWayland(client.display, comp, 10);

        // Stop auto-acking so the post-map clamp configure stays unacked on the next commit.
        cropWin.autoAckConfigure = false;
        const std::int32_t expectedClampedH = grownUsable.height - floatInsets.top - floatInsets.bottom;
        QVERIFY(cropWin.shmBuf.create(client.shm, 600, 860, 0xFF224466u));
        wl_surface_attach(cropWin.surface, cropWin.shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(cropWin.surface, 0, 0, 600, 860);
        wl_surface_commit(cropWin.surface);
        pumpWayland(client.display, comp, 10);

        const ViewId cropVid = comp.views().ids().back();
        QVERIFY(comp.views().hot(cropVid)->croppedLateClient);
        QVERIFY(comp.views().hot(cropVid)->cropExpectedSerial != 0);
        QCOMPARE(comp.views().hot(cropVid)->geometry.height, expectedClampedH);

        // An unacked commit with oversized buffer must not undo the clamp.
        wl_surface_attach(cropWin.surface, cropWin.shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(cropWin.surface, 0, 0, 600, 860);
        wl_surface_commit(cropWin.surface);
        pumpWayland(client.display, comp, 10);
        QVERIFY(comp.views().hot(cropVid)->croppedLateClient);
        QCOMPARE(comp.views().hot(cropVid)->geometry.height, expectedClampedH);

        // Acking the clamp configure and committing the clamped size clears croppedLateClient.
        ClientShmBuf ackBuf;
        QVERIFY(ackBuf.create(client.shm, 600, expectedClampedH, 0xFF335577u));
        xdg_surface_ack_configure(cropWin.xdgSurf, cropWin.lastConfigureSerial);
        wl_surface_attach(cropWin.surface, ackBuf.buffer, 0, 0);
        wl_surface_damage_buffer(cropWin.surface, 0, 0, 600, expectedClampedH);
        wl_surface_commit(cropWin.surface);
        pumpWayland(client.display, comp, 10);
        QVERIFY(!comp.views().hot(cropVid)->croppedLateClient);
        QCOMPARE(comp.views().hot(cropVid)->geometry.height, expectedClampedH);

        // 5. Explicit geometry set before initial map is preserved instead of replaced by placement.
        DecoWindow explicitWin;
        explicitWin.surface = wl_compositor_create_surface(client.compositor);
        explicitWin.xdgSurf = xdg_wm_base_get_xdg_surface(client.wmBase, explicitWin.surface);
        xdg_surface_add_listener(explicitWin.xdgSurf, &cropXdgListener, &explicitWin);
        explicitWin.toplevel = xdg_surface_get_toplevel(explicitWin.xdgSurf);
        xdg_toplevel_add_listener(explicitWin.toplevel, &cropTlListener, &explicitWin);
        explicitWin.decoration =
            zxdg_decoration_manager_v1_get_toplevel_decoration(client.decoMgr, explicitWin.toplevel);
        wl_surface_commit(explicitWin.surface);
        pumpWayland(client.display, comp, 10);
        const ViewId explicitVid = comp.views().ids().back();
        QVERIFY(comp.setViewGeometry(explicitVid, RectI{240, 260, 400, 300}, false));
        QVERIFY(explicitWin.shmBuf.create(client.shm, 400, 300, 0xFF446688u));
        wl_surface_attach(explicitWin.surface, explicitWin.shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(explicitWin.surface, 0, 0, 400, 300);
        wl_surface_commit(explicitWin.surface);
        pumpWayland(client.display, comp, 10);
        QCOMPARE(comp.views().hot(explicitVid)->geometry.x, 240);
        QCOMPARE(comp.views().hot(explicitVid)->geometry.y, 260);

        // 6. Off-screen scrolling columns are skipped by usable-area clamping.
        const WorkspaceId ws = comp.activeWorkspace();
        QVERIFY(comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Scroll));
        DecoWindow scrollWin;
        QVERIFY(scrollWin.create(client, comp, 700, 400));
        const ViewId scrollVid = comp.views().ids().back();
        QVERIFY(comp.setViewGeometry(scrollVid, RectI{1900, 180, 700, 400}, false));
        zwlr_layer_surface_v1_set_exclusive_zone(barLayer, 140);
        wl_surface_commit(barSurf);
        pumpWayland(client.display, comp, 10);
        QCOMPARE(comp.views().hot(scrollVid)->geometry.x, 1900);

        DecorationStyle tallerStyle = style;
        tallerStyle.titleBarHeight = 50;
        comp.setDecorationStyle(tallerStyle);
        pumpWayland(client.display, comp, 6);
        QCOMPARE(comp.views().hot(scrollVid)->geometry.x, 1900);
    }

    void testSsdEdgeClampResizeAndMultiOutputMove()
    {
        Compositor comp;
        OutputSpec spec1;
        spec1.name = "HEADLESS-1";
        spec1.width = 1600;
        spec1.height = 900;
        spec1.x = 0;
        spec1.y = 0;
        spec1.scale = 1.0;

        OutputSpec spec2;
        spec2.name = "HEADLESS-2";
        spec2.width = 1600;
        spec2.height = 900;
        spec2.x = 1600;
        spec2.y = 0;
        spec2.scale = 1.0;

        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec1, spec2})));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        DecorationStyle style = comp.decorationStyle();
        style.enabled = true;
        style.titleBarHeight = 42;
        style.borderWidth = 2;
        comp.setDecorationStyle(style);
        comp.setDecorationMode(DecorationMode::ServerSide);

        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QCOMPARE(comp.outputs().ids().size(), std::size_t{2});
        const OutputId out1 = comp.outputs().ids()[0];
        const OutputId out2 = comp.outputs().ids()[1];

        // Map a 76 px top exclusive zone on out1 so out1 usableArea is (0, 76, 1600, 824).
        wl_surface* barSurf = wl_compositor_create_surface(client.compositor);
        zwlr_layer_surface_v1* barLayer = zwlr_layer_shell_v1_get_layer_surface(
            client.layerShell, barSurf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "top-bar");
        auto cleanupBar = qScopeGuard([&]() {
            if (barLayer) {
                zwlr_layer_surface_v1_destroy(barLayer);
            }
            if (barSurf) {
                wl_surface_destroy(barSurf);
            }
        });
        zwlr_layer_surface_v1_set_size(barLayer, 0, 76);
        zwlr_layer_surface_v1_set_anchor(barLayer,
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                                             | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(barLayer, 76);
        static constexpr zwlr_layer_surface_v1_listener barListener{
            [](void*, zwlr_layer_surface_v1* ls, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                zwlr_layer_surface_v1_ack_configure(ls, serial);
            },
            [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(barLayer, &barListener, nullptr);
        wl_surface_commit(barSurf);
        pumpWayland(client.display, comp, 10);

        ClientShmBuf barBuf;
        QVERIFY(barBuf.create(client.shm, 1600, 76, 0xFF0B1730u));
        wl_surface_attach(barSurf, barBuf.buffer, 0, 0);
        wl_surface_damage_buffer(barSurf, 0, 0, 1600, 76);
        wl_surface_commit(barSurf);
        pumpWayland(client.display, comp, 10);

        const RectI usable1 = comp.outputs().hot(out1)->usableArea;
        QCOMPARE(usable1, (RectI{0, 76, 1600, 824}));

        DecoWindow win;
        QVERIFY(win.create(client, comp, 600, 400));
        const ViewId vid = comp.views().ids().back();
        const ExclusiveInsets insets = comp.viewDecorationInsets(vid);
        QCOMPARE(insets.top, 44);

        // 1. clampContentGeometryToUsableArea edge cases.
        const RectI sample{100, 50, 600, 400};
        QCOMPARE(comp.clampContentGeometryToUsableArea(vid, sample, RectI{0, 0, 0, 0}), sample);
        QCOMPARE(comp.clampContentGeometryToUsableArea(vid, sample, RectI{0, 0, -100, -50}), sample);

        // Usable area smaller than decoration insets must clamp content size to 1x1 cleanly.
        const RectI tinyClamped = comp.clampContentGeometryToUsableArea(vid, sample, RectI{0, 76, 3, 20});
        QCOMPARE(tinyClamped.width, 1);
        QCOMPARE(tinyClamped.height, 1);
        QCOMPARE(tinyClamped.x, 0 + insets.left);
        QCOMPARE(tinyClamped.y, 76 + insets.top);

        // Negative multi-monitor origin clamps cleanly into [-1600, 0).
        const RectI negUsable{-1600, 76, 1600, 824};
        const RectI negClamped = comp.clampContentGeometryToUsableArea(vid, RectI{-1700, 20, 600, 400}, negUsable);
        QCOMPARE(negClamped.x, -1600 + insets.left);
        QCOMPARE(negClamped.y, 76 + insets.top);

        // Oversized width clamps to usableArea.width - left - right.
        const RectI wideClamped = comp.clampContentGeometryToUsableArea(vid, RectI{50, 120, 2000, 400}, usable1);
        QCOMPARE(wideClamped.width, usable1.width - insets.left - insets.right);
        QCOMPARE(wideClamped.x, usable1.x + insets.left);

        // CSD / noBorder clamps with zero decoration insets.
        QVERIFY(comp.setViewNoBorder(vid, true));
        const RectI csdClamped = comp.clampContentGeometryToUsableArea(vid, RectI{50, 10, 600, 400}, usable1);
        QCOMPARE(csdClamped.y, usable1.y);
        QVERIFY(comp.setViewNoBorder(vid, false));

        // 2. Interactive top-edge resize cannot drag an SSD titlebar behind the top exclusive zone.
        QVERIFY(comp.setViewGeometry(vid, RectI{200, 220, 600, 400}, false));
        comp.focusView(vid);
        comp.injectPointerMotionAbsolute(300, 400.0, 220.0);
        QVERIFY(comp.beginInteractiveResize(vid, XDG_TOPLEVEL_RESIZE_EDGE_TOP, BTN_LEFT));
        comp.injectPointerMotionAbsolute(301, 400.0, -200.0);
        comp.injectPointerButton(302, BTN_LEFT, false);
        QVERIFY(comp.viewFrameGeometry(vid).y >= usable1.y);
        QVERIFY(comp.views().hot(vid)->geometry.y >= usable1.y + insets.top);

        // 3. Moving a view from out2 into out1 (with top exclusive zone) keeps its outer SSD frame inside usable1.
        QVERIFY(comp.moveViewToOutput(vid, out2));
        QCOMPARE(comp.views().hot(vid)->output, out2);
        QVERIFY(comp.moveViewToOutput(vid, out1));
        QCOMPARE(comp.views().hot(vid)->output, out1);
        const RectI movedFrame = comp.viewFrameGeometry(vid);
        QVERIFY(movedFrame.x >= usable1.x);
        QVERIFY(movedFrame.y >= usable1.y);
        QVERIFY(movedFrame.right() <= usable1.right());
        QVERIFY(movedFrame.bottom() <= usable1.bottom());
    }

    void testTestModeTurnsIdleTimersOffUnlessTheConfigSetsThem()
    {
        // A headless test session has no input that can wake it. A test-mode compositor must not lock the session or
        // turn its outputs off after the default idle timeouts, or a recording goes black after 10 minutes.
        QTemporaryDir cfgDir;
        QVERIFY(cfgDir.isValid());
        const QString cfgPath = cfgDir.filePath(QStringLiteral("config.json"));

        PhosphorConfigManager normal(cfgPath);
        QVERIFY(normal.reload());
        QCOMPARE(normal.data().idleLockTimeoutSec, 300);
        QCOMPARE(normal.data().idleDpmsTimeoutSec, 600);

        PhosphorConfigManager test(cfgPath);
        test.setIdleTimersOffByDefault(true);
        // No config file.
        QVERIFY(test.reload());
        QCOMPARE(test.data().idleLockTimeoutSec, 0);
        QCOMPARE(test.data().idleDpmsTimeoutSec, 0);

        // A config file that does not set the timeouts, such as a seeded demo home.
        QVERIFY(writeTextFile(cfgPath, "{\n  \"session\": {\n    \"lockBeforeSleep\": false\n  }\n}\n"));
        QVERIFY(test.reload());
        QCOMPARE(test.data().idleLockTimeoutSec, 0);
        QCOMPARE(test.data().idleDpmsTimeoutSec, 0);
        QVERIFY(normal.reload());
        QCOMPARE(normal.data().idleLockTimeoutSec, 300);
        QCOMPARE(normal.data().idleDpmsTimeoutSec, 600);

        // A test of the idle timers sets them in the config file.
        QVERIFY(writeTextFile(cfgPath,
                              "{\n  \"session\": {\n    \"idleLockTimeoutSec\": 2,\n"
                              "    \"idleDpmsTimeoutSec\": 4\n  }\n}\n"));
        QVERIFY(test.reload());
        QCOMPARE(test.data().idleLockTimeoutSec, 2);
        QCOMPARE(test.data().idleDpmsTimeoutSec, 4);

        // Each key falls back on its own.
        QVERIFY(writeTextFile(cfgPath, "{\n  \"session\": {\n    \"idleDpmsTimeoutSec\": 4\n  }\n}\n"));
        QVERIFY(test.reload());
        QCOMPARE(test.data().idleLockTimeoutSec, 0);
        QCOMPARE(test.data().idleDpmsTimeoutSec, 4);

        // A value that is not a whole number keeps the one from before.
        QVERIFY(writeTextFile(cfgPath,
                              "{\n  \"session\": {\n    \"idleLockTimeoutSec\": \"300\",\n"
                              "    \"idleDpmsTimeoutSec\": 1.5\n  }\n}\n"));
        QVERIFY(test.reload());
        QCOMPARE(test.data().idleLockTimeoutSec, 0);
        QCOMPARE(test.data().idleDpmsTimeoutSec, 4);
        QVERIFY(normal.reload());
        QCOMPARE(normal.data().idleLockTimeoutSec, 300);
        QCOMPARE(normal.data().idleDpmsTimeoutSec, 600);

        // An invalid file falls back to the defaults of test mode.
        PhosphorConfigManager fresh(cfgPath);
        fresh.setIdleTimersOffByDefault(true);
        QVERIFY(writeTextFile(cfgPath, "{ not json"));
        QVERIFY(!fresh.reload());
        QCOMPARE(fresh.data().idleLockTimeoutSec, 0);
        QCOMPARE(fresh.data().idleDpmsTimeoutSec, 0);

        // The session manager gets the values that applyTo() passes.
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 200)})));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        SessionManagerOptions opts;
        opts.exportEnvironment = false;
        opts.enableAutostart = false;
        opts.enableStartupCommands = false;
        opts.connectLogind = false;
        opts.enableScreenSaverBridge = false;
        opts.processLauncher = [](const QStringList&, const QProcessEnvironment&, const QString&) {
            return true;
        };
        SessionManager sm(&comp, std::move(opts));
        QVERIFY(sm.start());
        auto sessGuard = qScopeGuard([&sm]() {
            sm.stop();
        });
        QCOMPARE(sm.idleLockTimeoutSec(), 300);
        QCOMPARE(sm.idleDpmsTimeoutSec(), 600);
        QVERIFY(QFile::remove(cfgPath));
        QVERIFY(test.reload());
        test.applyTo(comp, nullptr, &sm);
        QCOMPARE(sm.idleLockTimeoutSec(), 0);
        QCOMPARE(sm.idleDpmsTimeoutSec(), 0);
    }

    void testDefaultLockCommandSleepCoordinationIdleInhibitorsAndSessionUnit()
    {
        // 1. Default lockCommand in SessionManagerOptions and PhosphorConfigData is ["lambentctl", "call",
        // "lock.lock"].
        const QStringList expectedDefault{
            QStringLiteral("lambentctl"),
            QStringLiteral("call"),
            QStringLiteral("lock.lock"),
        };
        const SessionManagerOptions defaultSessOpts{};
        QCOMPARE(defaultSessOpts.lockCommand, expectedDefault);
        const PhosphorConfigData defaultCfgData{};
        QCOMPARE(defaultCfgData.lockCommand, expectedDefault);

        // 2. Multi-token string and custom single-token lockCommand parsing in PhosphorConfigManager.
        QTemporaryDir cfgDir;
        QVERIFY(cfgDir.isValid());
        const QString cfgPath = cfgDir.filePath(QStringLiteral("config.json"));
        {
            PhosphorConfigManager mgr(cfgPath);
            QVERIFY(mgr.reload());
            QCOMPARE(mgr.data().lockCommand, expectedDefault);

            const QByteArray multiTokenJson =
                "{\n"
                "  \"session\": {\n"
                "    \"lockCommand\": \"lambentctl call lock.lock\",\n"
                "    \"idleLockTimeoutSec\": 2,\n"
                "    \"idleDpmsTimeoutSec\": 4\n"
                "  }\n"
                "}\n";
            QVERIFY(writeTextFile(cfgPath, multiTokenJson));
            QVERIFY(mgr.reload());
            QCOMPARE(mgr.data().lockCommand, expectedDefault);
            QCOMPARE(mgr.data().idleLockTimeoutSec, 2);
            QCOMPARE(mgr.data().idleDpmsTimeoutSec, 4);

            const QByteArray singleTokenJson =
                "{\n"
                "  \"session\": {\n"
                "    \"lockCommand\": \"swaylock\"\n"
                "  }\n"
                "}\n";
            QVERIFY(writeTextFile(cfgPath, singleTokenJson));
            QVERIFY(mgr.reload());
            QCOMPARE(mgr.data().lockCommand, QStringList{QStringLiteral("swaylock")});

            const QByteArray quotedTokenJson =
                "{\n"
                "  \"session\": {\n"
                "    \"lockCommand\": \"swaylock --color \\\"#102030\\\"\"\n"
                "  }\n"
                "}\n";
            QVERIFY(writeTextFile(cfgPath, quotedTokenJson));
            QVERIFY(mgr.reload());
            QCOMPARE(mgr.data().lockCommand,
                     (QStringList{QStringLiteral("swaylock"), QStringLiteral("--color"), QStringLiteral("#102030")}));
        }

        // 3. PrepareForSleep coordination:
        //    (a) Already locked and latched releases the inhibitor without spawning a duplicate lockCommand.
        //    (b) Already locked with pending output latch waits for latch without spawning a duplicate lockCommand.
        //    (c) Duplicate PrepareForSleep(true) while waiting spawns lockCommand only once.
        //    (d) Synchronous lock inside requestLock() releases immediately without arming a stale timer.
        //    (e) Early-release branches clear waiting state and stop the sleep lock timer.
        {
            Compositor comp;
            QVERIFY(
                comp.init(std::make_unique<PresentingMockBackend>(std::vector<OutputSpec>{makeOutputSpec(800, 600)}),
                          "phosphor-p11-sleep-coord"));
            auto compGuard = qScopeGuard([&comp]() {
                comp.shutdown();
            });
            const OutputId outId = comp.outputs().ids().front();

            int lockSpawns = 0;
            QStringList lastSpawnArgs;
            bool syncLockOnLaunch = false;
            int pipeReadEnd = -1;
            auto closePipe = qScopeGuard([&]() {
                if (pipeReadEnd >= 0) {
                    ::close(pipeReadEnd);
                }
            });

            SessionManagerOptions opts;
            opts.lockBeforeSleep = true;
            opts.sleepLockTimeoutMs = 200;
            opts.idleLockTimeoutSec = 0;
            opts.idleDpmsTimeoutSec = 0;
            opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
                ++lockSpawns;
                lastSpawnArgs = args;
                if (syncLockOnLaunch) {
                    comp.setSessionLocked(true);
                }
                return true;
            };
            opts.sleepInhibitorAcquirer = [&]() -> int {
                int fds[2]{-1, -1};
                if (::pipe2(fds, O_CLOEXEC) != 0) {
                    return -1;
                }
                if (pipeReadEnd >= 0) {
                    ::close(pipeReadEnd);
                }
                pipeReadEnd = fds[0];
                return fds[1];
            };

            SessionManager mgr(&comp, std::move(opts));
            QVERIFY(mgr.start());
            auto sessGuard = qScopeGuard([&mgr]() {
                mgr.stop();
            });

            // (b) An ext_session_lock_v1 client locks first on a presentation backend (pending output latch).
            DecoTestClient lockClient;
            QVERIFY(lockClient.connect(comp.display().socketName(), comp));
            QVERIFY(lockClient.sessionLockMgr != nullptr);
            bool clientReceivedLocked = false;
            static const ext_session_lock_v1_listener kLockListener = {
                [](void* d, ext_session_lock_v1*) {
                    *static_cast<bool*>(d) = true;
                },
                [](void*, ext_session_lock_v1*) { },
            };
            ext_session_lock_v1* lockObj = ext_session_lock_manager_v1_lock(lockClient.sessionLockMgr);
            QVERIFY(lockObj != nullptr);
            ext_session_lock_v1_add_listener(lockObj, &kLockListener, &clientReceivedLocked);
            pumpWayland(lockClient.display, comp, 6);

            QVERIFY(comp.isSessionLocked());
            QVERIFY(comp.sessionLock().hasPendingLockedOutputs());
            QVERIFY(!clientReceivedLocked);

            // PrepareForSleep(true) must NOT spawn a duplicate lockCommand and must hold inhibitor until latch.
            mgr.handlePrepareForSleep(true);
            QCOMPARE(lockSpawns, 0);
            QVERIFY(mgr.isWaitingForSleepLock());
            QVERIFY(mgr.isSleepInhibitorHeld());

            // Presenting the locked frame latches ext_session_lock_v1.locked and releases the delay inhibitor.
            comp.sessionLock().onOutputPresented(outId);
            pumpWayland(lockClient.display, comp, 4);
            QVERIFY(clientReceivedLocked);
            QVERIFY(!mgr.isWaitingForSleepLock());
            QVERIFY(!mgr.isSleepInhibitorHeld());

            // Resume -> re-acquires sleep inhibitor while STILL locked and latched.
            mgr.handlePrepareForSleep(false);
            QVERIFY(mgr.isSleepInhibitorHeld());

            // (a) Already locked & latched -> releases inhibitor immediately with zero lockCommand spawns.
            mgr.handlePrepareForSleep(true);
            QCOMPARE(lockSpawns, 0);
            QVERIFY(!mgr.isWaitingForSleepLock());
            QVERIFY(!mgr.isSleepInhibitorHeld());

            // Unlock cleanly.
            ext_session_lock_v1_unlock_and_destroy(lockObj);
            lockObj = nullptr;
            pumpWayland(lockClient.display, comp, 6);
            QVERIFY(!comp.isSessionLocked());

            // (c) Duplicate PrepareForSleep(true) while unlocked and waiting must only launch default lockCommand once.
            mgr.handlePrepareForSleep(false);
            QVERIFY(mgr.isSleepInhibitorHeld());
            mgr.handlePrepareForSleep(true);
            mgr.handlePrepareForSleep(true);
            QCOMPARE(lockSpawns, 1);
            QCOMPARE(lastSpawnArgs, expectedDefault);
            QVERIFY(mgr.isWaitingForSleepLock());
            QVERIFY(mgr.isSleepInhibitorHeld());

            // Timeout releases the inhibitor cleanly.
            QTRY_VERIFY_WITH_TIMEOUT(!mgr.isSleepInhibitorHeld(), 1000);
            QVERIFY(!mgr.isWaitingForSleepLock());

            // (d) Synchronous lock latch inside requestLock() releases inhibitor without leaving timer waiting.
            mgr.handlePrepareForSleep(false);
            QVERIFY(mgr.isSleepInhibitorHeld());
            syncLockOnLaunch = true;
            mgr.handlePrepareForSleep(true);
            QCOMPARE(lockSpawns, 2);
            QVERIFY(!mgr.isWaitingForSleepLock());
            QVERIFY(!mgr.isSleepInhibitorHeld());
            comp.setSessionLocked(false);

            // (e) Early-release branches clear stale waiting state and stop the sleep lock timer.
            syncLockOnLaunch = false;
            mgr.handlePrepareForSleep(false);
            QVERIFY(mgr.isSleepInhibitorHeld());
            mgr.handlePrepareForSleep(true);
            QCOMPARE(lockSpawns, 3);
            QVERIFY(mgr.isWaitingForSleepLock());
            mgr.setLockBeforeSleep(false);
            mgr.handlePrepareForSleep(true);
            QCOMPARE(lockSpawns, 3);
            QVERIFY(!mgr.isWaitingForSleepLock());
            QVERIFY(!mgr.isSleepInhibitorHeld());

            // Re-enable lockBeforeSleep, arm waiting state, then verify locked+latched early-release clears it too.
            mgr.setLockBeforeSleep(true);
            mgr.handlePrepareForSleep(false);
            QVERIFY(mgr.isSleepInhibitorHeld());
            mgr.handlePrepareForSleep(true);
            QCOMPARE(lockSpawns, 4);
            QVERIFY(mgr.isWaitingForSleepLock());
            comp.setSessionLocked(true);
            QVERIFY(!mgr.isWaitingForSleepLock());
            QVERIFY(!mgr.isSleepInhibitorHeld());
            comp.setSessionLocked(false);
        }

        // 4. Idle lock & DPMS timeouts: zwp_idle_inhibit_manager_v1 suppression, already-locked dedup,
        //    real compositor input wake (pointer/key/button), and disabling via config.reload (0).
        {
            Compositor comp;
            QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(800, 600)}),
                              "phosphor-p11-idle-inhibit"));
            auto compGuard = qScopeGuard([&comp]() {
                comp.shutdown();
            });
            const OutputId outId = comp.outputs().ids().front();

            DecoTestClient client;
            QVERIFY(client.connect(comp.display().socketName(), comp));
            QVERIFY(client.idleInhibitMgr != nullptr);

            // Map a visible toplevel window so zwp_idle_inhibitor_v1 attaches to a mapped visible surface.
            wl_surface* surf = wl_compositor_create_surface(client.compositor);
            xdg_surface* xSurf = xdg_wm_base_get_xdg_surface(client.wmBase, surf);
            xdg_toplevel* xTop = xdg_surface_get_toplevel(xSurf);
            static const xdg_surface_listener kXdgSurfListener = {
                [](void*, xdg_surface* xs, std::uint32_t serial) {
                    xdg_surface_ack_configure(xs, serial);
                },
            };
            static const xdg_toplevel_listener kXdgTopListener = {
                [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
                [](void*, xdg_toplevel*) { },
                [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
                [](void*, xdg_toplevel*, wl_array*) { },
            };
            xdg_surface_add_listener(xSurf, &kXdgSurfListener, nullptr);
            xdg_toplevel_add_listener(xTop, &kXdgTopListener, nullptr);
            wl_surface_commit(surf);
            pumpWayland(client.display, comp, 6);

            ClientShmBuf shmBuf;
            QVERIFY(shmBuf.create(client.shm, 200, 150, 0xFF336699u));
            wl_surface_attach(surf, shmBuf.buffer, 0, 0);
            wl_surface_damage_buffer(surf, 0, 0, 200, 150);
            wl_surface_commit(surf);
            pumpWayland(client.display, comp, 6);
            QCOMPARE(comp.views().size(), std::size_t{1});
            const SurfaceId sid = comp.views().hot(comp.views().ids().front())->surface;
            QVERIFY(sid.isValid());
            // Mark surface visible via a global visibility pass.
            updateGlobalSurfaceVisibility(comp);
            QVERIFY(comp.surfaces().hot(sid)->committed.visible);

            int lockLaunches = 0;
            SessionManagerOptions opts;
            opts.idleLockTimeoutSec = 2;
            opts.idleDpmsTimeoutSec = 4;
            opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
                if (args == expectedDefault) {
                    ++lockLaunches;
                }
                return true;
            };
            SessionManager mgr(&comp, std::move(opts));
            QVERIFY(mgr.start());
            auto sessGuard = qScopeGuard([&mgr]() {
                mgr.stop();
            });

            QSignalSpy idleStateChanges(&mgr, &SessionManager::idleStateChanged);
            // Attach zwp_idle_inhibitor_v1 to the visible mapped surface.
            zwp_idle_inhibitor_v1* inhibitor =
                zwp_idle_inhibit_manager_v1_create_inhibitor(client.idleInhibitMgr, surf);
            QVERIFY(inhibitor != nullptr);
            pumpWayland(client.display, comp, 4);
            QVERIFY(comp.idle().isInhibited());
            QCOMPARE(mgr.idleState().inhibitorCount, 1U);
            const std::vector<IdleInhibitor> inhibitors = mgr.idleInhibitors();
            QCOMPARE(inhibitors.size(), std::size_t{1});
            QCOMPARE(inhibitors.front().kind, QStringLiteral("wayland"));
            // The window has no app ID, so this is the program of the client.
            QCOMPARE(inhibitors.front().app, QStringLiteral("test_phase11_session"));
            QCOMPARE(idleStateChanges.count(), 1);

            const std::uint64_t t0 = comp.currentMonotonicNs();
            comp.idle().notifyUserActivity(t0);
            comp.idle().advanceTimers(t0 + 10'000'000'000ULL);
            QCOMPARE(lockLaunches, 0);
            QVERIFY(comp.outputs().hot(outId)->powerOn);

            // Destroy inhibitor -> countdown restarts from release timestamp, then triggers lock and DPMS.
            zwp_idle_inhibitor_v1_destroy(inhibitor);
            inhibitor = nullptr;
            pumpWayland(client.display, comp, 4);
            QVERIFY(!comp.idle().isInhibited());
            QCOMPARE(idleStateChanges.count(), 2);
            QVERIFY(mgr.idleInhibitors().empty());

            const std::uint64_t tRelease = comp.currentMonotonicNs();
            comp.idle().advanceTimers(tRelease + 2'500'000'000ULL);
            QCOMPARE(lockLaunches, 1);
            QVERIFY(comp.outputs().hot(outId)->powerOn);

            comp.idle().advanceTimers(tRelease + 4'500'000'000ULL);
            QVERIFY(!comp.outputs().hot(outId)->powerOn);

            // Real compositor pointer motion wakes displays back up!
            comp.injectPointerMotionAbsolute(100, 120.0, 140.0);
            QVERIFY(comp.outputs().hot(outId)->powerOn);

            // Trigger DPMS off again, then verify keyboard key input wakes displays back up!
            const std::uint64_t tAfterPtr = comp.currentMonotonicNs();
            comp.idle().advanceTimers(tAfterPtr + 4'500'000'000ULL);
            QVERIFY(!comp.outputs().hot(outId)->powerOn);
            comp.injectKey(101, KEY_A, true);
            comp.injectKey(102, KEY_A, false);
            QVERIFY(comp.outputs().hot(outId)->powerOn);

            // Trigger DPMS off again, then verify pointer button input wakes displays back up!
            const std::uint64_t tAfterKey = comp.currentMonotonicNs();
            comp.idle().advanceTimers(tAfterKey + 4'500'000'000ULL);
            QVERIFY(!comp.outputs().hot(outId)->powerOn);
            comp.injectPointerButton(103, BTN_LEFT, true);
            comp.injectPointerButton(104, BTN_LEFT, false);
            QVERIFY(comp.outputs().hot(outId)->powerOn);

            // Already locked session must NOT spawn duplicate lockCommand when idleLockTimeoutSec fires.
            comp.setSessionLocked(true);
            const int launchesBeforeLockedIdle = lockLaunches;
            const std::uint64_t tLocked = comp.currentMonotonicNs();
            comp.idle().notifyUserActivity(tLocked);
            comp.idle().advanceTimers(tLocked + 2'500'000'000ULL);
            QCOMPARE(lockLaunches, launchesBeforeLockedIdle);
            comp.setSessionLocked(false);

            // Trigger DPMS off, then disable both idle timers via config.reload (0) -> wakes outputs & disables timers.
            const std::uint64_t tBeforeDisable = comp.currentMonotonicNs();
            comp.idle().notifyUserActivity(tBeforeDisable);
            comp.idle().advanceTimers(tBeforeDisable + 4'500'000'000ULL);
            QVERIFY(!comp.outputs().hot(outId)->powerOn);

            const QByteArray disableIdleJson =
                "{\n"
                "  \"session\": {\n"
                "    \"idleLockTimeoutSec\": 0,\n"
                "    \"idleDpmsTimeoutSec\": 0\n"
                "  }\n"
                "}\n";
            QVERIFY(writeTextFile(cfgPath, disableIdleJson));
            PhosphorConfigManager disableCfg(cfgPath);
            QVERIFY(disableCfg.reload());
            disableCfg.applyTo(comp, nullptr, &mgr);
            QCOMPARE(mgr.idleLockTimeoutSec(), 0);
            QCOMPARE(mgr.idleDpmsTimeoutSec(), 0);
            QVERIFY(comp.outputs().hot(outId)->powerOn);

            const int launchesAfterDisable = lockLaunches;
            const std::uint64_t tDisabled = comp.currentMonotonicNs();
            comp.idle().advanceTimers(tDisabled + 60'000'000'000ULL);
            QCOMPARE(lockLaunches, launchesAfterDisable);
            QVERIFY(comp.outputs().hot(outId)->powerOn);

            xdg_toplevel_destroy(xTop);
            xdg_surface_destroy(xSurf);
            wl_surface_destroy(surf);
            pumpWayland(client.display, comp, 4);
        }

        // 5. Verify data/session/phosphor-session.target pulls in lambent.service via Wants= and Before=.
        const QString targetPath = QStringLiteral(PHOSPHOR_SESSION_DATA_DIR "/phosphor-session.target");
        QFile targetFile(targetPath);
        QVERIFY2(targetFile.open(QIODevice::ReadOnly | QIODevice::Text),
                 qPrintable(QStringLiteral("Unable to open ") + targetPath));
        const QString targetContent = QString::fromUtf8(targetFile.readAll());
        QVERIFY(targetContent.contains(QLatin1String("BindsTo=graphical-session.target")));
        QVERIFY(targetContent.contains(QLatin1String("Before=graphical-session.target")));
        QVERIFY(targetContent.contains(QLatin1String("Wants=lambent.service")));
        QVERIFY(targetContent.contains(QLatin1String("Before=lambent.service")));

        // 6. Verify data/session/phosphor-portals.conf routes FileChooser, GlobalShortcuts, Inhibit, ScreenCast, and
        // Screenshot to Lambent with non-Lambent fallbacks.
        const QString portalsPath = QStringLiteral(PHOSPHOR_SESSION_DATA_DIR "/phosphor-portals.conf");
        QFile portalsFile(portalsPath);
        QVERIFY2(portalsFile.open(QIODevice::ReadOnly | QIODevice::Text),
                 qPrintable(QStringLiteral("Unable to open ") + portalsPath));
        const QString portalsContent = QString::fromUtf8(portalsFile.readAll());
        const QStringList portalLines = portalsContent.split(QLatin1Char('\n'));
        QVERIFY(portalLines.contains(QStringLiteral("org.freedesktop.impl.portal.FileChooser=lambent;gtk;kde")));
        QVERIFY(portalLines.contains(QStringLiteral("org.freedesktop.impl.portal.GlobalShortcuts=lambent;gtk;kde")));
        QVERIFY(portalLines.contains(QStringLiteral("org.freedesktop.impl.portal.Inhibit=lambent;gtk;kde")));
        QVERIFY(portalLines.contains(QStringLiteral("org.freedesktop.impl.portal.ScreenCast=lambent;wlr;gtk;kde")));
        QVERIFY(portalLines.contains(QStringLiteral("org.freedesktop.impl.portal.Screenshot=lambent;wlr;gtk;kde")));
    }

    void testScreenSaverMethodsThrottleIdleAndSecurity()
    {
        // 1. Null-compositor safety: idle/active queries return 0/false cleanly without crashing.
        {
            SessionManagerOptions opts;
            opts.lockCommand = QStringList{QStringLiteral("mock-lock")};
            int lockLaunches = 0;
            opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
                if (!args.isEmpty() && args.first() == QLatin1String("mock-lock")) {
                    ++lockLaunches;
                }
                return true;
            };
            SessionManager mgr(nullptr, std::move(opts));
            QVERIFY(mgr.start());
            QVERIFY(!mgr.isScreenSaverActive());
            QCOMPARE(mgr.screenSaverActiveTimeSec(), quint32{0});
            QCOMPARE(mgr.sessionIdleTimeSec(), quint32{0});
            mgr.simulateUserActivity();
            QCOMPARE(mgr.sessionIdleTimeSec(), quint32{0});
            QVERIFY(mgr.setScreenSaverActive(false));
            QVERIFY(mgr.setScreenSaverActive(true));
            QCOMPARE(lockLaunches, 1);
            mgr.stop();
        }

        // 2. Full SessionManager + Compositor integration: Throttle/UnThrottle, caps, owner cleanup,
        //    GetActive, GetActiveTime, GetSessionIdleTime, SimulateUserActivity, SetActive security,
        //    and ActiveChanged deduplication.
        Compositor comp;
        std::vector<OutputSpec> specs{makeOutputSpec(800, 600)};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        auto compGuard = qScopeGuard([&comp]() {
            comp.setClockOverrideNs(std::nullopt);
            comp.shutdown();
        });
        const OutputId outId = comp.outputs().ids().front();

        const std::uint64_t baseNs = 10'000'000'000ULL;
        comp.setClockOverrideNs(baseNs);
        comp.notifyUserActivity();

        int lockLaunches = 0;
        bool lockLaunchShouldSucceed = true;
        SessionManagerOptions opts;
        opts.lockCommand = QStringList{QStringLiteral("mock-lock")};
        opts.idleLockTimeoutSec = 0;
        opts.idleDpmsTimeoutSec = 5;
        opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
            if (!args.isEmpty() && args.first() == QLatin1String("mock-lock")) {
                ++lockLaunches;
                return lockLaunchShouldSucceed;
            }
            return true;
        };

        SessionManager mgr(&comp, std::move(opts));
        QSignalSpy activeSpy(&mgr, &SessionManager::screenSaverActiveChanged);
        QSignalSpy throttleSpy(&mgr, &SessionManager::screenSaverThrottleCountChanged);
        QVERIFY(mgr.start());
        auto sessGuard = qScopeGuard([&mgr]() {
            mgr.stop();
        });

        // Initial state: inactive, 0 active time, 0 idle time.
        QVERIFY(!mgr.isScreenSaverActive());
        QCOMPARE(mgr.screenSaverActiveTimeSec(), quint32{0});
        QCOMPARE(mgr.sessionIdleTimeSec(), quint32{0});

        // Advance clock by 12.7s -> GetSessionIdleTime returns 12s, and idle DPMS turns output off.
        comp.setClockOverrideNs(baseNs + 12'700'000'000ULL);
        comp.idle().advanceTimers(baseNs + 12'700'000'000ULL);
        QCOMPARE(mgr.sessionIdleTimeSec(), quint32{12});
        QVERIFY(!comp.outputs().hot(outId)->powerOn);

        // SimulateUserActivity resets idle time to 0 and wakes idle DPMS.
        mgr.simulateUserActivity();
        QCOMPARE(mgr.sessionIdleTimeSec(), quint32{0});
        QVERIFY(comp.outputs().hot(outId)->powerOn);

        // SetActive(true) launches the lock client. A failed launch returns false.
        lockLaunchShouldSucceed = false;
        QVERIFY(!mgr.setScreenSaverActive(true));
        QCOMPARE(lockLaunches, 1);
        lockLaunchShouldSucceed = true;
        QVERIFY(mgr.setScreenSaverActive(true));
        QCOMPARE(lockLaunches, 2);

        // Locking activates screensaver, emits ActiveChanged(true) once, and starts GetActiveTime counter.
        const std::uint64_t lockNs = baseNs + 20'000'000'000ULL;
        comp.setClockOverrideNs(lockNs);
        comp.setSessionLocked(true);
        QVERIFY(mgr.isScreenSaverActive());
        QCOMPARE(activeSpy.count(), 1);
        QCOMPARE(activeSpy.at(0).at(0).toBool(), true);
        QCOMPARE(mgr.screenSaverActiveTimeSec(), quint32{0});

        // Duplicate handleSessionLockedChanged(true) must NOT re-emit ActiveChanged or reset active timer.
        comp.setClockOverrideNs(lockNs + 7'500'000'000ULL);
        mgr.handleSessionLockedChanged(true);
        QCOMPARE(activeSpy.count(), 1);
        QCOMPARE(mgr.screenSaverActiveTimeSec(), quint32{7});

        // Security: SetActive(false) MUST NOT unlock an authenticated session lock and returns false.
        QVERIFY(!mgr.setScreenSaverActive(false));
        QVERIFY(mgr.isScreenSaverActive());
        QVERIFY(comp.isSessionLocked());
        QCOMPARE(activeSpy.count(), 1);

        // SetActive(true) while already locked returns true without launching a duplicate lock client.
        QVERIFY(mgr.setScreenSaverActive(true));
        QCOMPARE(lockLaunches, 2);

        // SimulateUserActivity while locked resets idle time without unlocking the session.
        QCOMPARE(mgr.sessionIdleTimeSec(), quint32{14});
        mgr.simulateUserActivity();
        QCOMPARE(mgr.sessionIdleTimeSec(), quint32{0});
        QVERIFY(mgr.isScreenSaverActive());

        // Unlocking emits ActiveChanged(false) once and resets GetActiveTime to 0.
        comp.setSessionLocked(false);
        QVERIFY(!mgr.isScreenSaverActive());
        QCOMPARE(mgr.screenSaverActiveTimeSec(), quint32{0});
        QCOMPARE(activeSpy.count(), 2);
        QCOMPARE(activeSpy.at(1).at(0).toBool(), false);
        mgr.handleSessionLockedChanged(false);
        QCOMPARE(activeSpy.count(), 2);

        // SetActive(false) when unlocked returns true and resets idle time.
        comp.setClockOverrideNs(lockNs + 15'000'000'000ULL);
        QVERIFY(mgr.sessionIdleTimeSec() >= 7u);
        QVERIFY(mgr.setScreenSaverActive(false));
        QCOMPARE(mgr.sessionIdleTimeSec(), quint32{0});

        // Throttle / UnThrottle table: separate from Inhibit, enforces ownership and caps, clears on owner vanish.
        const quint32 throttleCookie =
            mgr.throttleScreenSaver(QStringLiteral(":1.50"), QStringLiteral("indexer"), QStringLiteral("Indexing"));
        QVERIFY(throttleCookie != 0);
        QCOMPARE(mgr.screenSaverThrottleCount(), 1u);
        QCOMPARE(throttleSpy.count(), 1);
        QCOMPARE(mgr.statusMap().value(QStringLiteral("screenSaverThrottleCount")).toInt(), 1);
        // Throttle must NOT inhibit idle lock/DPMS.
        QVERIFY(!comp.idle().isInhibited());
        // UnInhibit cannot remove a Throttle cookie, and wrong peer cannot UnThrottle it.
        QVERIFY(!mgr.uninhibitScreenSaver(throttleCookie, QStringLiteral(":1.50")));
        QVERIFY(!mgr.unthrottleScreenSaver(throttleCookie, QStringLiteral(":1.99")));
        QCOMPARE(mgr.screenSaverThrottleCount(), 1u);

        // Per-owner cap rejects throttle #33.
        for (std::size_t i = 1; i < SessionManager::MaxScreenSaverThrottlesPerOwner; ++i) {
            QVERIFY(mgr.throttleScreenSaver(QStringLiteral(":1.50"), QStringLiteral("indexer"), QStringLiteral("r"))
                    != 0);
        }
        QCOMPARE(mgr.throttleScreenSaver(QStringLiteral(":1.50"), QStringLiteral("indexer"), QStringLiteral("cap")),
                 quint32{0});

        // Owner disconnect clears all throttles for that owner.
        mgr.removeScreenSaverThrottlesForOwner(QStringLiteral(":1.50"));
        QCOMPARE(mgr.screenSaverThrottleCount(), 0u);
    }

    void systemBellIpcBroadcast()
    {
#ifndef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
        QSKIP("wayland-protocols does not ship xdg-system-bell-v1.xml");
#else
        std::vector<OutputSpec> specs;
        specs.push_back(*parseOutputSpec("1280x720"));
        auto backend = std::make_unique<HeadlessBackend>(std::move(specs));
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));
        QVERIFY(comp.xdgSystemBell().isActive());

        std::uint64_t nowNs = 5'000'000'000ULL;
        comp.setClockOverrideNs(nowNs);

        PhosphorIpc::IpcRouter router;
        SessionIpcTarget sessionTarget(&comp, nullptr, &router);
        QVERIFY(router.registerTarget(QStringLiteral("session"), &sessionTarget));
        const QString sockPath = m_env->runtimePath(QStringLiteral("p11-bell-ipc.sock"));
        QVERIFY(router.start(sockPath));
        auto routerGuard = qScopeGuard([&]() {
            router.stop();
            router.unregisterTarget(QStringLiteral("session"), &sessionTarget);
        });

        QList<QJsonArray> receivedEvents;
        PhosphorIpc::IpcClient ipcClient;
        QObject::connect(
            &ipcClient, &PhosphorIpc::IpcClient::eventReceived, &ipcClient,
            [&receivedEvents](qint64, const QString& target, const QString& signalName, const QJsonArray& args) {
                if (target == QLatin1String("session") && signalName == QLatin1String("systemBell")) {
                    receivedEvents.append(args);
                }
            });
        QVERIFY(ipcClient.connectToServer(sockPath));
        QTRY_COMPARE(ipcClient.state(), PhosphorIpc::IpcClient::State::Connected);
        bool subscribed = false;
        ipcClient.subscribe(QStringLiteral("session"), QStringLiteral("systemBell"),
                            [&subscribed](const PhosphorIpc::IpcReply& reply) {
                                subscribed = !reply.isError();
                            });
        QTRY_VERIFY(subscribed);
        QTRY_VERIFY(router.hasSubscribers(QStringLiteral("session"), QStringLiteral("systemBell")));

        struct BellClient
        {
            wl_compositor* compositor = nullptr;
            wl_shm* shm = nullptr;
            xdg_wm_base* wmBase = nullptr;
            xdg_system_bell_v1* bell = nullptr;
            bool configured = false;
        };

        BellClient cl;
        static const xdg_wm_base_listener kWmListener = {
            .ping =
                [](void*, xdg_wm_base* wm, std::uint32_t serial) {
                    xdg_wm_base_pong(wm, serial);
                },
        };
        static const wl_registry_listener kRegListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version) {
                    auto* c = static_cast<BellClient*>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        c->compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 6u)));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        c->shm =
                            static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, std::min(version, 2u)));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        c->wmBase = static_cast<xdg_wm_base*>(
                            wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 6u)));
                        xdg_wm_base_add_listener(c->wmBase, &kWmListener, c);
                    } else if (std::strcmp(iface, xdg_system_bell_v1_interface.name) == 0) {
                        c->bell = static_cast<xdg_system_bell_v1*>(
                            wl_registry_bind(reg, name, &xdg_system_bell_v1_interface, 1));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        static const xdg_surface_listener kXdgSurfListener = {
            .configure =
                [](void* data, xdg_surface* xs, std::uint32_t serial) {
                    static_cast<BellClient*>(data)->configured = true;
                    xdg_surface_ack_configure(xs, serial);
                },
        };
        static const xdg_toplevel_listener kTlListener = {
            .configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
            .close = [](void*, xdg_toplevel*) { },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };

        auto pump = [&comp](wl_display* dpy) -> bool {
            const int fd = wl_display_get_fd(dpy);
            for (int iter = 0; iter < 6; ++iter) {
                if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
                    return false;
                }
                comp.display().dispatchPending(0);
                comp.display().flushClients();
                while (wl_display_prepare_read(dpy) != 0) {
                    if (wl_display_dispatch_pending(dpy) < 0) {
                        return false;
                    }
                }
                if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
                    wl_display_cancel_read(dpy);
                    return false;
                }
                pollfd pfd{fd, POLLIN, 0};
                if (poll(&pfd, 1, 5) > 0 && (pfd.revents & POLLIN) != 0) {
                    if (wl_display_read_events(dpy) != 0) {
                        return false;
                    }
                } else {
                    wl_display_cancel_read(dpy);
                }
                if (wl_display_dispatch_pending(dpy) < 0 || wl_display_get_error(dpy) != 0) {
                    return false;
                }
            }
            return wl_display_get_error(dpy) == 0;
        };

        wl_display* dpy = wl_display_connect(comp.display().socketName().c_str());
        QVERIFY(dpy != nullptr);
        wl_registry* reg = wl_display_get_registry(dpy);
        wl_registry_add_listener(reg, &kRegListener, &cl);
        auto cleanupClient = qScopeGuard([&]() {
            if (cl.bell) {
                xdg_system_bell_v1_destroy(cl.bell);
            }
            if (cl.wmBase) {
                xdg_wm_base_destroy(cl.wmBase);
            }
            if (cl.shm) {
                wl_shm_destroy(cl.shm);
            }
            if (cl.compositor) {
                wl_compositor_destroy(cl.compositor);
            }
            wl_registry_destroy(reg);
            wl_display_disconnect(dpy);
        });
        QVERIFY(pump(dpy));
        QVERIFY(cl.compositor != nullptr && cl.shm != nullptr && cl.wmBase != nullptr && cl.bell != nullptr);

        // 1. ring(null) broadcasts session.systemBell with empty metadata strings.
        xdg_system_bell_v1_ring(cl.bell, nullptr);
        QVERIFY(pump(dpy));
        QTRY_COMPARE(receivedEvents.size(), 1);
        const QJsonArray args0 = receivedEvents.at(0);
        QCOMPARE(args0.size(), 1);
        const QJsonObject payload0 = args0.at(0).toObject();
        QCOMPARE(payload0.value(QStringLiteral("windowId")).toString(), QString());
        QCOMPARE(payload0.value(QStringLiteral("appId")).toString(), QString());
        QVERIFY(!payload0.contains(QStringLiteral("title")));
        QCOMPARE(payload0.value(QStringLiteral("output")).toString(), QString());
        QCOMPARE(payload0.value(QStringLiteral("timestampMs")).toInteger(), static_cast<qint64>(nowNs / 1'000'000ULL));

        // 2. ring(surface) on a mapped toplevel broadcasts populated window metadata.
        wl_surface* surf = wl_compositor_create_surface(cl.compositor);
        xdg_surface* xdgSurf = xdg_wm_base_get_xdg_surface(cl.wmBase, surf);
        xdg_surface_add_listener(xdgSurf, &kXdgSurfListener, &cl);
        xdg_toplevel* toplevel = xdg_surface_get_toplevel(xdgSurf);
        xdg_toplevel_add_listener(toplevel, &kTlListener, &cl);
        xdg_toplevel_set_app_id(toplevel, "org.phosphor_works.Editor");
        xdg_toplevel_set_title(toplevel, "README.md");
        wl_surface_commit(surf);
        QVERIFY(pump(dpy));
        QVERIFY(cl.configured);

        const int fd = memfd_create("phosphor-bell-ipc-shm", MFD_CLOEXEC);
        QVERIFY(fd >= 0);
        QCOMPARE(::ftruncate(fd, 64 * 64 * 4), 0);
        wl_shm_pool* pool = wl_shm_create_pool(cl.shm, fd, 64 * 64 * 4);
        wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, 64, 64, 64 * 4, WL_SHM_FORMAT_ARGB8888);
        ::close(fd);
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_commit(surf);
        QVERIFY(pump(dpy));

        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId viewId = comp.views().ids().front();
        const QString expectedWindowId = QString::fromStdString(comp.views().cold(viewId)->stableId);

        nowNs += XdgSystemBellGlobal::kPerClientCooldownNs;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(cl.bell, surf);
        QVERIFY(pump(dpy));
        QTRY_COMPARE(receivedEvents.size(), 2);
        const QJsonArray args1 = receivedEvents.at(1);
        QCOMPARE(args1.size(), 1);
        const QJsonObject payload1 = args1.at(0).toObject();
        QCOMPARE(payload1.value(QStringLiteral("windowId")).toString(), expectedWindowId);
        QCOMPARE(payload1.value(QStringLiteral("appId")).toString(), QStringLiteral("org.phosphor_works.Editor"));
        // The lock screen shows the bell too, so the event has no title.
        QVERIFY(!payload1.contains(QStringLiteral("title")));
        QCOMPARE(payload1.value(QStringLiteral("output")).toString(), QStringLiteral("HEADLESS-1"));
        QCOMPARE(payload1.value(QStringLiteral("timestampMs")).toInteger(), static_cast<qint64>(nowNs / 1'000'000ULL));

        ipcClient.close();

        wl_buffer_destroy(buf);
        wl_shm_pool_destroy(pool);
        xdg_toplevel_destroy(toplevel);
        xdg_surface_destroy(xdgSurf);
        wl_surface_destroy(surf);
        QVERIFY(pump(dpy));
#endif
    }

    /// A client unmaps its surface while a configure is on its way, and answers it after that. The answer has no
    /// effect: the client keeps its connection, and the surface still waits for its new first configure.
    void testLateAcknowledgeAfterUnmap_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addColumn<QString>("answer");
        const std::array<std::pair<const char*, SilentSurface::Kind>, 3> kinds{{
            {"toplevel", SilentSurface::Kind::Toplevel},
            {"popup", SilentSurface::Kind::Popup},
            {"layer surface", SilentSurface::Kind::Layer},
        }};
        for (const auto& [name, kind] : kinds) {
            for (const char* const answer : {"after the unmap", "after the new configure", "with the new commit",
                                             "a serial of no configure", "two times", "an earlier answer again"}) {
                QTest::addRow("%s, %s", name, answer) << static_cast<int>(kind) << QString::fromLatin1(answer);
            }
        }
    }
    void testLateAcknowledgeAfterUnmap()
    {
        QFETCH(const int, kind);
        QFETCH(const QString, answer);
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(1280, 720)})));
        const auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        DecoWindow parent;
        QVERIFY(parent.create(client, comp, 400, 300));

        SilentSurface late;
        QVERIFY(late.create(client, comp, static_cast<SilentSurface::Kind>(kind), parent.xdgSurf));
        late.acknowledge(late.serial);
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        const auto isMapped = [&]() {
            const std::vector<SurfaceId> ids = comp.surfaces().ids();
            return comp.surfaces().hot(ids.back())->committed.mapped;
        };
        QVERIFY(isMapped());
        const std::uint32_t first = late.serial;
        late.causeConfigure(comp);
        pumpWayland(client.display, comp, 8);
        const std::uint32_t old = late.serial;
        QVERIFY(old != first);

        late.unmap();
        if (answer == QStringLiteral("with the new commit")) {
            // The answer and the new first commit come together.
            late.acknowledge(old);
        } else {
            pumpWayland(client.display, comp, 8);
            QVERIFY(!isMapped());
        }
        if (answer == QStringLiteral("a serial of no configure")
            || answer == QStringLiteral("an earlier answer again")) {
            late.acknowledge(answer == QStringLiteral("a serial of no configure") ? old + 1000 : first);
            pumpWayland(client.display, comp, 8);
            QCOMPARE(wl_display_get_error(client.display), EPROTO);
            return;
        }
        if (answer == QStringLiteral("after the unmap") || answer == QStringLiteral("two times")) {
            late.acknowledge(old);
            pumpWayland(client.display, comp, 8);
            QCOMPARE(wl_display_get_error(client.display), 0);
        }
        if (answer == QStringLiteral("two times")) {
            late.acknowledge(old);
            pumpWayland(client.display, comp, 8);
            QCOMPARE(wl_display_get_error(client.display), EPROTO);
            return;
        }
        const int before = late.configures;
        wl_surface_commit(late.surface);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(wl_display_get_error(client.display), 0);
        QCOMPARE(late.configures, before + 1);
        if (answer == QStringLiteral("after the new configure")) {
            late.acknowledge(old);
            pumpWayland(client.display, comp, 8);
            QCOMPARE(wl_display_get_error(client.display), 0);
        }
        const auto kindOf = static_cast<SilentSurface::Kind>(kind);
        const bool isConfigured = kindOf == SilentSurface::Kind::Layer
            ? comp.layerSurfaces().hot(comp.layerSurfaces().ids().back())->configured
            : comp.xdgSurfaces().hot(comp.xdgSurfaces().ids().back())->configured;
        QVERIFY(!isConfigured);
        // The answer to the new configure counts.
        late.acknowledge(late.serial);
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        QCOMPARE(wl_display_get_error(client.display), 0);
        QVERIFY(isMapped());
    }

    /// A surface that shows its content with only the late answer breaks the protocol, as one with no answer does.
    void testLateAcknowledgeDoesNotMap_data()
    {
        QTest::addColumn<int>("kind");
        QTest::newRow("toplevel") << static_cast<int>(SilentSurface::Kind::Toplevel);
        QTest::newRow("popup") << static_cast<int>(SilentSurface::Kind::Popup);
        QTest::newRow("layer surface") << static_cast<int>(SilentSurface::Kind::Layer);
    }
    void testLateAcknowledgeDoesNotMap()
    {
        QFETCH(const int, kind);
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(1280, 720)})));
        const auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        DecoWindow parent;
        QVERIFY(parent.create(client, comp, 400, 300));
        SilentSurface late;
        QVERIFY(late.create(client, comp, static_cast<SilentSurface::Kind>(kind), parent.xdgSurf));
        late.acknowledge(late.serial);
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        late.causeConfigure(comp);
        pumpWayland(client.display, comp, 8);
        const std::uint32_t old = late.serial;
        late.unmap();
        wl_surface_commit(late.surface);
        pumpWayland(client.display, comp, 8);
        late.acknowledge(old);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(wl_display_get_error(client.display), 0);
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        QCOMPARE(wl_display_get_error(client.display), EPROTO);
    }

    /// The unmap waits in the queue of commits. The answer comes before the compositor applies the unmap.
    void testLateAcknowledgeWhileTheUnmapWaits_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addColumn<bool>("answersAgain"); ///< The client answers the new configure too.
        for (const bool answersAgain : {false, true}) {
            const char* const end = answersAgain ? "it maps again" : "it answers no more";
            QTest::addRow("toplevel, %s", end) << static_cast<int>(SilentSurface::Kind::Toplevel) << answersAgain;
            QTest::addRow("popup, %s", end) << static_cast<int>(SilentSurface::Kind::Popup) << answersAgain;
            QTest::addRow("layer surface, %s", end) << static_cast<int>(SilentSurface::Kind::Layer) << answersAgain;
        }
    }
    void testLateAcknowledgeWhileTheUnmapWaits()
    {
#ifdef PHOSPHOR_HAVE_FIFO_V1
        QFETCH(const int, kind);
        QFETCH(const bool, answersAgain);
        const auto kindOf = static_cast<SilentSurface::Kind>(kind);
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(1280, 720)})));
        const auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QVERIFY(client.fifoMgr);
        DecoWindow parent;
        QVERIFY(parent.create(client, comp, 400, 300));
        SilentSurface late;
        QVERIFY(late.create(client, comp, kindOf, parent.xdgSurf));
        late.acknowledge(late.serial);
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        late.causeConfigure(comp);
        pumpWayland(client.display, comp, 8);
        const std::uint32_t old = late.serial;

        wp_fifo_v1* const fifo = wp_fifo_manager_v1_get_fifo(client.fifoMgr, late.surface);
        const auto fifoGuard = qScopeGuard([fifo]() {
            wp_fifo_v1_destroy(fifo);
        });
        wp_fifo_v1_set_barrier(fifo);
        late.commitBuffer();
        wp_fifo_v1_wait_barrier(fifo);
        late.unmap();
        pumpWayland(client.display, comp, 8);
        const SurfaceId sid = kindOf == SilentSurface::Kind::Layer
            ? comp.layerSurfaces().hot(comp.layerSurfaces().ids().back())->surface
            : comp.xdgSurfaces().hot(comp.xdgSurfaces().ids().back())->surface;
        QCOMPARE(comp.commitQueues().pendingCount(sid), std::size_t{1});
        QVERIFY(comp.surfaces().hot(sid)->committed.mapped);
        late.acknowledge(old);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(wl_display_get_error(client.display), 0);

        comp.commitOutputFrame(comp.primaryOutput(), 1, 16'000'000ULL);
        pumpWayland(client.display, comp, 8);
        QVERIFY(!comp.surfaces().hot(sid)->committed.mapped);
        const int before = late.configures;
        wl_surface_commit(late.surface);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(late.configures, before + 1);
        if (answersAgain) {
            late.acknowledge(late.serial);
        }
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        // The late answer is not one for the new configure.
        QCOMPARE(wl_display_get_error(client.display), answersAgain ? 0 : EPROTO);
        if (answersAgain) {
            QVERIFY(comp.surfaces().hot(sid)->committed.mapped);
        }
#else
        QSKIP("fifo-v1 is not available");
#endif
    }

    /// A popup gets a new place, and it unmaps before the client takes that place. Its next map has the new place, and
    /// the client hears of it with the first configure.
    void testAPopupThatMapsAgainHasItsNewPlace_data()
    {
        QTest::addColumn<QString>("request");
        for (const char* const request : {"before the unmap", "after the unmap", "while the unmap waits"}) {
            QTest::newRow(request) << QString::fromLatin1(request);
        }
    }
    void testAPopupThatMapsAgainHasItsNewPlace()
    {
        QFETCH(const QString, request);
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(1280, 720)})));
        const auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        DecoWindow parent;
        QVERIFY(parent.create(client, comp, 400, 300));
        SilentSurface late;
        QVERIFY(late.create(client, comp, SilentSurface::Kind::Popup, parent.xdgSurf));
        late.acknowledge(late.serial);
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        const RectI place = late.popupPlace;
        const RectI moved{place.x + 5, place.y + 5, place.width, place.height};
        if (request == QStringLiteral("while the unmap waits")) {
#ifdef PHOSPHOR_HAVE_FIFO_V1
            // An answered commit and the unmap wait in the queue. The popup keeps its place until it unmaps.
            QVERIFY(client.fifoMgr);
            wp_fifo_v1* const fifo = wp_fifo_manager_v1_get_fifo(client.fifoMgr, late.surface);
            const auto fifoGuard = qScopeGuard([fifo]() {
                wp_fifo_v1_destroy(fifo);
            });
            xdg_popup_reposition(late.popup, late.positioner, 7);
            pumpWayland(client.display, comp, 8);
            wp_fifo_v1_set_barrier(fifo);
            late.commitBuffer();
            late.acknowledge(late.serial);
            wp_fifo_v1_wait_barrier(fifo);
            wp_fifo_v1_set_barrier(fifo);
            late.commitBuffer();
            wp_fifo_v1_wait_barrier(fifo);
            late.unmap();
            pumpWayland(client.display, comp, 8);
            const int before = late.configures;
            late.causeConfigure(comp);
            pumpWayland(client.display, comp, 8);
            QCOMPARE(late.configures, before);
            const XdgPopupId popup = comp.xdgPopups().ids().back();
            const SurfaceId sid = comp.xdgPopups().hot(popup)->surface;
            QCOMPARE(comp.commitQueues().pendingCount(sid), std::size_t{2});
            comp.commitOutputFrame(comp.primaryOutput(), 1, 16'000'000ULL);
            QCOMPARE(comp.commitQueues().pendingCount(sid), std::size_t{1});
            QCOMPARE(comp.xdgPopups().hot(popup)->geometry, place);
            comp.commitOutputFrame(comp.primaryOutput(), 2, 32'000'000ULL);
            pumpWayland(client.display, comp, 8);
            QVERIFY(!comp.surfaces().hot(sid)->committed.mapped);
#else
            QSKIP("fifo-v1 is not available");
#endif
        } else if (request == QStringLiteral("after the unmap")) {
            late.unmap();
            pumpWayland(client.display, comp, 8);
            const int before = late.configures;
            late.causeConfigure(comp);
            pumpWayland(client.display, comp, 8);
            // The first configure comes only after the new first commit.
            QCOMPARE(late.configures, before);
        } else {
            late.causeConfigure(comp);
            pumpWayland(client.display, comp, 8);
            QCOMPARE(late.popupPlace, moved);
            late.unmap();
            late.acknowledge(late.serial);
            pumpWayland(client.display, comp, 8);
        }
        late.popupPlace = {};
        wl_surface_commit(late.surface);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(late.popupPlace, moved);
        QCOMPARE(late.token, 1u);
        late.acknowledge(late.serial);
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        QCOMPARE(wl_display_get_error(client.display), 0);
        QCOMPARE(comp.xdgPopups().hot(comp.xdgPopups().ids().back())->geometry, moved);
    }

    /// A change of the states sends nothing to a window that unmapped. Its next first configure carries them.
    void testNoStateConfigureBeforeTheFirstOne()
    {
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(1280, 720)})));
        const auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        SilentSurface late;
        QVERIFY(late.create(client, comp, SilentSurface::Kind::Toplevel, nullptr));
        late.acknowledge(late.serial);
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        const XdgToplevelId toplevel = comp.xdgToplevels().ids().back();
        QVERIFY(comp.xdgShell().sendToplevelStateConfigure(toplevel) != 0);
        late.unmap();
        pumpWayland(client.display, comp, 8);
        const int before = late.configures;
        QCOMPARE(comp.xdgShell().sendToplevelStateConfigure(toplevel), 0u);
        pumpWayland(client.display, comp, 8);
        QCOMPARE(late.configures, before);
    }

    /// A client that did not run for a time answers all its configures in their order.
    void testAClientAnswersManyConfigures_data()
    {
        testLateAcknowledgeDoesNotMap_data();
    }
    void testAClientAnswersManyConfigures()
    {
        QFETCH(const int, kind);
        const auto kindOf = static_cast<SilentSurface::Kind>(kind);
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(1280, 720)})));
        const auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        DecoTestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        DecoWindow parent;
        QVERIFY(parent.create(client, comp, 400, 300));
        SilentSurface late;
        QVERIFY(late.create(client, comp, kindOf, parent.xdgSurf));
        late.acknowledge(late.serial);
        late.commitBuffer();
        pumpWayland(client.display, comp, 8);
        std::vector<std::uint32_t> serials;
        for (int i = 0; i < 200; ++i) {
            const int before = late.configures;
            if (kindOf == SilentSurface::Kind::Layer) {
                zwlr_layer_surface_v1_set_size(late.layer, 100 + i, 60);
                wl_surface_commit(late.surface);
            } else if (kindOf == SilentSurface::Kind::Popup) {
                late.causeConfigure(comp);
            } else {
                (void)comp.setViewGeometry(comp.views().ids().back(), RectI{40, 40, 200 + i, 150});
            }
            pumpWayland(client.display, comp, 2);
            QVERIFY(late.configures > before);
            serials.push_back(late.serial);
        }
        for (const std::uint32_t serial : serials) {
            late.acknowledge(serial);
        }
        pumpWayland(client.display, comp, 8);
        QCOMPARE(wl_display_get_error(client.display), 0);
    }

    /// A client that never answers does not make the list grow without end, and its late answers are no error.
    void testTheListOfConfiguresHasALimit()
    {
        ConfigureSerials serials;
        constexpr std::uint32_t kStart = 0xFFFFFF00u; // The serials pass zero.
        constexpr std::uint32_t kCount = 5000;
        for (std::uint32_t i = 0; i < kCount; ++i) {
            serials.add(kStart + i);
            QVERIFY(serials.size() <= ConfigureSerials::kLimit);
        }
        QCOMPARE(serials.acknowledge(kStart), ConfigureSerials::Answer::Current);
        QCOMPARE(serials.acknowledge(kStart + kCount), ConfigureSerials::Answer::Unknown);
        ConfigureSerials unmapped = serials;
        unmapped.reset();
        unmapped.add(kStart + kCount);
        QCOMPARE(unmapped.acknowledge(kStart), ConfigureSerials::Answer::Late);
        QCOMPARE(unmapped.acknowledge(kStart + kCount - 1), ConfigureSerials::Answer::Late);
        QCOMPARE(unmapped.acknowledge(kStart + kCount), ConfigureSerials::Answer::Current);
        QCOMPARE(serials.acknowledge(kStart + kCount - 2), ConfigureSerials::Answer::Current);
        // The client answered a later one.
        QCOMPARE(serials.acknowledge(kStart), ConfigureSerials::Answer::Unknown);
        QCOMPARE(serials.size(), std::size_t{1});

        // The same for a client that maps and unmaps and answers nothing.
        for (std::uint32_t i = kCount; i < 2 * kCount; ++i) {
            serials.add(kStart + i);
            serials.reset();
            QVERIFY(serials.size() <= ConfigureSerials::kLimit);
        }
        QCOMPARE(serials.acknowledge(kStart + kCount), ConfigureSerials::Answer::Late);
        QCOMPARE(serials.acknowledge(kStart + 2 * kCount - 1), ConfigureSerials::Answer::Late);
        QCOMPARE(serials.size(), std::size_t{0});

        // An answer to a configure before the last answered one is an error, also after an unmap.
        ConfigureSerials order;
        order.add(1);
        order.add(2);
        order.reset();
        QCOMPARE(order.acknowledge(2), ConfigureSerials::Answer::Late);
        QCOMPARE(order.acknowledge(1), ConfigureSerials::Answer::Unknown);
    }

private:
    std::unique_ptr<ScopedTestEnv> m_env;
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase11Session tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase11_session.moc"
