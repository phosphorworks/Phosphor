// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/FramePlan.h>
#include <core/LayoutTransaction.h>
#include <ipc/PlacementIpcTarget.h>
#include <ipc/WindowsIpcTarget.h>
#include <ipc/WorkspacesIpcTarget.h>
#include <placement/PhosphorHost.h>
#include <placement/PlacementController.h>

#include <PhosphorEngineRules/ActionParams.h>
#include <PhosphorEngineRules/ActionTypes.h>
#include <PhosphorEngineRuntime/LayoutService.h>
#include <PhosphorEngineRuntime/RuleService.h>
#include <PhosphorEngineRuntime/ScrollingService.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/TilingService.h>
#include <PhosphorEngineRuntime/WindowTracker.h>
#include <PhosphorIdentity/WindowId.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorRules/MatchExpression.h>
#include <PhosphorRules/Rule.h>
#include <PhosphorRules/RuleSet.h>
#include <PhosphorScrollEngine/ScrollEngine.h>
#include <PhosphorTileEngine/AutotileEngine.h>
#include <PhosphorTiles/AlgorithmRegistry.h>
#include <PhosphorTiles/SplitTree.h>
#include <PhosphorTiles/TilingAlgorithm.h>
#include <PhosphorTiles/TilingState.h>
#include <PhosphorZones/LayoutRegistry.h>

// The protocol names a parameter "namespace", a C++ keyword.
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
#include "xdg-activation-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#ifdef PHOSPHOR_HAVE_FIFO_V1
#include "fifo-v1-client-protocol.h"
#endif
#include "xdg-dialog-v1-client-protocol.h"
#include "xdg-foreign-unstable-v2-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-shell-server-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"
#include <wayland-client.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QRect>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QString>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <QVariantList>
#include <QVariantMap>
#include <QtPlugin>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <algorithm>
#include <array>
#include <cerrno>
#include <functional>
#include <linux/input-event-codes.h>
#include <memory>
#include <memory_resource>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace Phosphor;

namespace Phosphor {
/// Prints a RectI in a failed QCOMPARE.
char* toString(const RectI& rect)
{
    return QTest::toString(
        QStringLiteral("RectI{%1, %2, %3, %4}").arg(rect.x).arg(rect.y).arg(rect.width).arg(rect.height));
}
} // namespace Phosphor

namespace Phase6Test {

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
            // Keep Vulkan ICD discovery, and keep the installed phosphor-works data (such as the
            // scripted tiling algorithms) out: a CI runner has none of it.
            if (QDir(QStringLiteral("/usr/share/vulkan")).exists()) {
                (void)QFile::link(QStringLiteral("/usr/share/vulkan"), data + QStringLiteral("/vulkan"));
            }
            setVar("XDG_RUNTIME_DIR", runtime.toUtf8());
            setVar("HOME", home.toUtf8());
            setVar("XDG_CONFIG_HOME", config.toUtf8());
            setVar("XDG_CACHE_HOME", cache.toUtf8());
            setVar("XDG_DATA_HOME", data.toUtf8());
            setVar("XDG_DATA_DIRS", data.toUtf8());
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

struct TestShmBuffer
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    std::int32_t width = 0;
    std::int32_t height = 0;

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h)
    {
        destroy();
        width = w;
        height = h;
        const std::size_t size = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        int fd = ::memfd_create("phosphor-p6-shm", MFD_CLOEXEC);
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
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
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
    }

    ~TestShmBuffer()
    {
        destroy();
    }
};

/// A wl_output of the test client, with the position that its geometry event gives.
struct TestOutput
{
    wl_output* output = nullptr;
    std::int32_t x = -1;
    std::int32_t y = -1;
};

struct TestClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_subcompositor* subcompositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    xdg_wm_base* wmBase = nullptr;
    /// The highest xdg_wm_base version that the client binds.
    std::uint32_t wmBaseVersion = 6;
    xdg_activation_v1* activation = nullptr;
    xdg_wm_dialog_v1* wmDialog = nullptr;
    xdg_toplevel_icon_manager_v1* iconManager = nullptr;
    zxdg_exporter_v2* exporter = nullptr;
    zxdg_importer_v2* importer = nullptr;
    zxdg_decoration_manager_v1* decorationMgr = nullptr;
    zwlr_layer_shell_v1* layerShell = nullptr;
#ifdef PHOSPHOR_HAVE_FIFO_V1
    wp_fifo_manager_v1* fifoMgr = nullptr;
#endif
    std::vector<std::unique_ptr<TestOutput>> outputs;

    std::vector<std::int32_t> advertisedIconSizes;
    bool iconSizesDone = false;
    int pointerEnterCount = 0;
    int pointerLeaveCount = 0;
    std::uint32_t lastButtonSerial = 0;

    bool connect(const std::string& socketName, Compositor& comp)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static const wl_registry_listener kRegListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version) {
                    auto* self = static_cast<TestClient*>(data);
                    const std::string_view sv(iface);
                    if (sv == wl_compositor_interface.name) {
                        self->compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(reg, name, &wl_compositor_interface, std::min<std::uint32_t>(version, 6)));
                    } else if (sv == wl_subcompositor_interface.name) {
                        self->subcompositor =
                            static_cast<wl_subcompositor*>(wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
                    } else if (sv == wl_shm_interface.name) {
                        self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
                    } else if (sv == wl_seat_interface.name) {
                        self->seat = static_cast<wl_seat*>(
                            wl_registry_bind(reg, name, &wl_seat_interface, std::min<std::uint32_t>(version, 7)));
                        self->pointer = wl_seat_get_pointer(self->seat);
                        static const wl_pointer_listener kPtrListener = []() {
                            wl_pointer_listener l{};
                            l.enter = [](void* d, wl_pointer*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) {
                                ++static_cast<TestClient*>(d)->pointerEnterCount;
                            };
                            l.leave = [](void* d, wl_pointer*, std::uint32_t, wl_surface*) {
                                ++static_cast<TestClient*>(d)->pointerLeaveCount;
                            };
                            l.motion = [](void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) { };
                            l.button = [](void* d, wl_pointer*, std::uint32_t serial, std::uint32_t, std::uint32_t,
                                          std::uint32_t state) {
                                if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
                                    static_cast<TestClient*>(d)->lastButtonSerial = serial;
                                }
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
                        wl_pointer_add_listener(self->pointer, &kPtrListener, self);
                    } else if (sv == xdg_wm_base_interface.name) {
                        self->wmBase = static_cast<xdg_wm_base*>(wl_registry_bind(
                            reg, name, &xdg_wm_base_interface, std::min(version, self->wmBaseVersion)));
                    } else if (sv == xdg_activation_v1_interface.name) {
                        self->activation = static_cast<xdg_activation_v1*>(
                            wl_registry_bind(reg, name, &xdg_activation_v1_interface, 1));
                    } else if (sv == xdg_wm_dialog_v1_interface.name) {
                        self->wmDialog =
                            static_cast<xdg_wm_dialog_v1*>(wl_registry_bind(reg, name, &xdg_wm_dialog_v1_interface, 1));
                    } else if (sv == xdg_toplevel_icon_manager_v1_interface.name) {
                        self->iconManager = static_cast<xdg_toplevel_icon_manager_v1*>(
                            wl_registry_bind(reg, name, &xdg_toplevel_icon_manager_v1_interface, 1));
                        static const xdg_toplevel_icon_manager_v1_listener kIconMgrListener = {
                            .icon_size =
                                [](void* d, xdg_toplevel_icon_manager_v1*, std::int32_t sz) {
                                    static_cast<TestClient*>(d)->advertisedIconSizes.push_back(sz);
                                },
                            .done =
                                [](void* d, xdg_toplevel_icon_manager_v1*) {
                                    static_cast<TestClient*>(d)->iconSizesDone = true;
                                },
                        };
                        xdg_toplevel_icon_manager_v1_add_listener(self->iconManager, &kIconMgrListener, self);
                    } else if (sv == zxdg_exporter_v2_interface.name) {
                        self->exporter =
                            static_cast<zxdg_exporter_v2*>(wl_registry_bind(reg, name, &zxdg_exporter_v2_interface, 1));
                    } else if (sv == zxdg_importer_v2_interface.name) {
                        self->importer =
                            static_cast<zxdg_importer_v2*>(wl_registry_bind(reg, name, &zxdg_importer_v2_interface, 1));
                    } else if (sv == zxdg_decoration_manager_v1_interface.name) {
                        self->decorationMgr = static_cast<zxdg_decoration_manager_v1*>(
                            wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1));
#ifdef PHOSPHOR_HAVE_FIFO_V1
                    } else if (sv == wp_fifo_manager_v1_interface.name) {
                        self->fifoMgr = static_cast<wp_fifo_manager_v1*>(
                            wl_registry_bind(reg, name, &wp_fifo_manager_v1_interface, 1));
#endif
                    } else if (sv == zwlr_layer_shell_v1_interface.name) {
                        self->layerShell = static_cast<zwlr_layer_shell_v1*>(
                            wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1));
                    } else if (sv == wl_output_interface.name) {
                        static const wl_output_listener kOutputListener = {
                            .geometry =
                                [](void* data, wl_output*, std::int32_t x, std::int32_t y, std::int32_t, std::int32_t,
                                   std::int32_t, const char*, const char*, std::int32_t) {
                                    auto* out = static_cast<TestOutput*>(data);
                                    out->x = x;
                                    out->y = y;
                                },
                            .mode = [](void*, wl_output*, std::uint32_t, std::int32_t, std::int32_t, std::int32_t) { },
                            .done = [](void*, wl_output*) { },
                            .scale = [](void*, wl_output*, std::int32_t) { },
                            .name = [](void*, wl_output*, const char*) { },
                            .description = [](void*, wl_output*, const char*) { },
                        };
                        auto out = std::make_unique<TestOutput>();
                        out->output = static_cast<wl_output*>(wl_registry_bind(reg, name, &wl_output_interface, 1));
                        wl_output_add_listener(out->output, &kOutputListener, out.get());
                        self->outputs.push_back(std::move(out));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegListener, this);
        pump(comp);
        pump(comp);
        return compositor && shm && wmBase;
    }

    void pump(Compositor& comp, int iterations = 4)
    {
        for (int i = 0; i < iterations; ++i) {
            if (display) {
                wl_display_flush(display);
            }
            comp.display().dispatchPending(0);
            comp.display().flushClients();
            if (display) {
                wl_display_dispatch_pending(display);
                if (wl_display_prepare_read(display) == 0) {
                    struct pollfd pfd{};
                    pfd.fd = wl_display_get_fd(display);
                    pfd.events = POLLIN;
                    if (::poll(&pfd, 1, 2) > 0) {
                        wl_display_read_events(display);
                    } else {
                        wl_display_cancel_read(display);
                    }
                    wl_display_dispatch_pending(display);
                }
            }
            QCoreApplication::processEvents();
        }
    }

    ~TestClient()
    {
        if (decorationMgr) {
            zxdg_decoration_manager_v1_destroy(decorationMgr);
        }
        if (layerShell) {
            zwlr_layer_shell_v1_destroy(layerShell);
        }
#ifdef PHOSPHOR_HAVE_FIFO_V1
        if (fifoMgr) {
            wp_fifo_manager_v1_destroy(fifoMgr);
        }
#endif
        for (const std::unique_ptr<TestOutput>& out : outputs) {
            wl_output_destroy(out->output);
        }
        if (importer) {
            zxdg_importer_v2_destroy(importer);
        }
        if (exporter) {
            zxdg_exporter_v2_destroy(exporter);
        }
        if (iconManager) {
            xdg_toplevel_icon_manager_v1_destroy(iconManager);
        }
        if (wmDialog) {
            xdg_wm_dialog_v1_destroy(wmDialog);
        }
        if (activation) {
            xdg_activation_v1_destroy(activation);
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
        }
        if (pointer) {
            wl_pointer_destroy(pointer);
        }
        if (seat) {
            wl_seat_destroy(seat);
        }
        if (shm) {
            wl_shm_destroy(shm);
        }
        if (subcompositor) {
            wl_subcompositor_destroy(subcompositor);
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

struct TestToplevel
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    TestShmBuffer shmBuf;

    std::uint32_t lastConfigureSerial = 0;
    std::uint32_t lastAckedConfigureSerial = 0;
    std::int32_t lastConfigureWidth = 0;
    std::int32_t lastConfigureHeight = 0;
    bool lastConfigureResizing = false;
    bool lastConfigureActivated = false;
    bool lastConfigureMaximized = false;
    bool lastConfigureFullscreen = false;
    /// The last configure had all four tiled states.
    bool lastConfigureTiled = false;
    /// Each configure: its size, and whether it had all four tiled states.
    struct ConfigureRecord
    {
        std::int32_t width = 0;
        std::int32_t height = 0;
        bool tiled = false;
    };
    std::vector<ConfigureRecord> configureLog;
    std::int32_t initialConfigureWidth = -1;
    std::int32_t initialConfigureHeight = -1;
    bool closeReceived = false;
    int configureCount = 0;

    bool create(TestClient& client, Compositor& comp, const char* appId, const char* title, std::int32_t w,
                std::int32_t h, const std::function<void(xdg_toplevel*)>& beforeInitialCommit = {})
    {
        if (!createUnmapped(client, comp, appId, title, beforeInitialCommit)) {
            return false;
        }
        // Ack + attach buffer + commit -> mapped!
        return commitSize(client, comp, w, h, lastConfigureSerial);
    }

    /// Creates the toplevel and makes the initial commit, but maps no buffer: the client has the initial
    /// configure and can map at its size, as a Qt window does.
    bool createUnmapped(TestClient& client, Compositor& comp, const char* appId, const char* title,
                        const std::function<void(xdg_toplevel*)>& beforeInitialCommit = {})
    {
        lastAckedConfigureSerial = 0;
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurf = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        toplevel = xdg_surface_get_toplevel(xdgSurf);
        if (!surface || !xdgSurf || !toplevel) {
            return false;
        }
        xdg_toplevel_set_app_id(toplevel, appId);
        xdg_toplevel_set_title(toplevel, title);
        if (beforeInitialCommit) {
            beforeInitialCommit(toplevel);
        }

        static const xdg_surface_listener kXdgSurfListener = {
            .configure =
                [](void* data, xdg_surface*, std::uint32_t serial) {
                    auto* self = static_cast<TestToplevel*>(data);
                    self->lastConfigureSerial = serial;
                    ++self->configureCount;
                },
        };
        static const xdg_toplevel_listener kToplevelListener = {
            .configure =
                [](void* data, xdg_toplevel*, std::int32_t width, std::int32_t height, wl_array* states) {
                    auto* self = static_cast<TestToplevel*>(data);
                    if (self->configureCount == 0) {
                        self->initialConfigureWidth = width;
                        self->initialConfigureHeight = height;
                    }
                    self->lastConfigureWidth = width;
                    self->lastConfigureHeight = height;
                    self->lastConfigureResizing = false;
                    self->lastConfigureActivated = false;
                    self->lastConfigureMaximized = false;
                    self->lastConfigureFullscreen = false;
                    self->lastConfigureTiled = false;
                    if (states) {
                        const auto* begin = static_cast<const std::uint32_t*>(states->data);
                        const auto* end = begin + (states->size / sizeof(std::uint32_t));
                        int tiledEdges = 0;
                        for (const std::uint32_t* it = begin; it != end; ++it) {
                            if (*it == XDG_TOPLEVEL_STATE_TILED_LEFT || *it == XDG_TOPLEVEL_STATE_TILED_RIGHT
                                || *it == XDG_TOPLEVEL_STATE_TILED_TOP || *it == XDG_TOPLEVEL_STATE_TILED_BOTTOM) {
                                ++tiledEdges;
                            }
                            if (*it == XDG_TOPLEVEL_STATE_RESIZING) {
                                self->lastConfigureResizing = true;
                            } else if (*it == XDG_TOPLEVEL_STATE_ACTIVATED) {
                                self->lastConfigureActivated = true;
                            } else if (*it == XDG_TOPLEVEL_STATE_MAXIMIZED) {
                                self->lastConfigureMaximized = true;
                            } else if (*it == XDG_TOPLEVEL_STATE_FULLSCREEN) {
                                self->lastConfigureFullscreen = true;
                            }
                        }
                        self->lastConfigureTiled = tiledEdges == 4;
                    }
                    self->configureLog.push_back({width, height, self->lastConfigureTiled});
                },
            .close =
                [](void* data, xdg_toplevel*) {
                    static_cast<TestToplevel*>(data)->closeReceived = true;
                },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_surface_add_listener(xdgSurf, &kXdgSurfListener, this);
        xdg_toplevel_add_listener(toplevel, &kToplevelListener, this);

        // Initial empty commit triggers initial configure.
        wl_surface_commit(surface);
        client.pump(comp);
        return configureCount > 0;
    }

    bool commitSize(TestClient& client, Compositor& comp, std::int32_t w, std::int32_t h, std::uint32_t ackSerial)
    {
        if (!shmBuf.create(client.shm, w, h)) {
            return false;
        }
        if (ackSerial != 0 && ackSerial != lastAckedConfigureSerial) {
            xdg_surface_ack_configure(xdgSurf, ackSerial);
            lastAckedConfigureSerial = ackSerial;
        }
        wl_surface_attach(surface, shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        client.pump(comp);
        return wl_display_get_error(client.display) == 0;
    }

    /// Commits a frame of w x h with client-side shadows around it, as a GTK 4 window does: the buffer is larger
    /// by the shadow on each side, and the window geometry is the frame inside it.
    bool commitShadowed(TestClient& client, Compositor& comp, std::int32_t w, std::int32_t h, const RectI& shadow,
                        std::uint32_t ackSerial)
    {
        // shadow holds the left, top, right and bottom sizes in x, y, width and height.
        const std::int32_t bufW = shadow.x + w + shadow.width;
        const std::int32_t bufH = shadow.y + h + shadow.height;
        if (!shmBuf.create(client.shm, bufW, bufH)) {
            return false;
        }
        if (ackSerial != 0 && ackSerial != lastAckedConfigureSerial) {
            xdg_surface_ack_configure(xdgSurf, ackSerial);
            lastAckedConfigureSerial = ackSerial;
        }
        xdg_surface_set_window_geometry(xdgSurf, shadow.x, shadow.y, w, h);
        wl_surface_attach(surface, shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, bufW, bufH);
        wl_surface_commit(surface);
        client.pump(comp);
        return wl_display_get_error(client.display) == 0;
    }

    void destroy()
    {
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
            toplevel = nullptr;
        }
        if (xdgSurf) {
            xdg_surface_destroy(xdgSurf);
            xdgSurf = nullptr;
        }
        if (surface) {
            wl_surface_destroy(surface);
            surface = nullptr;
        }
        shmBuf.destroy();
    }

    ~TestToplevel()
    {
        destroy();
    }
};

class DeterministicSplitAlgorithm final : public PhosphorTiles::TilingAlgorithm
{
    Q_OBJECT

public:
    explicit DeterministicSplitAlgorithm(QObject* parent = nullptr, int maxWin = 0)
        : PhosphorTiles::TilingAlgorithm(parent)
        , m_defaultMaxWindows(maxWin)
    {
    }

    int defaultMaxWindows() const override
    {
        return m_defaultMaxWindows > 0 ? m_defaultMaxWindows : PhosphorTiles::TilingAlgorithm::defaultMaxWindows();
    }

    QString name() const override
    {
        return QStringLiteral("Phase6 Test Split");
    }

    QString description() const override
    {
        return QStringLiteral("Deterministic SplitTree test algorithm");
    }

    bool supportsMemory() const noexcept override
    {
        return true;
    }

    void prepareTilingState(PhosphorTiles::TilingState* state) const override
    {
        if (!state) {
            return;
        }
        if (!state->splitTree()) {
            state->setSplitTree(std::make_unique<PhosphorTiles::SplitTree>());
        }
        PhosphorTiles::SplitTree* tree = state->splitTree();
        if (!tree) {
            return;
        }
        const QStringList tiled = state->tiledWindows();
        if (tree->leafOrder() != tiled) {
            tree->rebuildFromOrder(tiled, state->splitRatio());
        }
    }

    QVector<QRect> calculateZones(const PhosphorTiles::TilingParams& params) const override
    {
        if (!params.state || !params.state->splitTree() || params.windowCount <= 0) {
            return {};
        }
        const QRect area(params.screenGeometry.x() + params.outerGaps.left,
                         params.screenGeometry.y() + params.outerGaps.top,
                         params.screenGeometry.width() - params.outerGaps.left - params.outerGaps.right,
                         params.screenGeometry.height() - params.outerGaps.top - params.outerGaps.bottom);
        const PhosphorTiles::SplitTree* const tree = params.state->splitTree();
        if (params.windowCount >= tree->leafCount()) {
            return tree->applyGeometry(area, params.innerGap);
        }
        // The engine probes with fewer windows than the state tiles (the minimum sizes do not all
        // fit). Lay out the first windowCount of them, as an algorithm gives one zone per window.
        PhosphorTiles::SplitTree probe;
        (void)probe.rebuildFromOrder(params.state->tiledWindows().first(params.windowCount),
                                     params.state->splitRatio());
        return probe.applyGeometry(area, params.innerGap);
    }

private:
    int m_defaultMaxWindows = 0;
};

class MockHostObserver final : public PhosphorCompositor::IHostObserver
{
public:
    int addedCount = 0;
    int closedCount = 0;
    int timerFiredCount = 0;
    PhosphorCompositor::TimerToken lastFiredToken;

    void onWindowAdded(PhosphorCompositor::WindowId) override
    {
        ++addedCount;
    }
    void onWindowClosed(PhosphorCompositor::WindowId) override
    {
        ++closedCount;
    }
    void onOutputTimerFired(PhosphorCompositor::OutputId, PhosphorCompositor::TimerToken token) override
    {
        ++timerFiredCount;
        lastFiredToken = token;
    }
};

} // namespace Phase6Test

using namespace Phase6Test;

/// Two outputs and one client, for the cases where a toplevel asks for maximized or fullscreen. Each case opens
/// one window and destroys it before the next. The helpers return false on a failure, so that each call is in a
/// QVERIFY and the case stops there.
struct StateFixture
{
    ScopedTestEnv env;
    Compositor comp;
    TestClient client;
    OutputId firstOutput;
    OutputId secondOutputId;
    RectI firstArea;
    RectI usable;
    wl_output* firstWlOutput = nullptr;
    wl_output* secondWlOutput = nullptr;
    // A top panel on the first output, so that its work area is not the whole output.
    wl_surface* panelSurface = nullptr;
    zwlr_layer_surface_v1* panelLayer = nullptr;
    TestShmBuffer panelBuffer;
    std::uint32_t panelSerial = 0;
    static constexpr std::int32_t kPanelHeight = 40;

    ~StateFixture()
    {
        if (panelLayer) {
            zwlr_layer_surface_v1_destroy(panelLayer);
        }
        if (panelSurface) {
            wl_surface_destroy(panelSurface);
        }
        panelBuffer.destroy();
    }

    bool addPanel()
    {
        if (!client.layerShell) {
            return false;
        }
        panelSurface = wl_compositor_create_surface(client.compositor);
        panelLayer = zwlr_layer_shell_v1_get_layer_surface(client.layerShell, panelSurface, firstWlOutput,
                                                           ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel");
        static const zwlr_layer_surface_v1_listener kPanelListener = {
            .configure =
                [](void* data, zwlr_layer_surface_v1*, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                    static_cast<StateFixture*>(data)->panelSerial = serial;
                },
            .closed = [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(panelLayer, &kPanelListener, this);
        zwlr_layer_surface_v1_set_anchor(panelLayer,
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                                             | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_size(panelLayer, 0, kPanelHeight);
        zwlr_layer_surface_v1_set_exclusive_zone(panelLayer, kPanelHeight);
        wl_surface_commit(panelSurface);
        client.pump(comp);
        if (panelSerial == 0 || !panelBuffer.create(client.shm, 1280, kPanelHeight)) {
            return false;
        }
        zwlr_layer_surface_v1_ack_configure(panelLayer, panelSerial);
        wl_surface_attach(panelSurface, panelBuffer.buffer, 0, 0);
        wl_surface_commit(panelSurface);
        client.pump(comp);
        return true;
    }

    bool init()
    {
        std::vector<OutputSpec> specs{
            OutputSpec{.name = "OUT-1", .width = 1280, .height = 650, .x = 0, .y = 0, .hasExplicitPosition = true},
            OutputSpec{.name = "OUT-2",
                       .width = 1920,
                       .height = 1080,
                       .x = 1280,
                       .y = 0,
                       .scale = 1.5,
                       .hasExplicitPosition = true,
                       .hasExplicitScale = true},
        };
        if (!env.dir.isValid() || !comp.init(std::make_unique<HeadlessBackend>(std::move(specs)))
            || comp.outputs().size() != 2 || !client.connect(comp.display().socketName(), comp)
            || client.outputs.size() != 2) {
            return false;
        }
        firstOutput = comp.outputs().ids().front();
        secondOutputId = comp.outputs().ids().back();
        firstArea = comp.outputs().hot(firstOutput)->logicalGeometry;
        for (const std::unique_ptr<TestOutput>& out : client.outputs) {
            (out->x == 1280 ? secondWlOutput : firstWlOutput) = out->output;
        }
        if (!firstWlOutput || !addPanel()) {
            return false;
        }
        usable = comp.outputs().hot(firstOutput)->workArea();
        if (usable != RectI{0, kPanelHeight, 1280, 650 - kPanelHeight}) {
            return false;
        }
        // 1920x1080 at scale 1.5 is 1280x720 logical.
        return firstArea == RectI{0, 0, 1280, 650}
        && comp.outputs().hot(secondOutputId)->logicalGeometry == RectI{1280, 0, 1280, 720} && firstWlOutput
            && secondWlOutput;
    }

    ViewId onlyViewId() const
    {
        return comp.stackingOrder().size() == 1 ? comp.stackingOrder().front() : ViewId{};
    }

    const ViewHot* onlyView() const
    {
        return comp.views().hot(onlyViewId());
    }

    bool frameInsideOwnOutput() const
    {
        const ViewHot* const vh = onlyView();
        const OutputHot* const oh = vh ? comp.outputs().hot(vh->output) : nullptr;
        if (!oh) {
            return false;
        }
        const RectI frame = comp.viewFrameGeometry(onlyViewId());
        const RectI area = oh->workArea();
        return frame.x >= area.x && frame.y >= area.y && frame.x + frame.width <= area.x + area.width
            && frame.y + frame.height <= area.y + area.height;
    }

    bool onOwnOutputWorkspace() const
    {
        const ViewHot* const vh = onlyView();
        const WorkspaceHot* const wh = vh ? comp.workspaces().hot(vh->workspace) : nullptr;
        return wh && wh->output == vh->output;
    }

    bool onOutputAt(std::int32_t x) const
    {
        const ViewHot* const vh = onlyView();
        const OutputHot* const oh = vh ? comp.outputs().hot(vh->output) : nullptr;
        return oh && oh->logicalGeometry.x == x;
    }

    /// The client asks for a state before its initial commit, as Qt's showFullScreen() and showMaximized() do.
    /// Server-side decorations come after the initial commit, as the protocol allows, and before the first buffer.
    bool openUnmapped(TestToplevel& win, const std::function<void(xdg_toplevel*)>& setState, bool ssd = true)
    {
        if (!win.createUnmapped(client, comp, "app.state", "State", setState) || !onlyView()) {
            return false;
        }
        if (ssd) {
            comp.setViewServerDecorations(onlyViewId(), true);
        }
        client.pump(comp);
        return true;
    }

    /// The client maps (or commits) a buffer at the configured size.
    bool commitAtConfigure(TestToplevel& win)
    {
        return win.lastConfigureWidth > 0 && win.lastConfigureHeight > 0
            && win.commitSize(client, comp, win.lastConfigureWidth, win.lastConfigureHeight, win.lastConfigureSerial)
            && onlyView() && onlyView()->mapped;
    }

    bool openWithState(TestToplevel& win, const std::function<void(xdg_toplevel*)>& setState, bool ssd = true)
    {
        return openUnmapped(win, setState, ssd) && commitAtConfigure(win);
    }

    /// The client gets 0x0 and answers with a size of its own (912x500). The frame is then inside the work area
    /// of its output, so the title bar is never above the top edge.
    bool answerZeroWithOwnSize(TestToplevel& win)
    {
        return win.lastConfigureWidth == 0 && win.lastConfigureHeight == 0
            && win.commitSize(client, comp, 912, 500, win.lastConfigureSerial) && onlyView() && onlyView()->mapped
            && onlyView()->geometry.width == 912 && onlyView()->geometry.height == 500 && frameInsideOwnOutput();
    }

    /// A null-buffer unmap, then a new initial commit (setState runs before it).
    bool unmapAndCommitAgain(TestToplevel& win, const std::function<void(xdg_toplevel*)>& setState = {})
    {
        wl_surface_attach(win.surface, nullptr, 0, 0);
        wl_surface_commit(win.surface);
        client.pump(comp);
        if (!onlyView() || onlyView()->mapped) {
            return false;
        }
        if (setState) {
            setState(win.toplevel);
        }
        const int before = win.configureCount;
        wl_surface_commit(win.surface);
        client.pump(comp);
        return win.configureCount > before;
    }

    /// Opens a normal window and gives it the geometry {100, 100, 400, 300}.
    bool openNormal(TestToplevel& win)
    {
        if (!win.create(client, comp, "app.normal", "Normal", 400, 300) || !onlyView()) {
            return false;
        }
        const bool placed = comp.setViewGeometry(onlyViewId(), kNormal);
        client.pump(comp);
        return placed && win.commitSize(client, comp, 400, 300, win.lastConfigureSerial)
            && onlyView()->geometry == kNormal;
    }

    static constexpr RectI kNormal{100, 100, 400, 300};
};

class TestPhase6Placement final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testXdgActivationV1()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        comp.setClockOverrideNs(1'000'000'000ULL);

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QVERIFY(client.activation != nullptr);

        TestToplevel winA;
        TestToplevel winB;
        QVERIFY(winA.create(client, comp, "app.a", "Window A", 400, 300));
        QVERIFY(winB.create(client, comp, "app.b", "Window B", 400, 300));
        QCOMPARE(comp.views().size(), std::size_t{2});

        QVERIFY(comp.stackingOrder().size() >= 2);
        const ViewId viewA = comp.stackingOrder().at(0);
        const ViewId viewB = comp.stackingOrder().at(1);
        comp.focusView(viewA);
        QCOMPARE(comp.activeView(), viewA);

        // Request an activation token and use it to activate winB.
        std::string receivedToken;
        xdg_activation_token_v1* tokenObj = xdg_activation_v1_get_activation_token(client.activation);
        static const xdg_activation_token_v1_listener kTokListener = {
            .done =
                [](void* data, xdg_activation_token_v1*, const char* token) {
                    *static_cast<std::string*>(data) = token ? token : "";
                },
        };
        xdg_activation_token_v1_add_listener(tokenObj, &kTokListener, &receivedToken);
        xdg_activation_token_v1_set_app_id(tokenObj, "app.b");
        xdg_activation_token_v1_set_surface(tokenObj, winA.surface);
        xdg_activation_token_v1_commit(tokenObj);
        client.pump(comp);

        QVERIFY(!receivedToken.empty());
        QCOMPARE(comp.xdgActivation().activeTokenCount(), std::size_t{1});

        xdg_activation_v1_activate(client.activation, receivedToken.c_str(), winB.surface);
        client.pump(comp);

        QCOMPARE(comp.activeView(), viewB);
        QCOMPARE(comp.xdgActivation().activeTokenCount(), std::size_t{0});

        // Reusing a consumed one-shot token does not change focus back to winA.
        xdg_activation_v1_activate(client.activation, receivedToken.c_str(), winA.surface);
        client.pump(comp);
        QCOMPARE(comp.activeView(), viewB);

        xdg_activation_token_v1_destroy(tokenObj);
        winB.destroy();
        winA.destroy();
        client.pump(comp);
    }

    void testXdgDialogIconAndForeign()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        TestClient clientA;
        TestClient clientB;
        QVERIFY(clientA.connect(comp.display().socketName(), comp));
        QVERIFY(clientB.connect(comp.display().socketName(), comp));
        QVERIFY(clientA.wmDialog != nullptr);
        QVERIFY(clientB.wmDialog != nullptr);
        QVERIFY(clientA.iconManager != nullptr);
        QVERIFY(clientA.iconSizesDone);
        QVERIFY(!clientA.advertisedIconSizes.empty());
        QVERIFY(clientA.exporter != nullptr);
        QVERIFY(clientB.importer != nullptr);

        TestToplevel parentWin;
        TestToplevel childWin;
        QVERIFY(parentWin.create(clientA, comp, "app.parent", "Parent", 600, 400));
        QVERIFY(childWin.create(clientB, comp, "app.child", "Child", 300, 200));

        QVERIFY(comp.stackingOrder().size() >= 2);
        const ViewId parentView = comp.stackingOrder().at(0);
        const ViewId childView = comp.stackingOrder().at(1);
        QVERIFY(comp.views().hot(parentView) != nullptr);
        QVERIFY(comp.views().hot(childView) != nullptr);
        const XdgToplevelId parentTl = comp.views().hot(parentView)->toplevel;
        const XdgToplevelId childTl = comp.views().hot(childView)->toplevel;
        QVERIFY(comp.xdgToplevels().hot(parentTl) != nullptr);
        QVERIFY(comp.xdgToplevels().hot(childTl) != nullptr);

        // 1. xdg_dialog_v1 has no effect on an unparented non-modal toplevel (toolkits like GTK4 attach it to every
        // normal window). Calling set_modal floats the view and marks it Dialog|Modal. Calling unset_modal clears
        // floating.
        xdg_dialog_v1* dlg = xdg_wm_dialog_v1_get_xdg_dialog(clientB.wmDialog, childWin.toplevel);
        clientB.pump(comp);

        QVERIFY(comp.xdgToplevels().hot(childTl)->isDialog);
        QVERIFY(!comp.xdgToplevels().hot(childTl)->isModal);
        QVERIFY(!comp.views().hot(childView)->floating);

        PhosphorHost host(&comp);
        auto preModalSnap = host.windowSnapshot(PhosphorHost::toWindowId(childView));
        QVERIFY(preModalSnap.has_value());
        QVERIFY(!PhosphorCompositor::hasRole(preModalSnap->role, PhosphorCompositor::WindowRoleFlags::Dialog));

        xdg_dialog_v1_set_modal(dlg);
        clientB.pump(comp);

        QVERIFY(comp.xdgToplevels().hot(childTl)->isDialog);
        QVERIFY(comp.xdgToplevels().hot(childTl)->isModal);
        QVERIFY(comp.views().hot(childView)->floating);

        auto snap = host.windowSnapshot(PhosphorHost::toWindowId(childView));
        QVERIFY(snap.has_value());
        QVERIFY(PhosphorCompositor::hasRole(snap->role, PhosphorCompositor::WindowRoleFlags::Dialog));
        QVERIFY(PhosphorCompositor::hasRole(snap->role, PhosphorCompositor::WindowRoleFlags::Modal));

        xdg_dialog_v1_unset_modal(dlg);
        clientB.pump(comp);
        QVERIFY(!comp.xdgToplevels().hot(childTl)->isModal);
        QVERIFY(!comp.views().hot(childView)->floating);
        auto postUnmodalSnap = host.windowSnapshot(PhosphorHost::toWindowId(childView));
        QVERIFY(postUnmodalSnap.has_value());
        QVERIFY(!PhosphorCompositor::hasRole(postUnmodalSnap->role, PhosphorCompositor::WindowRoleFlags::Dialog));
        QVERIFY(!PhosphorCompositor::hasRole(postUnmodalSnap->role, PhosphorCompositor::WindowRoleFlags::Modal));

        xdg_dialog_v1_destroy(dlg);
        clientB.pump(comp);
        QVERIFY(!comp.xdgToplevels().hot(childTl)->isDialog);

        // 1b. Native xdg_toplevel.set_parent promotes a non-modal xdg_dialog_v1 in either order and un-floats on clear.
        TestToplevel nativeChild;
        QVERIFY(nativeChild.create(clientA, comp, "app.nativeChild", "NativeChild", 300, 200));
        const ViewId nativeChildView = comp.stackingOrder().back();
        QVERIFY(comp.views().hot(nativeChildView) != nullptr);
        const XdgToplevelId nativeChildTl = comp.views().hot(nativeChildView)->toplevel;
        QVERIFY(comp.xdgToplevels().hot(nativeChildTl) != nullptr);

        // Order A: get_xdg_dialog first, then set_parent.
        xdg_dialog_v1* nativeDlgA = xdg_wm_dialog_v1_get_xdg_dialog(clientA.wmDialog, nativeChild.toplevel);
        clientA.pump(comp);
        QVERIFY(!comp.views().hot(nativeChildView)->floating);

        xdg_toplevel_set_parent(nativeChild.toplevel, parentWin.toplevel);
        clientA.pump(comp);
        QVERIFY(comp.views().hot(nativeChildView)->floating);
        auto nativeSnapA = host.windowSnapshot(PhosphorHost::toWindowId(nativeChildView));
        QVERIFY(nativeSnapA.has_value());
        QVERIFY(PhosphorCompositor::hasRole(nativeSnapA->role, PhosphorCompositor::WindowRoleFlags::Dialog));
        QVERIFY(PhosphorCompositor::hasRole(nativeSnapA->role, PhosphorCompositor::WindowRoleFlags::Transient));
        QVERIFY(!PhosphorCompositor::hasRole(nativeSnapA->role, PhosphorCompositor::WindowRoleFlags::Modal));

        xdg_toplevel_set_parent(nativeChild.toplevel, nullptr);
        clientA.pump(comp);
        QVERIFY(!comp.views().hot(nativeChildView)->floating);
        auto nativeClearedA = host.windowSnapshot(PhosphorHost::toWindowId(nativeChildView));
        QVERIFY(nativeClearedA.has_value());
        QVERIFY(!PhosphorCompositor::hasRole(nativeClearedA->role, PhosphorCompositor::WindowRoleFlags::Dialog));
        QVERIFY(!PhosphorCompositor::hasRole(nativeClearedA->role, PhosphorCompositor::WindowRoleFlags::Transient));
        xdg_dialog_v1_destroy(nativeDlgA);
        clientA.pump(comp);

        // Order B: set_parent first, then get_xdg_dialog, then destroy xdg_dialog_v1.
        xdg_toplevel_set_parent(nativeChild.toplevel, parentWin.toplevel);
        clientA.pump(comp);
        QVERIFY(!comp.views().hot(nativeChildView)->floating);

        xdg_dialog_v1* nativeDlgB = xdg_wm_dialog_v1_get_xdg_dialog(clientA.wmDialog, nativeChild.toplevel);
        clientA.pump(comp);
        QVERIFY(comp.views().hot(nativeChildView)->floating);
        auto nativeSnapB = host.windowSnapshot(PhosphorHost::toWindowId(nativeChildView));
        QVERIFY(nativeSnapB.has_value());
        QVERIFY(PhosphorCompositor::hasRole(nativeSnapB->role, PhosphorCompositor::WindowRoleFlags::Dialog));
        QVERIFY(PhosphorCompositor::hasRole(nativeSnapB->role, PhosphorCompositor::WindowRoleFlags::Transient));

        xdg_dialog_v1_destroy(nativeDlgB);
        clientA.pump(comp);
        QVERIFY(!comp.views().hot(nativeChildView)->floating);
        auto nativeClearedB = host.windowSnapshot(PhosphorHost::toWindowId(nativeChildView));
        QVERIFY(nativeClearedB.has_value());
        QVERIFY(!PhosphorCompositor::hasRole(nativeClearedB->role, PhosphorCompositor::WindowRoleFlags::Dialog));
        xdg_toplevel_set_parent(nativeChild.toplevel, nullptr);
        nativeChild.destroy();
        clientA.pump(comp);

        // 2. xdg_toplevel_icon_v1 name + square SHM buffer (double-buffered until wl_surface.commit).
        TestShmBuffer iconBuf;
        QVERIFY(iconBuf.create(clientA.shm, 32, 32));
        xdg_toplevel_icon_v1* icon = xdg_toplevel_icon_manager_v1_create_icon(clientA.iconManager);
        xdg_toplevel_icon_v1_set_name(icon, "utilities-terminal");
        xdg_toplevel_icon_v1_add_buffer(icon, iconBuf.buffer, 1);
        xdg_toplevel_icon_manager_v1_set_icon(clientA.iconManager, parentWin.toplevel, icon);
        clientA.pump(comp);

        const XdgToplevelCold* parentTlc = comp.xdgToplevels().cold(parentTl);
        QVERIFY(parentTlc != nullptr);
        QVERIFY(parentTlc->icon.name.empty());

        wl_surface_commit(parentWin.surface);
        clientA.pump(comp);
        parentTlc = comp.xdgToplevels().cold(parentTl);
        QVERIFY(parentTlc != nullptr);
        QCOMPARE(parentTlc->icon.name, std::string("utilities-terminal"));
        QCOMPARE(parentTlc->icon.buffers.size(), std::size_t{1});
        QCOMPARE(parentTlc->icon.buffers.front().scale, 1);
        QCOMPARE(parentTlc->icon.buffers.front().width, 32);
        QCOMPARE(parentTlc->icon.buffers.front().pixels.size(), std::size_t{32 * 32 * 4});
        xdg_toplevel_icon_v1_destroy(icon);

        // 3. xdg_foreign_v2 cross-client export, import, set_parent_of, and revocation.
        std::string exportedHandle;
        zxdg_exported_v2* exp = zxdg_exporter_v2_export_toplevel(clientA.exporter, parentWin.surface);
        static const zxdg_exported_v2_listener kExpListener = {
            .handle =
                [](void* data, zxdg_exported_v2*, const char* handle) {
                    *static_cast<std::string*>(data) = handle ? handle : "";
                },
        };
        zxdg_exported_v2_add_listener(exp, &kExpListener, &exportedHandle);
        clientA.pump(comp);
        QVERIFY(!exportedHandle.empty());
        QCOMPARE(comp.xdgForeign().exportedCount(), std::size_t{1});

        bool importedDestroyed = false;
        zxdg_imported_v2* imp = zxdg_importer_v2_import_toplevel(clientB.importer, exportedHandle.c_str());
        static const zxdg_imported_v2_listener kImpListener = {
            .destroyed =
                [](void* data, zxdg_imported_v2*) {
                    *static_cast<bool*>(data) = true;
                },
        };
        zxdg_imported_v2_add_listener(imp, &kImpListener, &importedDestroyed);
        xdg_dialog_v1* foreignDlg = xdg_wm_dialog_v1_get_xdg_dialog(clientB.wmDialog, childWin.toplevel);
        clientB.pump(comp);
        QVERIFY(!comp.views().hot(childView)->floating);

        zxdg_imported_v2_set_parent_of(imp, childWin.surface);
        clientB.pump(comp);

        QCOMPARE(comp.xdgToplevels().hot(childTl)->foreignParent, parentTl);
        QVERIFY(comp.views().hot(childView)->floating);
        auto childSnap = host.windowSnapshot(PhosphorHost::toWindowId(childView));
        QVERIFY(childSnap.has_value());
        QVERIFY(PhosphorCompositor::hasRole(childSnap->role, PhosphorCompositor::WindowRoleFlags::Dialog));
        QVERIFY(PhosphorCompositor::hasRole(childSnap->role, PhosphorCompositor::WindowRoleFlags::Transient));
        QVERIFY(!PhosphorCompositor::hasRole(childSnap->role, PhosphorCompositor::WindowRoleFlags::Modal));
        QVERIFY(!importedDestroyed);

        // Destroying exporter revokes foreign parent, notifies importer, and un-floats the dialog.
        zxdg_exported_v2_destroy(exp);
        clientA.pump(comp);
        clientB.pump(comp);
        QVERIFY(importedDestroyed);
        QVERIFY(!comp.xdgToplevels().hot(childTl)->foreignParent.isValid());
        QVERIFY(!comp.views().hot(childView)->floating);
        auto postRevokeSnap = host.windowSnapshot(PhosphorHost::toWindowId(childView));
        QVERIFY(postRevokeSnap.has_value());
        QVERIFY(!PhosphorCompositor::hasRole(postRevokeSnap->role, PhosphorCompositor::WindowRoleFlags::Dialog));

        xdg_dialog_v1_destroy(foreignDlg);
        zxdg_imported_v2_destroy(imp);
        childWin.destroy();
        parentWin.destroy();
        clientA.pump(comp);
        clientB.pump(comp);
    }

    void testLayoutTransactionAtomicAndTimeoutCrop()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        comp.setClockOverrideNs(10'000'000'000ULL);

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        TestToplevel winA;
        TestToplevel winB;
        QVERIFY(winA.create(client, comp, "app.a", "A", 600, 800));
        QVERIFY(winB.create(client, comp, "app.b", "B", 600, 800));

        QVERIFY(comp.stackingOrder().size() >= 2);
        const ViewId viewA = comp.stackingOrder().at(0);
        const ViewId viewB = comp.stackingOrder().at(1);
        QVERIFY(comp.setViewGeometry(viewA, RectI{0, 0, 600, 800}));
        QVERIFY(comp.setViewGeometry(viewB, RectI{600, 0, 600, 800}));
        client.pump(comp);

        // Transaction 1: resize winA -> 800x800 and winB -> 400x800 atomically.
        const std::array<LayoutTransactionTarget, 2> targets{
            LayoutTransactionTarget{viewA, RectI{0, 0, 800, 800}, /*resizing=*/true},
            LayoutTransactionTarget{viewB, RectI{800, 0, 400, 800}, /*resizing=*/true},
        };
        const std::uint64_t tx1 = comp.beginLayoutTransaction(targets);
        QVERIFY(tx1 != 0);
        QVERIFY(comp.layoutTransactions().hasActiveTransaction());
        client.pump(comp);

        QCOMPARE(winA.lastConfigureWidth, 800);
        QCOMPARE(winA.lastConfigureHeight, 800);
        QVERIFY(winA.lastConfigureResizing);
        QCOMPARE(winB.lastConfigureWidth, 400);
        QCOMPARE(winB.lastConfigureHeight, 800);

        // Only winA commits so far -> its commit MUST remain locked and neither view updates early!
        QVERIFY(winA.commitSize(client, comp, 800, 800, winA.lastConfigureSerial));
        comp.applyCommits();
        QVERIFY(comp.layoutTransactions().hasActiveTransaction());
        QCOMPARE(comp.views().hot(viewA)->geometry, RectI(0, 0, 600, 800));
        QCOMPARE(comp.views().hot(viewB)->geometry, RectI(600, 0, 600, 800));
        QCOMPARE(comp.surfaces().hot(comp.views().hot(viewA)->surface)->committed.surfaceWidth, 600);

        // Now winB commits -> BOTH update atomically in the exact same turn!
        QVERIFY(winB.commitSize(client, comp, 400, 800, winB.lastConfigureSerial));
        QVERIFY(!comp.layoutTransactions().hasActiveTransaction());
        QCOMPARE(comp.layoutTransactions().completedCount(), std::uint64_t{1});
        QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{0});
        QCOMPARE(comp.views().hot(viewA)->geometry, RectI(0, 0, 800, 800));
        QCOMPARE(comp.views().hot(viewB)->geometry, RectI(800, 0, 400, 800));
        QCOMPARE(comp.surfaces().hot(comp.views().hot(viewA)->surface)->committed.surfaceWidth, 800);
        QCOMPARE(comp.surfaces().hot(comp.views().hot(viewB)->surface)->committed.surfaceWidth, 400);

        // Transaction 2: winA commits on time, winB stalls past 200 ms deadline -> cropped, not stretched!
        const std::array<LayoutTransactionTarget, 2> targets2{
            LayoutTransactionTarget{viewA, RectI{0, 0, 1000, 800}, /*resizing=*/true},
            LayoutTransactionTarget{viewB, RectI{1000, 0, 200, 800}, /*resizing=*/true},
        };
        const std::uint64_t tx2 = comp.beginLayoutTransaction(targets2);
        QVERIFY(tx2 != 0);
        client.pump(comp);

        QVERIFY(winA.commitSize(client, comp, 1000, 800, winA.lastConfigureSerial));
        comp.applyCommits();
        QVERIFY(comp.layoutTransactions().hasActiveTransaction());

        // Advance clock 250 ms past deadline.
        comp.setClockOverrideNs(10'250'000'000ULL);
        comp.applyCommits();
        QVERIFY(!comp.layoutTransactions().hasActiveTransaction());
        QCOMPARE(comp.layoutTransactions().completedCount(), std::uint64_t{2});
        QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{1});

        QCOMPARE(comp.views().hot(viewA)->geometry, RectI(0, 0, 1000, 800));
        QVERIFY(!comp.views().hot(viewA)->croppedLateClient);
        QCOMPARE(comp.views().hot(viewB)->geometry, RectI(1000, 0, 200, 800));
        QVERIFY(comp.views().hot(viewB)->croppedLateClient);
        QVERIFY(
            hasNodeFlag(comp.scene().hot(comp.surfaces().hot(comp.views().hot(viewB)->surface)->containerNode)->flags,
                        NodeFlags::ClipChildren));

        // Verify Scene::flatten crops winB's 400x800 surface to 200x800 with srcUv.u1 == 0.5 (zero stretching!).
        auto drawList = comp.frameArena().makeVector<DrawListEntry>(16);
        comp.scene().flattenAll(drawList);
        bool foundCroppedB = false;
        for (const DrawListEntry& e : drawList) {
            if (e.view == viewB && e.kind == NodeKind::Surface) {
                foundCroppedB = true;
                QCOMPARE(e.globalGeometry, RectI(1000, 0, 200, 800));
                QVERIFY(std::abs(e.srcUv[0] - 0.0f) < 1e-4f);
                QVERIFY(std::abs(e.srcUv[2] - 0.5f) < 1e-4f);
            }
        }
        QVERIFY(foundCroppedB);

        // Once late client winB catches up, crop flag clears cleanly.
        QVERIFY(winB.commitSize(client, comp, 200, 800, winB.lastConfigureSerial));
        QVERIFY(!comp.views().hot(viewB)->croppedLateClient);
        QVERIFY(
            !hasNodeFlag(comp.scene().hot(comp.surfaces().hot(comp.views().hot(viewB)->surface)->containerNode)->flags,
                         NodeFlags::ClipChildren));

        winB.destroy();
        winA.destroy();
        client.pump(comp);
    }

    void testLiveInteractiveResizeTiledAtomicTransaction()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        comp.setClockOverrideNs(20'000'000'000ULL);

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-resize");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        // Put OUT-1 into deterministic autotile mode through EngineRuntime's real settings/layout router.
        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        QVERIFY(rt->settings() != nullptr);
        QVERIFY(rt->layoutManager() != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
        QVERIFY(autotile != nullptr);
        auto* algoReg = autotile->algorithmRegistry();
        QVERIFY(algoReg != nullptr);
        algoReg->registerAlgorithm(QStringLiteral("p6-test-split"), new DeterministicSplitAlgorithm(algoReg));
        rt->settings()->setAutotileEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(),
                                              QStringLiteral("autotile:p6-test-split"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        TestToplevel winA;
        TestToplevel winB;
        QVERIFY(winA.create(client, comp, "app.a", "Left", 600, 800));
        QVERIFY(winB.create(client, comp, "app.b", "Right", 600, 800));
        QCoreApplication::processEvents();
        client.pump(comp);

        QVERIFY(comp.stackingOrder().size() >= 2);
        const ViewId viewA = comp.stackingOrder().at(0);
        const ViewId viewB = comp.stackingOrder().at(1);
        QCoreApplication::processEvents();
        client.pump(comp);
        if (winA.lastConfigureWidth > 0 && winA.lastConfigureHeight > 0) {
            QVERIFY(winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight,
                                    winA.lastConfigureSerial));
        }
        if (winB.lastConfigureWidth > 0 && winB.lastConfigureHeight > 0) {
            QVERIFY(winB.commitSize(client, comp, winB.lastConfigureWidth, winB.lastConfigureHeight,
                                    winB.lastConfigureSerial));
        }
        const int initialWidthA = comp.views().hot(viewA)->geometry.width;
        const int initialWidthB = comp.views().hot(viewB)->geometry.width;
        QVERIFY(initialWidthA > 0 && initialWidthB > 0);
        const int initialSumWidth = initialWidthA + initialWidthB;

        // Start interactive resize drag on winA's right edge.
        comp.injectPointerMotionAbsolute(100, static_cast<double>(initialWidthA), 400.0);
        comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(comp.beginInteractiveResize(viewA, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        QVERIFY(comp.interactiveGrab().handledByPlacement);

        // Step 1, Step 2, Step 3 -> 1 atomic LayoutTransaction per pointer step!
        const std::uint64_t txBefore = placement.interactiveResizeTransactionsStarted();
        for (int dx : {40, 100, 160}) {
            comp.injectPointerMotionAbsolute(static_cast<std::uint32_t>(110 + dx),
                                             static_cast<double>(initialWidthA + dx), 400.0);
            client.pump(comp);
            QVERIFY(winA.lastConfigureWidth > initialWidthA);
            QVERIFY(winB.lastConfigureWidth < initialWidthB);
            QVERIFY(winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight,
                                    winA.lastConfigureSerial));
            QVERIFY(winB.commitSize(client, comp, winB.lastConfigureWidth, winB.lastConfigureHeight,
                                    winB.lastConfigureSerial));
        }
        QCOMPARE(placement.interactiveResizeTransactionsStarted() - txBefore, std::uint64_t{3});
        QVERIFY(comp.views().hot(viewA)->geometry.width > initialWidthA);
        QVERIFY(comp.views().hot(viewB)->geometry.width < initialWidthB);
        QCOMPARE(comp.views().hot(viewA)->geometry.width + comp.views().hot(viewB)->geometry.width, initialSumWidth);

        // Release button commits the interactive resize session.
        comp.injectPointerButton(300, BTN_LEFT, false);
        QCoreApplication::processEvents();
        client.pump(comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QVERIFY(!comp.views().hot(viewA)->interactiveResizing);

        // Start a second drag and cancel with Escape -> pre-resize geometries restore atomically.
        const int committedWidthA = comp.views().hot(viewA)->geometry.width;
        const int committedWidthB = comp.views().hot(viewB)->geometry.width;
        comp.injectPointerMotionAbsolute(310, static_cast<double>(committedWidthA), 400.0);
        comp.injectPointerButton(311, BTN_LEFT, true);
        QVERIFY(comp.beginInteractiveResize(viewA, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        comp.injectPointerMotionAbsolute(320, static_cast<double>(committedWidthA - 100), 400.0);
        client.pump(comp);
        QVERIFY(
            winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight, winA.lastConfigureSerial));
        QVERIFY(
            winB.commitSize(client, comp, winB.lastConfigureWidth, winB.lastConfigureHeight, winB.lastConfigureSerial));
        QVERIFY(comp.views().hot(viewA)->geometry.width < committedWidthA);
        const int midDragWidthB = comp.views().hot(viewB)->geometry.width;
        QVERIFY(midDragWidthB > committedWidthB);

        // A mid-drag retile on the resized output must not snap sibling tiles back to pre-drag width.
        QVERIFY(rt->tilingService() != nullptr);
        QSignalSpy tileSpy(rt->tilingService(), &PhosphorEngineRuntime::TilingService::windowsTileRequested);
        const int winBConfiguresBeforeRetile = winB.configureCount;
        autotile->retile(QStringLiteral("OUT-1"));
        QCoreApplication::processEvents();
        client.pump(comp);
        QVERIFY(tileSpy.count() >= 1);
        QCOMPARE(winB.configureCount, winBConfiguresBeforeRetile);
        QCOMPARE(comp.views().hot(viewB)->geometry.width, midDragWidthB);

        comp.injectKey(330, KEY_ESC, true);
        comp.injectKey(331, KEY_ESC, false);
        QCoreApplication::processEvents();
        client.pump(comp);
        QVERIFY(
            winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight, winA.lastConfigureSerial));
        QVERIFY(
            winB.commitSize(client, comp, winB.lastConfigureWidth, winB.lastConfigureHeight, winB.lastConfigureSerial));
        QCOMPARE(wl_display_get_error(client.display), 0);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QCOMPARE(comp.views().hot(viewA)->geometry.width, committedWidthA);
        QCOMPARE(comp.views().hot(viewB)->geometry.width, committedWidthB);

        winB.destroy();
        winA.destroy();
        client.pump(comp);
    }

    void testScrollingPlacementEndToEnd()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId out1 = comp.outputs().ids().front();

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-scrolling");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        QVERIFY(rt->settings() != nullptr);
        QVERIFY(rt->layoutManager() != nullptr);
        auto* scrollService = rt->scrollingService();
        QVERIFY(scrollService != nullptr);
        auto* tilingService = rt->tilingService();
        QVERIFY(tilingService != nullptr);
        auto* scrollEngine = qobject_cast<PhosphorScrollEngine::ScrollEngine*>(rt->scrollEngine());
        QVERIFY(scrollEngine != nullptr);

        // Enable scrolling mode on OUT-1 with 50% default column width so 3 columns overflow the 1200 px viewport.
        rt->settings()->setScrollingEnabled(true);
        rt->settings()->setScrollingDefaultColumnWidthKind(0); // Proportion
        rt->settings()->setScrollingDefaultColumnWidthValue(0.5);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(), QStringLiteral("scrolling:"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(scrollEngine->isActiveOnScreen(QStringLiteral("OUT-1")));
        QVERIFY(scrollService->scrollingScreens().contains(QStringLiteral("OUT-1")));

        // Verify PlacementIpcTarget::status reports scrolling state accurately.
        PlacementIpcTarget placementTarget(&comp, &placement);
        const QVariantMap ipcStatus = placementTarget.status();
        QVERIFY(ipcStatus.value(QStringLiteral("running")).toBool());
        QVERIFY(ipcStatus.value(QStringLiteral("scrollingEnabled")).toBool());
        QVERIFY(ipcStatus.value(QStringLiteral("scrollingScreens")).toStringList().contains(QStringLiteral("OUT-1")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        TestToplevel winA;
        TestToplevel winB;
        TestToplevel winC;

        // Track last acked configure serial per window so every fresh configure commits cleanly.
        std::uint32_t ackedA = 0;
        std::uint32_t ackedB = 0;
        std::uint32_t ackedC = 0;
        const auto settleClients = [&]() -> bool {
            for (int round = 0; round < 6; ++round) {
                QCoreApplication::processEvents();
                client.pump(comp);
                bool anyCommitted = false;
                auto syncOne = [&](TestToplevel& w, std::uint32_t& lastAcked) -> bool {
                    if (!w.toplevel || w.lastConfigureSerial == 0 || w.lastConfigureSerial == lastAcked) {
                        return true;
                    }
                    const std::int32_t cw = w.lastConfigureWidth > 0 ? w.lastConfigureWidth : w.shmBuf.width;
                    const std::int32_t ch = w.lastConfigureHeight > 0 ? w.lastConfigureHeight : w.shmBuf.height;
                    if (cw <= 0 || ch <= 0) {
                        return false;
                    }
                    const std::uint32_t serial = w.lastConfigureSerial;
                    if (!w.commitSize(client, comp, cw, ch, serial)) {
                        return false;
                    }
                    lastAcked = serial;
                    anyCommitted = true;
                    return true;
                };
                if (!syncOne(winA, ackedA) || !syncOne(winB, ackedB) || !syncOne(winC, ackedC)) {
                    return false;
                }
                comp.applyCommits();
                if (!anyCommitted && !comp.layoutTransactions().hasActiveTransaction()) {
                    return true;
                }
            }
            return !comp.layoutTransactions().hasActiveTransaction();
        };

        const auto parseStrip = [&]() -> QJsonObject {
            return QJsonDocument::fromJson(scrollService->stripModelJson(QStringLiteral("OUT-1")).toUtf8()).object();
        };

        // 1. Open three real Wayland clients -> 3 columns along the horizontal strip.
        QVERIFY(winA.create(client, comp, "app.scroll.a", "Col A", 500, 400));
        QVERIFY(settleClients());

        QVERIFY(winB.create(client, comp, "app.scroll.b", "Col B", 500, 400));
        QVERIFY(settleClients());

        QVERIFY(winC.create(client, comp, "app.scroll.c", "Col C", 500, 400));
        QVERIFY(settleClients());

        QCOMPARE(comp.views().size(), std::size_t{3});
        QCOMPARE(comp.stackingOrder().size(), std::size_t{3});
        const ViewId viewA = comp.stackingOrder().at(0);
        const ViewId viewB = comp.stackingOrder().at(1);
        const ViewId viewC = comp.stackingOrder().at(2);
        const auto canonicalIdFor = [&](ViewId vid) -> QString {
            const ViewCold* const vc = comp.views().cold(vid);
            if (!vc) {
                return {};
            }
            const QString stableId = QString::fromStdString(vc->stableId);
            const QString appId = QString::fromStdString(vc->appId);
            return appId.isEmpty() ? stableId : (appId + QLatin1Char('|') + stableId);
        };
        const QString canonB = canonicalIdFor(viewB);
        const QString canonC = canonicalIdFor(viewC);

        QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{0});
        QVERIFY(comp.layoutTransactions().completedCount() >= 3);

        const QJsonObject initialStrip = parseStrip();
        QCOMPARE(initialStrip.value(QLatin1String("axis")).toInt(-1), 0); // Horizontal
        const QJsonArray initialCols = initialStrip.value(QLatin1String("columns")).toArray();
        QCOMPARE(initialCols.size(), 3);
        QVERIFY(initialStrip.value(QLatin1String("stripExtentPx")).toInt() > 1200);

        const QJsonArray visibleTiles =
            QJsonDocument::fromJson(scrollService->visibleStripJson(QStringLiteral("OUT-1")).toUtf8()).array();
        QVERIFY(!visibleTiles.isEmpty());

        // Three 50% columns overflow the 1200 px output, so at least one column parks off-screen.
        const RectI outBounds{0, 0, 1200, 800};
        auto isOnScreen = [&](ViewId vid) {
            const ViewHot* const vh = comp.views().hot(vid);
            return vh && !vh->geometry.intersected(outBounds).isEmpty();
        };
        const int onScreenCount =
            (isOnScreen(viewA) ? 1 : 0) + (isOnScreen(viewB) ? 1 : 0) + (isOnScreen(viewC) ? 1 : 0);
        QVERIFY(onScreenCount >= 1);
        QVERIFY(onScreenCount < 3);

        // Build an output frame plan and verify parked off-screen scrolling columns are culled from draws.
        comp.damageAllOutputs();
        OutputFramePlan framePlan(std::pmr::get_default_resource());
        comp.buildOutputPlan(out1, /*bufferKey=*/1, framePlan);
        const auto surfaceInPlan = [&](ViewId vid) {
            const SurfaceId sid = comp.views().hot(vid)->surface;
            for (const QuadDrawItem& item : framePlan.draws) {
                if (item.surface == sid) {
                    return true;
                }
            }
            return false;
        };
        for (ViewId vid : {viewA, viewB, viewC}) {
            QCOMPARE(surfaceInPlan(vid), isOnScreen(vid));
        }

        // 2. Column navigation (focusColumnAt / focusColumn) pans strip and moves Wayland focus atomically.
        scrollService->focusColumnAt(QStringLiteral("OUT-1"), 0);
        QVERIFY(settleClients());
        QCOMPARE(parseStrip().value(QLatin1String("activeColumn")).toInt(-1), 0);
        QCOMPARE(comp.activeView(), viewA);
        QVERIFY(isOnScreen(viewA));
        QVERIFY(!isOnScreen(viewC));

        scrollService->focusColumn(QStringLiteral("OUT-1"), +1);
        QVERIFY(settleClients());
        QCOMPARE(parseStrip().value(QLatin1String("activeColumn")).toInt(-1), 1);
        QCOMPARE(comp.activeView(), viewB);
        QVERIFY(isOnScreen(viewB));

        scrollService->focusColumn(QStringLiteral("OUT-1"), +1);
        QVERIFY(settleClients());
        QCOMPARE(parseStrip().value(QLatin1String("activeColumn")).toInt(-1), 2);
        QCOMPARE(comp.activeView(), viewC);
        QVERIFY(isOnScreen(viewC));
        QVERIFY(!isOnScreen(viewA));

        // 3. Detached view pan (scrollViewByPx) moves viewport without stealing keyboard focus.
        const int viewOffsetBeforePan = parseStrip().value(QLatin1String("viewOffsetPx")).toInt();
        scrollService->scrollViewByPx(QStringLiteral("OUT-1"), -200);
        QVERIFY(settleClients());
        QVERIFY(parseStrip().value(QLatin1String("viewOffsetPx")).toInt() < viewOffsetBeforePan);
        QCOMPARE(comp.activeView(), viewC);

        // 4. Column reorder (moveColumnTo) moves column 2 (viewC) to index 0 and keeps it focused.
        scrollService->moveColumnTo(QStringLiteral("OUT-1"), 2, 0);
        QVERIFY(settleClients());
        const QJsonObject reorderedStrip = parseStrip();
        QCOMPARE(reorderedStrip.value(QLatin1String("activeColumn")).toInt(-1), 0);
        const QJsonArray col0Tiles = reorderedStrip.value(QLatin1String("columns"))
                                         .toArray()
                                         .at(0)
                                         .toObject()
                                         .value(QLatin1String("tiles"))
                                         .toArray();
        QCOMPARE(col0Tiles.size(), 1);
        QVERIFY(col0Tiles.at(0)
                    .toObject()
                    .value(QLatin1String("windowId"))
                    .toString()
                    .endsWith(QString::fromStdString(comp.views().cold(viewC)->stableId)));
        QCOMPARE(comp.activeView(), viewC);
        QVERIFY(isOnScreen(viewC));

        // 5. Column sizing (setColumnWidthProportion, toggleMaximizeColumn, toggleMaximizeToEdges).
        scrollService->setColumnWidthProportion(QStringLiteral("OUT-1"), 0.75);
        QVERIFY(settleClients());
        const int width75 = comp.views().hot(viewC)->geometry.width;
        QVERIFY(width75 > 800 && width75 <= 920);

        QVERIFY(scrollService->toggleMaximizeColumn(QStringLiteral("OUT-1"), QString()));
        QVERIFY(settleClients());
        QVERIFY(comp.views().hot(viewC)->geometry.width > width75);
        QVERIFY(scrollService->toggleMaximizeColumn(QStringLiteral("OUT-1"), QString()));
        QVERIFY(settleClients());
        QCOMPARE(comp.views().hot(viewC)->geometry.width, width75);

        QVERIFY(scrollService->toggleMaximizeToEdges(QStringLiteral("OUT-1"), QString()));
        QVERIFY(settleClients());
        QVERIFY(scrollEngine->isMaximizedToEdges(canonC));
        QCOMPARE(comp.views().hot(viewC)->geometry, RectI(0, 0, 1200, 800));
        QVERIFY(scrollService->toggleMaximizeToEdges(QStringLiteral("OUT-1"), QString()));
        QVERIFY(settleClients());
        QVERIFY(!scrollEngine->isMaximizedToEdges(canonC));
        QCOMPARE(comp.views().hot(viewC)->geometry.width, width75);

        // 6. Live interactive resize on a scrolling column (commit + Escape cancel).
        const RectI beforeResizeC = comp.views().hot(viewC)->geometry;
        comp.injectPointerMotionAbsolute(400, static_cast<double>(beforeResizeC.x + beforeResizeC.width), 400.0);
        comp.injectPointerButton(401, BTN_LEFT, true);
        QVERIFY(comp.beginInteractiveResize(viewC, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        QVERIFY(comp.interactiveGrab().handledByPlacement);

        const std::uint64_t resizeTxBefore = placement.interactiveResizeTransactionsStarted();
        std::uint32_t motionTs = 410;
        for (int dx : {-60, -120}) {
            motionTs += 10;
            comp.injectPointerMotionAbsolute(motionTs, static_cast<double>(beforeResizeC.x + beforeResizeC.width + dx),
                                             400.0);
            QVERIFY(settleClients());
        }
        QCOMPARE(placement.interactiveResizeTransactionsStarted() - resizeTxBefore, std::uint64_t{2});
        QVERIFY(comp.views().hot(viewC)->geometry.width < beforeResizeC.width);
        comp.injectPointerButton(450, BTN_LEFT, false);
        QVERIFY(settleClients());
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        const int committedScrollWidthC = comp.views().hot(viewC)->geometry.width;
        QVERIFY(committedScrollWidthC < beforeResizeC.width);

        // Second drag cancelled with Escape restores committed width atomically.
        const RectI afterCommitC = comp.views().hot(viewC)->geometry;
        comp.injectPointerMotionAbsolute(460, static_cast<double>(afterCommitC.x + afterCommitC.width), 400.0);
        comp.injectPointerButton(461, BTN_LEFT, true);
        QVERIFY(comp.beginInteractiveResize(viewC, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        comp.injectPointerMotionAbsolute(470, static_cast<double>(afterCommitC.x + afterCommitC.width - 100), 400.0);
        QVERIFY(settleClients());
        QVERIFY(comp.views().hot(viewC)->geometry.width < committedScrollWidthC);
        comp.injectKey(480, KEY_ESC, true);
        comp.injectKey(481, KEY_ESC, false);
        QVERIFY(settleClients());
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QCOMPARE(comp.views().hot(viewC)->geometry.width, committedScrollWidthC);
        comp.injectPointerButton(482, BTN_LEFT, false);
        QVERIFY(settleClients());

        // 7. Stacked & tabbed column (consumeWindowIntoColumn -> toggleColumnTabbed -> cycleTab -> expel).
        scrollEngine->consumeWindowIntoColumn(QStringLiteral("OUT-1"));
        QVERIFY(settleClients());
        QCOMPARE(parseStrip().value(QLatin1String("columns")).toArray().size(), 2);
        QCOMPARE(parseStrip()
                     .value(QLatin1String("columns"))
                     .toArray()
                     .at(0)
                     .toObject()
                     .value(QLatin1String("tiles"))
                     .toArray()
                     .size(),
                 2);

        scrollEngine->toggleColumnTabbed(QStringLiteral("OUT-1"));
        QVERIFY(settleClients());
        QCOMPARE(parseStrip()
                     .value(QLatin1String("columns"))
                     .toArray()
                     .at(0)
                     .toObject()
                     .value(QLatin1String("display"))
                     .toInt(-1),
                 1); // ColumnDisplay::Tabbed
        // The newly consumed tile (viewA) is on-screen. The hidden tab (viewC) parks off-screen.
        QCOMPARE(comp.activeView(), viewA);
        QVERIFY(isOnScreen(viewA));
        QVERIFY(!isOnScreen(viewC));

        scrollEngine->cycleTab(+1, QStringLiteral("OUT-1"));
        QVERIFY(settleClients());
        QCOMPARE(comp.activeView(), viewC);
        QVERIFY(isOnScreen(viewC));
        QVERIFY(!isOnScreen(viewA));

        scrollEngine->expelWindowFromColumn(QStringLiteral("OUT-1"));
        QVERIFY(settleClients());
        QCOMPARE(parseStrip().value(QLatin1String("columns")).toArray().size(), 3);

        // 8. Own-fullscreen hold: fullscreen scrolling window keeps full output geometry across strip relayouts
        // and returns cleanly to its post-pan live strip slot on exit.
        scrollService->focusColumnAt(QStringLiteral("OUT-1"), 0);
        QVERIFY(settleClients());
        const RectI preFullscreenC = comp.views().hot(viewC)->geometry;
        QVERIFY(isOnScreen(viewC));
        QVERIFY(comp.setViewFullscreen(viewC, true));
        QVERIFY(settleClients());
        QVERIFY(scrollEngine->isFullscreenHeld(canonC));
        QCOMPARE(comp.views().hot(viewC)->geometry, RectI(0, 0, 1200, 800));

        // Relayout / scroll while viewC is fullscreen must NOT clobber its fullscreen geometry.
        scrollService->focusColumnAt(QStringLiteral("OUT-1"), 2);
        QVERIFY(settleClients());
        QCOMPARE(comp.views().hot(viewC)->geometry, RectI(0, 0, 1200, 800));
        QVERIFY(comp.isViewFullscreen(viewC));

        // Exiting fullscreen releases the hold and moves viewC to its post-pan strip rect (not stale preFullscreenC).
        QVERIFY(comp.setViewFullscreen(viewC, false));
        QVERIFY(settleClients());
        QVERIFY(!scrollEngine->isFullscreenHeld(canonC));
        QVERIFY(comp.views().hot(viewC)->geometry != RectI(0, 0, 1200, 800));
        QVERIFY(comp.views().hot(viewC)->geometry != preFullscreenC);

        // Floating a scrolling window while fullscreen-held must remain floating on fullscreen exit.
        scrollService->focusColumnAt(QStringLiteral("OUT-1"), 2);
        QVERIFY(settleClients());
        QVERIFY(comp.setViewFullscreen(viewB, true));
        QVERIFY(settleClients());
        QVERIFY(scrollEngine->isFullscreenHeld(canonB));
        QVERIFY(placementTarget.toggleFloat(QString::fromStdString(comp.views().cold(viewB)->stableId)));
        QVERIFY(settleClients());
        QVERIFY(comp.views().hot(viewB)->floating);
        QVERIFY(scrollEngine->isWindowFloatingInScroll(canonB));
        QVERIFY(comp.setViewFullscreen(viewB, false));
        QVERIFY(settleClients());
        QVERIFY(comp.views().hot(viewB)->floating);
        QVERIFY(scrollEngine->isWindowFloatingInScroll(canonB));
        QCOMPARE(parseStrip().value(QLatin1String("columns")).toArray().size(), 2);

        // 9. Unfloat restores slot. Closing windows cleans strip and tilingService cache.
        QVERIFY(placementTarget.toggleFloat(QString::fromStdString(comp.views().cold(viewB)->stableId)));
        QVERIFY(settleClients());
        QVERIFY(!comp.views().hot(viewB)->floating);
        QVERIFY(!scrollEngine->isWindowFloatingInScroll(canonB));
        QCOMPARE(parseStrip().value(QLatin1String("columns")).toArray().size(), 3);
        QCOMPARE(comp.layoutTransactions().timedOutCount(), std::uint64_t{0});

        // 9a. Linked columns: link columns 0 and 1, verify stripModelJson link ids and
        // scrollColumnGroups replay map, then unlink cleanly.
        scrollService->focusColumnAt(QStringLiteral("OUT-1"), 0);
        QVERIFY(settleClients());
        scrollService->setColumnWidthProportion(QStringLiteral("OUT-1"), 0.35);
        QVERIFY(settleClients());
        scrollService->focusColumnAt(QStringLiteral("OUT-1"), 1);
        QVERIFY(settleClients());
        scrollService->setColumnWidthProportion(QStringLiteral("OUT-1"), 0.35);
        QVERIFY(settleClients());
        scrollService->focusColumnAt(QStringLiteral("OUT-1"), 0);
        QVERIFY(settleClients());
        QVERIFY(scrollService->linkColumn(QString(), +1));
        QVERIFY(settleClients());
        const QJsonArray linkedCols = parseStrip().value(QLatin1String("columns")).toArray();
        QCOMPARE(linkedCols.size(), 3);
        const int linkId = linkedCols.at(0).toObject().value(QLatin1String("link")).toInt(0);
        QVERIFY(linkId > 0);
        QCOMPARE(linkedCols.at(1).toObject().value(QLatin1String("link")).toInt(0), linkId);
        QCOMPARE(linkedCols.at(2).toObject().value(QLatin1String("link")).toInt(-1), 0);
        QVERIFY(scrollService->scrollColumnGroups().contains(QStringLiteral("OUT-1")));
        QVERIFY(scrollService->unlinkColumn(QString()));
        QVERIFY(settleClients());
        const QJsonArray unlinkedCols = parseStrip().value(QLatin1String("columns")).toArray();
        QCOMPARE(unlinkedCols.size(), 3);
        QCOMPARE(unlinkedCols.at(0).toObject().value(QLatin1String("link")).toInt(-1), 0);
        QCOMPARE(unlinkedCols.at(1).toObject().value(QLatin1String("link")).toInt(-1), 0);
        QCOMPARE(unlinkedCols.at(2).toObject().value(QLatin1String("link")).toInt(-1), 0);
        QVERIFY(scrollService->scrollColumnGroups().isEmpty());

        // Destroy winC normally and winB while fullscreen-held. Both must vanish from strip and cached tiles.
        winC.destroy();
        QVERIFY(settleClients());
        QCOMPARE(parseStrip().value(QLatin1String("columns")).toArray().size(), 2);
        QVERIFY(!tilingService->currentTilesJson(QStringLiteral("OUT-1")).contains(canonC));

        QVERIFY(comp.setViewFullscreen(viewB, true));
        QVERIFY(settleClients());
        QVERIFY(scrollEngine->isFullscreenHeld(canonB));
        winB.destroy();
        QVERIFY(settleClients());
        QCOMPARE(parseStrip().value(QLatin1String("columns")).toArray().size(), 1);
        QVERIFY(!tilingService->currentTilesJson(QStringLiteral("OUT-1")).contains(canonB));

        winA.destroy();
        QVERIFY(settleClients());
        QCOMPARE(parseStrip().value(QLatin1String("columns")).toArray().size(), 0);
        QCOMPARE(comp.views().size(), std::size_t{0});
    }

    void testPhosphorHostAndIpcTargets()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{
            OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .x = 0, .y = 0, .scale = 1.0},
            OutputSpec{.name = "OUT-2", .width = 1280, .height = 720, .x = 1280, .y = 0, .scale = 1.0},
        };
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-ipc");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        MockHostObserver hostObs;
        placement.host()->addObserver(&hostObs);
        auto removeObsGuard = qScopeGuard([&placement, &hostObs]() {
            placement.host()->removeObserver(&hostObs);
        });

        // Verify per-output timers on PhosphorHost.
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId out1 = comp.outputs().ids().front();
        const auto token = placement.host()->scheduleOutputTimer(PhosphorHost::toOutputId(out1), 1);
        QVERIFY(token.isValid());
        QTRY_COMPARE(hostObs.timerFiredCount, 1);
        QCOMPARE(hostObs.lastFiredToken, token);

        // Register windows, workspaces, placement IPC targets on IpcRouter.
        PhosphorIpc::IpcRouter router;
        WindowsIpcTarget windowsTarget(&comp, &placement, &router);
        WorkspacesIpcTarget workspacesTarget(&comp, &placement, &router);
        PlacementIpcTarget placementTarget(&comp, &placement);
        QVERIFY(router.registerTarget(QStringLiteral("windows"), &windowsTarget));
        QVERIFY(router.registerTarget(QStringLiteral("workspaces"), &workspacesTarget));
        QVERIFY(router.registerTarget(QStringLiteral("placement"), &placementTarget));
        auto unregisterTargets = qScopeGuard([&router]() {
            router.unregisterTarget(QStringLiteral("placement"));
            router.unregisterTarget(QStringLiteral("workspaces"));
            router.unregisterTarget(QStringLiteral("windows"));
        });

        const QString sockPath = runtimeDir.dir.filePath(QStringLiteral("p6-ipc.sock"));
        QVERIFY(router.start(sockPath));
        auto stopRouter = qScopeGuard([&router]() {
            router.stop();
        });

        // Connect a subscriber socket to verify workspaceChanged and windowOpened broadcasts.
        QLocalSocket sub;
        sub.connectToServer(sockPath);
        QVERIFY(sub.waitForConnected(2000));
        sub.write("{\"id\":1,\"type\":\"subscribe\",\"target\":\"windows\",\"signal\":\"windowOpened\"}\n");
        sub.write("{\"id\":2,\"type\":\"subscribe\",\"target\":\"workspaces\",\"signal\":\"workspaceChanged\"}\n");
        QVERIFY(sub.waitForBytesWritten(2000));
        QCoreApplication::processEvents();
        QTRY_VERIFY(router.hasSubscribers(QStringLiteral("windows"), QStringLiteral("windowOpened")));
        QTRY_VERIFY(router.hasSubscribers(QStringLiteral("workspaces"), QStringLiteral("workspaceChanged")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "org.example.demo", "Demo App", 500, 350));
        QCOMPARE(hostObs.addedCount, 1);

        // Query windows.list via router.invoke().
        const QVariantList winList = router.invoke(QStringLiteral("windows"), QStringLiteral("list"), {}).toList();
        QCOMPARE(winList.size(), 1);
        const QVariantMap winInfo = winList.first().toMap();
        const QString stableId = winInfo.value(QStringLiteral("stableId")).toString();
        QCOMPARE(winInfo.value(QStringLiteral("appId")).toString(), QStringLiteral("org.example.demo"));
        QCOMPARE(winInfo.value(QStringLiteral("title")).toString(), QStringLiteral("Demo App"));

        // Workspaces IPC: create workspace 2, move window there, activate workspace 2.
        const QVariantMap ws2 =
            router.invoke(QStringLiteral("workspaces"), QStringLiteral("create"), {QStringLiteral("Dev")}).toMap();
        QCOMPARE(ws2.value(QStringLiteral("number")).toInt(), 2);
        QVERIFY(
            router.invoke(QStringLiteral("windows"), QStringLiteral("moveToWorkspace"), {stableId, QStringLiteral("2")})
                .toBool());
        QVERIFY(
            router.invoke(QStringLiteral("workspaces"), QStringLiteral("activate"), {QStringLiteral("2")}).toBool());
        QCOMPARE(comp.workspaces().hot(comp.activeWorkspace())->number, 2u);

        // Windows IPC: setFloating, setFullscreen, moveToOutput, close.
        QVERIFY(router.invoke(QStringLiteral("windows"), QStringLiteral("setFloating"), {stableId, true}).toBool());
        QVERIFY(router.invoke(QStringLiteral("windows"), QStringLiteral("setFullscreen"), {stableId, true}).toBool());
        QVERIFY(router.invoke(QStringLiteral("windows"), QStringLiteral("setFullscreen"), {stableId, false}).toBool());
        QVERIFY(
            router
                .invoke(QStringLiteral("windows"), QStringLiteral("moveToOutput"), {stableId, QStringLiteral("OUT-2")})
                .toBool());

        // Placement IPC status check.
        const QVariantMap status = router.invoke(QStringLiteral("placement"), QStringLiteral("status"), {}).toMap();
        QVERIFY(status.value(QStringLiteral("running")).toBool());
        QVERIFY(status.value(QStringLiteral("inProcess")).toBool());

        // Verify broadcast event frames arrived on the subscriber socket (NDJSON event frames carry subscriptionId +
        // args).
        QByteArray payload;
        bool sawWindowOpenedEvent = false;
        bool sawWorkspaceChangedEvent = false;
        QTRY_VERIFY_WITH_TIMEOUT(
            [&]() {
                if (sub.bytesAvailable() > 0 || sub.waitForReadyRead(20)) {
                    payload.append(sub.readAll());
                }
                const QList<QByteArray> lines = payload.split('\n');
                for (const QByteArray& line : lines) {
                    if (line.trimmed().isEmpty()) {
                        continue;
                    }
                    const QJsonObject obj = QJsonDocument::fromJson(line).object();
                    if (obj.value(QStringLiteral("type")).toString() != QLatin1String("event")) {
                        continue;
                    }
                    const QJsonArray args = obj.value(QStringLiteral("args")).toArray();
                    if (args.isEmpty()) {
                        continue;
                    }
                    const QJsonObject first = args.at(0).toObject();
                    if (first.value(QStringLiteral("appId")).toString() == QLatin1String("org.example.demo")) {
                        sawWindowOpenedEvent = true;
                    }
                    if (first.value(QStringLiteral("name")).toString() == QLatin1String("Dev")
                        && first.value(QStringLiteral("active")).toBool()) {
                        sawWorkspaceChangedEvent = true;
                    }
                }
                return sawWindowOpenedEvent && sawWorkspaceChangedEvent;
            }(),
            3000);

        // Close window via IPC sends xdg_toplevel.close.
        QVERIFY(router.invoke(QStringLiteral("windows"), QStringLiteral("close"), {stableId}).toBool());
        client.pump(comp);
        QVERIFY(win.closeReceived);

        win.destroy();
        client.pump(comp);
        QCOMPARE(hostObs.closedCount, 1);
    }

    void testCommitQueueReentrancyAndStaleCropGuard()
    {
        // 1. Re-entrant drainReady() from inside an apply callback must not corrupt the wave.
        CommitQueueManager queues;
        const SurfaceId surfA = SurfaceId::pack(1, 1);
        const SurfaceId surfB = SurfaceId::pack(2, 1);
        const CommitId cA = queues.enqueue(surfA, SurfaceStateSnapshot{}, 0);
        const CommitId cB = queues.enqueue(surfB, SurfaceStateSnapshot{}, 1);
        QVERIFY(cA.isValid() && cB.isValid());

        std::vector<SurfaceId> appliedOrder;
        bool unlockedB = false;
        std::size_t reentrantApplied = 99;
        const std::size_t applied = queues.drainReady([&](SurfaceId sid, SurfaceStateSnapshot&&) {
            appliedOrder.push_back(sid);
            if (sid == surfA) {
                unlockedB = queues.unlock(cB);
                // Re-entrant call must be a safe no-op; outer loop drains surfB on the next wave.
                reentrantApplied = queues.drainReady([&](SurfaceId, SurfaceStateSnapshot&&) {
                    appliedOrder.push_back(SurfaceId::pack(99, 1));
                });
            }
        });
        QVERIFY(unlockedB);
        QCOMPARE(reentrantApplied, std::size_t{0});
        QCOMPARE(applied, std::size_t{2});
        QCOMPARE(appliedOrder.size(), std::size_t{2});
        QCOMPARE(appliedOrder[0], surfA);
        QCOMPARE(appliedOrder[1], surfB);

        // 2. Stale ack_configure must not uncrop a late client before its transaction configure serial is acked.
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        comp.setClockOverrideNs(50'000'000'000ULL);

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.stale", "Stale", 600, 400));
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId vid = comp.stackingOrder().front();

        // Trigger an earlier configure serial, then start a transaction that times out.
        QVERIFY(comp.setViewGeometry(vid, RectI{0, 0, 500, 400}));
        client.pump(comp);
        const std::uint32_t earlierSerial = win.lastConfigureSerial;

        const LayoutTransactionTarget target{vid, RectI{0, 0, 250, 400}, /*resizing=*/true};
        QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        client.pump(comp);
        const std::uint32_t txSerial = win.lastConfigureSerial;
        QVERIFY(txSerial != earlierSerial);

        comp.setClockOverrideNs(50'300'000'000ULL);
        comp.applyCommits();
        QVERIFY(comp.views().hot(vid)->croppedLateClient);

        // Acking the earlier (stale) serial MUST keep croppedLateClient set.
        QVERIFY(win.commitSize(client, comp, 200, 400, earlierSerial));
        QVERIFY(comp.views().hot(vid)->croppedLateClient);

        // Acking the transaction serial clears croppedLateClient.
        QVERIFY(win.commitSize(client, comp, 250, 400, txSerial));
        QVERIFY(!comp.views().hot(vid)->croppedLateClient);

        // 3. Externally locked committed entry that times out must still set croppedLateClient.
        const LayoutTransactionTarget targetExt{vid, RectI{0, 0, 180, 400}, /*resizing=*/true};
        QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&targetExt, 1)) != 0);
        client.pump(comp);
        const std::uint32_t extSerial = win.lastConfigureSerial;
        const SurfaceId surfId = comp.views().hot(vid)->surface;
        SurfaceStateSnapshot extSnap;
        extSnap.xdgState.hasAckedSerial = true;
        extSnap.xdgState.ackedSerial = extSerial;
        // Enqueue with an external lock (e.g., explicit sync fence / commit timing) and register with transaction.
        const CommitId extCommit = comp.commitQueues().enqueue(surfId, std::move(extSnap), /*initialLocks=*/1);
        QVERIFY(extCommit.isValid());
        QVERIFY(comp.layoutTransactions().onSurfaceCommitQueued(surfId, extSerial, extCommit, comp.commitQueues()));
        QCOMPARE(comp.commitQueues().lockCount(extCommit), 2u);
        // Must NOT complete early while external lock is held.
        QVERIFY(!comp.layoutTransactions().tryComplete(comp, 50'350'000'000ULL));
        // On timeout, transaction unlocks its own lock (leaving external lock == 1) and MUST crop.
        comp.setClockOverrideNs(50'600'000'000ULL);
        comp.applyCommits();
        QVERIFY(!comp.layoutTransactions().hasActiveTransaction());
        QVERIFY(comp.views().hot(vid)->croppedLateClient);
        // Once external lock releases and drains, crop clears cleanly.
        QVERIFY(comp.commitQueues().unlock(extCommit));
        comp.applyCommits();
        QVERIFY(!comp.views().hot(vid)->croppedLateClient);

        win.destroy();
        client.pump(comp);
    }

    void testXdgShellProtocolAndInteractiveGrabs()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.proto", "Proto", 400, 300));
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId vid = comp.stackingOrder().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{100, 100, 400, 300}));
        client.pump(comp);

        // 1. Idempotent set_maximized must still send a configure event per xdg-shell spec.
        const int beforeFirstMax = win.configureCount;
        xdg_toplevel_set_maximized(win.toplevel);
        client.pump(comp);
        QVERIFY(win.configureCount > beforeFirstMax);
        const int beforeSecondMax = win.configureCount;
        xdg_toplevel_set_maximized(win.toplevel);
        client.pump(comp);
        QVERIFY(win.configureCount > beforeSecondMax);
        xdg_toplevel_unset_maximized(win.toplevel);
        client.pump(comp);
        QVERIFY(comp.setViewGeometry(vid, RectI{100, 100, 400, 300}));
        client.pump(comp);

        // 2. Interactive resize grab revokes pointer focus and emits post-resize configure without RESIZING.
        comp.injectPointerMotionAbsolute(10, 200.0, 200.0);
        client.pump(comp);
        QVERIFY(client.pointerEnterCount >= 1);
        const int leavesBeforeGrab = client.pointerLeaveCount;

        comp.injectPointerButton(20, BTN_LEFT, true);
        client.pump(comp);
        QVERIFY(client.lastButtonSerial != 0);

        xdg_toplevel_resize(win.toplevel, client.seat, client.lastButtonSerial, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT);
        client.pump(comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Resize);
        QVERIFY(client.pointerLeaveCount > leavesBeforeGrab);

        const int cfgBeforeRelease = win.configureCount;
        comp.injectPointerButton(30, BTN_LEFT, false);
        client.pump(comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QVERIFY(win.configureCount > cfgBeforeRelease);
        QVERIFY(!win.lastConfigureResizing);

        // 2b. Cancelling a non-placement interactive resize while an in-flight resize transaction is
        // pending must cancel that transaction so the restored startGeometry is not overwritten.
        const RectI startBeforeCancel = comp.views().hot(vid)->geometry;
        const std::uint32_t staleSerial = client.lastButtonSerial;
        // Replaying the released button's serial while pressing on empty background must be rejected.
        comp.injectPointerMotionAbsolute(35, 5.0, 5.0);
        comp.injectPointerButton(36, BTN_LEFT, true);
        client.pump(comp);
        xdg_toplevel_resize(win.toplevel, client.seat, staleSerial, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT);
        client.pump(comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        comp.injectPointerButton(37, BTN_LEFT, false);
        client.pump(comp);

        // Start a real resize, move pointer (starts in-flight transaction), then cancel with Escape.
        comp.injectPointerMotionAbsolute(40, 200.0, 200.0);
        comp.injectPointerButton(41, BTN_LEFT, true);
        client.pump(comp);
        xdg_toplevel_resize(win.toplevel, client.seat, client.lastButtonSerial, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT);
        client.pump(comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Resize);
        comp.injectPointerMotionAbsolute(42, 320.0, 200.0);
        client.pump(comp);
        QVERIFY(comp.layoutTransactions().hasActiveTransaction());
        const int cfgBeforeCancel = win.configureCount;
        comp.injectKey(43, KEY_ESC, true);
        comp.injectKey(44, KEY_ESC, false);
        client.pump(comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QVERIFY(!comp.layoutTransactions().hasActiveTransaction());
        QCOMPARE(comp.views().hot(vid)->geometry, startBeforeCancel);
        QVERIFY(win.configureCount > cfgBeforeCancel);
        QVERIFY(!win.lastConfigureResizing);
        comp.injectPointerButton(45, BTN_LEFT, false);
        client.pump(comp);

        // 3. Invalid resize edges (TOP | BOTTOM) posts XDG_TOPLEVEL_ERROR_INVALID_RESIZE_EDGE protocol error.
        TestClient badClient;
        QVERIFY(badClient.connect(comp.display().socketName(), comp));
        TestToplevel badWin;
        QVERIFY(badWin.create(badClient, comp, "app.bad", "Bad", 200, 200));
        xdg_toplevel_resize(badWin.toplevel, badClient.seat, 1,
                            XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM);
        badClient.pump(comp);
        QVERIFY(wl_display_get_error(badClient.display) == EPROTO);
        const std::uint32_t errCode = wl_display_get_protocol_error(badClient.display, nullptr, nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(XDG_TOPLEVEL_ERROR_INVALID_RESIZE_EDGE));

        win.destroy();
        client.pump(comp);
    }

    void testInitialFullscreenConfigureCarriesOutputSize()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openWithState(win, [](xdg_toplevel* tl) {
            xdg_toplevel_set_fullscreen(tl, nullptr);
        }));
        // The initial configure carries the state with its size (xdg-shell), not 0x0.
        QCOMPARE(win.initialConfigureWidth, 1280);
        QCOMPARE(win.initialConfigureHeight, 650);
        QVERIFY(win.lastConfigureFullscreen);
        QCOMPARE(f.onlyView()->geometry, f.firstArea);

        // Leaving a state that the window had from its start lets the client choose its size again.
        xdg_toplevel_unset_fullscreen(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(!win.lastConfigureFullscreen);
        QVERIFY(f.answerZeroWithOwnSize(win));
    }

    void testInitialMaximizedConfigureCarriesUsableArea()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openWithState(win, [](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
        }));
        // The initial configure is the whole usable area: the decoration came after it. The refit before the
        // first buffer takes the decoration off.
        QCOMPARE(win.initialConfigureWidth, f.usable.width);
        QCOMPARE(win.initialConfigureHeight, f.usable.height);
        QVERIFY(win.lastConfigureMaximized);
        QCOMPARE(f.onlyView()->geometry, f.comp.frameToContentGeometry(f.onlyViewId(), f.usable));
        QCOMPARE(f.comp.viewFrameGeometry(f.onlyViewId()), f.usable);

        // The compositor (IPC, the title bar button) leaves the state.
        QVERIFY(f.comp.setViewMaximized(f.onlyViewId(), false));
        f.client.pump(f.comp);
        QVERIFY(!win.lastConfigureMaximized);
        QVERIFY(f.answerZeroWithOwnSize(win));
    }

    void testCompositorGeometryReplacesClientChosenSize()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openWithState(win, [](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
        }));
        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QCOMPARE(win.lastConfigureWidth, 0);
        const std::uint32_t zeroSerial = win.lastConfigureSerial;
        // A geometry that the compositor sets before the client answers is not fitted again.
        const RectI partlyOff{-200, 300, 500, 400};
        QVERIFY(f.comp.setViewGeometry(f.onlyViewId(), partlyOff));
        f.client.pump(f.comp);
        QVERIFY(win.lastConfigureSerial != zeroSerial);
        QVERIFY(win.commitSize(f.client, f.comp, 500, 400, win.lastConfigureSerial));
        QCOMPARE(f.onlyView()->geometry, partlyOff);
    }

    void testInitialFullscreenAndMaximizedTogether()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openWithState(win, [](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
            xdg_toplevel_set_fullscreen(tl, nullptr);
        }));
        // Fullscreen wins, leaving it gives the maximized size, and leaving that gives 0x0.
        QCOMPARE(win.initialConfigureWidth, 1280);
        QCOMPARE(win.initialConfigureHeight, 650);
        QVERIFY(win.lastConfigureFullscreen);
        QVERIFY(win.lastConfigureMaximized);

        xdg_toplevel_unset_fullscreen(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(!win.lastConfigureFullscreen);
        QVERIFY(win.lastConfigureMaximized);
        const RectI maxGeometry = f.comp.frameToContentGeometry(f.onlyViewId(), f.usable);
        QCOMPARE(win.lastConfigureWidth, maxGeometry.width);
        QCOMPARE(win.lastConfigureHeight, maxGeometry.height);
        QVERIFY(f.commitAtConfigure(win));

        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(!win.lastConfigureMaximized);
        QVERIFY(f.answerZeroWithOwnSize(win));
    }

    void testMaximizeWhileFullscreenKeepsOutput()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        xdg_toplevel_set_fullscreen(win.toplevel, nullptr);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        QCOMPARE(f.onlyView()->geometry, f.firstArea);

        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(win.lastConfigureFullscreen);
        QVERIFY(win.lastConfigureMaximized);
        QCOMPARE(win.lastConfigureWidth, f.firstArea.width);
        QCOMPARE(win.lastConfigureHeight, f.firstArea.height);
        QCOMPARE(f.onlyView()->geometry, f.firstArea);

        // Each state goes back to the one before it.
        xdg_toplevel_unset_fullscreen(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(win.lastConfigureMaximized);
        QVERIFY(f.commitAtConfigure(win));
        QCOMPARE(f.onlyView()->geometry, f.comp.frameToContentGeometry(f.onlyViewId(), f.usable));

        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(!win.lastConfigureMaximized);
        QCOMPARE(win.lastConfigureWidth, StateFixture::kNormal.width);
        QCOMPARE(win.lastConfigureHeight, StateFixture::kNormal.height);
        QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);
    }

    void testNullBufferUnmapDiscardsState()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(win.lastConfigureMaximized);

        // xdg-shell: the remap starts with no state, at 0x0, at the geometry from before the state.
        QVERIFY(f.unmapAndCommitAgain(win));
        QVERIFY(!f.comp.isViewMaximized(f.onlyViewId()));
        QVERIFY(!win.lastConfigureMaximized);
        QCOMPARE(win.lastConfigureWidth, 0);
        QCOMPARE(win.lastConfigureHeight, 0);
        QVERIFY(win.commitSize(f.client, f.comp, 400, 300, win.lastConfigureSerial));
        QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);

        // A remap that asks for the state again goes back to that geometry when it leaves the state.
        QVERIFY(f.unmapAndCommitAgain(win, [](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
        }));
        QVERIFY(win.lastConfigureMaximized);
        QVERIFY(f.commitAtConfigure(win));
        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QCOMPARE(win.lastConfigureWidth, StateFixture::kNormal.width);
        QCOMPARE(win.lastConfigureHeight, StateFixture::kNormal.height);
        QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);
    }

    void testRemapAfterFullscreenOnAnotherOutput()
    {
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        f.client.pump(f.comp);
        for (const bool ssd : {true, false}) {
            // Fullscreen from the start on the second output: the remap is placed inside its work area, with
            // server-side decorations by the map placement, and without them by the fit.
            TestToplevel win;
            wl_output* const output = f.secondWlOutput;
            QVERIFY(f.openWithState(
                win,
                [output](xdg_toplevel* tl) {
                    xdg_toplevel_set_fullscreen(tl, output);
                },
                ssd));
            QVERIFY(f.unmapAndCommitAgain(win));
            QVERIFY(!win.lastConfigureFullscreen);
            QVERIFY(f.answerZeroWithOwnSize(win));
            QVERIFY(f.onOutputAt(1280));
            QVERIFY(f.onOwnOutputWorkspace());
        }
        f.client.pump(f.comp);
        {
            // A normal window on the first output, fullscreen on the second, then unmapped: the remap goes
            // back to the first output, its geometry and a workspace of that output.
            TestToplevel win;
            QVERIFY(f.openNormal(win));
            QVERIFY(f.onOutputAt(0));
            xdg_toplevel_set_fullscreen(win.toplevel, f.secondWlOutput);
            f.client.pump(f.comp);
            QVERIFY(f.commitAtConfigure(win));
            QVERIFY(f.onOutputAt(1280));
            QVERIFY(f.unmapAndCommitAgain(win));
            QVERIFY(win.commitSize(f.client, f.comp, 400, 300, win.lastConfigureSerial));
            QVERIFY(f.onOutputAt(0));
            QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);
            QVERIFY(f.onOwnOutputWorkspace());
        }
    }

    void testUnmapObserversSeeStateBeforeDiscard()
    {
        StateFixture f;
        QVERIFY(f.init());
        struct Seen
        {
            Compositor* comp = nullptr;
            int unmaps = 0;
            bool fullscreen = false;
            std::int32_t outputX = -1;
        } seen{&f.comp};
        PlacementObserver obs{};
        obs.userData = &seen;
        obs.onViewUnmapped = [](void* data, ViewId id) {
            auto* s = static_cast<Seen*>(data);
            ++s->unmaps;
            s->fullscreen = s->comp->isViewFullscreen(id);
            const ViewHot* const vh = s->comp->views().hot(id);
            const OutputHot* const oh = vh ? s->comp->outputs().hot(vh->output) : nullptr;
            s->outputX = oh ? oh->logicalGeometry.x : -1;
        };
        f.comp.setPlacementObserver(obs);
        const auto clearObs = qScopeGuard([&f]() {
            f.comp.setPlacementObserver(PlacementObserver{});
        });

        // The unmap observers see the window as it was, fullscreen on the second output. The state is
        // discarded after them.
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        xdg_toplevel_set_fullscreen(win.toplevel, f.secondWlOutput);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.unmapAndCommitAgain(win));
        QCOMPARE(seen.unmaps, 1);
        QVERIFY(seen.fullscreen);
        QCOMPARE(seen.outputX, 1280);
        QVERIFY(!f.comp.isViewFullscreen(f.onlyViewId()));
        QVERIFY(f.onOutputAt(0));
    }

    void testFullscreenOverInitialMaximizeHasNoOwnGeometry()
    {
        StateFixture f;
        QVERIFY(f.init());
        // Maximized from the initial configure, then fullscreen: the window has no geometry of its own. A remap
        // after a null-buffer unmap lets the client choose its size, and the placement at map chooses the position.
        TestToplevel win;
        QVERIFY(f.openWithState(win, [](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
        }));
        xdg_toplevel_set_fullscreen(win.toplevel, nullptr);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.unmapAndCommitAgain(win));
        QCOMPARE(win.lastConfigureWidth, 0);
        QCOMPARE(win.lastConfigureHeight, 0);
        QVERIFY(!f.onlyView()->hasExplicitGeometry);
        QVERIFY(f.answerZeroWithOwnSize(win));
        win.destroy();
        f.client.pump(f.comp);

        // The same without an unmap: leaving maximize and then fullscreen lets the client choose its size.
        TestToplevel second;
        QVERIFY(f.openWithState(second, [](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
        }));
        xdg_toplevel_set_fullscreen(second.toplevel, nullptr);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(second));
        xdg_toplevel_unset_maximized(second.toplevel);
        f.client.pump(f.comp);
        xdg_toplevel_unset_fullscreen(second.toplevel);
        f.client.pump(f.comp);
        QVERIFY(!second.lastConfigureFullscreen);
        QVERIFY(f.answerZeroWithOwnSize(second));
    }

    void testFitAfterAckInEarlierCommit()
    {
        StateFixture f;
        QVERIFY(f.init());
        // A maximized window is unmapped and goes back to its own position. It acks the 0x0 of its remap in a
        // commit with no buffer, and maps a large size of its own in the next commit with no ack. The frame is
        // fitted at that map.
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.unmapAndCommitAgain(win));
        QCOMPARE(win.lastConfigureWidth, 0);
        xdg_surface_ack_configure(win.xdgSurf, win.lastConfigureSerial);
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        QVERIFY(!f.onlyView()->mapped);
        QVERIFY(win.commitSize(f.client, f.comp, 1200, 560, 0));
        QVERIFY(f.onlyView()->mapped);
        QVERIFY(f.frameInsideOwnOutput());
    }

    void testUnchangedGeometryFollowsState()
    {
        StateFixture f;
        QVERIFY(f.init());
        {
            // Before the initial commit the compositor maximizes, moves the view to its own geometry and ends
            // maximize. That geometry is its own again, so a client fullscreen records it as the restore geometry.
            TestToplevel win;
            bool applied = false;
            QVERIFY(win.createUnmapped(f.client, f.comp, "app.same", "Same", [&f, &applied](xdg_toplevel* tl) {
                f.client.pump(f.comp);
                const ViewId vid = f.onlyViewId();
                applied = vid.isValid() && f.comp.setViewGeometry(vid, StateFixture::kNormal)
                    && f.comp.setViewMaximized(vid, true) && f.comp.setViewGeometry(vid, StateFixture::kNormal)
                    && f.comp.setViewMaximized(vid, false);
                xdg_toplevel_set_fullscreen(tl, nullptr);
            }));
            QVERIFY(applied);
            QVERIFY(win.lastConfigureFullscreen);
            QVERIFY(f.commitAtConfigure(win));
            QVERIFY(f.comp.setViewFullscreen(f.onlyViewId(), false));
            f.client.pump(f.comp);
            QCOMPARE(win.lastConfigureWidth, StateFixture::kNormal.width);
            QCOMPARE(win.lastConfigureHeight, StateFixture::kNormal.height);
        }
        f.client.pump(f.comp);
        {
            // Before the initial commit the compositor maximizes and ends maximize, and a rule then moves the view.
            // A client maximize goes back to where the rule put it, not to the geometry of the first maximize.
            TestToplevel win;
            constexpr RectI kMoved{200, 150, 500, 320};
            bool applied = false;
            QVERIFY(
                win.createUnmapped(f.client, f.comp, "app.moved", "Moved", [&f, &applied, kMoved](xdg_toplevel* tl) {
                    f.client.pump(f.comp);
                    const ViewId vid = f.onlyViewId();
                    applied = vid.isValid() && f.comp.setViewGeometry(vid, StateFixture::kNormal)
                        && f.comp.setViewMaximized(vid, true) && f.comp.setViewMaximized(vid, false)
                        && f.comp.setViewGeometry(vid, kMoved);
                    xdg_toplevel_set_maximized(tl);
                }));
            QVERIFY(applied);
            QVERIFY(win.lastConfigureMaximized);
            QVERIFY(f.commitAtConfigure(win));
            QVERIFY(f.comp.setViewMaximized(f.onlyViewId(), false));
            f.client.pump(f.comp);
            QCOMPARE(win.lastConfigureWidth, kMoved.width);
            QCOMPARE(win.lastConfigureHeight, kMoved.height);
        }
        f.client.pump(f.comp);
        {
            // A rule places the view, the client asks for maximize, and the compositor ends it, all before the
            // initial commit. The geometry that the rule gave stays.
            TestToplevel win;
            bool applied = false;
            QVERIFY(win.createUnmapped(f.client, f.comp, "app.rule", "Rule", [&f, &applied](xdg_toplevel* tl) {
                f.client.pump(f.comp);
                const ViewId vid = f.onlyViewId();
                applied = vid.isValid() && f.comp.setViewGeometry(vid, StateFixture::kNormal);
                xdg_toplevel_set_maximized(tl);
                f.client.pump(f.comp);
                applied = applied && f.comp.isViewMaximized(vid) && f.comp.setViewMaximized(vid, false);
            }));
            QVERIFY(applied);
            QVERIFY(!win.lastConfigureMaximized);
            QVERIFY(f.onlyView()->hasExplicitGeometry);
            QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);
        }
    }

    void testStateBeforeRemapBufferKeepsOwnGeometry()
    {
        StateFixture f;
        QVERIFY(f.init());
        // The remap of a window that had a state gets 0x0. The client maximizes before its first buffer: leaving
        // maximize goes back to the geometry that the window had before the first state.
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.unmapAndCommitAgain(win));
        QCOMPARE(win.lastConfigureWidth, 0);
        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(win.lastConfigureMaximized);
        QVERIFY(f.commitAtConfigure(win));
        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QCOMPARE(win.lastConfigureWidth, StateFixture::kNormal.width);
        QCOMPARE(win.lastConfigureHeight, StateFixture::kNormal.height);
    }

    void testRemapFitsSizeThatClientKeeps()
    {
        StateFixture f;
        QVERIFY(f.init());
        // A window with a geometry of its own is maximized and unmapped. At the remap the client answers the
        // 0x0 with its last size, the maximized one: the frame is fitted into the work area.
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        const std::int32_t keptWidth = win.lastConfigureWidth;
        const std::int32_t keptHeight = win.lastConfigureHeight;
        QVERIFY(f.unmapAndCommitAgain(win));
        QCOMPARE(win.lastConfigureWidth, 0);
        QVERIFY(win.commitSize(f.client, f.comp, keptWidth, keptHeight, win.lastConfigureSerial));
        QVERIFY(f.onlyView()->mapped);
        QVERIFY(f.frameInsideOwnOutput());
    }

    void testStateToggleBeforeClientAnswers()
    {
        StateFixture f;
        QVERIFY(f.init());
        // The window leaves a state that it has had since its initial configure, and enters it again before it
        // answers the 0x0. Its geometry is still that of the state, so leaving again sends 0x0, not that size.
        for (const bool fullscreen : {false, true}) {
            TestToplevel win;
            QVERIFY(f.openWithState(win, [fullscreen](xdg_toplevel* tl) {
                if (fullscreen) {
                    xdg_toplevel_set_fullscreen(tl, nullptr);
                } else {
                    xdg_toplevel_set_maximized(tl);
                }
            }));
            const ViewId vid = f.onlyViewId();
            const auto setState = [&f, vid, fullscreen](bool on) {
                return fullscreen ? f.comp.setViewFullscreen(vid, on) : f.comp.setViewMaximized(vid, on);
            };
            QVERIFY(setState(false));
            QVERIFY(setState(true));
            QVERIFY(setState(false));
            f.client.pump(f.comp);
            QCOMPARE(win.lastConfigureWidth, 0);
            QCOMPARE(win.lastConfigureHeight, 0);
            QVERIFY(f.answerZeroWithOwnSize(win));
            win.destroy();
            f.client.pump(f.comp);
        }
    }

    void testClientUnmaximizeKeepsCompositorFullscreenGeometry()
    {
        StateFixture f;
        QVERIFY(f.init());
        // The compositor places the view and makes it fullscreen before the initial commit. The client sets and
        // ends maximize in the same time. Leaving fullscreen goes back to the geometry from before fullscreen.
        TestToplevel win;
        bool applied = false;
        QVERIFY(win.createUnmapped(f.client, f.comp, "app.ipcfs", "IpcFs", [&f, &applied](xdg_toplevel* tl) {
            f.client.pump(f.comp);
            const ViewId vid = f.onlyViewId();
            applied = vid.isValid() && f.comp.setViewGeometry(vid, StateFixture::kNormal)
                && f.comp.setViewFullscreen(vid, true);
            xdg_toplevel_set_maximized(tl);
            xdg_toplevel_unset_maximized(tl);
        }));
        QVERIFY(applied);
        QVERIFY(win.lastConfigureFullscreen);
        QVERIFY(!win.lastConfigureMaximized);
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.comp.setViewFullscreen(f.onlyViewId(), false));
        f.client.pump(f.comp);
        QCOMPARE(win.lastConfigureWidth, StateFixture::kNormal.width);
        QCOMPARE(win.lastConfigureHeight, StateFixture::kNormal.height);
        QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);
        win.destroy();
        f.client.pump(f.comp);

        // The client keeps maximize over that fullscreen. Leaving fullscreen and then maximize also goes back.
        TestToplevel second;
        bool secondApplied = false;
        QVERIFY(second.createUnmapped(f.client, f.comp, "app.ipcfs2", "IpcFs2", [&f, &secondApplied](xdg_toplevel* tl) {
            f.client.pump(f.comp);
            const ViewId vid = f.onlyViewId();
            secondApplied = vid.isValid() && f.comp.setViewGeometry(vid, StateFixture::kNormal)
                && f.comp.setViewFullscreen(vid, true);
            xdg_toplevel_set_maximized(tl);
        }));
        QVERIFY(secondApplied);
        QVERIFY(second.lastConfigureFullscreen);
        QVERIFY(f.commitAtConfigure(second));
        xdg_toplevel_unset_fullscreen(second.toplevel);
        f.client.pump(f.comp);
        QVERIFY(second.lastConfigureMaximized);
        QVERIFY(f.commitAtConfigure(second));
        xdg_toplevel_unset_maximized(second.toplevel);
        f.client.pump(f.comp);
        QCOMPARE(second.lastConfigureWidth, StateFixture::kNormal.width);
        QCOMPARE(second.lastConfigureHeight, StateFixture::kNormal.height);
    }

    void testCompositorStateOverClientStateBeforeInitialCommit()
    {
        StateFixture f;
        QVERIFY(f.init());
        // A rule places the view and adds one state over the state that the client set before its initial
        // commit. Leaving both states goes back to the geometry that the rule gave.
        for (const bool clientFullscreen : {false, true}) {
            TestToplevel win;
            bool applied = false;
            QVERIFY(win.createUnmapped(f.client, f.comp, "app.both", "Both",
                                       [&f, &applied, clientFullscreen](xdg_toplevel* tl) {
                                           if (clientFullscreen) {
                                               xdg_toplevel_set_fullscreen(tl, nullptr);
                                           } else {
                                               xdg_toplevel_set_maximized(tl);
                                           }
                                           f.client.pump(f.comp);
                                           const ViewId vid = f.onlyViewId();
                                           applied = vid.isValid() && f.comp.setViewGeometry(vid, StateFixture::kNormal)
                                               && (clientFullscreen ? f.comp.setViewMaximized(vid, true)
                                                                    : f.comp.setViewFullscreen(vid, true));
                                       }));
            QVERIFY(applied);
            QVERIFY(win.lastConfigureFullscreen);
            QVERIFY(win.lastConfigureMaximized);
            QVERIFY(f.commitAtConfigure(win));
            xdg_toplevel_unset_fullscreen(win.toplevel);
            f.client.pump(f.comp);
            QVERIFY(f.commitAtConfigure(win));
            xdg_toplevel_unset_maximized(win.toplevel);
            f.client.pump(f.comp);
            QCOMPARE(win.lastConfigureWidth, StateFixture::kNormal.width);
            QCOMPARE(win.lastConfigureHeight, StateFixture::kNormal.height);
            win.destroy();
            f.client.pump(f.comp);
        }
    }

    void testMoveToOutputBeforeInitialCommitKeepsRestoreGeometry()
    {
        StateFixture f;
        QVERIFY(f.init());
        // Before the initial commit the view is placed and maximized, by the client or by the compositor, and
        // then moved to the second output. It maps maximized there, and leaving maximize goes back to the size
        // of its own geometry on that output, not to the work area.
        for (const bool byCompositor : {false, true}) {
            TestToplevel win;
            bool applied = false;
            QVERIFY(win.createUnmapped(
                f.client, f.comp, "app.move", "Move", [&f, &applied, byCompositor](xdg_toplevel* tl) {
                    f.client.pump(f.comp);
                    const ViewId vid = f.onlyViewId();
                    applied = vid.isValid() && f.comp.setViewGeometry(vid, StateFixture::kNormal);
                    if (byCompositor) {
                        applied = applied && f.comp.setViewMaximized(vid, true);
                    } else {
                        xdg_toplevel_set_maximized(tl);
                        f.client.pump(f.comp);
                    }
                    applied = applied && f.comp.moveViewToOutput(vid, f.secondOutputId);
                }));
            QVERIFY(applied);
            QVERIFY(win.lastConfigureMaximized);
            QVERIFY(f.onOutputAt(1280));
            QVERIFY(f.commitAtConfigure(win));
            QVERIFY(f.comp.setViewMaximized(f.onlyViewId(), false));
            f.client.pump(f.comp);
            QVERIFY(!win.lastConfigureMaximized);
            QCOMPARE(win.lastConfigureWidth, StateFixture::kNormal.width);
            QCOMPARE(win.lastConfigureHeight, StateFixture::kNormal.height);
            QVERIFY(f.onOutputAt(1280));
            win.destroy();
            f.client.pump(f.comp);
        }
    }

    // In PerOutput mode a view moves from a tiling workspace of the first output to the second output, whose
    // workspace does not tile. The one configure of the move has the new size and no tiled states.
    void testTiledStatesFollowTheWorkspaceOfTheMove()
    {
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        f.client.pump(f.comp);
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId viewId = f.onlyViewId();
        const WorkspaceId firstWorkspace = f.onlyView()->workspace;
        QVERIFY(f.comp.setWorkspaceLayoutMode(firstWorkspace, WorkspaceLayoutMode::Autotile));
        f.client.pump(f.comp);
        QVERIFY(win.lastConfigureTiled);
        QVERIFY(
            win.commitSize(f.client, f.comp, win.lastConfigureWidth, win.lastConfigureHeight, win.lastConfigureSerial));
        f.client.pump(f.comp);

        const std::size_t logStart = win.configureLog.size();
        QVERIFY(f.comp.setViewGeometry(viewId, RectI{1400, 100, 420, 320}));
        f.client.pump(f.comp);
        QVERIFY(f.onlyView()->workspace != firstWorkspace);
        QVERIFY(!f.comp.isViewTiled(viewId));
        QCOMPARE(win.configureLog.size(), logStart + 1);
        QCOMPARE(win.configureLog.back().width, 420);
        QVERIFY(!win.configureLog.back().tiled);
    }

    // A tiled view whose client commits a frame larger than its tile keeps the output of its tile, even when most of
    // the larger frame is on the next output. A floating view follows its frame.
    void testClientResizeKeepsTheOutputOfATile()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId viewId = f.onlyViewId();
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.onlyView()->workspace, WorkspaceLayoutMode::Autotile));
        f.client.pump(f.comp);
        QVERIFY(f.comp.isViewTiled(viewId));
        QVERIFY(f.comp.setViewGeometry(viewId, RectI{1100, 100, 150, 300}));
        f.client.pump(f.comp);
        QVERIFY(win.commitSize(f.client, f.comp, 150, 300, win.lastConfigureSerial));
        f.client.pump(f.comp);
        QCOMPARE(f.onlyView()->output, f.firstOutput);
        // Placement hears of each new frame with the output that the view has after it.
        struct Reports
        {
            Compositor* comp = nullptr;
            int count = 0;
            OutputId output;
        } reports{&f.comp, 0, {}};
        PlacementObserver observer;
        observer.userData = &reports;
        observer.onViewGeometryChanged = [](void* userData, ViewId view, const RectI&) {
            auto* const r = static_cast<Reports*>(userData);
            ++r->count;
            r->output = r->comp->views().hot(view)->output;
        };
        f.comp.setPlacementObserver(observer);
        QVERIFY(win.commitSize(f.client, f.comp, 900, 300, 0));
        f.client.pump(f.comp);
        QCOMPARE(f.onlyView()->geometry.width, 900);
        QCOMPARE(f.onlyView()->output, f.firstOutput);
        QCOMPARE(reports.count, 1);

        // A subsurface grows the frame of a client without a window geometry. The tile keeps its output.
        TestShmBuffer childBuffer;
        QVERIFY(childBuffer.create(f.client.shm, 400, 100));
        wl_surface* const childSurface = wl_compositor_create_surface(f.client.compositor);
        wl_subsurface* const child = wl_subcompositor_get_subsurface(f.client.subcompositor, childSurface, win.surface);
        wl_subsurface_set_desync(child);
        wl_subsurface_set_position(child, 900, 0);
        wl_surface_attach(childSurface, childBuffer.buffer, 0, 0);
        // The position applies with the commit of the parent. The child maps with its own commit after it.
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        wl_surface_commit(childSurface);
        f.client.pump(f.comp);
        QCOMPARE(f.onlyView()->geometry.width, 1300);
        QCOMPARE(f.onlyView()->output, f.firstOutput);
        wl_subsurface_destroy(child);
        wl_surface_destroy(childSurface);
        f.client.pump(f.comp);

        QVERIFY(f.comp.setViewFloating(viewId, true));
        f.client.pump(f.comp);
        QVERIFY(win.commitSize(f.client, f.comp, 950, 300, 0));
        f.client.pump(f.comp);
        QCOMPARE(f.onlyView()->output, f.secondOutputId);
        QCOMPARE(reports.output, f.secondOutputId);
        f.comp.setPlacementObserver(PlacementObserver{});
    }

    // A maximized or fullscreen view keeps the output of its state when a subsurface grows its frame mostly onto
    // the next output.
    void testClientFrameKeepsTheOutputOfAState()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId viewId = f.onlyViewId();
        // The second output is 1280x720 logical, and the first is 1280x650: a frame as wide as both and taller than
        // the first has most of its area on the second.
        TestShmBuffer childBuffer;
        QVERIFY(childBuffer.create(f.client.shm, 1500, 700));
        for (const bool fullscreen : {false, true}) {
            QVERIFY(fullscreen ? f.comp.setViewFullscreen(viewId, true, false, f.firstOutput)
                               : f.comp.setViewMaximized(viewId, true));
            f.client.pump(f.comp);
            QVERIFY(win.commitSize(f.client, f.comp, win.lastConfigureWidth, win.lastConfigureHeight,
                                   win.lastConfigureSerial));
            f.client.pump(f.comp);
            QCOMPARE(f.onlyView()->output, f.firstOutput);
            wl_surface* const childSurface = wl_compositor_create_surface(f.client.compositor);
            wl_subsurface* const child =
                wl_subcompositor_get_subsurface(f.client.subcompositor, childSurface, win.surface);
            wl_subsurface_set_desync(child);
            wl_subsurface_set_position(child, f.onlyView()->geometry.width, 0);
            wl_surface_commit(win.surface);
            f.client.pump(f.comp);
            wl_surface_attach(childSurface, childBuffer.buffer, 0, 0);
            wl_surface_commit(childSurface);
            f.client.pump(f.comp);
            QVERIFY(f.onlyView()->geometry.width > 2 * 1280);
            QCOMPARE(f.onlyView()->output, f.firstOutput);
            wl_subsurface_destroy(child);
            wl_surface_destroy(childSurface);
            f.client.pump(f.comp);
            QVERIFY(fullscreen ? f.comp.setViewFullscreen(viewId, false) : f.comp.setViewMaximized(viewId, false));
            f.client.pump(f.comp);
            QVERIFY(win.commitSize(f.client, f.comp, win.lastConfigureWidth > 0 ? win.lastConfigureWidth : 400,
                                   win.lastConfigureHeight > 0 ? win.lastConfigureHeight : 300,
                                   win.lastConfigureSerial));
            f.client.pump(f.comp);
        }
    }

    // A tiled X11 view keeps the output of its tile when its frame grows mostly onto the next output. A floating
    // X11 view follows its frame.
    void testXwaylandFrameKeepsTheOutputOfATile()
    {
        StateFixture f;
        QVERIFY(f.init());
        wl_surface* const surface = wl_compositor_create_surface(f.client.compositor);
        f.client.pump(f.comp);
        SurfaceId surfaceId;
        for (const SurfaceId id : f.comp.surfaces().ids()) {
            surfaceId = id;
        }
        QVERIFY(surfaceId.isValid());
        const ViewId viewId =
            f.comp.createXwaylandView(surfaceId, RectI{1100, 100, 150, 300}, "X11", "org.test.x11", ViewSizeHints{});
        QVERIFY(viewId.isValid());
        f.comp.setXwaylandViewMapped(viewId, true);
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.views().hot(viewId)->workspace, WorkspaceLayoutMode::Autotile));
        QVERIFY(f.comp.isViewTiled(viewId));
        QCOMPARE(f.comp.views().hot(viewId)->output, f.firstOutput);
        f.comp.updateXwaylandViewGeometryFromClient(viewId, RectI{1100, 100, 900, 300});
        QCOMPARE(f.comp.views().hot(viewId)->output, f.firstOutput);
        // The client moves the tile wholly onto the next output: the view moves with it.
        f.comp.updateXwaylandViewGeometryFromClient(viewId, RectI{1300, 100, 300, 300});
        QCOMPARE(f.comp.views().hot(viewId)->output, f.secondOutputId);
        f.comp.updateXwaylandViewGeometryFromClient(viewId, RectI{1100, 100, 150, 300});
        QCOMPARE(f.comp.views().hot(viewId)->output, f.firstOutput);
        // A fullscreen and a maximized client that move wholly onto the next output move the view too.
        for (const bool fullscreen : {true, false}) {
            QVERIFY(fullscreen ? f.comp.setViewFullscreen(viewId, true, false, f.firstOutput)
                               : f.comp.setViewMaximized(viewId, true));
            QCOMPARE(f.comp.views().hot(viewId)->output, f.firstOutput);
            f.comp.updateXwaylandViewGeometryFromClient(viewId, RectI{1400, 0, 1280, 720});
            QCOMPARE(f.comp.views().hot(viewId)->output, f.secondOutputId);
            QCOMPARE(f.comp.views().hot(viewId)->workspace, f.comp.activeWorkspaceForOutput(f.secondOutputId));
            QVERIFY(fullscreen ? f.comp.setViewFullscreen(viewId, false) : f.comp.setViewMaximized(viewId, false));
            f.comp.updateXwaylandViewGeometryFromClient(viewId, RectI{1100, 100, 150, 300});
            QCOMPARE(f.comp.views().hot(viewId)->output, f.firstOutput);
        }
        QVERIFY(f.comp.setViewFloating(viewId, true));
        f.comp.updateXwaylandViewGeometryFromClient(viewId, RectI{1100, 100, 950, 300});
        QCOMPARE(f.comp.views().hot(viewId)->output, f.secondOutputId);
        f.comp.destroyXwaylandView(viewId);
        wl_surface_destroy(surface);
        f.client.pump(f.comp);
    }

    // The parent of a dialog closes. The dialog stops floating, and placement tiles it in the same call: its one
    // configure has the tile size and the tiled states.
    void testTiledStatesOfADialogWhoseParentCloses()
    {
        StateFixture f;
        QVERIFY(f.init());
        QVERIFY(f.client.wmDialog != nullptr);
        TestToplevel parent;
        QVERIFY(f.openNormal(parent));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.onlyView()->workspace, WorkspaceLayoutMode::Autotile));
        f.client.pump(f.comp);
        QVERIFY(parent.commitSize(f.client, f.comp, parent.lastConfigureWidth, parent.lastConfigureHeight,
                                  parent.lastConfigureSerial));
        TestToplevel child;
        QVERIFY(child.create(f.client, f.comp, "app.dialog", "Dialog", 300, 200));
        const ViewId childView = f.comp.stackingOrder().back();
        xdg_toplevel_set_parent(child.toplevel, parent.toplevel);
        xdg_dialog_v1* const dialog = xdg_wm_dialog_v1_get_xdg_dialog(f.client.wmDialog, child.toplevel);
        f.client.pump(f.comp);
        QVERIFY(f.comp.views().hot(childView)->floating);
        QVERIFY(child.commitSize(f.client, f.comp, child.lastConfigureWidth > 0 ? child.lastConfigureWidth : 300,
                                 child.lastConfigureHeight > 0 ? child.lastConfigureHeight : 200,
                                 child.lastConfigureSerial));
        f.client.pump(f.comp);
        QVERIFY(!child.lastConfigureTiled);

        struct Tiler
        {
            Compositor* comp = nullptr;
            ViewId view;
        } tiler{&f.comp, childView};
        PlacementObserver observer;
        observer.userData = &tiler;
        observer.onViewStateChanged = [](void* userData, ViewId view) {
            auto* const t = static_cast<Tiler*>(userData);
            t->comp->syncAllViewTiledStates();
            if (const ViewHot* const vh = t->comp->views().hot(view); vh && !vh->floating && view == t->view) {
                (void)t->comp->setViewGeometry(view, RectI{0, 40, 640, 600});
            }
        };
        f.comp.setPlacementObserver(observer);
        const std::size_t logStart = child.configureLog.size();
        parent.destroy();
        f.client.pump(f.comp);
        QVERIFY(!f.comp.views().hot(childView)->floating);
        QVERIFY(child.configureLog.size() > logStart);
        for (std::size_t i = logStart; i < child.configureLog.size(); ++i) {
            QCOMPARE(child.configureLog[i].width, 640);
            QVERIFY(child.configureLog[i].tiled);
        }
        f.comp.setPlacementObserver(PlacementObserver{});
        xdg_dialog_v1_destroy(dialog);
        child.destroy();
        f.client.pump(f.comp);
    }

    // A popup of a layer surface moves with the layer surface, and its outputs follow it.
    void testLayerPopupOutputsFollowTheLayerSurface()
    {
        StateFixture f;
        QVERIFY(f.init());
        QVERIFY(f.client.layerShell);
        wl_surface* const layerSurface = wl_compositor_create_surface(f.client.compositor);
        zwlr_layer_surface_v1* const layer = zwlr_layer_shell_v1_get_layer_surface(
            f.client.layerShell, layerSurface, f.firstWlOutput, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "edge");
        std::uint32_t layerSerial = 0;
        static const zwlr_layer_surface_v1_listener kLayerListener = {
            .configure =
                [](void* data, zwlr_layer_surface_v1*, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                    *static_cast<std::uint32_t*>(data) = serial;
                },
            .closed = [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(layer, &kLayerListener, &layerSerial);
        zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_size(layer, 100, 40);
        wl_surface_commit(layerSurface);
        f.client.pump(f.comp);
        QVERIFY(layerSerial != 0);
        TestShmBuffer layerBuffer;
        QVERIFY(layerBuffer.create(f.client.shm, 100, 40));
        zwlr_layer_surface_v1_ack_configure(layer, layerSerial);
        wl_surface_attach(layerSurface, layerBuffer.buffer, 0, 0);
        wl_surface_commit(layerSurface);
        f.client.pump(f.comp);

        // The popup goes past the right edge of the first output into the second output.
        xdg_positioner* const positioner = xdg_wm_base_create_positioner(f.client.wmBase);
        xdg_positioner_set_size(positioner, 60, 30);
        xdg_positioner_set_anchor_rect(positioner, 80, 10, 1, 1);
        xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        wl_surface* const popupSurface = wl_compositor_create_surface(f.client.compositor);
        int popupOutputEvents = 0;
        static const wl_surface_listener kPopupSurfaceListener = {
            .enter =
                [](void* data, wl_surface*, wl_output*) {
                    ++*static_cast<int*>(data);
                },
            .leave =
                [](void* data, wl_surface*, wl_output*) {
                    ++*static_cast<int*>(data);
                },
            .preferred_buffer_scale = [](void*, wl_surface*, std::int32_t) { },
            .preferred_buffer_transform = [](void*, wl_surface*, std::uint32_t) { },
        };
        wl_surface_add_listener(popupSurface, &kPopupSurfaceListener, &popupOutputEvents);
        xdg_surface* const popupXdg = xdg_wm_base_get_xdg_surface(f.client.wmBase, popupSurface);
        xdg_popup* const popup = xdg_surface_get_popup(popupXdg, nullptr, positioner);
        xdg_positioner_destroy(positioner);
        zwlr_layer_surface_v1_get_popup(layer, popup);
        std::uint32_t popupSerial = 0;
        static const xdg_surface_listener kPopupXdgListener = {
            .configure =
                [](void* data, xdg_surface*, std::uint32_t serial) {
                    *static_cast<std::uint32_t*>(data) = serial;
                },
        };
        xdg_surface_add_listener(popupXdg, &kPopupXdgListener, &popupSerial);
        wl_surface_commit(popupSurface);
        f.client.pump(f.comp);
        QVERIFY(popupSerial != 0);
        TestShmBuffer popupBuffer;
        QVERIFY(popupBuffer.create(f.client.shm, 60, 30));
        xdg_surface_ack_configure(popupXdg, popupSerial);
        wl_surface_attach(popupSurface, popupBuffer.buffer, 0, 0);
        wl_surface_commit(popupSurface);
        f.client.pump(f.comp);
        QCOMPARE(popupOutputEvents, 2);

        // The layer surface moves away from the edge: the popup leaves the second output.
        zwlr_layer_surface_v1_set_margin(layer, 0, 200, 0, 0);
        wl_surface_commit(layerSurface);
        f.client.pump(f.comp);
        if (layerSerial != 0) {
            zwlr_layer_surface_v1_ack_configure(layer, layerSerial);
            wl_surface_commit(layerSurface);
            f.client.pump(f.comp);
        }
        QCOMPARE(popupOutputEvents, 3);

        xdg_popup_destroy(popup);
        xdg_surface_destroy(popupXdg);
        wl_surface_destroy(popupSurface);
        zwlr_layer_surface_v1_destroy(layer);
        wl_surface_destroy(layerSurface);
        f.client.pump(f.comp);
    }

    // A client whose null-buffer commit waits in the queue has unmapped. A change of its tiled state sends no
    // configure then: the configure of its next map carries the tiled states.
    void testTiledStatesWaitForAQueuedReset()
    {
#ifdef PHOSPHOR_HAVE_FIFO_V1
        StateFixture f;
        QVERIFY(f.init());
        QVERIFY(f.client.fifoMgr);
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        wp_fifo_v1* const fifo = wp_fifo_manager_v1_get_fifo(f.client.fifoMgr, win.surface);
        const auto fifoGuard = qScopeGuard([fifo]() {
            wp_fifo_v1_destroy(fifo);
        });
        QVERIFY(win.commitSize(f.client, f.comp, 400, 300, 0));
        wl_surface_attach(win.surface, win.shmBuf.buffer, 0, 0);
        wp_fifo_v1_set_barrier(fifo);
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        const ViewId viewId = f.onlyViewId();
        const SurfaceId sid = f.comp.views().hot(viewId)->surface;
        QVERIFY(f.comp.surfaces().hot(sid)->committed.fifoBarrierActive);
        wl_surface_attach(win.surface, nullptr, 0, 0);
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        QCOMPARE(f.comp.commitQueues().pendingCount(sid), std::size_t{1});
        QVERIFY(f.onlyView()->mapped);
        QVERIFY(!win.lastConfigureTiled);

        const int before = win.configureCount;
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.onlyView()->workspace, WorkspaceLayoutMode::Autotile));
        f.comp.syncAllViewTiledStates();
        f.client.pump(f.comp);
        QVERIFY(f.comp.isViewTiled(viewId));
        QCOMPARE(win.configureCount, before);

        f.comp.commitOutputFrame(f.firstOutput, 1, 16'000'000ULL);
        f.client.pump(f.comp);
        QVERIFY(!f.onlyView()->mapped);
        QCOMPARE(win.configureCount, before);
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        QVERIFY(win.configureCount > before);
        QVERIFY(win.lastConfigureTiled);
#else
        QSKIP("fifo-v1 is not available");
#endif
    }

    void testStateRequestAfterQueuedUnmapIsForRemap()
    {
#ifdef PHOSPHOR_HAVE_FIFO_V1
        StateFixture f;
        QVERIFY(f.init());
        QVERIFY(f.client.fifoMgr);
        // The null-buffer commit waits behind a fifo barrier. A set_maximized that comes after it is for the
        // remap: the unmap must not discard it, and the new initial configure carries it.
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        wp_fifo_v1* const fifo = wp_fifo_manager_v1_get_fifo(f.client.fifoMgr, win.surface);
        const auto fifoGuard = qScopeGuard([fifo]() {
            wp_fifo_v1_destroy(fifo);
        });
        QVERIFY(win.commitSize(f.client, f.comp, 400, 300, 0));
        wl_surface_attach(win.surface, win.shmBuf.buffer, 0, 0);
        wp_fifo_v1_set_barrier(fifo);
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        const SurfaceId sid = f.comp.views().hot(f.onlyViewId())->surface;
        QVERIFY(f.comp.surfaces().hot(sid)->committed.fifoBarrierActive);

        wl_surface_attach(win.surface, nullptr, 0, 0);
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(win.surface);
        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QCOMPARE(f.comp.commitQueues().pendingCount(sid), std::size_t{1});
        QVERIFY(f.onlyView()->mapped);

        f.comp.commitOutputFrame(f.firstOutput, 1, 16'000'000ULL);
        f.client.pump(f.comp);
        QVERIFY(!f.onlyView()->mapped);
        QVERIFY(f.comp.isViewMaximized(f.onlyViewId()));
        const int before = win.configureCount;
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        QVERIFY(win.configureCount > before);
        QVERIFY(win.lastConfigureMaximized);
        QCOMPARE(win.lastConfigureWidth, f.usable.width);
        QCOMPARE(win.lastConfigureHeight, f.usable.height);

        // Two null-buffer commits wait in the queue. The second reset discards set_fullscreen, which came
        // between them, and the remap applies only set_maximized, which came after both.
        QVERIFY(f.commitAtConfigure(win));
        wl_surface_attach(win.surface, win.shmBuf.buffer, 0, 0);
        wp_fifo_v1_set_barrier(fifo);
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        QVERIFY(f.comp.surfaces().hot(sid)->committed.fifoBarrierActive);
        wl_surface_attach(win.surface, nullptr, 0, 0);
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(win.surface);
        xdg_toplevel_set_fullscreen(win.toplevel, nullptr);
        wl_surface_attach(win.surface, nullptr, 0, 0);
        wl_surface_commit(win.surface);
        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QCOMPARE(f.comp.commitQueues().pendingCount(sid), std::size_t{2});

        f.comp.commitOutputFrame(f.firstOutput, 2, 32'000'000ULL);
        f.client.pump(f.comp);
        QCOMPARE(f.comp.commitQueues().pendingCount(sid), std::size_t{0});
        QVERIFY(f.comp.isViewMaximized(f.onlyViewId()));
        QVERIFY(!f.comp.isViewFullscreen(f.onlyViewId()));
        const int beforeSecond = win.configureCount;
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        QVERIFY(win.configureCount > beforeSecond);
        QVERIFY(win.lastConfigureMaximized);
        QVERIFY(!win.lastConfigureFullscreen);
#else
        QSKIP("fifo-v1 is not available");
#endif
    }

    void testSetFullscreenHonorsOutput()
    {
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        f.client.pump(f.comp);
        // Before and after the initial configure: that output, at its logical size, and in PerOutput mode a
        // workspace of that output.
        for (const std::unique_ptr<TestOutput>& out : f.client.outputs) {
            {
                TestToplevel win;
                wl_output* const output = out->output;
                QVERIFY(f.openWithState(win, [output](xdg_toplevel* tl) {
                    xdg_toplevel_set_fullscreen(tl, output);
                }));
                QVERIFY(f.onOutputAt(out->x));
                QCOMPARE(f.onlyView()->geometry, f.comp.outputs().hot(f.onlyView()->output)->logicalGeometry);
                QCOMPARE(win.initialConfigureWidth, f.onlyView()->geometry.width);
                QCOMPARE(win.initialConfigureHeight, f.onlyView()->geometry.height);
                QVERIFY(f.onOwnOutputWorkspace());
            }
            f.client.pump(f.comp);
            {
                TestToplevel win;
                QVERIFY(win.create(f.client, f.comp, "app.later", "Later", 400, 300));
                xdg_toplevel_set_fullscreen(win.toplevel, out->output);
                f.client.pump(f.comp);
                QVERIFY(win.lastConfigureFullscreen);
                QVERIFY(f.commitAtConfigure(win));
                QVERIFY(f.onOutputAt(out->x));
                QCOMPARE(f.onlyView()->geometry, f.comp.outputs().hot(f.onlyView()->output)->logicalGeometry);
                QVERIFY(f.onOwnOutputWorkspace());
            }
            f.client.pump(f.comp);
        }
    }

    void testStateEndedBeforeFirstBuffer()
    {
        StateFixture f;
        QVERIFY(f.init());
        for (const bool ssd : {true, false}) {
            // The client ends the state after the initial configure: the window maps at its own size inside
            // the work area of the output that it was to be fullscreen on.
            TestToplevel win;
            wl_output* const output = f.secondWlOutput;
            QVERIFY(f.openUnmapped(
                win,
                [output](xdg_toplevel* tl) {
                    xdg_toplevel_set_fullscreen(tl, output);
                },
                ssd));
            QVERIFY(win.lastConfigureFullscreen);
            xdg_toplevel_unset_fullscreen(win.toplevel);
            f.client.pump(f.comp);
            QVERIFY(!win.lastConfigureFullscreen);
            QVERIFY(f.answerZeroWithOwnSize(win));
            QVERIFY(f.onOutputAt(1280));
        }
        {
            // The compositor sets and ends the state before the initial commit: the initial configure is 0x0.
            TestToplevel win;
            bool toggled = false;
            QVERIFY(win.createUnmapped(f.client, f.comp, "app.ipc", "Ipc", [&f, &toggled](xdg_toplevel*) {
                f.client.pump(f.comp);
                toggled = f.onlyView() && f.comp.setViewMaximized(f.onlyViewId(), true)
                    && f.comp.setViewMaximized(f.onlyViewId(), false);
            }));
            QVERIFY(toggled);
            QVERIFY(f.onlyView());
            QCOMPARE(win.initialConfigureWidth, 0);
            QCOMPARE(win.initialConfigureHeight, 0);
            QVERIFY(!win.lastConfigureMaximized);
            // The geometry of the state is gone, so the placement at map chooses the position.
            QVERIFY(!f.onlyView()->hasExplicitGeometry);
            QVERIFY(f.answerZeroWithOwnSize(win));
        }
    }

    void testCompositorStateBeforeInitialCommit()
    {
        StateFixture f;
        QVERIFY(f.init());
        // The compositor (IPC, a script) maximizes the view before its initial commit, optionally after it gave
        // the view a geometry. The client maps maximized. Leaving the state goes back to that geometry, or lets
        // the client choose its size.
        for (const bool placed : {false, true}) {
            TestToplevel win;
            QVERIFY(win.createUnmapped(f.client, f.comp, "app.ipcmax", "IpcMax", [&f, placed](xdg_toplevel*) {
                f.client.pump(f.comp);
                if (const ViewId vid = f.onlyViewId(); vid.isValid()) {
                    if (placed) {
                        (void)f.comp.setViewGeometry(vid, StateFixture::kNormal);
                    }
                    (void)f.comp.setViewMaximized(vid, true);
                }
            }));
            QVERIFY(f.onlyView());
            QVERIFY(win.lastConfigureMaximized);
            QCOMPARE(win.initialConfigureWidth, f.usable.width);
            QVERIFY(f.commitAtConfigure(win));
            QVERIFY(f.comp.setViewMaximized(f.onlyViewId(), false));
            f.client.pump(f.comp);
            QVERIFY(!win.lastConfigureMaximized);
            if (placed) {
                QCOMPARE(win.lastConfigureWidth, StateFixture::kNormal.width);
                QCOMPARE(win.lastConfigureHeight, StateFixture::kNormal.height);
                QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);
            } else {
                QVERIFY(f.answerZeroWithOwnSize(win));
            }
        }
        f.client.pump(f.comp);
        {
            // The client ends the state that the compositor applied before the initial commit: the initial
            // configure is 0x0, and the placement at map chooses the position.
            TestToplevel win;
            QVERIFY(win.createUnmapped(f.client, f.comp, "app.ipcunset", "IpcUnset", [&f](xdg_toplevel* tl) {
                f.client.pump(f.comp);
                if (const ViewId vid = f.onlyViewId(); vid.isValid()) {
                    (void)f.comp.setViewMaximized(vid, true);
                }
                xdg_toplevel_unset_maximized(tl);
            }));
            QVERIFY(f.onlyView());
            QCOMPARE(win.initialConfigureWidth, 0);
            QCOMPARE(win.initialConfigureHeight, 0);
            QVERIFY(!win.lastConfigureMaximized);
            QVERIFY(!f.onlyView()->hasExplicitGeometry);
            QVERIFY(f.answerZeroWithOwnSize(win));
        }
    }

    void testRemapWithBothStatesKeepsGeometry()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        QVERIFY(f.unmapAndCommitAgain(win, [](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
            xdg_toplevel_set_fullscreen(tl, nullptr);
        }));
        QVERIFY(win.lastConfigureFullscreen);
        QVERIFY(f.commitAtConfigure(win));
        xdg_toplevel_unset_fullscreen(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(win.lastConfigureMaximized);
        QVERIFY(f.commitAtConfigure(win));
        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QCOMPARE(win.lastConfigureWidth, StateFixture::kNormal.width);
        QCOMPARE(win.lastConfigureHeight, StateFixture::kNormal.height);
        QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);

        // A null-buffer unmap while maximized and fullscreen (maximized while fullscreen) also goes back.
        xdg_toplevel_set_fullscreen(win.toplevel, nullptr);
        f.client.pump(f.comp);
        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(f.unmapAndCommitAgain(win));
        QVERIFY(win.commitSize(f.client, f.comp, 400, 300, win.lastConfigureSerial));
        QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);
    }

    void testUnsetFullscreenBeforeInitialCommitDropsOutput()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        wl_output* const output = f.secondWlOutput;
        QVERIFY(win.createUnmapped(f.client, f.comp, "app.undo", "Undo", [output](xdg_toplevel* tl) {
            xdg_toplevel_set_fullscreen(tl, output);
            xdg_toplevel_unset_fullscreen(tl);
        }));
        QCOMPARE(win.initialConfigureWidth, 0);
        QCOMPARE(win.initialConfigureHeight, 0);
        QVERIFY(!win.lastConfigureFullscreen);
        QVERIFY(f.onOutputAt(0));
    }

    void testDisabledOutputIsNotUsedForFullscreen()
    {
        StateFixture f;
        QVERIFY(f.init());
        QVERIFY(f.comp.setOutputEnabled(f.secondOutputId, false));
        f.client.pump(f.comp);
        TestToplevel win;
        wl_output* const output = f.secondWlOutput;
        QVERIFY(f.openWithState(win, [output](xdg_toplevel* tl) {
            xdg_toplevel_set_fullscreen(tl, output);
        }));
        QCOMPARE(f.onlyView()->geometry, f.firstArea);
    }

    void testIconNoBufferAndForeignToplevelDestroy()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        // 1. Destroying wl_buffer while attached to live xdg_toplevel_icon_v1 posts NO_BUFFER error.
        {
            TestClient iconClient;
            QVERIFY(iconClient.connect(comp.display().socketName(), comp));
            QVERIFY(iconClient.iconManager != nullptr);
            TestShmBuffer buf;
            QVERIFY(buf.create(iconClient.shm, 16, 16));
            xdg_toplevel_icon_v1* icon = xdg_toplevel_icon_manager_v1_create_icon(iconClient.iconManager);
            xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, 1);
            iconClient.pump(comp);
            buf.destroy();
            iconClient.pump(comp);
            QVERIFY(wl_display_get_error(iconClient.display) == EPROTO);
            const std::uint32_t errCode = wl_display_get_protocol_error(iconClient.display, nullptr, nullptr);
            QCOMPARE(errCode, static_cast<std::uint32_t>(XDG_TOPLEVEL_ICON_V1_ERROR_NO_BUFFER));
            xdg_toplevel_icon_v1_destroy(icon);
        }

        // 2. Destroying the exported xdg_toplevel (while keeping wl_surface alive) revokes the export.
        TestClient clientA;
        TestClient clientB;
        QVERIFY(clientA.connect(comp.display().socketName(), comp));
        QVERIFY(clientB.connect(comp.display().socketName(), comp));
        TestToplevel parentWin;
        QVERIFY(parentWin.create(clientA, comp, "app.fgnp", "FgnParent", 400, 300));

        std::string handle;
        zxdg_exported_v2* exp = zxdg_exporter_v2_export_toplevel(clientA.exporter, parentWin.surface);
        static const zxdg_exported_v2_listener kExpL = {
            .handle =
                [](void* d, zxdg_exported_v2*, const char* h) {
                    *static_cast<std::string*>(d) = h ? h : "";
                },
        };
        zxdg_exported_v2_add_listener(exp, &kExpL, &handle);
        clientA.pump(comp);
        QVERIFY(!handle.empty());

        bool revoked = false;
        zxdg_imported_v2* imp = zxdg_importer_v2_import_toplevel(clientB.importer, handle.c_str());
        static const zxdg_imported_v2_listener kImpL = {
            .destroyed =
                [](void* d, zxdg_imported_v2*) {
                    *static_cast<bool*>(d) = true;
                },
        };
        zxdg_imported_v2_add_listener(imp, &kImpL, &revoked);
        clientB.pump(comp);
        QVERIFY(!revoked);

        // Destroy ONLY xdg_toplevel while keeping parentWin.surface alive.
        xdg_toplevel_destroy(parentWin.toplevel);
        parentWin.toplevel = nullptr;
        clientA.pump(comp);
        clientB.pump(comp);
        QVERIFY(revoked);

        zxdg_imported_v2_destroy(imp);
        zxdg_exported_v2_destroy(exp);
        parentWin.destroy();
        clientA.pump(comp);
        clientB.pump(comp);
    }

    void testLiveViewsPreservedAndWorkspaceOrderingAndDragTransport()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-regressions");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        // 1. Ordered workspaces stay in creation order after removing a middle workspace.
        const WorkspaceId ws1 = comp.activeWorkspace();
        const WorkspaceId ws2 = comp.createWorkspace("Two");
        const WorkspaceId ws3 = comp.createWorkspace("Three");
        QCOMPARE(comp.orderedWorkspaces().size(), std::size_t{3});
        QCOMPARE(comp.workspacePosition(ws1), 1u);
        QCOMPARE(comp.workspacePosition(ws2), 2u);
        QCOMPARE(comp.workspacePosition(ws3), 3u);
        QVERIFY(comp.removeWorkspace(ws2));
        QCOMPARE(comp.orderedWorkspaces().size(), std::size_t{2});
        QCOMPARE(comp.orderedWorkspaces()[0], ws1);
        QCOMPARE(comp.orderedWorkspaces()[1], ws3);
        QCOMPARE(comp.workspacePosition(ws3), 2u);
        QCOMPARE(comp.workspaceAtPosition(2), ws3);

        // 2. WindowDrag transport methods (beginDrag / updateDragCursor / endDrag) execute cleanly.
        MockHostObserver hostObs;
        placement.host()->addObserver(&hostObs);
        auto removeObs = qScopeGuard([&placement, &hostObs]() {
            placement.host()->removeObserver(&hostObs);
        });

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.drag", "DragWin", 400, 300));
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId vid = comp.stackingOrder().front();
        const QString stableId = QString::fromStdString(comp.views().cold(vid)->stableId);

        placement.onDragStarted(PhosphorHost::toWindowId(vid), stableId, QRectF(0, 0, 400, 300));
        placement.onDragMoved(stableId, QPointF(200, 200));
        placement.onDragStopped(PhosphorHost::toWindowId(vid), stableId, /*cancelled=*/true);
        QCoreApplication::processEvents();

        // 3. Closing a view after an interactive resize MUST still emit onWindowClosed (m_liveViews preserved!).
        comp.injectPointerMotionAbsolute(10, 400.0, 150.0);
        comp.injectPointerButton(11, BTN_LEFT, true);
        QVERIFY(comp.beginInteractiveResize(vid, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        comp.injectPointerButton(12, BTN_LEFT, false);
        client.pump(comp);

        win.destroy();
        client.pump(comp);
        QCOMPARE(hostObs.closedCount, 1);
    }

    void testSsdInsetsAndInteractiveResizeCoalescing()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        comp.setClockOverrideNs(40'000'000'000ULL);

        DecorationStyle style = comp.decorationStyle();
        style.enabled = true;
        style.titleBarHeight = 28;
        style.borderWidth = 2;
        comp.setDecorationStyle(style);

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-ssd-coalesce");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
        QVERIFY(autotile != nullptr);
        auto* algoReg = autotile->algorithmRegistry();
        QVERIFY(algoReg != nullptr);
        algoReg->registerAlgorithm(QStringLiteral("p6-test-split-ssd"), new DeterministicSplitAlgorithm(algoReg));
        rt->settings()->setAutotileEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(),
                                              QStringLiteral("autotile:p6-test-split-ssd"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        TestToplevel winA;
        TestToplevel winB;
        // Use mixed-case appIds (like real "Alacritty") to verify canonicalIdForView lookup during resize.
        QVERIFY(winA.create(client, comp, "Alacritty.A", "Left", 500, 500));
        QVERIFY(winB.create(client, comp, "Alacritty.B", "Right", 500, 500));
        QCoreApplication::processEvents();
        client.pump(comp);

        QVERIFY(comp.stackingOrder().size() >= 2);
        const ViewId viewA = comp.stackingOrder().at(0);
        const ViewId viewB = comp.stackingOrder().at(1);
        comp.setViewServerDecorations(viewA, true);
        comp.setViewServerDecorations(viewB, true);
        // Trigger a retile now that both views have SSD enabled so PlacementController applies SSD insets.
        autotile->retile(QStringLiteral("OUT-1"));
        QCoreApplication::processEvents();
        client.pump(comp);
        if (winA.lastConfigureWidth > 0 && winA.lastConfigureHeight > 0) {
            QVERIFY(winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight,
                                    winA.lastConfigureSerial));
        }
        if (winB.lastConfigureWidth > 0 && winB.lastConfigureHeight > 0) {
            QVERIFY(winB.commitSize(client, comp, winB.lastConfigureWidth, winB.lastConfigureHeight,
                                    winB.lastConfigureSerial));
        }

        // 1. SSD frame geometry fits cleanly inside the tile slot (titlebar + border never clipped above y=0).
        const ExclusiveInsets insetsA = comp.viewDecorationInsets(viewA);
        QCOMPARE(insetsA.top, 30); // titleBarHeight (28) + borderWidth (2)
        QCOMPARE(insetsA.bottom, 2);
        QCOMPARE(insetsA.left, 2);
        QCOMPARE(insetsA.right, 2);

        const RectI contentA = comp.views().hot(viewA)->geometry;
        const RectI frameA = comp.viewFrameGeometry(viewA);
        QCOMPARE(contentA.x, frameA.x + insetsA.left);
        QCOMPARE(contentA.y, frameA.y + insetsA.top);
        QCOMPARE(contentA.width, frameA.width - insetsA.left - insetsA.right);
        QCOMPARE(contentA.height, frameA.height - insetsA.top - insetsA.bottom);
        QVERIFY(frameA.y >= 0);
        QVERIFY(contentA.y >= style.titleBarHeight + style.borderWidth);

        const auto snapA = placement.host()->windowSnapshot(PhosphorHost::toWindowId(viewA));
        QVERIFY(snapA.has_value());
        QCOMPARE(snapA->frameGeometry.toRect(), QRect(frameA.x, frameA.y, frameA.width, frameA.height));

        // 2. Rapid unacked pointer motion during tiled interactive resize must coalesce rather than
        //    canceling the in-flight LayoutTransaction before clients can commit.
        // Advance past the initial open Transform2D animation so viewA and viewB sit at 1.0x scale.
        comp.setClockOverrideNs(41'000'000'000ULL);
        comp.advanceEffects(41'000'000'000ULL);
        const int startWidthA = contentA.width;
        const int startSumWidth = contentA.width + comp.views().hot(viewB)->geometry.width;
        comp.injectPointerMotionAbsolute(100, static_cast<double>(frameA.right()), 400.0);
        comp.injectPointerButton(101, BTN_LEFT, true);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Resize);
        QCOMPARE(comp.interactiveGrab().view, viewA);
        QVERIFY(comp.interactiveGrab().handledByPlacement);

        const std::uint64_t txBefore = placement.interactiveResizeTransactionsStarted();
        comp.injectPointerMotionAbsolute(110, static_cast<double>(frameA.right() + 20), 400.0);
        client.pump(comp);
        const std::uint64_t firstTxId = comp.layoutTransactions().activeTransactionId();
        QVERIFY(firstTxId != 0);
        const std::int32_t firstConfigureW = winA.lastConfigureWidth;
        QCOMPARE(placement.interactiveResizeTransactionsStarted() - txBefore, std::uint64_t{1});

        // Burst 4 more motion events while tx1 is still unacked. The compositor must not cancel tx1.
        for (int step : {40, 60, 80, 120}) {
            comp.injectPointerMotionAbsolute(static_cast<std::uint32_t>(110 + step),
                                             static_cast<double>(frameA.right() + step), 400.0);
            client.pump(comp);
            QCOMPARE(comp.layoutTransactions().activeTransactionId(), firstTxId);
        }
        QCOMPARE(placement.interactiveResizeTransactionsStarted() - txBefore, std::uint64_t{1});

        // Committing tx1 completes it and immediately flushes the coalesced +120px proposal as tx2.
        QVERIFY(
            winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight, winA.lastConfigureSerial));
        QVERIFY(
            winB.commitSize(client, comp, winB.lastConfigureWidth, winB.lastConfigureHeight, winB.lastConfigureSerial));
        QCOMPARE(comp.views().hot(viewA)->geometry.width, firstConfigureW);
        QCOMPARE(placement.interactiveResizeTransactionsStarted() - txBefore, std::uint64_t{2});
        QVERIFY(comp.layoutTransactions().hasActiveTransaction());
        QVERIFY(winA.lastConfigureWidth > firstConfigureW);

        // Committing tx2 applies the final +120px width atomically across both windows.
        const std::int32_t secondConfigureW = winA.lastConfigureWidth;
        QVERIFY(
            winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight, winA.lastConfigureSerial));
        QVERIFY(
            winB.commitSize(client, comp, winB.lastConfigureWidth, winB.lastConfigureHeight, winB.lastConfigureSerial));
        QCOMPARE(comp.views().hot(viewA)->geometry.width, secondConfigureW);
        QVERIFY(comp.views().hot(viewA)->geometry.width >= startWidthA + 100);
        QCOMPARE(comp.views().hot(viewA)->geometry.width + comp.views().hot(viewB)->geometry.width, startSumWidth);

        comp.injectPointerButton(300, BTN_LEFT, false);
        QCoreApplication::processEvents();
        client.pump(comp);
        if (winA.lastConfigureWidth > 0 && winA.lastConfigureHeight > 0) {
            QVERIFY(winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight,
                                    winA.lastConfigureSerial));
        }
        if (winB.lastConfigureWidth > 0 && winB.lastConfigureHeight > 0) {
            QVERIFY(winB.commitSize(client, comp, winB.lastConfigureWidth, winB.lastConfigureHeight,
                                    winB.lastConfigureSerial));
        }

        // 3. Free / floating interactive resize also coalesces rapid unacked motion and commits
        //    lastRequestedGeometry on release even when the final transaction is still in flight.
        const QString winAId = placement.canonicalIdForView(viewA);
        rt->windowTracker()->setWindowFloating(winAId, true);
        QCoreApplication::processEvents();
        QVERIFY(comp.views().hot(viewA)->floating);
        QVERIFY(comp.setViewGeometry(viewA, RectI{40, 60, 400, 300}, /*interactive=*/false, /*forceConfigure=*/true));
        client.pump(comp);
        QVERIFY(winA.commitSize(client, comp, 400, 300, winA.lastConfigureSerial));

        comp.injectPointerMotionAbsolute(400, 442.0, 200.0);
        comp.injectPointerButton(401, BTN_LEFT, true);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Resize);
        QCOMPARE(comp.interactiveGrab().view, viewA);
        QVERIFY(!comp.interactiveGrab().handledByPlacement);

        comp.injectPointerMotionAbsolute(410, 472.0, 200.0); // +30 -> 430
        client.pump(comp);
        const std::uint64_t floatTx1 = comp.layoutTransactions().activeTransactionId();
        QVERIFY(floatTx1 != 0);
        QCOMPARE(winA.lastConfigureWidth, 430);

        // Rapid burst while floatTx1 is unacked must coalesce without canceling floatTx1.
        comp.injectPointerMotionAbsolute(420, 502.0, 200.0); // +60 -> 460
        comp.injectPointerMotionAbsolute(430, 562.0, 200.0); // +120 -> 520
        client.pump(comp);
        QCOMPARE(comp.layoutTransactions().activeTransactionId(), floatTx1);

        // Commit floatTx1 and verify the coalesced 520px configure flushes as floatTx2.
        QVERIFY(winA.commitSize(client, comp, 430, 300, winA.lastConfigureSerial));
        QCOMPARE(comp.views().hot(viewA)->geometry.width, 430);
        QVERIFY(comp.layoutTransactions().hasActiveTransaction());
        QCOMPARE(winA.lastConfigureWidth, 520);

        // Release mouse button before the client commits floatTx2. Geometry must settle at 520.
        comp.injectPointerButton(450, BTN_LEFT, false);
        client.pump(comp);
        QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QCOMPARE(comp.views().hot(viewA)->geometry.width, 520);
        QCOMPARE(winA.lastConfigureWidth, 520);

        // 4. CSD / noBorder view has zero decoration insets.
        QVERIFY(comp.setViewNoBorder(viewA, true));
        const ExclusiveInsets noBorderInsets = comp.viewDecorationInsets(viewA);
        QCOMPARE(noBorderInsets, ExclusiveInsets{});
        QCOMPARE(comp.viewFrameGeometry(viewA), comp.views().hot(viewA)->geometry);

        winB.destroy();
        winA.destroy();
        client.pump(comp);
    }

    void testFluidInteractiveResizeOptimization()
    {
        // Part 1: Verify unchanged-size scrolling neighbors skip redundant configures
        // and move atomically. Verify rapid drag motion runs at most one transaction per frame.
        {
            ScopedTestEnv env;
            QVERIFY(env.dir.isValid());

            Compositor comp;
            std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
            QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
            comp.setDecorationMode(DecorationMode::ClientSide);

            PlacementControllerOptions opts;
            opts.registerOnSessionBus = false;
            opts.appDirectoryName = QStringLiteral("phosphor-test-p6-fluid-scroll");
            PlacementController placement(&comp, opts);
            QVERIFY(placement.start());
            const auto stopGuard = qScopeGuard([&placement]() {
                placement.stop();
            });

            auto* rt = placement.runtime();
            QVERIFY(rt != nullptr);
            QVERIFY(rt->settings() != nullptr);
            QVERIFY(rt->layoutManager() != nullptr);
            auto* scrollEngine = qobject_cast<PhosphorScrollEngine::ScrollEngine*>(rt->scrollEngine());
            QVERIFY(scrollEngine != nullptr);

            rt->settings()->setScrollingEnabled(true);
            rt->settings()->setScrollingDefaultColumnWidthKind(0);
            rt->settings()->setScrollingDefaultColumnWidthValue(0.45);
            rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(), QStringLiteral("scrolling:"));
            QCoreApplication::processEvents();
            QTRY_VERIFY(scrollEngine->isActiveOnScreen(QStringLiteral("OUT-1")));

            TestClient client;
            QVERIFY(client.connect(comp.display().socketName(), comp));

            TestToplevel winA;
            TestToplevel winB;
            std::uint32_t ackedA = 0;
            std::uint32_t ackedB = 0;
            const auto settleBoth = [&]() -> bool {
                for (int round = 0; round < 6; ++round) {
                    QCoreApplication::processEvents();
                    client.pump(comp);
                    bool anyCommitted = false;
                    auto syncOne = [&](TestToplevel& w, std::uint32_t& lastAcked) -> bool {
                        if (!w.toplevel || w.lastConfigureSerial == 0 || w.lastConfigureSerial == lastAcked) {
                            return true;
                        }
                        const std::int32_t cw = w.lastConfigureWidth > 0 ? w.lastConfigureWidth : w.shmBuf.width;
                        const std::int32_t ch = w.lastConfigureHeight > 0 ? w.lastConfigureHeight : w.shmBuf.height;
                        if (cw <= 0 || ch <= 0) {
                            return false;
                        }
                        const std::uint32_t serial = w.lastConfigureSerial;
                        if (!w.commitSize(client, comp, cw, ch, serial)) {
                            return false;
                        }
                        lastAcked = serial;
                        anyCommitted = true;
                        return true;
                    };
                    if (!syncOne(winA, ackedA) || !syncOne(winB, ackedB)) {
                        return false;
                    }
                    comp.applyCommits();
                    if (!anyCommitted && !comp.layoutTransactions().hasActiveTransaction()) {
                        return true;
                    }
                }
                return !comp.layoutTransactions().hasActiveTransaction();
            };

            QVERIFY(winA.create(client, comp, "org.phosphor.fluidA", "Fluid A", 400, 400));
            QVERIFY(settleBoth());
            QVERIFY(winB.create(client, comp, "org.phosphor.fluidB", "Fluid B", 400, 400));
            QVERIFY(settleBoth());

            QVERIFY(comp.stackingOrder().size() >= 2);
            const ViewId viewA = comp.stackingOrder().at(0);
            const ViewId viewB = comp.stackingOrder().at(1);
            QVERIFY(viewA.isValid());
            QVERIFY(viewB.isValid());

            comp.focusView(viewA);
            QVERIFY(settleBoth());
            const ViewHot* vhA = comp.views().hot(viewA);
            const ViewHot* vhB = comp.views().hot(viewB);
            QVERIFY(vhA != nullptr);
            QVERIFY(vhB != nullptr);
            const RectI beforeA = vhA->geometry;
            const RectI beforeB = vhB->geometry;
            QVERIFY(beforeB.x > beforeA.x);

            // Enter live-presenting mode so frame pacing activates.
            comp.finishFrame(16);
            QCOMPARE(comp.presentedFrameSequence(), std::uint64_t{1});

            comp.injectPointerMotionAbsolute(100, static_cast<double>(beforeA.x + beforeA.width), 400.0);
            comp.injectPointerButton(101, BTN_LEFT, true);
            QVERIFY(comp.beginInteractiveResize(viewA, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
            QVERIFY(comp.interactiveGrab().handledByPlacement);
            client.pump(comp);

            const int bConfiguresBefore = winB.configureCount;
            const std::uint64_t txBefore = placement.interactiveResizeTransactionsStarted();

            // Drag winA wider by 60px. winA receives a resizing configure, while winB
            // keeps the same size and receives no redundant configure.
            comp.injectPointerMotionAbsolute(110, static_cast<double>(beforeA.x + beforeA.width + 60), 400.0);
            client.pump(comp);
            QVERIFY(comp.layoutTransactions().hasActiveTransaction());
            QCOMPARE(placement.interactiveResizeTransactionsStarted() - txBefore, std::uint64_t{1});
            QVERIFY(winA.lastConfigureWidth > beforeA.width);
            QVERIFY(winA.lastConfigureResizing);
            QCOMPARE(winB.configureCount, bConfiguresBefore);
            QVERIFY(!winB.lastConfigureResizing);
            vhB = comp.views().hot(viewB);
            QVERIFY(vhB != nullptr);
            QCOMPARE(vhB->geometry, beforeB);

            // Committing winA alone completes the transaction and shifts winB atomically.
            QVERIFY(winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight,
                                    winA.lastConfigureSerial));
            ackedA = winA.lastConfigureSerial;
            QVERIFY(!comp.layoutTransactions().hasActiveTransaction());
            vhA = comp.views().hot(viewA);
            vhB = comp.views().hot(viewB);
            QVERIFY(vhA != nullptr);
            QVERIFY(vhB != nullptr);
            QCOMPARE(vhA->geometry.width, winA.lastConfigureWidth);
            QVERIFY(vhB->geometry.x > beforeB.x);
            QCOMPARE(vhB->geometry.width, beforeB.width);
            QCOMPARE(vhB->geometry.height, beforeB.height);
            QCOMPARE(winB.configureCount, bConfiguresBefore);

            // Rapid motion within the same presented frame coalesces until finishFrame().
            for (int dx : {80, 100, 120}) {
                comp.injectPointerMotionAbsolute(static_cast<std::uint32_t>(110 + dx),
                                                 static_cast<double>(beforeA.x + beforeA.width + dx), 400.0);
                client.pump(comp);
            }
            QCOMPARE(placement.interactiveResizeTransactionsStarted() - txBefore, std::uint64_t{1});

            // Advancing the frame dispatches the coalesced 120px proposal immediately.
            comp.finishFrame(32);
            client.pump(comp);
            QCOMPARE(placement.interactiveResizeTransactionsStarted() - txBefore, std::uint64_t{2});
            QVERIFY(winA.lastConfigureWidth >= beforeA.width + 100);
            QVERIFY(winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight,
                                    winA.lastConfigureSerial));
            ackedA = winA.lastConfigureSerial;
            QCOMPARE(winB.configureCount, bConfiguresBefore);

            // Releasing the button sends a final configure clearing resizing on winA.
            comp.injectPointerButton(250, BTN_LEFT, false);
            QVERIFY(settleBoth());
            QVERIFY(!winA.lastConfigureResizing);

            winB.destroy();
            winA.destroy();
            client.pump(comp);
        }

        // Part 2: Verify an interactive resize transaction times out at 80ms and crops
        // the late client while updating the fast neighbor.
        {
            ScopedTestEnv env;
            QVERIFY(env.dir.isValid());

            Compositor comp;
            std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
            QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
            comp.setDecorationMode(DecorationMode::ClientSide);
            comp.setClockOverrideNs(1'000'000'000ULL);

            PlacementControllerOptions opts;
            opts.registerOnSessionBus = false;
            opts.appDirectoryName = QStringLiteral("phosphor-test-p6-fluid-timeout");
            PlacementController placement(&comp, opts);
            QVERIFY(placement.start());
            const auto stopGuard = qScopeGuard([&placement]() {
                placement.stop();
            });

            auto* rt = placement.runtime();
            QVERIFY(rt != nullptr);
            QVERIFY(rt->settings() != nullptr);
            QVERIFY(rt->layoutManager() != nullptr);
            auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
            QVERIFY(autotile != nullptr);
            auto* algoReg = autotile->algorithmRegistry();
            QVERIFY(algoReg != nullptr);
            algoReg->registerAlgorithm(QStringLiteral("p6-fluid-timeout"), new DeterministicSplitAlgorithm(algoReg));
            rt->settings()->setAutotileEnabled(true);
            rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(),
                                                  QStringLiteral("autotile:p6-fluid-timeout"));
            QCoreApplication::processEvents();
            QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));

            TestClient client;
            QVERIFY(client.connect(comp.display().socketName(), comp));

            TestToplevel winA;
            TestToplevel winB;
            QVERIFY(winA.create(client, comp, "org.phosphor.toA", "Timeout A", 600, 800));
            QVERIFY(winB.create(client, comp, "org.phosphor.toB", "Timeout B", 600, 800));
            QCoreApplication::processEvents();
            client.pump(comp);

            QVERIFY(comp.stackingOrder().size() >= 2);
            const ViewId viewA = comp.stackingOrder().at(0);
            const ViewId viewB = comp.stackingOrder().at(1);
            QVERIFY(viewA.isValid());
            QVERIFY(viewB.isValid());

            std::uint32_t ackedA = 0;
            std::uint32_t ackedB = 0;
            for (int round = 0; round < 6; ++round) {
                QCoreApplication::processEvents();
                client.pump(comp);
                bool anyCommitted = false;
                auto syncOne = [&](TestToplevel& w, std::uint32_t& lastAcked) -> bool {
                    if (!w.toplevel || w.lastConfigureSerial == 0 || w.lastConfigureSerial == lastAcked) {
                        return true;
                    }
                    const std::int32_t cw = w.lastConfigureWidth > 0 ? w.lastConfigureWidth : w.shmBuf.width;
                    const std::int32_t ch = w.lastConfigureHeight > 0 ? w.lastConfigureHeight : w.shmBuf.height;
                    if (cw <= 0 || ch <= 0) {
                        return false;
                    }
                    const std::uint32_t serial = w.lastConfigureSerial;
                    if (!w.commitSize(client, comp, cw, ch, serial)) {
                        return false;
                    }
                    lastAcked = serial;
                    anyCommitted = true;
                    return true;
                };
                QVERIFY(syncOne(winA, ackedA));
                QVERIFY(syncOne(winB, ackedB));
                comp.applyCommits();
                if (!anyCommitted && !comp.layoutTransactions().hasActiveTransaction()) {
                    break;
                }
            }
            QVERIFY(!comp.layoutTransactions().hasActiveTransaction());

            const ViewHot* vhA = comp.views().hot(viewA);
            QVERIFY(vhA != nullptr);
            const RectI startA = vhA->geometry;

            comp.injectPointerMotionAbsolute(100, static_cast<double>(startA.x + startA.width), 400.0);
            comp.injectPointerButton(101, BTN_LEFT, true);
            QVERIFY(comp.beginInteractiveResize(viewA, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
            QVERIFY(comp.interactiveGrab().handledByPlacement);
            comp.injectPointerMotionAbsolute(110, static_cast<double>(startA.x + startA.width + 100), 400.0);
            client.pump(comp);
            QVERIFY(comp.layoutTransactions().hasActiveTransaction());

            // Fast client A commits. Slow client B does not commit.
            QVERIFY(winA.lastConfigureWidth > 0 && winA.lastConfigureHeight > 0);
            QVERIFY(winA.commitSize(client, comp, winA.lastConfigureWidth, winA.lastConfigureHeight,
                                    winA.lastConfigureSerial));
            QVERIFY(comp.layoutTransactions().hasActiveTransaction());

            // At 70ms (under 80ms), the transaction stays active.
            comp.setClockOverrideNs(1'070'000'000ULL);
            comp.applyCommits();
            QVERIFY(comp.layoutTransactions().hasActiveTransaction());

            // At 85ms (past 80ms kInteractiveResizeTimeoutNs), the transaction completes and crops late B.
            comp.setClockOverrideNs(1'085'000'000ULL);
            comp.applyCommits();
            QVERIFY(!comp.layoutTransactions().hasActiveTransaction());
            vhA = comp.views().hot(viewA);
            const ViewHot* vhB = comp.views().hot(viewB);
            QVERIFY(vhA != nullptr);
            QVERIFY(vhB != nullptr);
            QVERIFY(!vhA->croppedLateClient);
            QVERIFY(vhB->croppedLateClient);
            QCOMPARE(vhA->geometry.width, winA.lastConfigureWidth);

            comp.injectPointerButton(200, BTN_LEFT, false);
            winB.destroy();
            winA.destroy();
            client.pump(comp);
        }
    }

    void testSimultaneousClientDisconnectNoReentrantFlushUaf()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs;
        specs.push_back(OutputSpec{"OUT-1", 1200, 800, 60000, 0, 0, 1.0});
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        const auto shutdownGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-disconnect-flush");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        QVERIFY(rt->settings() != nullptr);
        QVERIFY(rt->layoutManager() != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
        QVERIFY(autotile != nullptr);
        auto* algoReg = autotile->algorithmRegistry();
        QVERIFY(algoReg != nullptr);
        algoReg->registerAlgorithm(QStringLiteral("p6-disconnect-split"), new DeterministicSplitAlgorithm(algoReg));
        rt->settings()->setAutotileEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(),
                                              QStringLiteral("autotile:p6-disconnect-split"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));

        {
            // Connect 3 separate Wayland clients so each owns a wl_client node.
            // Map one tiled window per client.
            TestClient client1;
            TestClient client2;
            TestClient client3;
            QVERIFY(client1.connect(comp.display().socketName(), comp));
            QVERIFY(client2.connect(comp.display().socketName(), comp));
            QVERIFY(client3.connect(comp.display().socketName(), comp));

            TestToplevel win1;
            TestToplevel win2;
            TestToplevel win3;
            QVERIFY(win1.create(client1, comp, "org.phosphor.disc1", "Disc 1", 400, 400));
            QVERIFY(win2.create(client2, comp, "org.phosphor.disc2", "Disc 2", 400, 400));
            QVERIFY(win3.create(client3, comp, "org.phosphor.disc3", "Disc 3", 400, 400));

            for (int round = 0; round < 6; ++round) {
                QCoreApplication::processEvents();
                client1.pump(comp);
                client2.pump(comp);
                client3.pump(comp);
                comp.applyCommits();
            }
            QCOMPARE(comp.display().clientCount(), std::size_t{3});
            QCOMPARE(comp.stackingOrder().size(), std::size_t{3});

            // Sever all 3 client sockets abruptly while all 3 surfaces remain
            // mapped on the server, then clean up client-side proxies locally.
            QCOMPARE(::shutdown(wl_display_get_fd(client1.display), SHUT_RDWR), 0);
            QCOMPARE(::shutdown(wl_display_get_fd(client2.display), SHUT_RDWR), 0);
            QCOMPARE(::shutdown(wl_display_get_fd(client3.display), SHUT_RDWR), 0);
            win1.destroy();
            win2.destroy();
            win3.destroy();
        }

        // Dispatching and flushing tear down all 3 dead clients. Re-entrant
        // beginLayoutTransaction() calls to flushClients() must not re-enter
        // wl_display_flush_clients() or free the next client.
        comp.display().dispatchPending(0);
        QCoreApplication::processEvents();
        comp.display().dispatchPending(0);
        QCoreApplication::processEvents();

        QCOMPARE(comp.display().clientCount(), std::size_t{0});
        QCOMPARE(comp.stackingOrder().size(), std::size_t{0});
        QVERIFY(!comp.layoutTransactions().hasActiveTransaction());
    }

    void testStage3SharedHandlersAndDecorationManager()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs;
        specs.push_back(OutputSpec{"OUT-1", 1920, 1080, 60000, 0, 0, 1.0});
        specs.push_back(OutputSpec{"OUT-2", 1920, 1080, 60000, 1920, 0, 1.0});
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        const auto shutdownGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        QCOMPARE(comp.outputs().ids().size(), std::size_t{2});
        const OutputId out2 = comp.outputs().ids().at(1);

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-stage3");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        QVERIFY(placement.decorationManager() != nullptr);
        QVERIFY(placement.snapAssistHandler() != nullptr);
        QVERIFY(placement.snapHandler() != nullptr);
        QVERIFY(placement.screenChangeHandler() != nullptr);

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win1;
        TestToplevel win2;
        TestToplevel win3;
        // Two windows share one appId to test exact canonical-ID exclusion in Snap Assist.
        QVERIFY(win1.create(client, comp, "org.phosphor.s3a", "Stage3 A1", 640, 480));
        QVERIFY(win2.create(client, comp, "org.phosphor.s3a", "Stage3 A2", 640, 480));
        QVERIFY(win3.create(client, comp, "org.phosphor.s3b", "Stage3 B", 640, 480));
        for (int i = 0; i < 4; ++i) {
            QCoreApplication::processEvents();
            client.pump(comp);
            comp.applyCommits();
        }
        QCOMPARE(comp.stackingOrder().size(), std::size_t{3});
        const ViewId v1 = comp.stackingOrder().at(0);
        const ViewId v2 = comp.stackingOrder().at(1);
        const ViewId v3 = comp.stackingOrder().at(2);
        const QString canon1 = placement.canonicalIdForView(v1);
        const QString canon2 = placement.canonicalIdForView(v2);
        const QString canon3 = placement.canonicalIdForView(v3);
        QVERIFY(canon1.contains(QLatin1Char('|')));
        QVERIFY(canon2.contains(QLatin1Char('|')));
        QVERIFY(canon3.contains(QLatin1Char('|')));

        // 1. PhosphorHost::findWindowByStableId matches exact canonical IDs, and DecorationManager toggles SSD.
        QCOMPARE(placement.host()->findWindowByStableId(canon1), PhosphorHost::toWindowId(v1));
        QCOMPARE(placement.host()->findWindowByStableId(canon2), PhosphorHost::toWindowId(v2));
        QVERIFY(!placement.host()->findWindowByStableId(QStringLiteral("missing")).isValid());
        // Bare instance suffix must not fuzzy-match a composite canonical ID.
        const QString bare1 = QString::fromStdString(comp.views().cold(v1)->stableId);
        QVERIFY(!placement.host()->findWindowByStableId(bare1).isValid());

        // Enable SSD on v1 so DecorationManager physically toggles noBorder.
        comp.setViewServerDecorations(v1, true);
        QVERIFY(!comp.views().hot(v1)->noBorder);
        placement.decorationManager()->setRuleOverride(canon1, true);
        QVERIFY(placement.decorationManager()->isBorderless(canon1));
        QVERIFY(comp.views().hot(v1)->noBorder);
        placement.decorationManager()->setRuleOverride(canon1, std::nullopt);
        QVERIFY(!placement.decorationManager()->isBorderless(canon1));
        QVERIFY(!comp.views().hot(v1)->noBorder);

        // 2. PlacementSnapAssistHandler excludes both the exact excluded window and snapped windows
        //    even when two windows share the same appId.
        const auto candidates =
            placement.snapAssistHandler()->buildCandidates(canon1, QStringLiteral("OUT-1"), QSet<QString>{canon3});
        QCOMPARE(candidates.size(), 1);
        QCOMPARE(candidates[0].windowId, canon2);
        QCOMPARE(candidates[0].compositorHandle, QString::number(PhosphorHost::toWindowId(v2).value));

        // 3. PlacementSnapHandler stores pre-snap geometry under the canonical ID recognized by WindowTracker.
        QVERIFY(placement.snapHandler()->storePreSnapGeometry(PhosphorHost::toWindowId(v1), QRectF(50, 60, 640, 480)));
        QCoreApplication::processEvents();
        QVERIFY(placement.runtime()->windowTracker()->hasPreTileGeometry(canon1));
        placement.snapHandler()->adoptMinimizeFloated(canon1);
        QVERIFY(placement.snapHandler()->isMinimizeFloated(canon1));

        // 4. PlacementScreenChangeHandler captures evacuees before output removal and builds S0 settle rows.
        QVERIFY(comp.moveViewToOutput(v2, out2));
        QCoreApplication::processEvents();
        QVERIFY(comp.removeOutput(out2));
        QCoreApplication::processEvents();
        QVERIFY(placement.screenChangeHandler()->isScreenChangeInProgress());
        const auto settleRows = placement.screenChangeHandler()->buildSettleRows();
        bool foundEvacueeRow = false;
        for (const auto& row : settleRows) {
            if (row.windowId == canon2) {
                foundEvacueeRow = true;
                QVERIFY(row.hasS0);
                QCOMPARE(row.s0ScreenId, QStringLiteral("OUT-2"));
            }
        }
        QVERIFY(foundEvacueeRow);
        // Pruning the parked output record by canonical ID drops the S0 evacuee entry.
        placement.screenChangeHandler()->noteParkDropped(canon2, QStringLiteral("OUT-2"));
        for (const auto& row : placement.screenChangeHandler()->buildSettleRows()) {
            if (row.windowId == canon2) {
                QVERIFY(!row.hasS0);
            }
        }

        // 5. Window teardown clears active DecorationManager ownership and PlacementSnapHandler state.
        placement.decorationManager()->setRuleOverride(canon1, true);
        QVERIFY(placement.decorationManager()->isOwned(canon1));
        QVERIFY(placement.decorationManager()->isBorderless(canon1));
        win1.destroy();
        win2.destroy();
        win3.destroy();
        for (int i = 0; i < 4; ++i) {
            client.pump(comp);
            comp.applyCommits();
            QCoreApplication::processEvents();
        }
        QVERIFY(!placement.decorationManager()->isOwned(canon1));
        QVERIFY(!placement.decorationManager()->isBorderless(canon1));
        QVERIFY(!placement.snapHandler()->isMinimizeFloated(canon1));
    }

    void testCrossHostDialogTilingAndOutputMove()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{
            OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .x = 0, .y = 0, .hasExplicitPosition = true},
            OutputSpec{.name = "OUT-2", .width = 1280, .height = 720, .x = 1280, .y = 0, .hasExplicitPosition = true},
        })));
        QCOMPARE(comp.outputs().size(), std::size_t{2});
        const OutputId out2 = comp.outputByName("OUT-2");
        QVERIFY(out2.isValid());

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        QVERIFY(rt->layoutService() != nullptr);
        QVERIFY(rt->tilingService() != nullptr);
        QVERIFY(rt->windowTracker() != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
        QVERIFY(autotile != nullptr);
        auto* algoReg = autotile->algorithmRegistry();
        QVERIFY(algoReg != nullptr);
        algoReg->registerAlgorithm(QStringLiteral("p6-cross-host-split"), new DeterministicSplitAlgorithm(algoReg));

        rt->layoutService()->assignLayoutToScreen(QStringLiteral("OUT-1"),
                                                  QStringLiteral("autotile:p6-cross-host-split"));
        rt->layoutService()->assignLayoutToScreen(QStringLiteral("OUT-2"),
                                                  QStringLiteral("autotile:p6-cross-host-split"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-2")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QVERIFY(client.wmDialog != nullptr);

        // Map a window with an unparented non-modal xdg_dialog_v1 attached before the initial commit (GTK4 pattern).
        TestToplevel win;
        xdg_dialog_v1* dlg = nullptr;
        QVERIFY(win.create(client, comp, "org.test.gtk", "GtkWin", 400, 300, [&](xdg_toplevel* tl) {
            dlg = xdg_wm_dialog_v1_get_xdg_dialog(client.wmDialog, tl);
        }));
        QVERIFY(dlg != nullptr);
        for (int i = 0; i < 4; ++i) {
            client.pump(comp);
            comp.applyCommits();
            QCoreApplication::processEvents();
        }

        QCOMPARE(comp.stackingOrder().size(), std::size_t{1});
        const ViewId vid = comp.stackingOrder().at(0);
        QVERIFY(comp.views().hot(vid) != nullptr);
        const QString canon = placement.canonicalIdForView(vid);
        QVERIFY(!canon.isEmpty());
        QVERIFY(canon.startsWith(QStringLiteral("org.test.gtk|")));
        QVERIFY(!comp.views().hot(vid)->floating);
        QVERIFY(placement.tilingHandler() != nullptr);
        QVERIFY(placement.tilingHandler()->isManagedScreen(QStringLiteral("OUT-1")));
        QVERIFY(placement.tilingHandler()->isManagedScreen(QStringLiteral("OUT-2")));
        QCOMPARE(placement.tilingHandler()->tiledScreenForWindow(canon), QStringLiteral("OUT-1"));
        QVERIFY(placement.runtime()->tilingService()->currentTilesJson(QStringLiteral("OUT-1")).contains(canon));

        // Cross-output move between two managed autotile outputs releases OUT-1 and adopts onto OUT-2.
        QVERIFY(comp.moveViewToOutput(vid, out2));
        for (int i = 0; i < 4; ++i) {
            client.pump(comp);
            comp.applyCommits();
            QCoreApplication::processEvents();
        }
        QCOMPARE(placement.tilingHandler()->tiledScreenForWindow(canon), QStringLiteral("OUT-2"));
        QVERIFY(!placement.runtime()->tilingService()->currentTilesJson(QStringLiteral("OUT-1")).contains(canon));
        QVERIFY(placement.runtime()->tilingService()->currentTilesJson(QStringLiteral("OUT-2")).contains(canon));

        // Post-map set_modal floats the window in Compositor, WindowTracker, and PlacementTilingHandler.
        xdg_dialog_v1_set_modal(dlg);
        for (int i = 0; i < 4; ++i) {
            client.pump(comp);
            comp.applyCommits();
            QCoreApplication::processEvents();
        }
        QVERIFY(comp.views().hot(vid) != nullptr);
        QVERIFY(comp.views().hot(vid)->floating);
        QVERIFY(placement.runtime()->windowTracker()->isWindowFloating(canon));
        QVERIFY(!placement.tilingHandler()->isWindowTiled(canon));

        // Moving a modal/floating dialog across managed outputs keeps it floating and preserves auto-float.
        const OutputId out1 = comp.outputByName("OUT-1");
        QVERIFY(out1.isValid());
        QVERIFY(comp.moveViewToOutput(vid, out1));
        for (int i = 0; i < 4; ++i) {
            client.pump(comp);
            comp.applyCommits();
            QCoreApplication::processEvents();
        }
        QVERIFY(comp.views().hot(vid)->floating);
        QVERIFY(!placement.tilingHandler()->isWindowTiled(canon));
        QVERIFY(comp.moveViewToOutput(vid, out2));
        for (int i = 0; i < 4; ++i) {
            client.pump(comp);
            comp.applyCommits();
            QCoreApplication::processEvents();
        }
        QVERIFY(comp.views().hot(vid)->floating);

        // Calling unset_modal clears dialog auto-floating in both Compositor and WindowTracker despite the echo-back.
        xdg_dialog_v1_unset_modal(dlg);
        for (int i = 0; i < 4; ++i) {
            client.pump(comp);
            comp.applyCommits();
            QCoreApplication::processEvents();
        }
        QVERIFY(!comp.views().hot(vid)->floating);
        QVERIFY(!placement.runtime()->windowTracker()->isWindowFloating(canon));
        QCOMPARE(placement.tilingHandler()->tiledScreenForWindow(canon), QStringLiteral("OUT-2"));
        QVERIFY(placement.runtime()->tilingService()->currentTilesJson(QStringLiteral("OUT-2")).contains(canon));

        // updatedWindowGeometriesReady must ignore views on managed tiling screens or on another screen.
        const RectI tiledFrameBefore = comp.viewFrameGeometry(vid);
        PhosphorProtocol::WindowGeometryEntry staleReapply;
        staleReapply.windowId = canon;
        staleReapply.screenId = QStringLiteral("OUT-1");
        staleReapply.x = 40;
        staleReapply.y = 40;
        staleReapply.width = 300;
        staleReapply.height = 200;
        Q_EMIT placement.runtime()->windowTracker()->updatedWindowGeometriesReady({staleReapply});
        QCoreApplication::processEvents();
        QCOMPARE(comp.viewFrameGeometry(vid), tiledFrameBefore);

        // Emitting windowsUntiledOnScreen clears PlacementTilingHandler membership on that screen.
        Q_EMIT placement.runtime()->tilingService()->windowsUntiledOnScreen(QStringLiteral("OUT-2"), {canon});
        QCoreApplication::processEvents();
        QVERIFY(!placement.tilingHandler()->isWindowTiled(canon));

        // Re-tile and then switch OUT-2 off autotile: managedScreensChanged clears tiled membership.
        placement.tilingHandler()->markWindowTiled(QStringLiteral("OUT-2"), canon);
        QVERIFY(placement.tilingHandler()->isWindowTiled(canon));
        Q_EMIT placement.runtime()->tilingService()->managedScreensChanged({QStringLiteral("OUT-1")}, false, {});
        QCoreApplication::processEvents();
        QVERIFY(!placement.tilingHandler()->isWindowTiled(canon));

        xdg_dialog_v1_destroy(dlg);
        win.destroy();
        for (int i = 0; i < 4; ++i) {
            client.pump(comp);
            comp.applyCommits();
            QCoreApplication::processEvents();
        }
        QVERIFY(!placement.tilingHandler()->isWindowTiled(canon));
    }

    void testCompositeIdCacheFollowsItsIds()
    {
        // The frame path keeps the composite id of a view that the window tracker does not know.
        CompositeIdCache cache;
        const QString stable = QStringLiteral("phosphor-view-7");
        const QString first = cache.get(stable, QStringLiteral("app.a"));
        QCOMPARE(first, QStringLiteral("app.a|phosphor-view-7"));
        // The same ids give the same string, with no new allocation.
        const QString& again = cache.get(stable, QStringLiteral("app.a"));
        QCOMPARE(again.constData(), first.constData());
        // A changed app id gives a new composite at the next call, whenever that call comes. A
        // cache that waited to be told kept the old app id when the change came unseen.
        QCOMPARE(cache.get(stable, QStringLiteral("app.b")), QStringLiteral("app.b|phosphor-view-7"));
        QCOMPARE(cache.get(QStringLiteral("phosphor-view-8"), QStringLiteral("app.b")),
                 QStringLiteral("app.b|phosphor-view-8"));
        // No app id: the stable id alone.
        QCOMPARE(cache.get(stable, QString()), stable);
        QCOMPARE(cache.get(stable, QStringLiteral("app.a")), first);
    }

    void testManagedQueryConvertsViewIdsOnce()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        const auto settle = [&] {
            for (int i = 0; i < 4; ++i) {
                client.pump(comp);
                comp.applyCommits();
                QCoreApplication::processEvents();
            }
        };
        TestToplevel winA;
        TestToplevel winB;
        QVERIFY(winA.create(client, comp, "app.a", "Window A", 400, 300));
        QVERIFY(winB.create(client, comp, "app.b", "Window B", 400, 300));
        settle();
        QCOMPARE(comp.views().size(), std::size_t{2});
        const ViewId viewA = comp.stackingOrder().at(0);
        const ViewId viewB = comp.stackingOrder().at(1);

        // The decoration controller asks this for each mapped view in each frame. The first answer
        // converts the stable id, the app id and the output name. The same ids convert no more.
        const bool managedA = placement.isViewManagedByPlacement(viewA);
        const bool managedB = placement.isViewManagedByPlacement(viewB);
        const std::uint64_t settled = placement.idTextConversionCount();
        QVERIFY(settled >= 3);
        for (int frame = 0; frame < 100; ++frame) {
            QCOMPARE(placement.isViewManagedByPlacement(viewA), managedA);
            QCOMPARE(placement.isViewManagedByPlacement(viewB), managedB);
        }
        QCOMPARE(placement.idTextConversionCount(), settled);

        // A changed app id converts once more.
        xdg_toplevel_set_app_id(winA.toplevel, "app.renamed");
        wl_surface_commit(winA.surface);
        settle();
        QCOMPARE(comp.views().cold(viewA)->appId, std::string("app.renamed"));
        (void)placement.isViewManagedByPlacement(viewA);
        QCOMPARE(placement.idTextConversionCount(), settled + 1);

        // A destroyed view leaves no cached strings behind.
        const std::size_t cachedWithBoth = placement.idTextCacheSize();
        winB.destroy();
        settle();
        QCOMPARE(comp.views().size(), std::size_t{1});
        QCOMPARE(placement.idTextCacheSize(), cachedWithBoth - 1);
        winA.destroy();
        settle();
    }

    // workspace#159: a tiled window that raises its xdg_toplevel min size after it maps must reach
    // the tiling engine and change the layout, and a lowered min must reach it too.
    void testTiledMinSizeChangeAfterMapRelayouts()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-minsize");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
        QVERIFY(autotile != nullptr);
        auto* algoReg = autotile->algorithmRegistry();
        QVERIFY(algoReg != nullptr);
        algoReg->registerAlgorithm(QStringLiteral("p6-minsize-split"), new DeterministicSplitAlgorithm(algoReg));
        rt->settings()->setAutotileEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(),
                                              QStringLiteral("autotile:p6-minsize-split"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        auto pumpAll = [&]() {
            for (int i = 0; i < 6; ++i) {
                client.pump(comp);
                comp.applyCommits();
                QCoreApplication::processEvents();
            }
        };

        TestToplevel winA;
        TestToplevel winB;
        QVERIFY(winA.create(client, comp, "app.a", "Left", 600, 800));
        QVERIFY(winB.create(client, comp, "app.b", "Right", 600, 800));
        pumpAll();
        QVERIFY(comp.stackingOrder().size() >= 2);
        const ViewId viewA = comp.stackingOrder().at(0);
        const QString idA = placement.canonicalIdForView(viewA);
        QCOMPARE(placement.tilingHandler()->tiledScreenForWindow(idA), QStringLiteral("OUT-1"));
        QCOMPARE(autotile->windowMinimumSize(idA), QSize(0, 0));

        const auto zoneWidthOfA = [&]() -> int {
            PhosphorTiles::TilingState* state = autotile->tilingStateForScreen(QStringLiteral("OUT-1"));
            if (!state) {
                return -1;
            }
            const int index = state->tiledWindows().indexOf(idA);
            const QVector<QRect> zones = state->calculatedZones();
            return (index >= 0 && index < zones.size()) ? zones.at(index).width() : -1;
        };
        QVERIFY(zoneWidthOfA() > 0);
        QVERIFY(zoneWidthOfA() < 800);

        // Raise the minimum after the window is mapped and tiled.
        xdg_toplevel_set_min_size(winA.toplevel, 800, 0);
        wl_surface_commit(winA.surface);
        pumpAll();
        QTRY_VERIFY(autotile->windowMinimumSize(idA).width() >= 800);
        QTRY_VERIFY(zoneWidthOfA() >= 800);
        pumpAll();
        QVERIFY(winA.lastConfigureWidth >= 800);

        // Lower it again: the engine drops the constraint, and the layout returns.
        xdg_toplevel_set_min_size(winA.toplevel, 0, 0);
        wl_surface_commit(winA.surface);
        pumpAll();
        QTRY_COMPARE(autotile->windowMinimumSize(idA), QSize(0, 0));
        QTRY_VERIFY(zoneWidthOfA() > 0 && zoneWidthOfA() < 800);

        // The engines lay out the minimum with the tile decoration insets. A no-border or
        // server-side decoration change moves them, and the engine takes the new minimum.
        comp.setViewServerDecorations(viewA, false);
        xdg_toplevel_set_min_size(winA.toplevel, 300, 200);
        wl_surface_commit(winA.surface);
        pumpAll();
        QCOMPARE(comp.viewTileDecorationInsets(viewA), ExclusiveInsets{});
        QTRY_COMPARE(autotile->windowMinimumSize(idA), QSize(300, 200));
        comp.setViewServerDecorations(viewA, true);
        pumpAll();
        const ExclusiveInsets tileInsets = comp.viewTileDecorationInsets(viewA);
        QVERIFY(tileInsets.left + tileInsets.right > 0);
        const QSize decoratedMin(300 + tileInsets.left + tileInsets.right, 200 + tileInsets.top + tileInsets.bottom);
        QTRY_COMPARE(autotile->windowMinimumSize(idA), decoratedMin);

        // A fullscreen view draws no decoration, so a server-side decoration change moves only
        // its tile insets. The engine takes the new minimum before the view leaves fullscreen.
        comp.setViewServerDecorations(viewA, false);
        pumpAll();
        QTRY_COMPARE(autotile->windowMinimumSize(idA), QSize(300, 200));
        QVERIFY(comp.setViewFullscreen(viewA, true));
        pumpAll();
        QVERIFY(comp.isViewFullscreen(viewA));
        comp.setViewServerDecorations(viewA, true);
        pumpAll();
        QVERIFY(comp.isViewFullscreen(viewA));
        QTRY_COMPARE(autotile->windowMinimumSize(idA), decoratedMin);
        QVERIFY(comp.setViewFullscreen(viewA, false));
        pumpAll();
        QTRY_VERIFY(placement.tilingHandler()->isWindowTiled(idA));

        QVERIFY(comp.setViewNoBorder(viewA, true));
        pumpAll();
        QTRY_COMPARE(autotile->windowMinimumSize(idA), QSize(300, 200));
        QVERIFY(comp.setViewNoBorder(viewA, false));
        pumpAll();
        QTRY_COMPARE(autotile->windowMinimumSize(idA), decoratedMin);

        // A float and a return to the tiles keep the minimum. It counts the tile insets in both
        // states, so the floating border does not change it.
        QVERIFY(comp.setViewFloating(viewA, true));
        pumpAll();
        QCOMPARE(autotile->windowMinimumSize(idA), decoratedMin);
        QVERIFY(comp.setViewFloating(viewA, false));
        pumpAll();
        QTRY_VERIFY(placement.tilingHandler()->isWindowTiled(idA));
        QCOMPARE(autotile->windowMinimumSize(idA), decoratedMin);

        // The same through the engine's own float toggle (the keyboard path). The compositor
        // reports minimums live, so the engine keeps the minimum on the return, and the first
        // layout after the return already gives the window its minimum.
        xdg_toplevel_set_min_size(winA.toplevel, 800, 200);
        wl_surface_commit(winA.surface);
        pumpAll();
        const QSize wideMin(800 + tileInsets.left + tileInsets.right, 200 + tileInsets.top + tileInsets.bottom);
        QTRY_COMPARE(autotile->windowMinimumSize(idA), wideMin);
        QTRY_VERIFY(zoneWidthOfA() >= wideMin.width());
        autotile->toggleWindowFloat(idA, QStringLiteral("OUT-1"));
        pumpAll();
        QTRY_VERIFY(!placement.tilingHandler()->isWindowTiled(idA));
        autotile->toggleWindowFloat(idA, QStringLiteral("OUT-1"));
        QVERIFY(placement.tilingHandler()->isWindowTiled(idA));
        QCOMPARE(autotile->windowMinimumSize(idA), wideMin);
        QVERIFY2(zoneWidthOfA() >= wideMin.width(), qPrintable(QString::number(zoneWidthOfA())));
        pumpAll();
        QCOMPARE(autotile->windowMinimumSize(idA), wideMin);
        xdg_toplevel_set_min_size(winA.toplevel, 300, 200);
        wl_surface_commit(winA.surface);
        pumpAll();
        QTRY_COMPARE(autotile->windowMinimumSize(idA), decoratedMin);

        // A decoration style change moves the tile insets of every view. A floating view keeps
        // its minimum for its return to the tiles, so the engine takes the new one too.
        QVERIFY(comp.setViewFloating(viewA, true));
        pumpAll();
        DecorationStyle style = comp.decorationStyle();
        style.borderWidth = 6;
        comp.setDecorationStyle(style);
        pumpAll();
        const ExclusiveInsets wideInsets = comp.viewTileDecorationInsets(viewA);
        QCOMPARE(wideInsets.left, 6);
        QTRY_COMPARE(autotile->windowMinimumSize(idA),
                     QSize(300 + wideInsets.left + wideInsets.right, 200 + wideInsets.top + wideInsets.bottom));

        // A maximized view draws no border, so a border width change moves only its tile insets.
        // The view keeps its geometry, and the style change alone sends the new minimum.
        QVERIFY(comp.setViewMaximized(viewA, true));
        pumpAll();
        style.borderWidth = 9;
        comp.setDecorationStyle(style);
        pumpAll();
        const ExclusiveInsets widerInsets = comp.viewTileDecorationInsets(viewA);
        QCOMPARE(widerInsets.left, 9);
        QTRY_COMPARE(autotile->windowMinimumSize(idA),
                     QSize(300 + widerInsets.left + widerInsets.right, 200 + widerInsets.top + widerInsets.bottom));

        // A minimum set before the first buffer reaches the engine with the map.
        const std::vector<ViewId> beforeC = comp.stackingOrder();
        TestToplevel winC;
        QVERIFY(winC.create(client, comp, "app.c", "Third", 400, 300, [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_min_size(toplevel, 250, 150);
        }));
        pumpAll();
        ViewId viewC;
        for (const ViewId id : comp.stackingOrder()) {
            if (std::find(beforeC.begin(), beforeC.end(), id) == beforeC.end()) {
                viewC = id;
            }
        }
        QVERIFY(viewC.isValid());
        const QString idC = placement.canonicalIdForView(viewC);
        const ExclusiveInsets insetsC = comp.viewTileDecorationInsets(viewC);
        QCOMPARE(autotile->windowMinimumSize(idC),
                 QSize(250 + insetsC.left + insetsC.right, 150 + insetsC.top + insetsC.bottom));

        // stop() drops the minimum of every view the engines heard of.
        QVERIFY(placement.reportedMinSizeCount() > 0);
        placement.stop();
        QCOMPARE(placement.reportedMinSizeCount(), 0);

        winC.destroy();
        winB.destroy();
        winA.destroy();
        client.pump(comp);
    }

    void testWindowGeometryIsTheTiledFrame_data()
    {
        QTest::addColumn<double>("scale");
        QTest::newRow("scale 1") << 1.0;
        QTest::newRow("scale 1.5") << 1.5;
    }

    // workspace#162: a window with client-side shadows tiles with its window geometry, not its surface. The frame
    // fills the tile, the configure carries the frame size, and the shadows draw outside the tile.
    void testWindowGeometryIsTheTiledFrame()
    {
        QFETCH(double, scale);
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        // 1200x800 logical at each scale.
        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1",
                                                 .width = static_cast<std::int32_t>(std::lround(1200 * scale)),
                                                 .height = static_cast<std::int32_t>(std::lround(800 * scale)),
                                                 .scale = scale,
                                                 .hasExplicitScale = true}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        const OutputId outputId = comp.outputs().ids().front();
        QCOMPARE(comp.outputs().hot(outputId)->logicalGeometry, (RectI{0, 0, 1200, 800}));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-window-geometry");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
        QVERIFY(autotile != nullptr);
        autotile->algorithmRegistry()->registerAlgorithm(
            QStringLiteral("p6-geometry-split"), new DeterministicSplitAlgorithm(autotile->algorithmRegistry()));
        rt->settings()->setAutotileEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(),
                                              QStringLiteral("autotile:p6-geometry-split"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        // The left, top, right and bottom shadow sizes differ, so that a swapped side or axis shows.
        const RectI shadow{14, 8, 18, 22};
        TestToplevel shadowed;
        TestToplevel plain;
        std::uint32_t shadowedCommitted = 0;
        std::uint32_t plainCommitted = 0;
        // Each client answers each configure at its size, as a client does.
        auto pumpAll = [&]() -> bool {
            for (int i = 0; i < 8; ++i) {
                client.pump(comp);
                comp.applyCommits();
                QCoreApplication::processEvents();
                if (shadowed.lastConfigureSerial != shadowedCommitted && shadowed.lastConfigureWidth > 0) {
                    shadowedCommitted = shadowed.lastConfigureSerial;
                    if (!shadowed.commitShadowed(client, comp, shadowed.lastConfigureWidth,
                                                 shadowed.lastConfigureHeight, shadow, shadowedCommitted)) {
                        return false;
                    }
                }
                if (plain.lastConfigureSerial != plainCommitted && plain.lastConfigureWidth > 0 && plain.surface) {
                    plainCommitted = plain.lastConfigureSerial;
                    if (!plain.commitSize(client, comp, plain.lastConfigureWidth, plain.lastConfigureHeight,
                                          plainCommitted)) {
                        return false;
                    }
                }
            }
            return true;
        };

        QVERIFY(shadowed.createUnmapped(client, comp, "app.shadowed", "Shadowed"));
        shadowedCommitted = shadowed.lastConfigureSerial;
        QVERIFY(shadowed.commitShadowed(client, comp, 500, 400, shadow, shadowedCommitted));
        QVERIFY(plain.create(client, comp, "app.plain", "Plain", 500, 400));
        plainCommitted = plain.lastConfigureSerial;
        QVERIFY(pumpAll());

        QCOMPARE(comp.stackingOrder().size(), std::size_t{2});
        const auto viewWithAppId = [&](std::string_view appId) {
            for (const ViewId id : comp.stackingOrder()) {
                if (const ViewCold* const vc = comp.views().cold(id); vc && vc->appId == appId) {
                    return id;
                }
            }
            return ViewId{};
        };
        const ViewId shadowedView = viewWithAppId("app.shadowed");
        const ViewId plainView = viewWithAppId("app.plain");
        QVERIFY(shadowedView.isValid());
        QVERIFY(plainView.isValid());
        const QString shadowedId = placement.canonicalIdForView(shadowedView);
        const QString plainId = placement.canonicalIdForView(plainView);
        PhosphorTiles::TilingState* const state = autotile->tilingStateForScreen(QStringLiteral("OUT-1"));
        QVERIFY(state != nullptr);
        const auto zoneOf = [&](const QString& id) -> RectI {
            const int index = state->tiledWindows().indexOf(id);
            const QVector<QRect> zones = state->calculatedZones();
            if (index < 0 || index >= zones.size()) {
                return {};
            }
            const QRect zone = zones.at(index);
            return RectI{zone.x(), zone.y(), zone.width(), zone.height()};
        };
        const RectI shadowedZone = zoneOf(shadowedId);
        const RectI plainZone = zoneOf(plainId);
        QVERIFY(!shadowedZone.isEmpty());
        QVERIFY(!plainZone.isEmpty());
        // The layout applies on a timer, and each client then answers its configure.
        const auto settledAt = [&](ViewId view, const RectI& zone) {
            const ViewHot* const vh = comp.views().hot(view);
            const RectI wg = comp.viewWindowGeometry(view);
            return vh && vh->geometry == zone && !vh->croppedLateClient && wg.width == zone.width
                && wg.height == zone.height;
        };
        QTRY_VERIFY(pumpAll() && settledAt(shadowedView, shadowedZone) && settledAt(plainView, plainZone));

        // The frame is the tile, and the configure asks for the frame size.
        const ViewHot* const svh = comp.views().hot(shadowedView);
        QVERIFY(svh != nullptr);
        QCOMPARE(svh->geometry, shadowedZone);
        QCOMPARE(comp.viewFrameGeometry(shadowedView), shadowedZone);
        QCOMPARE(shadowed.lastConfigureWidth, shadowedZone.width);
        QCOMPARE(shadowed.lastConfigureHeight, shadowedZone.height);
        // A tile has neighbors on its edges, so the clients drop their shadows there.
        QVERIFY(shadowed.lastConfigureTiled);
        QVERIFY(plain.lastConfigureTiled);
        QCOMPARE(comp.viewWindowGeometry(shadowedView),
                 (RectI{shadow.x, shadow.y, shadowedZone.width, shadowedZone.height}));

        // The buffer is at the frame origin minus the shadow, so the shadows draw outside the tile.
        const SurfaceHot* const ssh = comp.surfaces().hot(svh->surface);
        QVERIFY(ssh != nullptr);
        const RectI shadowedSurface{shadowedZone.x - shadow.x, shadowedZone.y - shadow.y,
                                    shadow.x + shadowedZone.width + shadow.width,
                                    shadow.y + shadowedZone.height + shadow.height};
        QCOMPARE(comp.scene().globalGeometry(ssh->contentNode), shadowedSurface);
        QCOMPARE(comp.viewVisualBounds(shadowedView, svh->geometry), shadowedSurface);

        // Input in the frame goes to the surface at the frame position in the surface.
        double localX = 0.0;
        double localY = 0.0;
        ViewId hitView;
        QCOMPARE(comp.surfaceAt(shadowedZone.x + 3.0, shadowedZone.y + 5.0, localX, localY, &hitView), svh->surface);
        QCOMPARE(hitView, shadowedView);
        QCOMPARE(localX, static_cast<double>(shadow.x + 3));
        QCOMPARE(localY, static_cast<double>(shadow.y + 5));

        // The frames do not overlap, and the window without a geometry fills its tile with its surface.
        const ViewHot* const pvh = comp.views().hot(plainView);
        QVERIFY(pvh != nullptr);
        QCOMPARE(pvh->geometry, plainZone);
        QVERIFY(!shadowedZone.intersects(plainZone));
        QCOMPARE(comp.scene().globalGeometry(comp.surfaces().hot(pvh->surface)->contentNode), plainZone);
        QCOMPARE(comp.viewVisualBounds(plainView, pvh->geometry), plainZone);

        // Maximized, the frame is the work area, and the shadows stay outside it.
        QVERIFY(comp.setViewMaximized(shadowedView, true));
        const RectI workArea = comp.outputs().hot(outputId)->workArea();
        QTRY_VERIFY(pumpAll() && settledAt(shadowedView, workArea));
        const ViewHot* const maxVh = comp.views().hot(shadowedView);
        QCOMPARE(shadowed.lastConfigureWidth, workArea.width);
        QVERIFY(shadowed.lastConfigureMaximized);
        QVERIFY(!shadowed.lastConfigureTiled);
        QCOMPARE(comp.scene().globalGeometry(comp.surfaces().hot(maxVh->surface)->contentNode).x,
                 workArea.x - shadow.x);
        QVERIFY(comp.setViewMaximized(shadowedView, false));
        QTRY_VERIFY(pumpAll() && settledAt(shadowedView, zoneOf(shadowedId)));
        QVERIFY(shadowed.lastConfigureTiled);

        // Fullscreen covers the output with the frame.
        QVERIFY(comp.setViewFullscreen(shadowedView, true));
        QTRY_VERIFY(pumpAll() && settledAt(shadowedView, RectI{0, 0, 1200, 800}));
        QCOMPARE(comp.scene().globalGeometry(comp.surfaces().hot(comp.views().hot(shadowedView)->surface)->contentNode),
                 (RectI{-shadow.x, -shadow.y, shadow.x + 1200 + shadow.width, shadow.y + 800 + shadow.height}));
        QVERIFY(!shadowed.lastConfigureTiled);
        QVERIFY(comp.setViewFullscreen(shadowedView, false));
        QTRY_VERIFY(pumpAll() && settledAt(shadowedView, zoneOf(shadowedId)));
        QVERIFY(shadowed.lastConfigureTiled);

        // A floating window has no neighbors on its edges. Each configure has the floating size without the tiled
        // states: no configure has the old size with the new states.
        const RectI tile = zoneOf(shadowedId);
        std::size_t logStart = shadowed.configureLog.size();
        QVERIFY(comp.setViewFloating(shadowedView, true));
        QTRY_VERIFY(pumpAll() && !shadowed.lastConfigureTiled);
        QVERIFY(pumpAll());
        const RectI floating = comp.views().hot(shadowedView)->geometry;
        QVERIFY(shadowed.configureLog.size() > logStart);
        for (std::size_t i = logStart; i < shadowed.configureLog.size(); ++i) {
            QVERIFY(!shadowed.configureLog[i].tiled);
            QCOMPARE(shadowed.configureLog[i].width, floating.width);
        }

        // Tiled again, each configure has the tile and the tiled states.
        logStart = shadowed.configureLog.size();
        QVERIFY(comp.setViewFloating(shadowedView, false));
        QTRY_VERIFY(pumpAll() && shadowed.lastConfigureTiled && settledAt(shadowedView, zoneOf(shadowedId)));
        QVERIFY(pumpAll());
        QVERIFY(shadowed.configureLog.size() > logStart);
        for (std::size_t i = logStart; i < shadowed.configureLog.size(); ++i) {
            QVERIFY(shadowed.configureLog[i].tiled);
            QCOMPARE(shadowed.configureLog[i].width, tile.width);
        }

        // Placement stops tiling the output. No frame runs here: placement itself sends the states.
        rt->settings()->setAutotileEnabled(false);
        QTRY_VERIFY(pumpAll() && !shadowed.lastConfigureTiled && !plain.lastConfigureTiled);
        QVERIFY(!comp.isViewTiled(shadowedView));

        plain.destroy();
        shadowed.destroy();
        client.pump(comp);
    }

    // xdg-shell: the window geometry is double-buffered, a commit applies it, and it is clamped to the bounds of
    // the surface tree. A surface without one has those bounds, its subsurfaces too. A popup is placed relative to
    // the window geometry of its parent, with its own window geometry at that position.
    void testWindowGeometryDoubleBufferedClampedAndPopups()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QVERIFY(client.subcompositor != nullptr);

        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.geometry", "Geometry", 400, 300));
        const ViewId viewId = comp.stackingOrder().back();
        const RectI frame{100, 80, 400, 300};
        QVERIFY(comp.setViewGeometry(viewId, frame));
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(viewId), (RectI{0, 0, 400, 300}));
        const SurfaceHot* const sh = comp.surfaces().hot(comp.views().hot(viewId)->surface);
        QVERIFY(sh != nullptr);
        QCOMPARE(comp.scene().globalGeometry(sh->contentNode), frame);

        // Pending until the commit.
        xdg_surface_set_window_geometry(win.xdgSurf, 10, 5, 300, 200);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(viewId), (RectI{0, 0, 400, 300}));
        QCOMPARE(comp.views().hot(viewId)->geometry, frame);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(viewId), (RectI{10, 5, 300, 200}));
        const RectI inset{frame.x, frame.y, 300, 200};
        QCOMPARE(comp.views().hot(viewId)->geometry, inset);
        QCOMPARE(comp.scene().globalGeometry(sh->contentNode), (RectI{frame.x - 10, frame.y - 5, 400, 300}));

        // A crop clips to the frame on every side, and the shadows outside it take no input.
        comp.cropViewUntilLayoutCompletes(viewId);
        const SurfaceId winSurface = comp.views().hot(viewId)->surface;
        double localX = 0.0;
        double localY = 0.0;
        QCOMPARE(comp.surfaceAt(inset.x + 5.0, inset.y + 5.0, localX, localY), winSurface);
        QCOMPARE(localX, 15.0);
        QCOMPARE(localY, 10.0);
        QCOMPARE(comp.surfaceAt(inset.right64() - 1.0, inset.bottom64() - 1.0, localX, localY), winSurface);
        QVERIFY(!comp.surfaceAt(inset.x - 5.0, inset.y + 50.0, localX, localY).isValid());
        QVERIFY(!comp.surfaceAt(inset.x + 50.0, inset.y - 3.0, localX, localY).isValid());
        QVERIFY(!comp.surfaceAt(inset.right64() + 5.0, inset.y + 50.0, localX, localY).isValid());
        QVERIFY(!comp.surfaceAt(inset.x + 50.0, inset.bottom64() + 5.0, localX, localY).isValid());
        // A commit that fits the frame ends the crop, and the shadows take input again.
        wl_surface_commit(win.surface);
        client.pump(comp);
        QVERIFY(!comp.views().hot(viewId)->croppedLateClient);
        QCOMPARE(comp.surfaceAt(inset.x - 5.0, inset.y + 50.0, localX, localY), winSurface);

        // Clamped to the surface.
        xdg_surface_set_window_geometry(win.xdgSurf, -20, 100, 500, 500);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(viewId), (RectI{0, 100, 400, 200}));
        QCOMPARE(comp.views().hot(viewId)->geometry, (RectI{frame.x, frame.y, 400, 200}));
        QCOMPARE(comp.scene().globalGeometry(sh->contentNode), (RectI{frame.x, frame.y - 100, 400, 300}));

        // A popup anchored at the top left of the parent frame, with a shadow of 4 around its own frame.
        xdg_surface_set_window_geometry(win.xdgSurf, 10, 5, 300, 200);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QVERIFY(comp.setViewGeometry(viewId, RectI{frame.x, frame.y, 300, 200}));
        client.pump(comp);
        xdg_positioner* const positioner = xdg_wm_base_create_positioner(client.wmBase);
        xdg_positioner_set_size(positioner, 50, 40);
        xdg_positioner_set_anchor_rect(positioner, 20, 30, 1, 1);
        xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        wl_surface* const popupSurface = wl_compositor_create_surface(client.compositor);
        xdg_surface* const popupXdg = xdg_wm_base_get_xdg_surface(client.wmBase, popupSurface);
        xdg_popup* const popup = xdg_surface_get_popup(popupXdg, win.xdgSurf, positioner);
        xdg_positioner_destroy(positioner);
        std::uint32_t popupSerial = 0;
        static const xdg_surface_listener kPopupXdgListener = {
            .configure =
                [](void* data, xdg_surface*, std::uint32_t serial) {
                    *static_cast<std::uint32_t*>(data) = serial;
                },
        };
        static const xdg_popup_listener kPopupListener = {
            .configure = [](void*, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { },
            .popup_done = [](void*, xdg_popup*) { },
            .repositioned = [](void*, xdg_popup*, std::uint32_t) { },
        };
        xdg_surface_add_listener(popupXdg, &kPopupXdgListener, &popupSerial);
        xdg_popup_add_listener(popup, &kPopupListener, nullptr);
        wl_surface_commit(popupSurface);
        client.pump(comp);
        QVERIFY(popupSerial != 0);
        TestShmBuffer popupBuffer;
        QVERIFY(popupBuffer.create(client.shm, 58, 48));
        xdg_surface_ack_configure(popupXdg, popupSerial);
        xdg_surface_set_window_geometry(popupXdg, 4, 4, 50, 40);
        wl_surface_attach(popupSurface, popupBuffer.buffer, 0, 0);
        wl_surface_commit(popupSurface);
        client.pump(comp);
        SurfaceId popupSurfaceId;
        for (const XdgPopupId pid : comp.xdgPopups().ids()) {
            popupSurfaceId = comp.xdgPopups().hot(pid)->surface;
        }
        const SurfaceHot* const popupSh = comp.surfaces().hot(popupSurfaceId);
        QVERIFY(popupSh != nullptr);
        // The popup frame is at the parent frame + (20, 30); its buffer starts 4 before it.
        QCOMPARE(comp.scene().globalGeometry(popupSh->contentNode),
                 (RectI{frame.x + 20 - 4, frame.y + 30 - 4, 58, 48}));
        // A new parent window geometry moves the popup with the parent frame.
        xdg_surface_set_window_geometry(win.xdgSurf, 0, 0, 400, 300);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QVERIFY(comp.setViewGeometry(viewId, frame));
        client.pump(comp);
        QCOMPARE(comp.scene().globalGeometry(popupSh->contentNode),
                 (RectI{frame.x + 20 - 4, frame.y + 30 - 4, 58, 48}));
        xdg_popup_destroy(popup);
        xdg_surface_destroy(popupXdg);
        wl_surface_destroy(popupSurface);
        client.pump(comp);

        // No window geometry: the bounds of the surface and its subsurfaces.
        TestToplevel bare;
        QVERIFY(bare.create(client, comp, "app.bare", "Bare", 200, 100));
        const ViewId bareView = comp.stackingOrder().back();
        QVERIFY(bareView != viewId);
        wl_surface* const childSurface = wl_compositor_create_surface(client.compositor);
        wl_subsurface* const child = wl_subcompositor_get_subsurface(client.subcompositor, childSurface, bare.surface);
        wl_subsurface_set_position(child, -10, -6);
        TestShmBuffer childBuffer;
        QVERIFY(childBuffer.create(client.shm, 30, 20));
        wl_surface_attach(childSurface, childBuffer.buffer, 0, 0);
        wl_surface_commit(childSurface);
        wl_surface_commit(bare.surface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(bareView), (RectI{-10, -6, 210, 106}));
        QCOMPARE(comp.views().hot(bareView)->geometry.width, 210);
        QCOMPARE(comp.views().hot(bareView)->geometry.height, 106);
        // The frame is larger than the main surface: a draw of the surface texture covers the surface rect only,
        // so the texture does not stretch over the frame.
        const RectI bareFrame = comp.views().hot(bareView)->geometry;
        const RectI bareSurface{bareFrame.x + 10, bareFrame.y + 6, 200, 100};
        QCOMPARE(comp.viewSurfaceTextureRect(bareView, bareFrame), bareSurface);
        QCOMPARE(comp.scene().globalGeometry(comp.surfaces().hot(comp.views().hot(bareView)->surface)->contentNode),
                 bareSurface);
        // A desynchronized subsurface that grows makes the tree larger on its own commit. A commit at the same size
        // leaves the frame as it is.
        wl_subsurface_set_desync(child);
        TestShmBuffer wideChildBuffer;
        QVERIFY(wideChildBuffer.create(client.shm, 300, 20));
        wl_surface_attach(childSurface, wideChildBuffer.buffer, 0, 0);
        wl_surface_commit(childSurface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(bareView), (RectI{-10, -6, 300, 106}));
        QCOMPARE(comp.views().hot(bareView)->geometry.width, 300);
        wl_surface_attach(childSurface, wideChildBuffer.buffer, 0, 0);
        wl_surface_damage_buffer(childSurface, 0, 0, 300, 20);
        wl_surface_commit(childSurface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(bareView), (RectI{-10, -6, 300, 106}));
        wl_surface_attach(childSurface, childBuffer.buffer, 0, 0);
        wl_surface_commit(childSurface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(bareView), (RectI{-10, -6, 210, 106}));
        // The subsurface leaves the tree when it is destroyed, with no commit of the parent.
        wl_subsurface_destroy(child);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(bareView), (RectI{0, 0, 200, 100}));
        QCOMPARE(comp.views().hot(bareView)->geometry.width, 200);
        QCOMPARE(comp.views().hot(bareView)->geometry.height, 100);
        wl_surface_destroy(childSurface);

        // The wl_surface of a subsurface can go first. It leaves the tree with its own subsurfaces.
        wl_surface* const middleSurface = wl_compositor_create_surface(client.compositor);
        wl_subsurface* const middle =
            wl_subcompositor_get_subsurface(client.subcompositor, middleSurface, bare.surface);
        wl_subsurface_set_position(middle, -20, -10);
        wl_surface* const innerSurface = wl_compositor_create_surface(client.compositor);
        wl_subsurface* const inner = wl_subcompositor_get_subsurface(client.subcompositor, innerSurface, middleSurface);
        wl_subsurface_set_position(inner, -5, -5);
        TestShmBuffer middleBuffer;
        QVERIFY(middleBuffer.create(client.shm, 30, 20));
        TestShmBuffer innerBuffer;
        QVERIFY(innerBuffer.create(client.shm, 10, 10));
        wl_surface_attach(innerSurface, innerBuffer.buffer, 0, 0);
        wl_surface_commit(innerSurface);
        wl_surface_attach(middleSurface, middleBuffer.buffer, 0, 0);
        wl_surface_commit(middleSurface);
        wl_surface_commit(bare.surface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(bareView), (RectI{-25, -15, 225, 115}));
        wl_surface_destroy(middleSurface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(bareView), (RectI{0, 0, 200, 100}));
        QCOMPARE(comp.views().hot(bareView)->geometry.width, 200);
        QCOMPARE(comp.views().hot(bareView)->geometry.height, 100);
        wl_subsurface_destroy(inner);
        wl_surface_destroy(innerSurface);
        wl_subsurface_destroy(middle);

        // A window geometry on a subsurface beside the main surface: a mirror of the main surface has no frame
        // part to show, and keeps the whole texture.
        wl_surface* const sideSurface = wl_compositor_create_surface(client.compositor);
        wl_subsurface* const side = wl_subcompositor_get_subsurface(client.subcompositor, sideSurface, bare.surface);
        wl_subsurface_set_position(side, 200, 0);
        TestShmBuffer sideBuffer;
        QVERIFY(sideBuffer.create(client.shm, 30, 20));
        wl_surface_attach(sideSurface, sideBuffer.buffer, 0, 0);
        wl_surface_commit(sideSurface);
        xdg_surface_set_window_geometry(bare.xdgSurf, 200, 0, 30, 20);
        wl_surface_commit(bare.surface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(bareView), (RectI{200, 0, 30, 20}));
        const std::uint64_t portalId = comp.createPortalMirror(bareView, RectI{600, 400, 160, 120});
        QVERIFY(portalId != 0);
        {
            const OutputHot* const oh = comp.outputs().hot(comp.outputs().ids().front());
            QVERIFY(oh != nullptr);
            std::pmr::vector<QuadDrawItem> mirrorDraws(std::pmr::get_default_resource());
            comp.appendPortalMirrorDraws(comp.outputs().ids().front(), *oh, mirrorDraws);
            const auto mirror = std::find_if(mirrorDraws.cbegin(), mirrorDraws.cend(), [](const QuadDrawItem& item) {
                return item.op == DrawOpKind::TexturedSurface;
            });
            QVERIFY(mirror != mirrorDraws.cend());
            QCOMPARE(mirror->srcUv, (std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f}));
        }
        QVERIFY(comp.removePortalMirror(portalId));
        wl_subsurface_destroy(side);
        wl_surface_destroy(sideSurface);
        bare.destroy();
        win.destroy();
        client.pump(comp);
    }

    // The tiled states follow the view: a change of the tiled state alone sends one configure. A client that bound
    // xdg_wm_base version 1 has no tiled states, so it never gets them and never gets a configure for them.
    void testTiledStatesFollowTheViewOnce_data()
    {
        QTest::addColumn<std::uint32_t>("wmBaseVersion");
        QTest::newRow("version 1") << std::uint32_t{1};
        QTest::newRow("version 6") << std::uint32_t{6};
    }

    void testTiledStatesFollowTheViewOnce()
    {
        QFETCH(std::uint32_t, wmBaseVersion);
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        TestClient client;
        client.wmBaseVersion = wmBaseVersion;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QCOMPARE(wl_proxy_get_version(reinterpret_cast<wl_proxy*>(client.wmBase)), wmBaseVersion);

        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.tiledstates", "Tiled states", 400, 300));
        const ViewId viewId = comp.stackingOrder().back();
        QVERIFY(!win.lastConfigureTiled);
        const bool hasTiledStates = wmBaseVersion >= XDG_TOPLEVEL_STATE_TILED_LEFT_SINCE_VERSION;

        // The workspace tiles its views and the view gets a new size: one configure has the size and the states.
        QVERIFY(comp.setWorkspaceLayoutMode(comp.views().hot(viewId)->workspace, WorkspaceLayoutMode::Autotile));
        client.pump(comp);
        QVERIFY(comp.isViewTiled(viewId));
        QCOMPARE(win.lastConfigureTiled, hasTiledStates);
        QVERIFY(win.commitSize(client, comp, win.lastConfigureWidth > 0 ? win.lastConfigureWidth : 400,
                               win.lastConfigureHeight > 0 ? win.lastConfigureHeight : 300, win.lastConfigureSerial));
        client.pump(comp);
        const int beforeResize = win.configureCount;
        QVERIFY(comp.setViewGeometry(viewId, RectI{20, 30, 500, 350}));
        client.pump(comp);
        QCOMPARE(win.configureCount, beforeResize + 1);
        QCOMPARE(win.lastConfigureWidth, 500);
        QCOMPARE(win.lastConfigureTiled, hasTiledStates);
        QVERIFY(win.commitSize(client, comp, 500, 350, win.lastConfigureSerial));
        client.pump(comp);
        const int afterTile = win.configureCount;

        // Each later sync of the decorations (a focus fade, a move) sends no configure.
        for (int i = 0; i < 5; ++i) {
            comp.syncViewDecorations(viewId);
        }
        client.pump(comp);
        QCOMPARE(win.configureCount, afterTile);

        // Placement stops managing the view, and its new size comes in the same call: one configure has the new
        // size and the new states. No configure has the old size with the new states.
        struct Managed
        {
            bool managed = true;
        } managed;
        PlacementObserver observer;
        observer.userData = &managed;
        observer.isViewManagedByPlacement = [](void* userData, ViewId) {
            return static_cast<Managed*>(userData)->managed;
        };
        comp.setPlacementObserver(observer);
        QVERIFY(comp.isViewTiled(viewId));
        managed.managed = false;
        // Placement untiles the view with no call into the compositor: the next frame sends the states. A client
        // without tiled states gets no configure.
        const auto tickAndAnswer = [&](std::uint32_t timeMs) -> bool {
            const int before = win.configureCount;
            comp.tickFrame(timeMs);
            client.pump(comp);
            if (win.configureCount != before + (hasTiledStates ? 1 : 0)) {
                return false;
            }
            return !hasTiledStates || win.commitSize(client, comp, 500, 350, win.lastConfigureSerial);
        };
        QVERIFY(tickAndAnswer(16));
        QVERIFY(!win.lastConfigureTiled);
        client.pump(comp);
        managed.managed = true;
        QVERIFY(tickAndAnswer(32));
        QCOMPARE(win.lastConfigureTiled, hasTiledStates);
        client.pump(comp);
        managed.managed = false;
        const std::size_t logStart = win.configureLog.size();
        QVERIFY(comp.setViewGeometry(viewId, RectI{20, 30, 420, 330}));
        client.pump(comp);
        if (hasTiledStates) {
            QCOMPARE(win.configureLog.size(), logStart + 1);
        }
        for (std::size_t i = logStart; i < win.configureLog.size(); ++i) {
            QCOMPARE(win.configureLog[i].width, 420);
            QVERIFY(!win.configureLog[i].tiled);
        }

        // The view floats, then tiles again, and placement gives it its tile in the same call. Each configure has
        // the tile size with the tiled states.
        QVERIFY(win.commitSize(client, comp, 420, 330, win.lastConfigureSerial));
        client.pump(comp);
        QVERIFY(comp.setViewFloating(viewId, true));
        client.pump(comp);
        QVERIFY(!win.lastConfigureTiled);
        struct Tiler
        {
            Compositor* comp = nullptr;
            bool managed = false;
        } tiler{&comp, false};
        observer.userData = &tiler;
        observer.isViewManagedByPlacement = [](void* userData, ViewId) {
            return static_cast<Tiler*>(userData)->managed;
        };
        observer.onViewStateChanged = [](void* userData, ViewId view) {
            auto* const t = static_cast<Tiler*>(userData);
            const ViewHot* const vh = t->comp->views().hot(view);
            t->managed = vh && !vh->floating;
            // Placement syncs the tiled states after each change of its membership, before it places the view.
            t->comp->syncAllViewTiledStates();
            if (t->managed) {
                (void)t->comp->setViewGeometry(view, RectI{0, 0, 600, 800});
            }
        };
        comp.setPlacementObserver(observer);
        tiler.managed = true;
        const std::size_t tileLogStart = win.configureLog.size();
        QVERIFY(comp.setViewFloating(viewId, false));
        client.pump(comp);
        QVERIFY(win.configureLog.size() > tileLogStart);
        for (std::size_t i = tileLogStart; i < win.configureLog.size(); ++i) {
            QCOMPARE(win.configureLog[i].width, 600);
            QCOMPARE(win.configureLog[i].tiled, hasTiledStates);
        }
        QVERIFY(win.commitSize(client, comp, 600, 800, win.lastConfigureSerial));
        client.pump(comp);

        // The workspace stops tiling, and placement gives the view its floating size in the same call. Each
        // configure has that size without the tiled states.
        struct ModePlacer
        {
            Compositor* comp = nullptr;
            ViewId view;
        } modePlacer{&comp, viewId};
        PlacementObserver modeObserver;
        modeObserver.userData = &modePlacer;
        modeObserver.isViewManagedByPlacement = [](void* userData, ViewId view) {
            auto* const m = static_cast<ModePlacer*>(userData);
            const ViewHot* const vh = m->comp->views().hot(view);
            return vh && !vh->floating && m->comp->workspaceLayoutMode(vh->workspace) == WorkspaceLayoutMode::Autotile;
        };
        modeObserver.onWorkspaceLayoutModeChanged = [](void* userData, WorkspaceId, WorkspaceLayoutMode,
                                                       std::string_view) {
            auto* const m = static_cast<ModePlacer*>(userData);
            m->comp->syncAllViewTiledStates();
            (void)m->comp->setViewGeometry(m->view, RectI{30, 30, 640, 480});
        };
        comp.setPlacementObserver(modeObserver);
        QVERIFY(comp.isViewTiled(viewId));
        const std::size_t modeLogStart = win.configureLog.size();
        QVERIFY(comp.setWorkspaceLayoutMode(comp.views().hot(viewId)->workspace, WorkspaceLayoutMode::Default));
        client.pump(comp);
        QVERIFY(win.configureLog.size() > modeLogStart);
        for (std::size_t i = modeLogStart; i < win.configureLog.size(); ++i) {
            QCOMPARE(win.configureLog[i].width, 640);
            QVERIFY(!win.configureLog[i].tiled);
        }
        QVERIFY(win.commitSize(client, comp, 640, 480, win.lastConfigureSerial));
        client.pump(comp);
        const std::size_t retileLogStart = win.configureLog.size();
        QVERIFY(comp.setWorkspaceLayoutMode(comp.views().hot(viewId)->workspace, WorkspaceLayoutMode::Autotile));
        client.pump(comp);
        if (win.configureLog.size() > retileLogStart) {
            QVERIFY(
                win.commitSize(client, comp, win.lastConfigureWidth, win.lastConfigureHeight, win.lastConfigureSerial));
            client.pump(comp);
        }
        QVERIFY(comp.isViewTiled(viewId));

        // The view becomes a dialog of another window, and placement gives it its floating size in the same call.
        // Each configure has that size without the tiled states.
        modeObserver.onWorkspaceLayoutModeChanged = nullptr;
        modeObserver.onViewStateChanged = [](void* userData, ViewId view) {
            auto* const m = static_cast<ModePlacer*>(userData);
            m->comp->syncAllViewTiledStates();
            if (const ViewHot* const vh = m->comp->views().hot(view); vh && vh->floating && view == m->view) {
                (void)m->comp->setViewGeometry(view, RectI{40, 40, 300, 200});
            }
        };
        comp.setPlacementObserver(modeObserver);
        TestToplevel parent;
        QVERIFY(parent.create(client, comp, "app.tiledstates.parent", "Parent", 400, 300));
        client.pump(comp);
        QVERIFY(comp.isViewTiled(viewId));
        xdg_toplevel_set_parent(win.toplevel, parent.toplevel);
        client.pump(comp);
        QVERIFY(client.wmDialog != nullptr);
        const std::size_t dialogLogStart = win.configureLog.size();
        xdg_dialog_v1* const dialog = xdg_wm_dialog_v1_get_xdg_dialog(client.wmDialog, win.toplevel);
        client.pump(comp);
        QVERIFY(comp.views().hot(viewId)->floating);
        QVERIFY(win.configureLog.size() > dialogLogStart);
        for (std::size_t i = dialogLogStart; i < win.configureLog.size(); ++i) {
            QCOMPARE(win.configureLog[i].width, 300);
            QVERIFY(!win.configureLog[i].tiled);
        }
        comp.setPlacementObserver(PlacementObserver{});
        xdg_dialog_v1_destroy(dialog);
        parent.destroy();

        win.destroy();
        client.pump(comp);
    }

    // Placement tiles the views of one output only. A view that moves to the other output gets one configure, and
    // that configure has the tiled states of the new output.
    void testTiledStatesFollowTheOutputOfTheMove()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs{
            OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0},
            OutputSpec{.name = "OUT-2", .width = 1200, .height = 800, .x = 1200, .scale = 1.0},
        };
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        struct Screens
        {
            Compositor* comp = nullptr;
            OutputId managed;
        } screens{&comp, {}};
        for (const OutputId id : comp.outputs().ids()) {
            if (comp.outputs().hot(id)->logicalGeometry.x == 0) {
                screens.managed = id;
            }
        }
        QVERIFY(screens.managed.isValid());
        PlacementObserver observer;
        observer.userData = &screens;
        observer.isViewManagedByPlacement = [](void* userData, ViewId view) {
            auto* const s = static_cast<Screens*>(userData);
            const ViewHot* const vh = s->comp->views().hot(view);
            return vh && vh->output == s->managed;
        };
        comp.setPlacementObserver(observer);
        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.tiledoutput", "Tiled output", 400, 300));
        const ViewId viewId = comp.stackingOrder().back();
        QVERIFY(comp.setViewGeometry(viewId, RectI{100, 100, 500, 400}));
        client.pump(comp);
        QVERIFY(win.lastConfigureTiled);
        QVERIFY(win.commitSize(client, comp, 500, 400, win.lastConfigureSerial));
        client.pump(comp);

        const std::size_t logStart = win.configureLog.size();
        QVERIFY(comp.setViewGeometry(viewId, RectI{1300, 100, 520, 400}));
        comp.tickFrame(16);
        client.pump(comp);
        QCOMPARE(win.configureLog.size(), logStart + 1);
        QCOMPARE(win.configureLog.back().width, 520);
        QVERIFY(!win.configureLog.back().tiled);

        comp.setPlacementObserver(PlacementObserver{});
        win.destroy();
        client.pump(comp);
    }

    // Placement puts a window with shadows on the second output when it maps. Its surface enters that output only:
    // it never enters the output of the place that the view has before placement.
    void testWindowWithShadowsEntersOnlyItsPlacedOutput()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs{
            OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0},
            OutputSpec{.name = "OUT-2", .width = 1200, .height = 800, .x = 1200, .scale = 1.0},
        };
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        PlacementObserver observer;
        observer.userData = &comp;
        observer.onViewMapped = [](void* userData, ViewId view) {
            (void)static_cast<Compositor*>(userData)->setViewGeometry(view, RectI{1500, 200, 360, 260});
        };
        comp.setPlacementObserver(observer);
        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.createUnmapped(client, comp, "app.shadowmap", "Shadow map"));
        int outputEvents = 0;
        static const wl_surface_listener kSurfaceListener = {
            .enter =
                [](void* data, wl_surface*, wl_output*) {
                    ++*static_cast<int*>(data);
                },
            .leave =
                [](void* data, wl_surface*, wl_output*) {
                    ++*static_cast<int*>(data);
                },
            .preferred_buffer_scale = [](void*, wl_surface*, std::int32_t) { },
            .preferred_buffer_transform = [](void*, wl_surface*, std::uint32_t) { },
        };
        wl_surface_add_listener(win.surface, &kSurfaceListener, &outputEvents);
        xdg_surface_set_window_geometry(win.xdgSurf, 20, 20, 360, 260);
        QVERIFY(win.commitSize(client, comp, 400, 300, win.lastConfigureSerial));
        client.pump(comp);
        const ViewId viewId = comp.stackingOrder().back();
        QCOMPARE(comp.views().hot(viewId)->geometry, (RectI{1500, 200, 360, 260}));
        QCOMPARE(outputEvents, 1);

        comp.setPlacementObserver(PlacementObserver{});
        win.destroy();
        client.pump(comp);
    }

    // A new window geometry origin moves the surface while the frame stays. The outputs of the surface follow it.
    void testWindowGeometryOriginMoveUpdatesOutputs()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs{
            OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0},
            OutputSpec{.name = "OUT-2", .width = 1200, .height = 800, .x = 1200, .scale = 1.0},
        };
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        OutputId left;
        OutputId right;
        for (const OutputId id : comp.outputs().ids()) {
            (comp.outputs().hot(id)->logicalGeometry.x == 0 ? left : right) = id;
        }
        QVERIFY(left.isValid() && right.isValid());
        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.origin", "Origin", 200, 150));
        const ViewId viewId = comp.stackingOrder().back();
        QVERIFY(comp.setViewFloating(viewId, true));
        const RectI frame{1150, 100, 200, 150};
        QVERIFY(comp.setViewGeometry(viewId, frame));
        client.pump(comp);
        const SurfaceHot* sh = comp.surfaces().hot(comp.views().hot(viewId)->surface);
        QVERIFY(sh != nullptr);
        // The surface is the frame: 50 on the left output and 150 on the right one.
        QCOMPARE(sh->committed.primaryOutput, right);
        // A subsurface over the surface is on the right output too.
        QVERIFY(client.subcompositor != nullptr);
        wl_surface* const childSurface = wl_compositor_create_surface(client.compositor);
        wl_subsurface* const child = wl_subcompositor_get_subsurface(client.subcompositor, childSurface, win.surface);
        TestShmBuffer childBuffer;
        QVERIFY(childBuffer.create(client.shm, 200, 150));
        wl_surface_attach(childSurface, childBuffer.buffer, 0, 0);
        wl_surface_commit(childSurface);
        wl_surface_commit(win.surface);
        client.pump(comp);
        const SurfaceHot* childSh = nullptr;
        for (const SurfaceId id : comp.surfaces().ids()) {
            if (const SurfaceHot* const candidate = comp.surfaces().hot(id);
                candidate && candidate->role == SurfaceRole::Subsurface && candidate->committed.mapped) {
                childSh = candidate;
            }
        }
        QVERIFY(childSh != nullptr);
        QCOMPARE(childSh->committed.primaryOutput, right);

        // A shadow of 300 on the left puts most of the surface on the left output.
        QVERIFY(win.commitShadowed(client, comp, 200, 150, RectI{300, 0, 0, 0}, win.lastConfigureSerial));
        client.pump(comp);
        QCOMPARE(comp.views().hot(viewId)->geometry, frame);
        sh = comp.surfaces().hot(comp.views().hot(viewId)->surface);
        QCOMPARE(comp.scene().globalGeometry(sh->contentNode), (RectI{frame.x - 300, frame.y, 500, 150}));
        QCOMPARE(sh->committed.primaryOutput, left);
        // The subsurface moved with the surface, to the left output.
        for (const SurfaceId id : comp.surfaces().ids()) {
            if (const SurfaceHot* const candidate = comp.surfaces().hot(id);
                candidate && candidate->role == SurfaceRole::Subsurface) {
                QCOMPARE(comp.scene().globalGeometry(candidate->contentNode),
                         (RectI{frame.x - 300, frame.y, 200, 150}));
                QCOMPARE(candidate->committed.primaryOutput, left);
            }
        }
        // A new position of the subsurface moves it to the right output, with no change of the window geometry.
        wl_subsurface_set_position(child, 400, 0);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QCOMPARE(comp.viewWindowGeometry(viewId), (RectI{300, 0, 200, 150}));
        for (const SurfaceId id : comp.surfaces().ids()) {
            if (const SurfaceHot* const candidate = comp.surfaces().hot(id);
                candidate && candidate->role == SurfaceRole::Subsurface) {
                QCOMPARE(comp.scene().globalGeometry(candidate->contentNode).x, frame.x - 300 + 400);
                QCOMPARE(candidate->committed.primaryOutput, right);
            }
        }

        // The view is on the output with the most of its frame. The shadows do not count.
        QVERIFY(comp.setViewGeometry(viewId, RectI{frame.x + 1, frame.y, frame.width, frame.height}));
        client.pump(comp);
        QCOMPARE(comp.surfaces().hot(comp.views().hot(viewId)->surface)->committed.primaryOutput, left);
        QCOMPARE(comp.views().hot(viewId)->output, right);

        // A popup moves with its view to the other output.
        QVERIFY(comp.setViewGeometry(viewId, RectI{500, 100, 200, 150}));
        client.pump(comp);
        xdg_positioner* const positioner = xdg_wm_base_create_positioner(client.wmBase);
        xdg_positioner_set_size(positioner, 50, 40);
        xdg_positioner_set_anchor_rect(positioner, 20, 30, 1, 1);
        xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        wl_surface* const popupSurface = wl_compositor_create_surface(client.compositor);
        xdg_surface* const popupXdg = xdg_wm_base_get_xdg_surface(client.wmBase, popupSurface);
        xdg_popup* const popup = xdg_surface_get_popup(popupXdg, win.xdgSurf, positioner);
        xdg_positioner_destroy(positioner);
        std::uint32_t popupSerial = 0;
        static const xdg_surface_listener kPopupXdgListener = {
            .configure =
                [](void* data, xdg_surface*, std::uint32_t serial) {
                    *static_cast<std::uint32_t*>(data) = serial;
                },
        };
        static const xdg_popup_listener kPopupListener = {
            .configure = [](void*, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { },
            .popup_done = [](void*, xdg_popup*) { },
            .repositioned = [](void*, xdg_popup*, std::uint32_t) { },
        };
        xdg_surface_add_listener(popupXdg, &kPopupXdgListener, &popupSerial);
        xdg_popup_add_listener(popup, &kPopupListener, nullptr);
        wl_surface_commit(popupSurface);
        client.pump(comp);
        QVERIFY(popupSerial != 0);
        TestShmBuffer popupBuffer;
        QVERIFY(popupBuffer.create(client.shm, 50, 40));
        xdg_surface_ack_configure(popupXdg, popupSerial);
        wl_surface_attach(popupSurface, popupBuffer.buffer, 0, 0);
        wl_surface_commit(popupSurface);
        client.pump(comp);
        SurfaceId popupSurfaceId;
        for (const XdgPopupId pid : comp.xdgPopups().ids()) {
            popupSurfaceId = comp.xdgPopups().hot(pid)->surface;
        }
        QVERIFY(popupSurfaceId.isValid());
        QCOMPARE(comp.surfaces().hot(popupSurfaceId)->committed.primaryOutput, left);
        QVERIFY(comp.setViewGeometry(viewId, RectI{1700, 100, 200, 150}));
        client.pump(comp);
        QVERIFY(comp.scene().globalGeometry(comp.surfaces().hot(popupSurfaceId)->contentNode).x > 1200);
        QCOMPARE(comp.surfaces().hot(popupSurfaceId)->committed.primaryOutput, right);
        xdg_popup_destroy(popup);
        xdg_surface_destroy(popupXdg);
        wl_surface_destroy(popupSurface);
        client.pump(comp);

        // The client makes its frame narrower, so all of it is on the left output.
        QVERIFY(comp.setViewGeometry(viewId, RectI{1150, 100, 200, 150}));
        client.pump(comp);
        QCOMPARE(comp.views().hot(viewId)->output, right);
        QVERIFY(win.commitShadowed(client, comp, 40, 150, RectI{300, 0, 0, 0}, 0));
        client.pump(comp);
        QCOMPARE(comp.views().hot(viewId)->geometry, (RectI{1150, 100, 40, 150}));
        QCOMPARE(comp.views().hot(viewId)->output, left);

        // A popup across the output edge keeps its place and its outputs when the window geometry origin of its
        // parent changes. It has a subsurface, and a reposition moves the popup and its subsurface to the right.
        {
            xdg_positioner* const edgePositioner = xdg_wm_base_create_positioner(client.wmBase);
            xdg_positioner_set_size(edgePositioner, 50, 40);
            xdg_positioner_set_anchor_rect(edgePositioner, 20, 30, 1, 1);
            xdg_positioner_set_anchor(edgePositioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
            xdg_positioner_set_gravity(edgePositioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
            wl_surface* const edgeSurface = wl_compositor_create_surface(client.compositor);
            // wl_surface.enter and leave events of the popup.
            int edgeOutputEvents = 0;
            static const wl_surface_listener kEdgeSurfaceListener = {
                .enter =
                    [](void* data, wl_surface*, wl_output*) {
                        ++*static_cast<int*>(data);
                    },
                .leave =
                    [](void* data, wl_surface*, wl_output*) {
                        ++*static_cast<int*>(data);
                    },
                .preferred_buffer_scale = [](void*, wl_surface*, std::int32_t) { },
                .preferred_buffer_transform = [](void*, wl_surface*, std::uint32_t) { },
            };
            wl_surface_add_listener(edgeSurface, &kEdgeSurfaceListener, &edgeOutputEvents);
            xdg_surface* const edgeXdg = xdg_wm_base_get_xdg_surface(client.wmBase, edgeSurface);
            xdg_popup* const edgePopup = xdg_surface_get_popup(edgeXdg, win.xdgSurf, edgePositioner);
            std::uint32_t edgeSerial = 0;
            static const xdg_surface_listener kEdgeXdgListener = {
                .configure =
                    [](void* data, xdg_surface*, std::uint32_t serial) {
                        *static_cast<std::uint32_t*>(data) = serial;
                    },
            };
            static const xdg_popup_listener kEdgeListener = {
                .configure = [](void*, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { },
                .popup_done = [](void*, xdg_popup*) { },
                .repositioned = [](void*, xdg_popup*, std::uint32_t) { },
            };
            xdg_surface_add_listener(edgeXdg, &kEdgeXdgListener, &edgeSerial);
            xdg_popup_add_listener(edgePopup, &kEdgeListener, nullptr);
            wl_surface_commit(edgeSurface);
            client.pump(comp);
            QVERIFY(edgeSerial != 0);
            TestShmBuffer edgeBuffer;
            QVERIFY(edgeBuffer.create(client.shm, 50, 40));
            xdg_surface_ack_configure(edgeXdg, edgeSerial);
            wl_surface_attach(edgeSurface, edgeBuffer.buffer, 0, 0);
            wl_surface_commit(edgeSurface);
            client.pump(comp);
            SurfaceId edgeId;
            for (const XdgPopupId pid : comp.xdgPopups().ids()) {
                edgeId = comp.xdgPopups().hot(pid)->surface;
            }
            QVERIFY(edgeId.isValid());
            // 30 on the left output and 20 on the right one.
            const RectI edgeRect = comp.scene().globalGeometry(comp.surfaces().hot(edgeId)->contentNode);
            QCOMPARE(edgeRect, (RectI{1170, 130, 50, 40}));
            QCOMPARE(comp.surfaces().hot(edgeId)->committed.primaryOutput, left);
            const std::uint64_t edgeMask = comp.surfaces().hot(edgeId)->committed.activeOutputsMask;
            QVERIFY(edgeOutputEvents > 0);
            const int edgeEventsBefore = edgeOutputEvents;

            // The parent drops its shadow: its window geometry origin moves by 300, and its frame stays.
            QVERIFY(win.commitShadowed(client, comp, 40, 150, RectI{0, 0, 0, 0}, 0));
            client.pump(comp);
            QCOMPARE(comp.viewWindowGeometry(viewId).x, 0);
            QCOMPARE(comp.views().hot(viewId)->geometry, (RectI{1150, 100, 40, 150}));
            QCOMPARE(comp.scene().globalGeometry(comp.surfaces().hot(edgeId)->contentNode), edgeRect);
            QCOMPARE(comp.surfaces().hot(edgeId)->committed.primaryOutput, left);
            QCOMPARE(comp.surfaces().hot(edgeId)->committed.activeOutputsMask, edgeMask);
            QCOMPARE(edgeOutputEvents, edgeEventsBefore);

            // A subsurface of the popup, then a reposition far to the right.
            wl_surface* const popupChildSurface = wl_compositor_create_surface(client.compositor);
            wl_subsurface* const popupChild =
                wl_subcompositor_get_subsurface(client.subcompositor, popupChildSurface, edgeSurface);
            TestShmBuffer popupChildBuffer;
            QVERIFY(popupChildBuffer.create(client.shm, 10, 10));
            wl_surface_attach(popupChildSurface, popupChildBuffer.buffer, 0, 0);
            wl_surface_commit(popupChildSurface);
            wl_surface_commit(edgeSurface);
            client.pump(comp);
            SurfaceId popupChildId;
            for (const SurfaceId id : comp.surfaces().ids()) {
                const SurfaceHot* const candidate = comp.surfaces().hot(id);
                if (candidate && candidate->role == SurfaceRole::Subsurface && candidate->committed.mapped
                    && comp.scene().globalGeometry(candidate->contentNode).x == edgeRect.x) {
                    popupChildId = id;
                }
            }
            QVERIFY(popupChildId.isValid());
            QCOMPARE(comp.surfaces().hot(popupChildId)->committed.primaryOutput, left);
            xdg_positioner* const farPositioner = xdg_wm_base_create_positioner(client.wmBase);
            xdg_positioner_set_size(farPositioner, 50, 40);
            xdg_positioner_set_anchor_rect(farPositioner, 200, 30, 1, 1);
            xdg_positioner_set_anchor(farPositioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
            xdg_positioner_set_gravity(farPositioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
            const std::uint32_t serialBefore = edgeSerial;
            xdg_popup_reposition(edgePopup, farPositioner, 1);
            xdg_positioner_destroy(farPositioner);
            client.pump(comp);
            QVERIFY(edgeSerial != serialBefore);
            xdg_surface_ack_configure(edgeXdg, edgeSerial);
            wl_surface_commit(edgeSurface);
            client.pump(comp);
            QCOMPARE(comp.scene().globalGeometry(comp.surfaces().hot(edgeId)->contentNode).x, 1350);
            QCOMPARE(comp.surfaces().hot(edgeId)->committed.primaryOutput, right);
            QCOMPARE(comp.surfaces().hot(popupChildId)->committed.primaryOutput, right);

            // A reposition back over the edge that also makes the popup wider: the popup enters the left output
            // once. Its outputs come from its new size at its new place.
            const int eventsBeforeResize = edgeOutputEvents;
            xdg_positioner* const widePositioner = xdg_wm_base_create_positioner(client.wmBase);
            xdg_positioner_set_size(widePositioner, 100, 40);
            xdg_positioner_set_anchor_rect(widePositioner, 0, 30, 1, 1);
            xdg_positioner_set_anchor(widePositioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
            xdg_positioner_set_gravity(widePositioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
            const std::uint32_t serialBeforeWide = edgeSerial;
            xdg_popup_reposition(edgePopup, widePositioner, 2);
            xdg_positioner_destroy(widePositioner);
            client.pump(comp);
            QVERIFY(edgeSerial != serialBeforeWide);
            TestShmBuffer wideBuffer;
            QVERIFY(wideBuffer.create(client.shm, 100, 40));
            xdg_surface_ack_configure(edgeXdg, edgeSerial);
            wl_surface_attach(edgeSurface, wideBuffer.buffer, 0, 0);
            wl_surface_commit(edgeSurface);
            client.pump(comp);
            QCOMPARE(comp.scene().globalGeometry(comp.surfaces().hot(edgeId)->contentNode),
                     (RectI{1150, 130, 100, 40}));
            QCOMPARE(edgeOutputEvents, eventsBeforeResize + 1);

            // A popup of the popup keeps its place and its outputs when the window geometry origin of the first
            // popup changes.
            xdg_positioner* const nestedPositioner = xdg_wm_base_create_positioner(client.wmBase);
            xdg_positioner_set_size(nestedPositioner, 30, 20);
            xdg_positioner_set_anchor_rect(nestedPositioner, 40, 10, 1, 1);
            xdg_positioner_set_anchor(nestedPositioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
            xdg_positioner_set_gravity(nestedPositioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
            wl_surface* const nestedSurface = wl_compositor_create_surface(client.compositor);
            int nestedOutputEvents = 0;
            wl_surface_add_listener(nestedSurface, &kEdgeSurfaceListener, &nestedOutputEvents);
            xdg_surface* const nestedXdg = xdg_wm_base_get_xdg_surface(client.wmBase, nestedSurface);
            xdg_popup* const nestedPopup = xdg_surface_get_popup(nestedXdg, edgeXdg, nestedPositioner);
            xdg_positioner_destroy(nestedPositioner);
            std::uint32_t nestedSerial = 0;
            xdg_surface_add_listener(nestedXdg, &kEdgeXdgListener, &nestedSerial);
            xdg_popup_add_listener(nestedPopup, &kEdgeListener, nullptr);
            wl_surface_commit(nestedSurface);
            client.pump(comp);
            QVERIFY(nestedSerial != 0);
            TestShmBuffer nestedBuffer;
            QVERIFY(nestedBuffer.create(client.shm, 30, 20));
            xdg_surface_ack_configure(nestedXdg, nestedSerial);
            wl_surface_attach(nestedSurface, nestedBuffer.buffer, 0, 0);
            wl_surface_commit(nestedSurface);
            client.pump(comp);
            SurfaceId nestedId;
            for (const XdgPopupId pid : comp.xdgPopups().ids()) {
                if (comp.xdgPopups().hot(pid)->surface != edgeId) {
                    nestedId = comp.xdgPopups().hot(pid)->surface;
                }
            }
            QVERIFY(nestedId.isValid());
            const RectI nestedRect = comp.scene().globalGeometry(comp.surfaces().hot(nestedId)->contentNode);
            QCOMPARE(nestedRect, (RectI{1190, 140, 30, 20}));
            QCOMPARE(nestedOutputEvents, 2);
            xdg_surface_set_window_geometry(edgeXdg, 30, 0, 70, 40);
            wl_surface_commit(edgeSurface);
            client.pump(comp);
            QCOMPARE(comp.scene().globalGeometry(comp.surfaces().hot(nestedId)->contentNode), nestedRect);
            QCOMPARE(nestedOutputEvents, 2);
            xdg_popup_destroy(nestedPopup);
            xdg_surface_destroy(nestedXdg);
            wl_surface_destroy(nestedSurface);
            client.pump(comp);

            wl_subsurface_destroy(popupChild);
            wl_surface_destroy(popupChildSurface);
            xdg_popup_destroy(edgePopup);
            xdg_surface_destroy(edgeXdg);
            wl_surface_destroy(edgeSurface);
            client.pump(comp);
        }

        wl_subsurface_destroy(child);
        wl_surface_destroy(childSurface);
        win.destroy();
        client.pump(comp);
    }

    // Server-side decorations frame the window geometry. When the geometry is inset in the surface, the corners of
    // the surface are not those of the frame, so the content keeps its own corners.
    void testServerDecorationFramesTheWindowGeometry()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.ssd", "Ssd", 400, 300));
        const ViewId viewId = comp.stackingOrder().back();
        comp.setViewServerDecorations(viewId, true);
        const RectI frame{200, 150, 400, 300};
        QVERIFY(comp.setViewGeometry(viewId, frame));
        client.pump(comp);
        const SurfaceHot* const sh = comp.surfaces().hot(comp.views().hot(viewId)->surface);
        QVERIFY(sh != nullptr);
        const auto contentRadii = [&]() {
            return comp.scene().hot(sh->contentNode)->cornerRadii;
        };
        QVERIFY(contentRadii() != (std::array<std::uint16_t, 4>{0, 0, 0, 0}));

        xdg_surface_set_window_geometry(win.xdgSurf, 10, 5, 380, 280);
        wl_surface_commit(win.surface);
        client.pump(comp);
        const ViewHot* const vh = comp.views().hot(viewId);
        QCOMPARE(vh->geometry, (RectI{frame.x, frame.y, 380, 280}));
        QCOMPARE(comp.viewFrameGeometry(viewId), comp.contentToFrameGeometry(viewId, vh->geometry));
        QVERIFY(comp.viewFrameGeometry(viewId).y < vh->geometry.y);
        QVERIFY(vh->ssdBounds.contains(vh->geometry.x, vh->geometry.y - 1));
        QCOMPARE(contentRadii(), (std::array<std::uint16_t, 4>{0, 0, 0, 0}));

        // A window geometry that is the whole surface gives the content the corners of the frame again.
        xdg_surface_set_window_geometry(win.xdgSurf, 0, 0, 400, 300);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QVERIFY(contentRadii() != (std::array<std::uint16_t, 4>{0, 0, 0, 0}));
        win.destroy();
        client.pump(comp);
    }

    // The compositor reports a size hints change once per real change of the committed values.
    // A commit that posts the min > max protocol error reports nothing.
    void testXdgSizeHintsNotifyOncePerCommittedChange()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        struct HintsSpy
        {
            std::vector<ViewId> views;
        } spy;
        comp.setPlacementObserver(PlacementObserver{
            .userData = &spy,
            .onViewSizeHintsChanged =
                [](void* userData, ViewId id) {
                    static_cast<HintsSpy*>(userData)->views.push_back(id);
                },
        });

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.hints", "Hints", 400, 300));
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId vid = comp.stackingOrder().front();
        spy.views.clear();

        xdg_toplevel_set_min_size(win.toplevel, 300, 200);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QCOMPARE(spy.views.size(), std::size_t{1});
        QCOMPARE(spy.views.front(), vid);

        // The same minimum again changes nothing.
        spy.views.clear();
        xdg_toplevel_set_min_size(win.toplevel, 300, 200);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QVERIFY(spy.views.empty());

        // A change of the maximum alone is a change.
        xdg_toplevel_set_max_size(win.toplevel, 900, 700);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QCOMPARE(spy.views.size(), std::size_t{1});

        // min > max in one commit is a protocol error that ends the client, and the compositor
        // reports no hints change for it.
        spy.views.clear();
        xdg_toplevel_set_min_size(win.toplevel, 500, 0);
        xdg_toplevel_set_max_size(win.toplevel, 400, 0);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QCOMPARE(wl_display_get_error(client.display), EPROTO);
        QVERIFY(spy.views.empty());
    }

    // A scrolling column whose client raises its minimum past the work area after it maps
    // floats inside the commit that raised it, and a later commit still resizes the view.
    void testScrollingMinPastWorkAreaFloatsInsideTheCommit()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-scroll-minsize");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        auto* scrollEngine = qobject_cast<PhosphorScrollEngine::ScrollEngine*>(rt->scrollEngine());
        QVERIFY(scrollEngine != nullptr);
        rt->settings()->setScrollingEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(), QStringLiteral("scrolling:"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(scrollEngine->isActiveOnScreen(QStringLiteral("OUT-1")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        std::uint32_t acked = 0;
        const auto settle = [&]() {
            for (int round = 0; round < 6; ++round) {
                QCoreApplication::processEvents();
                client.pump(comp);
                if (win.lastConfigureSerial != 0 && win.lastConfigureSerial != acked && win.lastConfigureWidth > 0
                    && win.lastConfigureHeight > 0) {
                    acked = win.lastConfigureSerial;
                    QVERIFY(win.commitSize(client, comp, win.lastConfigureWidth, win.lastConfigureHeight, acked));
                }
                comp.applyCommits();
            }
        };
        QVERIFY(win.create(client, comp, "app.scrollmin", "ScrollMin", 500, 700));
        settle();
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId vid = comp.stackingOrder().front();
        const ViewHot* vh = comp.views().hot(vid);
        QVERIFY(vh && vh->mapped);
        QVERIFY(!vh->floating);

        // A layout of the window is open: the client does not answer it.
        const RectI column = comp.views().hot(vid)->geometry;
        const LayoutTransactionTarget open{vid, RectI{column.x, column.y, 600, column.height}, false};
        QVERIFY(comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&open, 1)) != 0);
        client.pump(comp);

        // Wider than the 1200 px work area. The view floats inside the commit that raised it, with
        // no layout after it: the float is the only window.
        xdg_toplevel_set_min_size(win.toplevel, 1300, 0);
        wl_surface_commit(win.surface);
        client.pump(comp);
        comp.applyCommits();
        QVERIFY(comp.views().hot(vid) && comp.views().hot(vid)->floating);

        // The float grows to the client's minimum at the left of the work area. The open layout
        // applies nothing over it when its time runs out.
        const RectI grown = comp.views().hot(vid)->geometry;
        QCOMPARE(grown.width, 1300);
        QCOMPARE(comp.viewFrameGeometry(vid).x, 0);
        (void)comp.layoutTransactions().tryComplete(comp, comp.currentMonotonicNs() + 60'000'000'000ULL);
        QCOMPARE(comp.views().hot(vid)->geometry, grown);

        // The client draws at its own minimum, and that commit applies.
        settle();
        QVERIFY(win.commitSize(client, comp, 1300, 700, /*ackSerial=*/0));
        comp.applyCommits();
        QCoreApplication::processEvents();
        vh = comp.views().hot(vid);
        QVERIFY(vh && vh->mapped);
        QVERIFY(vh->floating);
        QCOMPARE(vh->geometry.width, 1300);
        QCOMPARE(wl_display_get_error(client.display), 0);

        win.destroy();
        client.pump(comp);
    }

    // A window rule can change the decorations while the window maps. The engines get the
    // minimum with the tile insets that the rules leave, not the ones from before the rules.
    void testMapSendsTheMinimumThatTheWindowRulesLeave_data()
    {
        QTest::addColumn<QString>("action");
        QTest::addColumn<QJsonValue>("value");
        QTest::addColumn<bool>("borderless");
        QTest::newRow("hide title bar") << QString(PhosphorEngineRules::ActionType::SetHideTitleBar) << QJsonValue(true)
                                        << true;
        // No rule grows the tile insets of a window that maps: it maps with its full frame. A
        // rule that keeps the frame is the control.
        QTest::newRow("keep title bar") << QString(PhosphorEngineRules::ActionType::SetHideTitleBar)
                                        << QJsonValue(false) << false;
    }

    void testMapSendsTheMinimumThatTheWindowRulesLeave()
    {
        QFETCH(QString, action);
        QFETCH(QJsonValue, value);
        QFETCH(bool, borderless);

        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-rules-minsize");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
        QVERIFY(autotile != nullptr);
        auto* algoReg = autotile->algorithmRegistry();
        QVERIFY(algoReg != nullptr);
        algoReg->registerAlgorithm(QStringLiteral("p6-rules-split"), new DeterministicSplitAlgorithm(algoReg));

        PhosphorRules::Rule rule;
        rule.id = QUuid::createUuid();
        rule.name = QStringLiteral("MinSizeRule");
        rule.enabled = true;
        rule.priority = 100;
        rule.match = PhosphorRules::MatchExpression::makeLeaf(
            PhosphorRules::Field::AppId, PhosphorRules::Operator::Equals, QStringLiteral("app.rule"));
        rule.actions = {
            PhosphorRules::RuleAction{action, QJsonObject{{PhosphorEngineRules::ActionParam::Value, value}}}};
        PhosphorRules::RuleSet ruleSet;
        (void)ruleSet.setRules({rule});
        QVERIFY(rt->ruleService()->setAllRules(
            QString::fromUtf8(QJsonDocument(ruleSet.toJson()).toJson(QJsonDocument::Compact))));
        QCoreApplication::processEvents();
        rt->settings()->setAutotileEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(),
                                              QStringLiteral("autotile:p6-rules-split"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QVERIFY(client.decorationMgr != nullptr);
        zxdg_toplevel_decoration_v1* decoration = nullptr;
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.rule", "Rule", 600, 400, [&](xdg_toplevel* toplevel) {
            xdg_toplevel_set_min_size(toplevel, 300, 200);
            decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(client.decorationMgr, toplevel);
            zxdg_toplevel_decoration_v1_set_mode(decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }));
        for (int round = 0; round < 6; ++round) {
            client.pump(comp);
            comp.applyCommits();
            QCoreApplication::processEvents();
        }
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId vid = comp.stackingOrder().front();
        const ViewHot* const vh = comp.views().hot(vid);
        QVERIFY(vh && vh->mapped && vh->serverDecorations);
        QCOMPARE(vh->noBorder, borderless);
        const QString id = placement.canonicalIdForView(vid);
        QTRY_COMPARE(placement.tilingHandler()->tiledScreenForWindow(id), QStringLiteral("OUT-1"));
        const ExclusiveInsets insets = comp.viewTileDecorationInsets(vid);
        QCOMPARE(autotile->windowMinimumSize(id),
                 QSize(300 + insets.left + insets.right, 200 + insets.top + insets.bottom));

        zxdg_toplevel_decoration_v1_destroy(decoration);
        win.destroy();
        client.pump(comp);
    }

    // An output removal can change the XWayland scale, and with it the minimum of an X11 window.
    // The minimum is judged on the output the window goes to, as for a window that opens there:
    // the narrow output that goes away does not float a window that fits the wide one.
    void testOutputRemovalJudgesTheNewMinimumOnTheRemainingOutput()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{
            OutputSpec{.name = "OUT-2", .width = 1280, .height = 720, .x = 0, .y = 0, .hasExplicitPosition = true},
            OutputSpec{.name = "OUT-1", .width = 2560, .height = 1440, .x = 1280, .y = 0, .hasExplicitPosition = true},
        };
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-removal-minsize");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        auto* scrollEngine = qobject_cast<PhosphorScrollEngine::ScrollEngine*>(rt->scrollEngine());
        QVERIFY(scrollEngine != nullptr);
        rt->settings()->setScrollingEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(), QStringLiteral("scrolling:"));
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-2"), 0, QString(), QStringLiteral("scrolling:"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(scrollEngine->isActiveOnScreen(QStringLiteral("OUT-1")));
        QTRY_VERIFY(scrollEngine->isActiveOnScreen(QStringLiteral("OUT-2")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.removal", "Removal", 500, 400));
        for (int round = 0; round < 4; ++round) {
            QCoreApplication::processEvents();
            client.pump(comp);
            comp.applyCommits();
        }
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId vid = comp.stackingOrder().front();
        const OutputId narrow = comp.outputByName("OUT-2");
        QVERIFY(narrow.isValid());
        if (comp.views().hot(vid)->output != narrow) {
            QVERIFY(comp.moveViewToOutput(vid, narrow));
            QCoreApplication::processEvents();
        }
        QVERIFY(!comp.views().hot(vid)->floating);

        // Stands in for the XWayland scale change that the output removal sets off: the minimum
        // grows past the narrow output, but it fits the wide one.
        struct ScaleChange
        {
            Compositor* comp = nullptr;
            ViewId view;
        } scaleChange{&comp, vid};
        comp.setXwaylandHooks(XwaylandHooks{
            .userData = &scaleChange,
            .onOutputsChanged =
                [](void* userData) {
                    auto* const self = static_cast<ScaleChange*>(userData);
                    ViewSizeHints hints;
                    hints.minWidth = 1500;
                    if (self->comp->setXwaylandViewSizeHints(self->view, hints)) {
                        self->comp->notifyViewSizeHintsChanged(self->view);
                    }
                },
        });
        QVERIFY(comp.removeOutput(narrow));
        for (int round = 0; round < 4; ++round) {
            QCoreApplication::processEvents();
            client.pump(comp);
            comp.applyCommits();
        }
        comp.setXwaylandHooks(XwaylandHooks{});
        QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 1500);
        QCOMPARE(comp.views().hot(vid)->output, comp.outputByName("OUT-1"));
        // The engines park the window with the output that went away, and the
        // park takes the new minimum (the engine tests cover that).
        QVERIFY(scrollEngine->hasParked(placement.canonicalIdForView(vid), QStringLiteral("OUT-2")));
        QVERIFY(!comp.views().hot(vid)->floating);

        win.destroy();
        client.pump(comp);
    }

    // An output scale change can change the XWayland scale too. The new minimum of an X11 window
    // is judged on the output at its new logical size.
    void testOutputScaleChangeJudgesTheNewMinimumOnTheNewSize()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 2560, .height = 1440, .scale = 2.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-scale-minsize");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        auto* scrollEngine = qobject_cast<PhosphorScrollEngine::ScrollEngine*>(rt->scrollEngine());
        QVERIFY(scrollEngine != nullptr);
        rt->settings()->setScrollingEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(), QStringLiteral("scrolling:"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(scrollEngine->isActiveOnScreen(QStringLiteral("OUT-1")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.rescale", "Rescale", 500, 400));
        const auto settle = [&]() {
            for (int round = 0; round < 4; ++round) {
                QCoreApplication::processEvents();
                client.pump(comp);
                comp.applyCommits();
            }
        };
        settle();
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId vid = comp.stackingOrder().front();
        QVERIFY(!comp.views().hot(vid)->floating);
        const OutputId out = comp.outputByName("OUT-1");
        QCOMPARE(comp.outputs().hot(out)->logicalGeometry.width, 1280);

        // Stands in for the XWayland scale change: the minimum grows past the old logical width
        // of the output, but it fits the new one.
        struct ScaleChange
        {
            Compositor* comp = nullptr;
            ViewId view;
        } scaleChange{&comp, vid};
        comp.setXwaylandHooks(XwaylandHooks{
            .userData = &scaleChange,
            .onOutputsChanged =
                [](void* userData) {
                    auto* const self = static_cast<ScaleChange*>(userData);
                    ViewSizeHints hints;
                    hints.minWidth = 2000;
                    if (self->comp->setXwaylandViewSizeHints(self->view, hints)) {
                        self->comp->notifyViewSizeHintsChanged(self->view);
                    }
                },
        });
        QVERIFY(comp.resizeOutput(out, 2560, 1440, 1.0));
        settle();
        comp.setXwaylandHooks(XwaylandHooks{});
        QCOMPARE(comp.outputs().hot(out)->logicalGeometry.width, 2560);
        QCOMPARE(comp.effectiveViewSizeHints(vid).minWidth, 2000);
        const QString id = placement.canonicalIdForView(vid);
        const ExclusiveInsets insets = comp.viewTileDecorationInsets(vid);
        QTRY_COMPARE(scrollEngine->windowMinimumSize(id).width(), 2000 + insets.left + insets.right);
        QVERIFY(!comp.views().hot(vid)->floating);

        win.destroy();
        client.pump(comp);
    }

    // Floating interactive resize clamps to the client's own minimum, with a 1 px floor for a
    // client that sets none, not a 32 px floor of the compositor's own.
    // Two minimums that cannot fit side by side: the engine floats one (overflow). The floated
    // window keeps no size below its client minimum, which an X11 client cannot leave on its own.
    void testOverflowFloatGrowsToTheClientMinimum()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        // OUT-2 lies right of OUT-1: a float that grows past OUT-1 would cross to it.
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1",
                                                 .width = 1200,
                                                 .height = 800,
                                                 .x = 0,
                                                 .y = 0,
                                                 .scale = 1.0,
                                                 .hasExplicitPosition = true},
                                      OutputSpec{.name = "OUT-2",
                                                 .width = 800,
                                                 .height = 800,
                                                 .x = 1200,
                                                 .y = 0,
                                                 .scale = 1.0,
                                                 .hasExplicitPosition = true}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-overflow-min");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
        QVERIFY(autotile != nullptr);
        // An algorithm built into the test: the scripted ones come from installed data that a
        // build tree need not have. The engine probes it with fewer windows to find a count that fits.
        auto* algoReg = autotile->algorithmRegistry();
        QVERIFY(algoReg != nullptr);
        algoReg->registerAlgorithm(QStringLiteral("p6-overflow-split"), new DeterministicSplitAlgorithm(algoReg));
        rt->settings()->setAutotileEnabled(true);
        rt->layoutManager()->assignLayoutById(QStringLiteral("OUT-1"), 0, QString(),
                                              QStringLiteral("autotile:p6-overflow-split"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel winA;
        TestToplevel winB;
        std::uint32_t ackedA = 0;
        std::uint32_t ackedB = 0;
        // The clients answer each configure with a buffer of the configured size.
        const auto answer = [&](TestToplevel& win, std::uint32_t& acked) {
            if (win.toplevel && win.lastConfigureSerial != acked && win.lastConfigureWidth > 0
                && win.lastConfigureHeight > 0) {
                acked = win.lastConfigureSerial;
                (void)win.commitSize(client, comp, win.lastConfigureWidth, win.lastConfigureHeight, acked);
            }
        };
        auto pumpAll = [&]() {
            for (int i = 0; i < 6; ++i) {
                client.pump(comp);
                answer(winA, ackedA);
                answer(winB, ackedB);
                comp.applyCommits();
                QCoreApplication::processEvents();
            }
        };

        QVERIFY(winA.create(client, comp, "app.a", "Left", 600, 800));
        QVERIFY(winB.create(client, comp, "app.b", "Right", 600, 800));
        pumpAll();
        QVERIFY(comp.stackingOrder().size() >= 2);
        const ViewId viewA = comp.stackingOrder().at(0);
        const ViewId viewB = comp.stackingOrder().at(1);
        QVERIFY(!comp.views().hot(viewA)->floating && !comp.views().hot(viewB)->floating);
        pumpAll();
        const OutputId out1 = comp.outputByName("OUT-1");
        QVERIFY(out1.isValid());
        QCOMPARE(comp.views().hot(viewA)->output, out1);
        QCOMPARE(comp.views().hot(viewB)->output, out1);
        QTRY_VERIFY2((pumpAll(), comp.views().hot(viewB)->geometry.x > 500),
                     qPrintable(QStringLiteral("A x=%1 B x=%2")
                                    .arg(comp.views().hot(viewA)->geometry.x)
                                    .arg(comp.views().hot(viewB)->geometry.x)));

        xdg_toplevel_set_min_size(winA.toplevel, 700, 0);
        wl_surface_commit(winA.surface);
        xdg_toplevel_set_min_size(winB.toplevel, 700, 0);
        wl_surface_commit(winB.surface);
        pumpAll();
        QTRY_VERIFY((pumpAll(), comp.views().hot(viewA)->floating != comp.views().hot(viewB)->floating));
        pumpAll();
        pumpAll();
        const bool aFloats = comp.views().hot(viewA)->floating;
        const ViewId floated = aFloats ? viewA : viewB;
        const TestToplevel& floatedWin = aFloats ? winA : winB;
        QVERIFY2(comp.views().hot(floated)->pendingGeometry.width >= 700,
                 qPrintable(QString::number(comp.views().hot(floated)->pendingGeometry.width)));
        QVERIFY2(floatedWin.lastConfigureWidth >= 700, qPrintable(QString::number(floatedWin.lastConfigureWidth)));
        // The tile's position put the grown frame past OUT-1. The float moves back inside it,
        // keeps its minimum and stays on OUT-1.
        const RectI frame = comp.viewFrameGeometry(floated);
        QVERIFY2(frame.x >= 0 && frame.right64() <= 1200,
                 qPrintable(QStringLiteral("%1..%2").arg(frame.x).arg(frame.right64())));
        QCOMPARE(comp.views().hot(floated)->output, out1);
    }

    void testFloatingResizeFloorIsTheClientMinimum()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.floor", "Floor", 400, 300));
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId vid = comp.stackingOrder().front();

        const auto dragRightEdgeTo = [&](std::uint32_t time, double x) {
            QVERIFY(comp.setViewGeometry(vid, RectI{100, 100, 400, 300}, /*interactive=*/false,
                                         /*forceConfigure=*/true));
            client.pump(comp);
            QVERIFY(win.commitSize(client, comp, 400, 300, win.lastConfigureSerial));
            comp.injectPointerMotionAbsolute(time, 500.0, 200.0);
            comp.injectPointerButton(time + 1, BTN_LEFT, true);
            QVERIFY(comp.beginInteractiveResize(vid, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
            comp.injectPointerMotionAbsolute(time + 2, x, 200.0);
            client.pump(comp);
        };
        const auto release = [&](std::uint32_t time) {
            QVERIFY(win.commitSize(client, comp, win.lastConfigureWidth, 300, win.lastConfigureSerial));
            comp.injectPointerButton(time, BTN_LEFT, false);
            client.pump(comp);
            QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
        };

        // No client minimum: the drag reaches 10 px.
        dragRightEdgeTo(100, 110.0);
        QCOMPARE(win.lastConfigureWidth, 10);
        release(110);

        // A client minimum holds the drag.
        xdg_toplevel_set_min_size(win.toplevel, 150, 0);
        wl_surface_commit(win.surface);
        client.pump(comp);
        dragRightEdgeTo(200, 110.0);
        QCOMPARE(win.lastConfigureWidth, 150);
        release(210);

        win.destroy();
        client.pump(comp);
    }

    void testOverflowMoveNextScreenAndNextDesktop()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{
            OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .x = 0, .y = 0, .hasExplicitPosition = true},
            OutputSpec{.name = "OUT-2", .width = 1280, .height = 720, .x = 1280, .y = 0, .hasExplicitPosition = true},
        })));
        const OutputId out1 = comp.outputByName("OUT-1");
        const OutputId out2 = comp.outputByName("OUT-2");
        QVERIFY(out1.isValid());
        QVERIFY(out2.isValid());
        const WorkspaceId ws1 = comp.activeWorkspace();
        const WorkspaceId ws2 = comp.createWorkspace("W2");
        QVERIFY(ws1.isValid());
        QVERIFY(ws2.isValid());

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(rt->autotileEngine());
        QVERIFY(autotile != nullptr);
        auto* algoReg = autotile->algorithmRegistry();
        QVERIFY(algoReg != nullptr);
        algoReg->registerAlgorithm(QStringLiteral("p6-overflow-split"), new DeterministicSplitAlgorithm(algoReg, 2));

        rt->settings()->setDefaultAutotileAlgorithm(QStringLiteral("p6-overflow-split"));
        rt->layoutService()->assignLayoutToScreen(QStringLiteral("OUT-1"),
                                                  QStringLiteral("autotile:p6-overflow-split"));
        rt->layoutService()->assignLayoutToScreen(QStringLiteral("OUT-2"),
                                                  QStringLiteral("autotile:p6-overflow-split"));
        rt->settings()->setAutotileMaxWindows(2);
        rt->settings()->setAutotileOverflowBehavior(PhosphorTiles::AutotileOverflowBehavior::NextScreen);
        rt->settings()->setAutotileOverflowFollowWindow(false);
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-1")));
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("OUT-2")));
        QCOMPARE(autotile->effectiveMaxWindows(QStringLiteral("OUT-1")), 2);
        QCOMPARE(autotile->effectiveMaxWindows(QStringLiteral("OUT-2")), 2);

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        auto pumpAll = [&]() {
            for (int i = 0; i < 6; ++i) {
                client.pump(comp);
                comp.applyCommits();
                QCoreApplication::processEvents();
            }
        };

        // 1. Fill OUT-1 with 2 windows, then open a 3rd: overflows to OUT-2 and tiles there.
        TestToplevel w1;
        TestToplevel w2;
        TestToplevel w3;
        QVERIFY(w1.create(client, comp, "org.test.ovf", "Ovf1", 400, 300));
        pumpAll();
        QVERIFY(w2.create(client, comp, "org.test.ovf", "Ovf2", 400, 300));
        pumpAll();
        QCOMPARE(comp.stackingOrder().size(), std::size_t{2});
        const ViewId v1 = comp.stackingOrder().at(0);
        const ViewId v2 = comp.stackingOrder().at(1);
        const QString c1 = placement.canonicalIdForView(v1);
        const QString c2 = placement.canonicalIdForView(v2);
        QCOMPARE(placement.tilingHandler()->tiledScreenForWindow(c1), QStringLiteral("OUT-1"));
        QCOMPARE(placement.tilingHandler()->tiledScreenForWindow(c2), QStringLiteral("OUT-1"));

        comp.focusView(v1);
        pumpAll();
        QVERIFY(w3.create(client, comp, "org.test.ovf", "Ovf3", 400, 300));
        pumpAll();
        QCOMPARE(comp.stackingOrder().size(), std::size_t{3});
        ViewId v3{};
        for (const ViewId vid : comp.stackingOrder()) {
            if (vid != v1 && vid != v2) {
                v3 = vid;
                break;
            }
        }
        QVERIFY(v3.isValid());
        const QString c3 = placement.canonicalIdForView(v3);
        QVERIFY(comp.views().hot(v3) != nullptr);
        QCOMPARE(comp.views().hot(v3)->output, out2);
        QVERIFY(!comp.views().hot(v3)->floating);
        QCOMPARE(placement.tilingHandler()->tiledScreenForWindow(c3), QStringLiteral("OUT-2"));
        QVERIFY(rt->tilingService()->currentTilesJson(QStringLiteral("OUT-2")).contains(c3));
        QCOMPARE(placement.tilingHandler()->tiledScreenForWindow(c1), QStringLiteral("OUT-1"));
        QCOMPARE(placement.tilingHandler()->tiledScreenForWindow(c2), QStringLiteral("OUT-1"));

        // 2. NextDesktop with follow=false: 4th window moves to ws2 while view stays on ws1;
        //    switching to ws2 tiles it via the desktop-switch catch-scan.
        rt->settings()->setAutotileOverflowBehavior(PhosphorTiles::AutotileOverflowBehavior::NextDesktop);
        rt->settings()->setAutotileOverflowFollowWindow(false);
        comp.focusView(v1);
        pumpAll();
        TestToplevel w4;
        QVERIFY(w4.create(client, comp, "org.test.ovf", "Ovf4", 400, 300));
        pumpAll();
        ViewId v4{};
        for (const ViewId vid : comp.stackingOrder()) {
            if (vid != v1 && vid != v2 && vid != v3) {
                v4 = vid;
                break;
            }
        }
        QVERIFY(v4.isValid());
        const QString c4 = placement.canonicalIdForView(v4);
        QCOMPARE(comp.views().hot(v4)->workspace, ws2);
        QCOMPARE(comp.views().hot(v4)->output, out1);
        QCOMPARE(comp.activeWorkspace(), ws1);

        QVERIFY(comp.activateWorkspace(ws2));
        pumpAll();
        QCOMPARE(comp.activeWorkspace(), ws2);
        QTRY_VERIFY(rt->tilingService()->currentTilesJson(QStringLiteral("OUT-1")).contains(c4));

        // 3. NextDesktop with follow=true: 5th window moves to ws2, switches workspace, and focuses v5.
        QVERIFY(comp.activateWorkspace(ws1));
        pumpAll();
        QTRY_VERIFY(rt->tilingService()->currentTilesJson(QStringLiteral("OUT-1")).contains(c1));
        rt->settings()->setAutotileOverflowFollowWindow(true);
        comp.focusView(v1);
        pumpAll();
        TestToplevel w5;
        QVERIFY(w5.create(client, comp, "org.test.ovf", "Ovf5", 400, 300));
        pumpAll();
        ViewId v5{};
        for (const ViewId vid : comp.stackingOrder()) {
            if (vid != v1 && vid != v2 && vid != v3 && vid != v4) {
                v5 = vid;
                break;
            }
        }
        QVERIFY(v5.isValid());
        const QString c5 = placement.canonicalIdForView(v5);
        QCOMPARE(comp.views().hot(v5)->workspace, ws2);
        QCOMPARE(comp.activeWorkspace(), ws2);
        QCOMPARE(comp.input().activeView(), v5);
        QTRY_VERIFY(rt->tilingService()->currentTilesJson(QStringLiteral("OUT-1")).contains(c5));

        w5.destroy();
        w4.destroy();
        w3.destroy();
        w2.destroy();
        w1.destroy();
        pumpAll();
    }

    void testWindowCorrelationIconsAndInactiveDesktopGeometry()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        std::vector<OutputSpec> specs = {
            OutputSpec{.name = "OUT-1", .width = 1920, .height = 1080, .x = 0, .y = 0, .scale = 1.0},
        };
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p6-corr"));
        DecorationStyle style = comp.decorationStyle();
        style.enabled = true;
        style.titleBarHeight = 28;
        style.borderWidth = 2;
        comp.setDecorationStyle(style);
        const WorkspaceId ws1 = comp.activeWorkspace();
        const WorkspaceId ws2 = comp.createWorkspace("Work");
        QVERIFY(ws1.isValid() && ws2.isValid());

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = QStringLiteral("phosphor-p6-corr-test");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopPlacement = qScopeGuard([&placement]() {
            placement.stop();
        });

        PhosphorIpc::IpcRouter router;
        WindowsIpcTarget windowsTarget(&comp, &placement, &router);
        WorkspacesIpcTarget workspacesTarget(&comp, &placement, &router);
        QVERIFY(router.registerTarget(QStringLiteral("windows"), &windowsTarget));
        QVERIFY(router.registerTarget(QStringLiteral("workspaces"), &workspacesTarget));
        auto unreg = qScopeGuard([&]() {
            router.unregisterTarget(QStringLiteral("workspaces"));
            router.unregisterTarget(QStringLiteral("windows"));
        });

        QSignalSpy metaSpy(&windowsTarget, &WindowsIpcTarget::windowMetadataChanged);
        QSignalSpy focusSpy(&windowsTarget, &WindowsIpcTarget::windowFocused);

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QVERIFY(client.iconManager != nullptr);

        TestToplevel win;
        QVERIFY(win.create(client, comp, "org.example.corr", "Correlated Window", 640, 480));
        QCOMPARE(comp.views().ids().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();
        comp.setViewServerDecorations(vid, true);
        QCoreApplication::processEvents();
        client.pump(comp);

        // 1. Window ID correlation: foreignToplevelId == stableId == WindowTracker instance ID.
        const QString expectedStable = QString::fromStdString(comp.views().cold(vid)->stableId);
        const QString expectedForeign = QString::fromStdString(std::string(comp.foreignToplevelIdForView(vid)));
        const QString canonicalId = placement.canonicalIdForView(vid);
        QVERIFY(!expectedStable.isEmpty());
        QCOMPARE(expectedForeign, expectedStable);
        QCOMPARE(PhosphorIdentity::WindowId::extractInstanceId(canonicalId), expectedForeign);

        const QVariantList winList = router.invoke(QStringLiteral("windows"), QStringLiteral("list"), {}).toList();
        QCOMPARE(winList.size(), 1);
        const QVariantMap listed = winList.first().toMap();
        QCOMPARE(listed.value(QStringLiteral("stableId")).toString(), expectedStable);
        QCOMPARE(listed.value(QStringLiteral("foreignToplevelId")).toString(), expectedForeign);
        QCOMPARE(listed.value(QStringLiteral("iconName")).toString(), QString());
        QCOMPARE(listed.value(QStringLiteral("hasIconBuffer")).toBool(), false);

        // windows.get resolves by stableId, foreignToplevelId, and canonicalId; unknown and empty fail with CallFailed.
        PhosphorIpc::IpcRouter::InvokeOutcome outcome = PhosphorIpc::IpcRouter::InvokeOutcome::Ok;
        QString errMsg;
        const QVariantMap gotByStable =
            router.invoke(QStringLiteral("windows"), QStringLiteral("get"), {expectedStable}, &outcome, &errMsg)
                .toMap();
        QCOMPARE(outcome, PhosphorIpc::IpcRouter::InvokeOutcome::Ok);
        QVERIFY(errMsg.isEmpty());
        const QVariantMap gotByCanonical =
            router.invoke(QStringLiteral("windows"), QStringLiteral("get"), {canonicalId}, &outcome, &errMsg).toMap();
        QCOMPARE(outcome, PhosphorIpc::IpcRouter::InvokeOutcome::Ok);
        QCOMPARE(gotByStable.value(QStringLiteral("stableId")).toString(), expectedStable);
        QCOMPARE(gotByStable.value(QStringLiteral("foreignToplevelId")).toString(), expectedForeign);
        QCOMPARE(gotByCanonical.value(QStringLiteral("stableId")).toString(), expectedStable);

        outcome = PhosphorIpc::IpcRouter::InvokeOutcome::Ok;
        errMsg.clear();
        QVERIFY(router
                    .invoke(QStringLiteral("windows"), QStringLiteral("get"), {QStringLiteral("no-such-window")},
                            &outcome, &errMsg)
                    .toMap()
                    .isEmpty());
        QCOMPARE(outcome, PhosphorIpc::IpcRouter::InvokeOutcome::CallFailed);
        QVERIFY(errMsg.contains(QStringLiteral("no-such-window")));

        outcome = PhosphorIpc::IpcRouter::InvokeOutcome::Ok;
        errMsg.clear();
        QVERIFY(router.invoke(QStringLiteral("windows"), QStringLiteral("get"), {QString()}, &outcome, &errMsg)
                    .toMap()
                    .isEmpty());
        QCOMPARE(outcome, PhosphorIpc::IpcRouter::InvokeOutcome::CallFailed);
        QVERIFY(!errMsg.isEmpty());

        // Fallback foreignToplevelId distinct from stableId resolves via windows.get (both bare and appId|id),
        // and via WindowsIpcTarget / WorkspacesIpcTarget with placement == nullptr.
        const ViewId fallbackView = comp.createXwaylandView(SurfaceId{}, RectI{40, 40, 300, 200}, "Fallback",
                                                            "org.example.fb", ViewSizeHints{});
        QVERIFY(fallbackView.isValid());
        const QString oversizedStable = QString(40, QLatin1Char('z'));
        comp.views().cold(fallbackView)->stableId = oversizedStable.toStdString();
        comp.setXwaylandViewMapped(fallbackView, true);
        QCoreApplication::processEvents();
        const QString fallbackForeign =
            QString::fromStdString(std::string(comp.foreignToplevelIdForView(fallbackView)));
        QVERIFY(!fallbackForeign.isEmpty());
        QVERIFY(fallbackForeign != oversizedStable);
        QVERIFY(fallbackForeign.startsWith(QStringLiteral("phosphor-")));

        const QVariantMap gotFallbackBare =
            router.invoke(QStringLiteral("windows"), QStringLiteral("get"), {fallbackForeign}, &outcome, &errMsg)
                .toMap();
        QCOMPARE(outcome, PhosphorIpc::IpcRouter::InvokeOutcome::Ok);
        QCOMPARE(gotFallbackBare.value(QStringLiteral("stableId")).toString(), oversizedStable);
        QCOMPARE(gotFallbackBare.value(QStringLiteral("foreignToplevelId")).toString(), fallbackForeign);

        const QString compositeFallback = QStringLiteral("org.example.fb|") + fallbackForeign;
        const QVariantMap gotFallbackComp =
            router.invoke(QStringLiteral("windows"), QStringLiteral("get"), {compositeFallback}, &outcome, &errMsg)
                .toMap();
        QCOMPARE(outcome, PhosphorIpc::IpcRouter::InvokeOutcome::Ok);
        QCOMPARE(gotFallbackComp.value(QStringLiteral("foreignToplevelId")).toString(), fallbackForeign);

        WindowsIpcTarget bareWinTarget(&comp, nullptr, nullptr);
        QCOMPARE(bareWinTarget.get(fallbackForeign).value(QStringLiteral("foreignToplevelId")).toString(),
                 fallbackForeign);
        QCOMPARE(bareWinTarget.get(compositeFallback).value(QStringLiteral("foreignToplevelId")).toString(),
                 fallbackForeign);
        WorkspacesIpcTarget bareWsTarget(&comp, nullptr, nullptr);
        QVERIFY(bareWsTarget.moveWindow(fallbackForeign, QStringLiteral("2")));
        QCOMPARE(comp.views().hot(fallbackView)->workspace, ws2);
        QVERIFY(bareWsTarget.moveWindow(compositeFallback, QStringLiteral("1")));
        QCOMPARE(comp.views().hot(fallbackView)->workspace, ws1);

        comp.destroyXwaylandView(fallbackView);
        QCoreApplication::processEvents();

        // 2. xdg_toplevel_icon_manager_v1 updates propagate through Compositor -> WindowsIpcTarget.
        metaSpy.clear();
        TestShmBuffer iconBuf;
        QVERIFY(iconBuf.create(client.shm, 32, 32));
        xdg_toplevel_icon_v1* iconA = xdg_toplevel_icon_manager_v1_create_icon(client.iconManager);
        xdg_toplevel_icon_v1_set_name(iconA, "utilities-terminal");
        xdg_toplevel_icon_v1_add_buffer(iconA, iconBuf.buffer, 1);
        xdg_toplevel_icon_manager_v1_set_icon(client.iconManager, win.toplevel, iconA);
        wl_surface_commit(win.surface);
        client.pump(comp);
        xdg_toplevel_icon_v1_destroy(iconA);

        QCOMPARE(metaSpy.count(), 1);
        const QVariantMap iconEventA = metaSpy.last().at(0).toMap();
        QCOMPARE(iconEventA.value(QStringLiteral("stableId")).toString(), expectedStable);
        QCOMPARE(iconEventA.value(QStringLiteral("iconName")).toString(), QStringLiteral("utilities-terminal"));
        QCOMPARE(iconEventA.value(QStringLiteral("hasIconBuffer")).toBool(), true);
        const qulonglong revA = iconEventA.value(QStringLiteral("iconRevision")).toULongLong();
        QVERIFY(revA >= 1);

        const QVariantMap gotAfterIconA =
            router.invoke(QStringLiteral("windows"), QStringLiteral("get"), {expectedStable}).toMap();
        QCOMPARE(gotAfterIconA.value(QStringLiteral("iconName")).toString(), QStringLiteral("utilities-terminal"));
        QCOMPARE(gotAfterIconA.value(QStringLiteral("hasIconBuffer")).toBool(), true);

        // Update to name-only icon (no SHM buffer).
        xdg_toplevel_icon_v1* iconB = xdg_toplevel_icon_manager_v1_create_icon(client.iconManager);
        xdg_toplevel_icon_v1_set_name(iconB, "org.kde.konsole");
        xdg_toplevel_icon_manager_v1_set_icon(client.iconManager, win.toplevel, iconB);
        wl_surface_commit(win.surface);
        client.pump(comp);
        xdg_toplevel_icon_v1_destroy(iconB);

        QCOMPARE(metaSpy.count(), 2);
        const QVariantMap iconEventB = metaSpy.last().at(0).toMap();
        QCOMPARE(iconEventB.value(QStringLiteral("iconName")).toString(), QStringLiteral("org.kde.konsole"));
        QCOMPARE(iconEventB.value(QStringLiteral("hasIconBuffer")).toBool(), false);
        QVERIFY(iconEventB.value(QStringLiteral("iconRevision")).toULongLong() > revA);

        // Clear icon via null xdg_toplevel_icon_v1.
        xdg_toplevel_icon_manager_v1_set_icon(client.iconManager, win.toplevel, nullptr);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QCOMPARE(metaSpy.count(), 3);
        const QVariantMap iconEventCleared = metaSpy.last().at(0).toMap();
        QCOMPARE(iconEventCleared.value(QStringLiteral("iconName")).toString(), QString());
        QCOMPARE(iconEventCleared.value(QStringLiteral("hasIconBuffer")).toBool(), false);

        // 3. Inactive-desktop geometry retention across workspace switches (with SSD chrome insets).
        const RectI targetContent{140, 90, 720, 510};
        QVERIFY(comp.setViewGeometry(vid, targetContent, /*interactive=*/false, /*forceConfigure=*/false,
                                     /*skipAnimation=*/true));
        client.pump(comp);
        QCoreApplication::processEvents();
        const RectI expectedContent = comp.views().hot(vid)->geometry;
        const RectI expectedFrame = comp.viewFrameGeometry(vid);
        QCOMPARE(expectedContent.width, targetContent.width);
        QCOMPARE(expectedContent.height, targetContent.height);
        QVERIFY(expectedFrame.width > expectedContent.width);
        QVERIFY(expectedFrame.height > expectedContent.height);

        auto* wt = placement.runtime()->windowTracker();
        QVERIFY(wt != nullptr);
        QCOMPARE(wt->frameGeometry(canonicalId),
                 QRect(expectedFrame.x, expectedFrame.y, expectedFrame.width, expectedFrame.height));

        // Switch to workspace 2 -> window on workspace 1 becomes inactive, geometry must remain intact.
        QVERIFY(comp.activateWorkspace(ws2));
        QCoreApplication::processEvents();
        QCOMPARE(comp.activeWorkspace(), ws2);
        QVERIFY(!comp.isViewVisibleOnActiveWorkspace(vid));
        QCOMPARE(comp.viewFrameGeometry(vid), expectedFrame);
        QCOMPARE(wt->frameGeometry(canonicalId),
                 QRect(expectedFrame.x, expectedFrame.y, expectedFrame.width, expectedFrame.height));

        const QVariantMap inactiveGet =
            router.invoke(QStringLiteral("windows"), QStringLiteral("get"), {expectedStable}).toMap();
        QCOMPARE(inactiveGet.value(QStringLiteral("workspace")).toInt(), 1);
        QCOMPARE(inactiveGet.value(QStringLiteral("width")).toInt(), expectedContent.width);
        QCOMPARE(inactiveGet.value(QStringLiteral("height")).toInt(), expectedContent.height);
        QCOMPARE(inactiveGet.value(QStringLiteral("frameX")).toInt(), expectedFrame.x);
        QCOMPARE(inactiveGet.value(QStringLiteral("frameY")).toInt(), expectedFrame.y);
        QCOMPARE(inactiveGet.value(QStringLiteral("frameWidth")).toInt(), expectedFrame.width);
        QCOMPARE(inactiveGet.value(QStringLiteral("frameHeight")).toInt(), expectedFrame.height);
        QVERIFY(inactiveGet.value(QStringLiteral("frameWidth")).toInt()
                > inactiveGet.value(QStringLiteral("width")).toInt());
        QVERIFY(inactiveGet.value(QStringLiteral("frameHeight")).toInt()
                > inactiveGet.value(QStringLiteral("height")).toInt());

        // workspaces.liveSnapshot also exposes foreignToplevelId, iconName, and SSD frame geometry for inactive
        // windows.
        const QVariantMap snap =
            router.invoke(QStringLiteral("workspaces"), QStringLiteral("liveSnapshot"), {}).toMap();
        const QVariantList snapWins = snap.value(QStringLiteral("windows")).toList();
        QCOMPARE(snapWins.size(), 1);
        const QVariantMap snapWin = snapWins.first().toMap();
        QCOMPARE(snapWin.value(QStringLiteral("foreignToplevelId")).toString(), expectedForeign);
        QCOMPARE(snapWin.value(QStringLiteral("frameX")).toInt(), expectedFrame.x);
        QCOMPARE(snapWin.value(QStringLiteral("frameY")).toInt(), expectedFrame.y);
        QCOMPARE(snapWin.value(QStringLiteral("frameWidth")).toInt(), expectedFrame.width);
        QCOMPARE(snapWin.value(QStringLiteral("frameHeight")).toInt(), expectedFrame.height);
        QVERIFY(snapWin.value(QStringLiteral("frameWidth")).toInt() > snapWin.value(QStringLiteral("width")).toInt());
        QVERIFY(snapWin.value(QStringLiteral("frameHeight")).toInt() > snapWin.value(QStringLiteral("height")).toInt());

        // Multi-workspace pin publishes VirtualDesktops; unpin and sticky clear it.
        QVERIFY(comp.pinViewToWorkspace(vid, ws2));
        QCoreApplication::processEvents();
        auto meta = placement.runtime()->windowRegistry()->metadata(expectedStable);
        QVERIFY(meta.has_value());
        QCOMPARE(meta->virtualDesktop, 1);
        QCOMPARE(meta->virtualDesktops, QList<int>({1, 2}));

        QVERIFY(comp.setViewSticky(vid, true));
        QCoreApplication::processEvents();
        meta = placement.runtime()->windowRegistry()->metadata(expectedStable);
        QVERIFY(meta.has_value());
        QVERIFY(meta->virtualDesktops.isEmpty());

        QVERIFY(comp.setViewSticky(vid, false));
        QCoreApplication::processEvents();
        meta = placement.runtime()->windowRegistry()->metadata(expectedStable);
        QVERIFY(meta.has_value());
        QCOMPARE(meta->virtualDesktops, QList<int>({1, 2}));

        QVERIFY(comp.unpinViewFromWorkspace(vid, ws2));
        QCoreApplication::processEvents();
        meta = placement.runtime()->windowRegistry()->metadata(expectedStable);
        QVERIFY(meta.has_value());
        QVERIFY(meta->virtualDesktops.isEmpty());

        // 4. Sole-window unmap+remap rotates stableId BEFORE focusView runs so windowFocused and WindowTracker
        //    both observe the new correlated stableId.
        QVERIFY(comp.activateWorkspace(ws1));
        QCoreApplication::processEvents();
        wl_surface_attach(win.surface, nullptr, 0, 0);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QCoreApplication::processEvents();
        QVERIFY(!comp.views().hot(vid)->mapped);
        QVERIFY(!comp.activeView().isValid());

        focusSpy.clear();
        wl_surface_commit(win.surface);
        client.pump(comp);
        xdg_surface_ack_configure(win.xdgSurf, win.lastConfigureSerial);
        wl_surface_attach(win.surface, win.shmBuf.buffer, 0, 0);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QCoreApplication::processEvents();

        const QString remappedStable = QString::fromStdString(comp.views().cold(vid)->stableId);
        const QString remappedForeign = QString::fromStdString(std::string(comp.foreignToplevelIdForView(vid)));
        QVERIFY(!remappedStable.isEmpty());
        QVERIFY(remappedStable != expectedStable);
        QCOMPARE(remappedForeign, remappedStable);
        QVERIFY(focusSpy.count() >= 1);
        QCOMPARE(focusSpy.last().at(0).toString(), remappedStable);
        QCOMPARE(PhosphorIdentity::WindowId::extractInstanceId(wt->lastActiveWindowId()), remappedStable);
        QCOMPARE(PhosphorIdentity::WindowId::extractInstanceId(placement.canonicalIdForView(vid)), remappedStable);

        win.destroy();
        client.pump(comp);
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase6Placement tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase6_placement.moc"
