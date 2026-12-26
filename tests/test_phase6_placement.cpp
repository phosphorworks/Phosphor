// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/FramePlan.h>
#include <core/LayoutTransaction.h>
#include <config/PhosphorConfig.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/WindowsIpcTarget.h>
#include <ipc/WorkspacesIpcTarget.h>
#include <placement/PhosphorHost.h>
#include <ipc/SessionIpcTarget.h>
#include <placement/OverviewView.h>
#include <placement/PlacementController.h>

#include <PhosphorEngineRules/ActionParams.h>
#include <PhosphorEngineRules/ActionTypes.h>
#include <PhosphorEngineRules/ContextRuleBridge.h>
#include <PhosphorEngineRuntime/Enums.h>
#include <PhosphorEngineRuntime/LayoutService.h>
#include <PhosphorEngineRuntime/OverlayControlService.h>
#include <PhosphorEngineRuntime/RuleService.h>
#include <PhosphorEngineRuntime/ScrollingService.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/SettingsService.h>
#include <PhosphorEngineRuntime/SnapService.h>
#include <PhosphorEngineRuntime/TilingService.h>
#include <PhosphorEngineRuntime/WindowTracker.h>
#include <PhosphorIdentity/VirtualScreenId.h>
#include <PhosphorIdentity/WindowId.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorRules/MatchExpression.h>
#include <PhosphorRules/Rule.h>
#include <PhosphorRules/RuleSet.h>
#include <PhosphorScreens/Manager.h>
#include <PhosphorScreens/VirtualScreen.h>
#include <PhosphorScrollEngine/ScrollEngine.h>
#include <PhosphorSnapEngine/SnapEngine.h>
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

#include <PhosphorWorkspaces/VirtualDesktopManager.h>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QRect>
#include <QRegularExpression>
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
    std::uint32_t pointerEnterSerial = 0;
    int buttonReleaseCount = 0;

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
                            l.enter = [](void* d, wl_pointer*, std::uint32_t serial, wl_surface*, wl_fixed_t,
                                         wl_fixed_t) {
                                static_cast<TestClient*>(d)->pointerEnterSerial = serial;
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
                                } else {
                                    ++static_cast<TestClient*>(d)->buttonReleaseCount;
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
                    // The compositor runs in this thread and has flushed already, so a wait gets nothing more.
                    if (::poll(&pfd, 1, 0) > 0) {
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

/// The user clicks in the middle of the view, and the client gets the events.
void clickView(TestClient& client, Compositor& comp, ViewId view)
{
    const RectI area = comp.views().hot(view)->geometry;
    comp.injectPointerMotionAbsolute(1, area.x + area.width / 2.0, area.y + area.height / 2.0);
    comp.injectPointerButton(1, 272 /* BTN_LEFT */, true);
    comp.injectPointerButton(1, 272 /* BTN_LEFT */, false);
    client.pump(comp);
}

/// Records the serial of the last keyboard enter and of the last key that the client gets.
wl_keyboard* listenToKeys(TestClient& c, std::array<std::uint32_t, 2>& serials)
{
    static const wl_keyboard_listener kKeys = {
        .keymap =
            [](void*, wl_keyboard*, std::uint32_t, int fd, std::uint32_t) {
                ::close(fd);
            },
        .enter =
            [](void* d, wl_keyboard*, std::uint32_t serial, wl_surface*, wl_array*) {
                static_cast<std::uint32_t*>(d)[0] = serial;
            },
        .leave = [](void*, wl_keyboard*, std::uint32_t, wl_surface*) { },
        .key =
            [](void* d, wl_keyboard*, std::uint32_t serial, std::uint32_t, std::uint32_t, std::uint32_t) {
                static_cast<std::uint32_t*>(d)[1] = serial;
            },
        .modifiers = [](void*, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                        std::uint32_t) { },
        .repeat_info = [](void*, wl_keyboard*, std::int32_t, std::int32_t) { },
    };
    wl_keyboard* const keyboard = wl_seat_get_keyboard(c.seat);
    wl_keyboard_add_listener(keyboard, &kKeys, serials.data());
    return keyboard;
}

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

    static OutputSpec secondSpec()
    {
        return OutputSpec{.name = "OUT-2",
                          .width = 1920,
                          .height = 1080,
                          .x = 1280,
                          .y = 0,
                          .scale = 1.5,
                          .hasExplicitPosition = true,
                          .hasExplicitScale = true};
    }

    bool init()
    {
        std::vector<OutputSpec> specs{
            OutputSpec{.name = "OUT-1", .width = 1280, .height = 650, .x = 0, .y = 0, .hasExplicitPosition = true},
            secondSpec(),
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

/// Two windows at @p place in one group with chips above them, and the first one shows.
struct ChipFixture : StateFixture
{
    TestToplevel first;
    TestToplevel second;
    ViewId a;
    ViewId b;
    TabGroupId group;

    static TabIndicatorConfig chips()
    {
        TabIndicatorConfig config;
        config.style = TabIndicatorStyle::Chips;
        config.edge = TabIndicatorEdge::Top;
        return config;
    }
    bool open(const RectI& place)
    {
        if (!init()) {
            return false;
        }
        comp.setTabIndicatorConfig(chips());
        if (!first.create(client, comp, "app.first", "First", place.width, place.height)) {
            return false;
        }
        a = comp.stackingOrder().back();
        if (!second.create(client, comp, "app.second", "Second", place.width, place.height)) {
            return false;
        }
        b = comp.stackingOrder().back();
        const bool placed = comp.setViewGeometry(a, place) && comp.setViewGeometry(b, place);
        client.pump(comp);
        return placed && join();
    }
    /// A window of 400 x 300 with chips, whose client keeps a minimum height and drew it in the group.
    bool openWithMinimum(int minimum)
    {
        if (!init()) {
            return false;
        }
        comp.setTabIndicatorConfig(chips());
        if (!first.create(client, comp, "app.first", "First", 400, 300, [minimum](xdg_toplevel* toplevel) {
                xdg_toplevel_set_min_size(toplevel, 400, minimum);
            })) {
            return false;
        }
        a = comp.stackingOrder().back();
        if (!second.create(client, comp, "app.second", "Second", 400, 300)) {
            return false;
        }
        b = comp.stackingOrder().back();
        const RectI place{200, 100, 400, 300};
        const bool placed = comp.setViewGeometry(a, place) && comp.setViewGeometry(b, place);
        client.pump(comp);
        return placed && join()
            && first.commitSize(client, comp, 400, std::max(265, minimum), first.lastConfigureSerial);
    }
    /// The place that the window has without its group.
    RectI ownPlace()
    {
        return comp.placeWithoutTabs(a, content(a));
    }
    RectI endGroup()
    {
        (void)comp.removeViewFromTabGroup(b);
        client.pump(comp);
        return content(a);
    }
    bool join()
    {
        group = comp.createTabGroup(a);
        const bool joined = comp.addViewToTabGroup(group, b);
        client.pump(comp);
        return joined;
    }
    RectI content(ViewId view) const
    {
        return comp.views().hot(view)->geometry;
    }
    /// The middle of a chip.
    QPointF chip(std::size_t index) const
    {
        RectI bar;
        std::vector<RectI> segments;
        if (!comp.computeTabIndicatorLayout(group, bar, segments) || index >= segments.size()) {
            return {-1.0, -1.0};
        }
        const RectI& at = segments[index];
        return {at.x + at.width / 2.0, at.y + at.height / 2.0};
    }
    void press(QPointF at, std::uint32_t button)
    {
        comp.injectPointerMotionAbsolute(1, at.x(), at.y());
        comp.injectPointerButton(2, button, true);
    }
};

/// Two X11 windows without a title bar, which can share a tab group with chips. The window manager of Xwayland does not
/// run, so a test gives the answers of the client itself.
struct X11TabFixture : StateFixture
{
    ViewId a;
    ViewId b;
    TabGroupId group;

    bool open(int height, const ViewSizeHints& hints)
    {
        if (!init()) {
            return false;
        }
        comp.setTabIndicatorConfig(ChipFixture::chips());
        const RectI place{200, 100, 400, height};
        a = comp.createXwaylandView(SurfaceId{}, place, "First", "org.test.a", hints);
        b = comp.createXwaylandView(SurfaceId{}, place, "Second", "org.test.b", ViewSizeHints{});
        bool placed = true;
        for (const ViewId view : {a, b}) {
            comp.setViewServerDecorations(view, false);
            comp.setXwaylandViewMapped(view, true);
            placed = comp.setViewGeometry(view, place) && placed;
        }
        return placed;
    }
    bool join()
    {
        group = comp.createTabGroup(a);
        return comp.addViewToTabGroup(group, b);
    }
    int height() const
    {
        return comp.views().hot(a)->geometry.height;
    }
};

/// One output with the runtime on it, and up to three clients windows that answer each configure.
struct ModeFixture
{
    ScopedTestEnv env;
    Compositor comp;
    std::unique_ptr<PlacementController> placement;
    TestClient client;
    std::array<TestToplevel, 5> windows;
    std::int32_t step = 1; ///< Each client rounds its size down to this step, as a terminal does
    QByteArray session; ///< The session file of an earlier session, for init()
    QString sessionPath;

    ~ModeFixture()
    {
        if (placement) {
            placement->stop();
        }
    }

    bool init(const QString& appDirectoryName)
    {
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        if (!env.dir.isValid() || !comp.init(std::make_unique<HeadlessBackend>(std::move(specs)))) {
            return false;
        }
        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = appDirectoryName;
        const QString directory = env.dir.path() + QStringLiteral("/config/phosphor-works/") + appDirectoryName;
        sessionPath = directory + QStringLiteral("/session.json");
        if (!session.isEmpty()) {
            QFile file(sessionPath);
            if (!QDir().mkpath(directory) || !file.open(QIODevice::WriteOnly) || file.write(session) < 0) {
                return false;
            }
        }
        placement = std::make_unique<PlacementController>(&comp, opts);
        if (!placement->start()) {
            return false;
        }
        auto* const autotile =
            qobject_cast<PhosphorTileEngine::AutotileEngine*>(placement->runtime()->autotileEngine());
        if (!autotile || !autotile->algorithmRegistry()) {
            return false;
        }
        autotile->algorithmRegistry()->registerAlgorithm(
            QStringLiteral("p6-test-split"), new DeterministicSplitAlgorithm(autotile->algorithmRegistry()));
        placement->runtime()->settings()->setAutotileEnabled(true);
        placement->runtime()->settings()->setScrollingEnabled(true);
        return client.connect(comp.display().socketName(), comp);
    }

    /// Stops placement and gives the session file that it wrote.
    QByteArray endSession()
    {
        placement->stop();
        placement.reset();
        QFile file(sessionPath);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

    /// The engine hears of a window that no client has.
    void reportWindow(const QString& stableId)
    {
        auto* const tracker = placement->runtime()->windowTracker();
        const QString app = QStringLiteral("app.gone");
        tracker->setWindowMetadata(stableId, app, app, QString(), QString(), 0, 1, QString(), 0, {});
        tracker->setFrameGeometry(stableId, 10, 20, 300, 200);
    }

    void floatWindow(ViewId vid)
    {
        placement->runtime()->windowTracker()->setWindowFloating(placement->canonicalIdForView(vid), true);
    }

    bool moveWindowTo(ViewId vid, const RectI& frame)
    {
        const LayoutTransactionTarget target{.view = vid, .targetGeometry = comp.frameToContentGeometry(vid, frame)};
        return comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0 && settle()
            && comp.viewFrameGeometry(vid) == frame;
    }

    /// The records of @p appId in a session file.
    static QJsonArray recordsOf(const QByteArray& file, const QString& appId)
    {
        const QJsonObject tracking =
            QJsonDocument::fromJson(file).object().value(QLatin1String("WindowTracking")).toObject();
        return tracking.value(QLatin1String("WindowPlacements")).toObject().value(appId).toArray();
    }

    /// Each client commits the size of its last configure, until no layout waits.
    bool settle()
    {
        for (int round = 0; round < 12; ++round) {
            QCoreApplication::processEvents();
            client.pump(comp);
            bool committed = false;
            for (TestToplevel& w : windows) {
                if (!w.toplevel || w.lastConfigureSerial == 0 || w.lastConfigureSerial == w.lastAckedConfigureSerial) {
                    continue;
                }
                const std::int32_t cw = w.lastConfigureWidth > 0 ? w.lastConfigureWidth : w.shmBuf.width;
                const std::int32_t ch = w.lastConfigureHeight > 0 ? w.lastConfigureHeight : w.shmBuf.height;
                if (!w.commitSize(client, comp, cw - cw % step, ch - ch % step, w.lastConfigureSerial)) {
                    return false;
                }
                committed = true;
            }
            comp.applyCommits();
            if (!committed && !comp.layoutTransactions().hasActiveTransaction() && round > 1) {
                return true;
            }
        }
        return !comp.layoutTransactions().hasActiveTransaction();
    }

    bool open(std::size_t index, const char* appId, std::int32_t w, std::int32_t h)
    {
        return windows[index].create(client, comp, appId, appId, w, h) && settle();
    }

    /// The screen gets a layout of two columns on @p desktop. Returns the id of the left zone.
    QString assignColumns(const QString& screen = QStringLiteral("OUT-1"), int desktop = 1)
    {
        auto* const layouts = placement->runtime()->layoutService();
        const QString layoutId = layouts->createLayout(QStringLiteral("TwoColumns"), QStringLiteral("columns"));
        layouts->setAssignmentEntry(screen, desktop, QString(), 0, layoutId, QString());
        layouts->applyAssignmentChanges();
        const QJsonObject layout = QJsonDocument::fromJson(layouts->getLayout(layoutId).toUtf8()).object();
        const QJsonArray zones = layout.value(QStringLiteral("zones")).toArray();
        return zones.at(0).toObject().value(QStringLiteral("id")).toString();
    }

    /// The user chooses tiling for @p desktop of OUT-1. A choice for the session is in no rule.
    void chooseTiling(int desktop, bool forTheSession)
    {
        const QString screen = QStringLiteral("OUT-1");
        const QString algorithm = QStringLiteral("p6-test-split");
        if (forTheSession) {
            placement->runtime()->settings()->setSessionOnlyLayoutSwitches(true);
            auto* const layouts = placement->runtime()->layoutManager();
            const PhosphorZones::LayoutRegistry::LayoutSwitchScope layoutSwitch(layouts);
            layouts->assignLayoutById(screen, desktop, QString(), QStringLiteral("autotile:") + algorithm);
        } else {
            auto* const layouts = placement->runtime()->layoutService();
            layouts->setAssignmentEntry(screen, desktop, QString(), 1, QString(), algorithm);
            layouts->applyAssignmentChanges();
        }
    }

    /// Opens a window with a title bar and a frame of @p frame, and gives it the left zone of OUT-1.
    ViewId openSnapped(const RectI& frame)
    {
        const QString zone = assignColumns();
        if (zone.isEmpty() || !open(0, "app.snapped", 300, 200)) {
            return {};
        }
        const ViewId vid = comp.stackingOrder().back();
        comp.setViewServerDecorations(vid, true);
        placement->runtime()->windowTracker()->snapEngine()->commitSnap(placement->canonicalIdForView(vid), zone,
                                                                        QStringLiteral("OUT-1"));
        const bool placed = comp.setViewGeometry(vid, comp.frameToContentGeometry(vid, frame)) && settle();
        return placed && comp.isViewTiled(vid) && comp.viewFrameGeometry(vid) == frame ? vid : ViewId{};
    }

    /// The engine sends the layout of OUT-1 again. @p tab is a window on it.
    void layOutAgain(bool scrolling, ViewId tab)
    {
        if (scrolling) {
            placement->runtime()->scrollingService()->reapplyWindowGeometry(
                QString::fromStdString(comp.views().cold(tab)->stableId));
        } else {
            placement->runtime()->tilingService()->retile(QStringLiteral("OUT-1"));
        }
    }

    /// The view has the place that the engine gives it.
    void checkLayout(bool scrolling, ViewId view)
    {
        const RectI now = comp.views().hot(view)->geometry;
        ViewId known = view;
        if (const TabGroupCold* const group = comp.tabGroups().cold(comp.views().hot(view)->tabGroup)) {
            known = group->views.front();
        }
        layOutAgain(scrolling, known);
        QVERIFY(settle());
        QCOMPARE(now, comp.views().hot(view)->geometry);
    }
};

/// OUT-1 has a left and a right part. New windows are free until a part tiles.
struct SplitFixture : ModeFixture
{
    const QString left = PhosphorIdentity::VirtualScreenId::make(QStringLiteral("OUT-1"), 0);
    const QString right = PhosphorIdentity::VirtualScreenId::make(QStringLiteral("OUT-1"), 1);

    bool init(const QString& name, double border)
    {
        if (!ModeFixture::init(name)) {
            return false;
        }
        const QString output = QStringLiteral("OUT-1");
        PhosphorScreens::VirtualScreenConfig config{output, {}};
        config.screens.append({left, output, QStringLiteral("Left"), QRectF(0, 0, border, 1), 0});
        config.screens.append({right, output, QStringLiteral("Right"), QRectF(border, 0, 1 - border, 1), 1});
        return placement->runtime()->screenManager()->setVirtualScreenConfig(output, config) && settle();
    }

    ViewId openAt(std::size_t index, const RectI& geometry)
    {
        if (!open(index, "app.part", 200, 200)) {
            return {};
        }
        const ViewId view = comp.stackingOrder().back();
        return comp.setViewGeometry(view, geometry) && settle() ? view : ViewId{};
    }

    bool tilePart(const QString& part)
    {
        auto* const layouts = placement->runtime()->layoutService();
        layouts->setAssignmentEntry(part, 1, QString(), 1, QString(), QStringLiteral("p6-test-split"));
        layouts->applyAssignmentChanges();
        return settle();
    }

    /// The part where the tiling engine has the window, or nothing.
    QString heldPart(ViewId view) const
    {
        return placement->runtime()->autotileEngine()->heldScreenForWindow(placement->canonicalIdForView(view));
    }
};

/// The display of the shell, which takes a line of text.
class ShellDisplay final : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE bool showText(const QString& icon, const QString& text, const QString& output)
    {
        shown.append(icon + QLatin1Char('|') + text + QLatin1Char('|') + output);
        return true;
    }

    QStringList shown;
};

/// Counts the messages of the engine for a context without a layout.
struct MissingLayoutMessages
{
    MissingLayoutMessages()
    {
        count = 0;
        offCount = 0;
        previous =
            qInstallMessageHandler([](QtMsgType type, const QMessageLogContext& context, const QString& message) {
                if (message.startsWith(QStringLiteral("OSD: No layout assigned"))) {
                    ++count;
                } else if (message.startsWith(QStringLiteral("Showing disabled OSD"))) {
                    ++offCount;
                }
                // Another thread can log before the assignment.
                if (previous) {
                    previous(type, context, message);
                }
            });
    }
    ~MissingLayoutMessages()
    {
        qInstallMessageHandler(previous);
    }
    Q_DISABLE_COPY_MOVE(MissingLayoutMessages)

    static inline int count = 0;
    static inline int offCount = 0; ///< The messages that tell where a mode is off
    static inline QtMessageHandler previous = nullptr;
};

/// A rule of the user that gives @p screen the engine mode @p mode before each assignment.
QString modeRule(const QString& screen, const QString& mode)
{
    PhosphorRules::Rule rule;
    rule.id = QUuid::createUuid();
    rule.name = QStringLiteral("Always this mode");
    rule.enabled = true;
    rule.priority = 1000000;
    rule.match = PhosphorRules::MatchExpression::makeLeaf(PhosphorRules::Field::ScreenId,
                                                          PhosphorRules::Operator::Equals, screen);
    PhosphorRules::RuleAction action;
    action.type = QString(PhosphorEngineRules::ActionType::SetEngineMode);
    action.params.insert(QString(PhosphorEngineRules::ActionParam::Mode), mode);
    rule.actions = {action};
    return QString::fromUtf8(QJsonDocument(rule.toJson()).toJson(QJsonDocument::Compact));
}

class TestPhase6Placement final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /// A group moves to another place, and a hidden tab leaves it. The tab shows at the place of the group.
    void testHiddenTabLeavesAtThePlaceOfItsGroup_data()
    {
        QTest::addColumn<RectI>("place");
        QTest::addColumn<bool>("maximized");
        QTest::addColumn<int>("tabs");
        QTest::newRow("on its output") << RectI{500, 200, 500, 400} << false << 2;
        QTest::newRow("on another output") << RectI{1500, 200, 500, 400} << false << 2;
        QTest::newRow("on another output, maximized") << RectI{1500, 200, 500, 400} << true << 2;
        QTest::newRow("the group stays") << RectI{1500, 200, 500, 400} << false << 3;
    }
    void testHiddenTabLeavesAtThePlaceOfItsGroup()
    {
        QFETCH(RectI, place);
        QFETCH(bool, maximized);
        QFETCH(int, tabs);
        StateFixture f;
        QVERIFY(f.init());
        std::array<TestToplevel, 3> windows;
        std::vector<ViewId> views;
        for (int i = 0; i < tabs; ++i) {
            QVERIFY(windows[static_cast<std::size_t>(i)].create(f.client, f.comp, "app.tab", "Tab", 400, 300));
            views.push_back(f.comp.stackingOrder().back());
            f.comp.setViewServerDecorations(views.back(), false);
            QVERIFY(f.comp.setViewGeometry(views.back(), RectI{200, 100, 400, 300}));
        }
        const TabGroupId group = f.comp.createTabGroup(views[0]);
        for (int i = 1; i < tabs; ++i) {
            QVERIFY(f.comp.addViewToTabGroup(group, views[static_cast<std::size_t>(i)]));
        }
        const ViewId leaver = views[1];
        if (maximized) {
            QVERIFY(f.comp.activateTabInGroup(group, leaver));
            QVERIFY(f.comp.setViewMaximized(leaver, true));
        }
        QVERIFY(f.comp.activateTabInGroup(group, views[0]));
        f.client.pump(f.comp);
        QVERIFY(f.comp.setViewGeometry(views[0], place));
        f.client.pump(f.comp);
        // The indicator takes a part of the frame. A window without a group has the whole frame.
        const RectI frame = f.comp.ownFrame(views[0]);
        QVERIFY(frame.width > place.width);
        QVERIFY(f.comp.removeViewFromTabGroup(leaver));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(leaver)->output, f.comp.views().hot(views[0])->output);
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(leaver, false));
            f.client.pump(f.comp);
        }
        QCOMPARE(f.comp.views().hot(leaver)->geometry, frame);
        QCOMPARE(f.comp.views().hot(views[0])->geometry, tabs == 3 ? place : frame);
        QCOMPARE(f.comp.views().hot(views[0])->tabGroup.isValid(), tabs == 3);
    }

    /// The tab that shows opened maximized and has no place. A hidden tab that leaves still goes to the output of its
    /// group.
    void testHiddenTabLeavesAMaximizedGroupOnItsOutput()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel shownWindow;
        QVERIFY(shownWindow.create(f.client, f.comp, "app.tabmax", "Shown", 400, 300, [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_maximized(toplevel);
        }));
        const ViewId shown = f.onlyViewId();
        QVERIFY(f.comp.isViewMaximized(shown));
        QVERIFY(f.comp.ownGeometry(shown).isEmpty());
        TestToplevel hiddenWindow;
        QVERIFY(hiddenWindow.create(f.client, f.comp, "app.tabmax", "Hidden", 400, 300));
        const ViewId hidden = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewGeometry(hidden, RectI{200, 100, 400, 300}));
        const TabGroupId group = f.comp.createTabGroup(shown);
        QVERIFY(f.comp.addViewToTabGroup(group, hidden));
        f.client.pump(f.comp);
        QVERIFY(f.comp.moveViewToOutput(shown, f.secondOutputId));
        f.client.pump(f.comp);
        QVERIFY(f.comp.removeViewFromTabGroup(hidden));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(shown)->output, f.secondOutputId);
        QCOMPARE(f.comp.views().hot(hidden)->output, f.secondOutputId);
    }

    /// Each output has its own workspaces, and the group is on one that does not show. A hidden tab that leaves, stays
    /// alone or shows is on the workspace of its group.
    void testHiddenTabHasTheWorkspaceOfItsGroup_data()
    {
        QTest::addColumn<QString>("action");
        QTest::newRow("the hidden tab leaves") << QStringLiteral("hidden");
        QTest::newRow("the hidden tab with pins leaves") << QStringLiteral("pinned");
        QTest::newRow("the shown tab leaves") << QStringLiteral("shown");
        QTest::newRow("the hidden tab shows") << QStringLiteral("switch");
    }
    void testHiddenTabHasTheWorkspaceOfItsGroup()
    {
        QFETCH(QString, action);
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        std::array<TestToplevel, 2> windows;
        std::vector<ViewId> views;
        for (TestToplevel& window : windows) {
            QVERIFY(window.create(f.client, f.comp, "app.tabws", "Tab", 400, 300));
            views.push_back(f.comp.stackingOrder().back());
            QVERIFY(f.comp.setViewGeometry(views.back(), RectI{200, 100, 400, 300}));
        }
        const TabGroupId group = f.comp.createTabGroup(views[0]);
        QVERIFY(f.comp.addViewToTabGroup(group, views[1]));
        f.client.pump(f.comp);
        if (action == QStringLiteral("pinned")) {
            QVERIFY(f.comp.pinViewToWorkspace(views[1], f.comp.createWorkspace("second", f.firstOutput)));
            QVERIFY(f.comp.views().hot(views[1])->hasPinnedWorkspaces);
        }
        QVERIFY(f.comp.setViewGeometry(views[0], RectI{1500, 200, 400, 300}));
        f.client.pump(f.comp);
        const WorkspaceId groupWorkspace = f.comp.views().hot(views[0])->workspace;
        QCOMPARE(groupWorkspace, f.comp.activeWorkspaceForOutput(f.secondOutputId));
        const WorkspaceId other = f.comp.createWorkspace("other", f.secondOutputId);
        QVERIFY(f.comp.activateWorkspace(other, f.secondOutputId));
        f.client.pump(f.comp);
        QVERIFY(action == QStringLiteral("switch")
                    ? f.comp.activateTabInGroup(group, views[1])
                    : f.comp.removeViewFromTabGroup(views[action == QStringLiteral("shown") ? 0 : 1]));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(views[1])->output, f.secondOutputId);
        QCOMPARE(f.comp.views().hot(views[1])->workspace, groupWorkspace);
    }

    /// A layout waits for the client, and the user presses the border or the title bar and moves nothing. The size of
    /// the layout stays.
    void testPressInAnOpenLayoutKeepsItsSize_data()
    {
        QTest::addColumn<bool>("resize");
        QTest::addColumn<bool>("cancelled");
        QTest::newRow("border") << true << false;
        QTest::newRow("border, cancelled") << true << true;
        QTest::newRow("title bar, cancelled") << false << true;
    }
    void testPressInAnOpenLayoutKeepsItsSize()
    {
        QFETCH(bool, resize);
        QFETCH(bool, cancelled);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.press", "Press", 400, 300));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(view, RectI{200, 100, 400, 300}));
        f.client.pump(f.comp);
        const LayoutTransactionTarget target{.view = view, .targetGeometry = {200, 100, 600, 400}};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        f.client.pump(f.comp);
        QCOMPARE(window.lastConfigureWidth, 600);
        f.comp.injectPointerMotionAbsolute(1, 590, 390);
        QVERIFY(resize ? f.comp.beginInteractiveResize(view, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT)
                       : f.comp.beginInteractiveMove(view));
        f.comp.endInteractiveGrab(cancelled);
        f.client.pump(f.comp);
        QCOMPARE(window.lastConfigureWidth, 600);
        QCOMPARE(window.lastConfigureHeight, 400);
        QVERIFY(window.commitSize(f.client, f.comp, 600, 400, window.lastConfigureSerial));
        QCOMPARE(f.comp.views().hot(view)->geometry, (RectI{200, 100, 600, 400}));
    }

    /// A layout waits for the client, and the user drags the title bar. The window stays under the pointer.
    void testMoveInAnOpenLayoutStaysUnderThePointer_data()
    {
        QTest::addColumn<bool>("waiting");
        QTest::newRow("the client is ready") << false;
        QTest::newRow("a request waits") << true;
    }
    void testMoveInAnOpenLayoutStaysUnderThePointer()
    {
        QFETCH(bool, waiting);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.drag", "Drag", 400, 300));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(view, RectI{100, 100, 400, 300}));
        f.client.pump(f.comp);
        if (waiting) {
            // The client did not answer this request before the layout began.
            QVERIFY(f.comp.setViewGeometry(view, RectI{100, 100, 500, 300}));
        }
        const LayoutTransactionTarget target{.view = view, .targetGeometry = {600, 100, 600, 400}};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        f.comp.injectPointerMotionAbsolute(1, 150, 110);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.comp.injectPointerMotionAbsolute(2, 200, 130);
        QCOMPARE(f.comp.views().hot(view)->geometry.x, 150);
        QCOMPARE(f.comp.views().hot(view)->geometry.y, 120);
        f.comp.endInteractiveGrab(/*cancelled=*/false);
    }

    /// The client is late, and the user moves the window. The size that the compositor asked for stays.
    void testMoveOfALateClientKeepsTheRequest()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.late", "Late", 400, 300));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(view, RectI{200, 100, 600, 400}));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 400, 300, 0));
        f.comp.injectPointerMotionAbsolute(1, 300, 110);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.comp.injectPointerMotionAbsolute(2, 350, 160);
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QCOMPARE(f.comp.ownGeometry(view), (RectI{250, 150, 600, 400}));
        f.comp.injectPointerMotionAbsolute(3, 640, 540);
        QVERIFY(f.comp.beginInteractiveResize(view, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT));
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        f.client.pump(f.comp);
        QCOMPARE(window.lastConfigureWidth, 600);
        QCOMPARE(window.lastConfigureHeight, 400);
    }

    /// A layout completes while the user moves the window, and the user cancels the move. The window has its place in
    /// the layout.
    void testCancelledMoveGoesBackToTheNewLayout_data()
    {
        QTest::addColumn<bool>("openAtStart");
        QTest::addColumn<bool>("grouped");
        QTest::newRow("the layout was open") << true << false;
        QTest::newRow("the layout begins in the move") << false << false;
        QTest::newRow("the layout of a tab was open") << true << true;
        QTest::newRow("the layout of a tab begins in the move") << false << true;
    }
    void testCancelledMoveGoesBackToTheNewLayout()
    {
        QFETCH(bool, openAtStart);
        QFETCH(bool, grouped);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.cancel", "Cancel", 400, 300));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(view, RectI{100, 100, 400, 300}));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 400, 300, window.lastConfigureSerial));
        if (grouped) {
            QVERIFY(f.comp.createTabGroup(view).isValid());
        }
        const RectI place{600, 100, 600, 400};
        const LayoutTransactionTarget target{.view = view, .targetGeometry = place};
        const auto beginLayout = [&] {
            return f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0;
        };
        if (openAtStart) {
            QVERIFY(beginLayout());
        }
        f.comp.injectPointerMotionAbsolute(1, 150, 110);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.comp.injectPointerMotionAbsolute(2, 200, 130);
        if (!openAtStart) {
            QVERIFY(beginLayout());
        }
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 600, 400, window.lastConfigureSerial));
        QVERIFY(!f.comp.layoutTransactions().hasActiveTransaction());
        f.comp.injectPointerMotionAbsolute(3, 220, 140);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(view)->geometry, place);
        QCOMPARE(f.comp.views().hot(view)->tabWidth.place, grouped ? 600 : 0);
    }

    /// A state begins during the move before the client answers the layout. The layout gave the place already.
    void testCancelledMoveKeepsALayoutThatAStateEnds_data()
    {
        QTest::addColumn<bool>("openAtStart");
        QTest::addColumn<bool>("inMove");
        QTest::addColumn<bool>("stateStays");
        QTest::addColumn<bool>("fullscreen");
        QTest::newRow("the layout was open") << true << false << false << false;
        QTest::newRow("the layout begins in the move") << false << true << false << false;
        QTest::newRow("the layout begins in the move, fullscreen") << false << true << false << true;
        QTest::newRow("another layout replaces it") << true << true << false << false;
        QTest::newRow("the window stays maximized") << false << true << true << false;
        QTest::newRow("the window stays fullscreen") << false << true << true << true;
    }
    void testCancelledMoveKeepsALayoutThatAStateEnds()
    {
        QFETCH(bool, openAtStart);
        QFETCH(bool, inMove);
        QFETCH(bool, stateStays);
        QFETCH(bool, fullscreen);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.statecancel", "Cancel", 400, 300));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(view, RectI{100, 100, 400, 300}));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 400, 300, window.lastConfigureSerial));
        RectI place{600, 100, 600, 400};
        const auto beginLayout = [&] {
            const LayoutTransactionTarget target{.view = view, .targetGeometry = place, .placeFrame = place};
            return f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0;
        };
        const auto setState = [&](bool on) {
            return fullscreen ? f.comp.setViewFullscreen(view, on) : f.comp.setViewMaximized(view, on);
        };
        f.comp.setViewServerDecorations(view, false);
        if (openAtStart) {
            QVERIFY(beginLayout());
        }
        f.comp.injectPointerMotionAbsolute(1, 150, 110);
        QVERIFY(f.comp.beginInteractiveMove(view));
        if (inMove) {
            place = RectI{500, 120, 640, 380};
            QVERIFY(beginLayout());
        }
        QVERIFY(setState(true));
        if (!stateStays) {
            QVERIFY(setState(false));
        }
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        if (stateStays) {
            QCOMPARE(f.comp.views().hot(view)->geometry, fullscreen ? f.firstArea : f.usable);
            QVERIFY(setState(false));
        }
        QCOMPARE(f.comp.views().hot(view)->geometry, place);
    }

    /// A window without a size of its own leaves a state, and a layout gives it its first one during the move.
    void testCancelledMoveKeepsTheFirstPlaceOfAWindow()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.firstplace", "Cancel", 400, 300, [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_maximized(toplevel);
        }));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.isViewMaximized(view));
        QVERIFY(f.comp.setViewMaximized(view, false));
        QVERIFY(f.comp.views().hot(view)->fitAfterConfigureSerial != 0);
        const RectI place{600, 100, 600, 400};
        const LayoutTransactionTarget target{.view = view, .targetGeometry = place};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        f.comp.injectPointerMotionAbsolute(1, 150, 110);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 600, 400, window.lastConfigureSerial));
        QVERIFY(!f.comp.layoutTransactions().hasActiveTransaction());
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(f.comp.views().hot(view)->geometry, place);
    }

    /// The window has no state while a layout completes, and it has its state again when the user cancels the move. It
    /// has the area of the output that the layout gave it.
    void testCancelledMoveOfAMaximizedWindowKeepsItsArea_data()
    {
        QTest::addColumn<RectI>("place");
        QTest::addColumn<bool>("losesOutput");
        QTest::newRow("on its output") << RectI{600, 100, 600, 400} << false;
        QTest::newRow("on the second output") << RectI{1400, 100, 600, 400} << false;
        QTest::newRow("the first output goes away") << RectI{1400, 100, 600, 400} << true;
    }
    void testCancelledMoveOfAMaximizedWindowKeepsItsArea()
    {
        QFETCH(RectI, place);
        QFETCH(bool, losesOutput);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.maxcancel", "Cancel", 400, 300));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(view, RectI{100, 100, 400, 300}));
        QVERIFY(f.comp.setViewMaximized(view, true));
        f.client.pump(f.comp);
        const RectI area = f.comp.views().hot(view)->geometry;
        QVERIFY(window.commitSize(f.client, f.comp, area.width, area.height, window.lastConfigureSerial));
        f.comp.injectPointerMotionAbsolute(1, 150, 110);
        QVERIFY(f.comp.beginInteractiveMove(view));
        QVERIFY(f.comp.setViewMaximized(view, false));
        const LayoutTransactionTarget target{.view = view, .targetGeometry = place};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 600, 400, window.lastConfigureSerial));
        QVERIFY(!f.comp.layoutTransactions().hasActiveTransaction());
        const OutputId home = f.comp.views().hot(view)->output;
        QVERIFY(f.comp.setViewMaximized(view, true));
        if (losesOutput) {
            QVERIFY(f.comp.removeOutput(f.firstOutput));
        }
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(f.comp.views().hot(view)->output, home);
        QCOMPARE(f.comp.views().hot(view)->geometry,
                 f.comp.frameToContentGeometry(view, f.comp.outputs().hot(home)->workArea()));
        QVERIFY(f.comp.setViewMaximized(view, false));
        QCOMPARE(f.comp.views().hot(view)->geometry, place);
    }

    /// A layout gives a fullscreen window its place at once, also during a move that the user cancels.
    void testCancelledMoveOfAFullscreenWindowTakesTheLayout_data()
    {
        QTest::addColumn<RectI>("place");
        QTest::addColumn<bool>("startsInState");
        QTest::newRow("on its output") << RectI{600, 100, 600, 400} << true;
        QTest::newRow("on the second output") << RectI{1400, 100, 600, 400} << true;
        QTest::newRow("the state begins in the move") << RectI{600, 100, 600, 400} << false;
    }
    void testCancelledMoveOfAFullscreenWindowTakesTheLayout()
    {
        QFETCH(RectI, place);
        QFETCH(bool, startsInState);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.fullcancel", "Cancel", 400, 300));
        const ViewId view = f.onlyViewId();
        f.comp.setViewServerDecorations(view, false);
        QVERIFY(f.comp.setViewGeometry(view, RectI{100, 100, 400, 300}));
        if (startsInState) {
            QVERIFY(f.comp.setViewFullscreen(view, true));
        }
        f.comp.injectPointerMotionAbsolute(1, 150, 110);
        QVERIFY(f.comp.beginInteractiveMove(view));
        if (!startsInState) {
            QVERIFY(f.comp.setViewFullscreen(view, true));
        }
        const LayoutTransactionTarget target{.view = view, .targetGeometry = place, .placeFrame = place};
        (void)f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
        if (!startsInState) {
            QVERIFY(f.comp.setViewFullscreen(view, false));
        }
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        if (startsInState) {
            const OutputId output = f.comp.outputForFrame(place);
            QCOMPARE(f.comp.views().hot(view)->output, output);
            QCOMPARE(f.comp.views().hot(view)->geometry, f.comp.outputs().hot(output)->logicalGeometry);
            QVERIFY(f.comp.setViewFullscreen(view, false));
        }
        QCOMPARE(f.comp.views().hot(view)->geometry, place);
    }

    /// A layout completes for a maximized tab during a move, and then the group ends. The area has no strip then.
    void testCancelledMoveOfAMaximizedTabFollowsTheEndOfItsGroup()
    {
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        QVERIFY(f.comp.activateTabInGroup(f.group, f.a));
        QVERIFY(f.comp.setViewMaximized(f.a, true));
        f.client.pump(f.comp);
        const RectI inGroup = f.comp.views().hot(f.a)->geometry;
        QVERIFY(f.first.commitSize(f.client, f.comp, inGroup.width, inGroup.height, f.first.lastConfigureSerial));
        f.comp.injectPointerMotionAbsolute(1, 150, 110);
        QVERIFY(f.comp.beginInteractiveMove(f.a));
        const LayoutTransactionTarget target{.view = f.a,
                                             .targetGeometry = inGroup,
                                             .placeFrame = RectI{600, 100, 500, 400}};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, inGroup.width, inGroup.height, f.first.lastConfigureSerial));
        QVERIFY(!f.comp.layoutTransactions().hasActiveTransaction());
        QVERIFY(f.comp.interactiveGrab().gotLayout);
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        const RectI alone = f.comp.frameToContentGeometry(f.a, f.usable);
        QVERIFY(alone != inGroup);
        QCOMPARE(f.comp.views().hot(f.a)->geometry, alone);
    }

    /// The user cancels the move of an X11 window while a layout waits for it. Its last configure is that of the
    /// layout.
    void testCancelledMoveOfAnX11WindowKeepsTheConfigureOfTheLayout()
    {
        X11TabFixture f;
        QVERIFY(f.open(300, ViewSizeHints{}));
        static RectI last;
        last = {};
        XwaylandHooks hooks;
        hooks.onViewConfigure = [](void*, ViewId, const RectI& geometry, bool) {
            last = geometry;
        };
        hooks.onBeginTransactionConfigure = [](void*, ViewId, const RectI& geometry, bool, std::uint64_t* serial) {
            last = geometry;
            *serial = 7;
            return true;
        };
        f.comp.setXwaylandHooks(hooks);
        const auto noHooks = qScopeGuard([&f] {
            f.comp.setXwaylandHooks(XwaylandHooks{});
        });
        f.comp.injectPointerMotionAbsolute(1, 250, 110);
        QVERIFY(f.comp.beginInteractiveMove(f.a));
        f.comp.injectPointerMotionAbsolute(2, 270, 130);
        const RectI place{600, 100, 500, 400};
        const LayoutTransactionTarget target{.view = f.a, .targetGeometry = place};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        QVERIFY(f.comp.layoutTransactions().entryFor(f.a) != nullptr);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(last, place);
    }

    /// The last configure of an X11 window after a cancelled move is the target of the layout, with the limits of the
    /// client, and in a state too.
    void testCancelledMoveOfAnX11WindowTakesTheTarget_data()
    {
        QTest::addColumn<bool>("maximized");
        QTest::newRow("a tab with a maximum size") << false;
        QTest::newRow("a maximized window that goes to another output") << true;
    }
    void testCancelledMoveOfAnX11WindowTakesTheTarget()
    {
        QFETCH(bool, maximized);
        X11TabFixture f;
        ViewSizeHints hints;
        if (!maximized) {
            hints.maxWidth = 500;
            hints.maxHeight = 400;
        }
        QVERIFY(f.open(300, hints));
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(f.a, true));
        } else {
            QVERIFY(f.join());
            QVERIFY(f.comp.activateTabInGroup(f.group, f.a));
        }
        static RectI last;
        last = {};
        XwaylandHooks hooks;
        hooks.onViewConfigure = [](void*, ViewId, const RectI& geometry, bool) {
            last = geometry;
        };
        hooks.onBeginTransactionConfigure = [](void*, ViewId, const RectI& geometry, bool, std::uint64_t* serial) {
            last = geometry;
            *serial = 7;
            return true;
        };
        f.comp.setXwaylandHooks(hooks);
        const auto noHooks = qScopeGuard([&f] {
            f.comp.setXwaylandHooks(XwaylandHooks{});
        });
        f.comp.injectPointerMotionAbsolute(1, 250, 145);
        QVERIFY(f.comp.beginInteractiveMove(f.a));
        f.comp.injectPointerMotionAbsolute(2, 270, 160);
        const RectI place = maximized ? RectI{1300, 100, 600, 400} : RectI{100, 50, 900, 700};
        const OutputId target = f.comp.outputForFrame(place);
        const RectI geometry = maximized ? f.comp.outputs().hot(target)->workArea() : place;
        const LayoutTransactionTarget layout{.view = f.a, .targetGeometry = geometry, .placeFrame = place};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&layout, 1)) != 0);
        const LayoutTransactionEntry* const entry = f.comp.layoutTransactions().entryFor(f.a);
        QVERIFY(entry != nullptr);
        const RectI wanted = entry->targetGeometry;
        QCOMPARE(last, wanted);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(last, wanted);
        QVERIFY(f.comp.layoutTransactions().tryComplete(f.comp, std::numeric_limits<std::uint64_t>::max()));
        QCOMPARE(f.comp.views().hot(f.a)->geometry, wanted);
        QCOMPARE(last, wanted);
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(f.a, false));
            QCOMPARE(f.comp.views().hot(f.a)->geometry, place);
        }
    }

    /// Each step of a resize is a layout of the window alone. A cancelled resize gives an X11 window its old size.
    void testCancelledResizeOfAnX11WindowTakesTheOldSize()
    {
        X11TabFixture f;
        QVERIFY(f.open(300, ViewSizeHints{}));
        XwaylandHooks hooks;
        hooks.onBeginTransactionConfigure = [](void*, ViewId, const RectI&, bool, std::uint64_t* serial) {
            *serial = 7;
            return true;
        };
        f.comp.setXwaylandHooks(hooks);
        const auto noHooks = qScopeGuard([&f] {
            f.comp.setXwaylandHooks(XwaylandHooks{});
        });
        const RectI before = f.comp.views().hot(f.a)->geometry;
        f.comp.injectPointerMotionAbsolute(1, 599, 200);
        QVERIFY(f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT));
        f.comp.injectPointerMotionAbsolute(2, 699, 200);
        QVERIFY(f.comp.layoutTransactions().entryFor(f.a) != nullptr);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(f.comp.views().hot(f.a)->geometry, before);
    }

    /// The client still draws an old size when a layout opens during a move. The cancel sends nothing after the
    /// configure of the layout, so the client answers with the size of the layout.
    void testCancelledMoveOfALateWindowTakesTheSizeOfTheLayout()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.latecancel", "Cancel", 400, 300));
        const ViewId view = f.onlyViewId();
        f.comp.setViewServerDecorations(view, false);
        QVERIFY(f.comp.setViewGeometry(view, RectI{200, 100, 600, 400}));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 400, 300, 0));
        f.comp.injectPointerMotionAbsolute(1, 300, 200);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.comp.injectPointerMotionAbsolute(2, 330, 220);
        const RectI place{500, 120, 800, 500};
        const LayoutTransactionTarget target{.view = view, .targetGeometry = place};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        f.client.pump(f.comp);
        QCOMPARE(window.lastConfigureWidth, place.width);
        QCOMPARE(window.lastConfigureHeight, place.height);
        QVERIFY(window.commitSize(f.client, f.comp, place.width, place.height, window.lastConfigureSerial));
        QVERIFY(!f.comp.layoutTransactions().hasActiveTransaction());
        QCOMPARE(f.comp.views().hot(view)->geometry, place);
    }

    /// The gap at the edge of the screen changes while a window of a zone is maximized. The window keeps its area, and
    /// it goes back to its zone of now.
    void testMaximizedWindowOfAZoneKeepsItsArea()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zonemax")));
        const ViewId view = f.openSnapped(RectI{8, 8, 588, 784});
        QVERIFY(view.isValid());
        QVERIFY(f.comp.setViewMaximized(view, true));
        QVERIFY(f.settle());
        const RectI area = f.comp.views().hot(view)->geometry;
        f.placement->runtime()->settings()->setOuterGap(24);
        auto* const tracker = f.placement->runtime()->windowTracker();
        Q_EMIT tracker->updatedWindowGeometriesReady(tracker->getUpdatedWindowGeometries());
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(view)->geometry, area);
        QVERIFY(f.comp.setViewMaximized(view, false));
        QVERIFY(f.settle());
        const QRect now = tracker->zoneGeometryRect(tracker->getZoneForWindow(f.placement->canonicalIdForView(view)),
                                                    QStringLiteral("OUT-1"));
        QCOMPARE(now.x(), 24);
        QCOMPARE(f.comp.viewFrameGeometry(view), (RectI{now.x(), now.y(), now.width(), now.height()}));
    }

    /// A layout completes during a move, and another one opens. The cancel takes the window to the place of the first
    /// one until the client answers the second.
    void testCancelledMoveWaitsAtTheLastPlace()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.lastplace", "Cancel", 400, 300));
        const ViewId view = f.onlyViewId();
        f.comp.setViewServerDecorations(view, false);
        QVERIFY(f.comp.setViewGeometry(view, RectI{200, 100, 400, 300}));
        f.comp.injectPointerMotionAbsolute(1, 300, 200);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.comp.injectPointerMotionAbsolute(2, 330, 220);
        const auto layOut = [&](const RectI& place) {
            const LayoutTransactionTarget target{.view = view, .targetGeometry = place, .placeFrame = place};
            const bool begun = f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0;
            f.client.pump(f.comp);
            return begun;
        };
        QVERIFY(layOut(RectI{600, 100, 500, 400}));
        QVERIFY(window.commitSize(f.client, f.comp, 500, 400, window.lastConfigureSerial));
        QVERIFY(!f.comp.layoutTransactions().hasActiveTransaction());
        QVERIFY(layOut(RectI{700, 150, 450, 350}));
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(f.comp.views().hot(view)->geometry, (RectI{600, 100, 500, 400}));
        f.client.pump(f.comp);
        QCOMPARE(window.lastConfigureWidth, 450);
        QVERIFY(window.commitSize(f.client, f.comp, 450, 350, window.lastConfigureSerial));
        QCOMPARE(f.comp.views().hot(view)->geometry, (RectI{700, 150, 450, 350}));
    }

    /// A maximized window still draws its old size when a layout takes it to another output during a move. The cancel
    /// sends nothing after the configure of the layout.
    void testCancelledMoveOfALateMaximizedWindow()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.latemax", "Cancel", 400, 300));
        const ViewId view = f.onlyViewId();
        f.comp.setViewServerDecorations(view, false);
        QVERIFY(f.comp.setViewGeometry(view, RectI{200, 100, 400, 300}));
        QVERIFY(f.comp.setViewMaximized(view, true));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 400, 300, 0));
        f.comp.injectPointerMotionAbsolute(1, 300, 60);
        QVERIFY(f.comp.beginInteractiveMove(view));
        const RectI place{1400, 100, 500, 400};
        const RectI area = f.comp.outputs().hot(f.comp.outputForFrame(place))->workArea();
        QVERIFY(area.height != f.usable.height);
        const LayoutTransactionTarget target{.view = view, .targetGeometry = area, .placeFrame = place};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        f.client.pump(f.comp);
        QCOMPARE(window.lastConfigureWidth, area.width);
        QCOMPARE(window.lastConfigureHeight, area.height);
        QVERIFY(window.commitSize(f.client, f.comp, area.width, area.height, window.lastConfigureSerial));
        QCOMPARE(f.comp.views().hot(view)->geometry, area);
        QVERIFY(f.comp.setViewMaximized(view, false));
        QCOMPARE(f.comp.views().hot(view)->geometry, place);
    }

    /// A window gets another zone during its move, and the user cancels before the client answers. The client gets the
    /// size of the zone one time.
    void testCancelledMoveSendsANewZoneOnce()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zoneonce")));
        const ViewId view = f.openSnapped(RectI{8, 8, 388, 784});
        QVERIFY(view.isValid());
        auto* const tracker = f.placement->runtime()->windowTracker();
        f.comp.injectPointerMotionAbsolute(1, 100, 20);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.comp.injectPointerMotionAbsolute(2, 130, 60);
        QVERIFY(f.settle());
        f.placement->runtime()->settings()->setOuterGap(24);
        QCoreApplication::processEvents();
        const QString id = f.placement->canonicalIdForView(view);
        const QString zone = tracker->getZoneForWindow(id);
        const QRect now = tracker->zoneGeometryRect(zone, QStringLiteral("OUT-1"));
        QCOMPARE(now.x(), 24);
        f.windows[0].configureLog.clear();
        Q_EMIT tracker->applyGeometryRequested(id, now.x(), now.y(), now.width(), now.height(), zone,
                                               QStringLiteral("OUT-1"), false, 0);
        QVERIFY(f.comp.layoutTransactions().entryFor(view) != nullptr);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        f.client.pump(f.comp);
        QCOMPARE(f.windows[0].configureLog.size(), std::size_t{1});
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(view), (RectI{now.x(), now.y(), now.width(), now.height()}));
    }

    /// The user drops a window on one that is smaller than its zone. The group keeps that size.
    void testDropAsATabKeepsTheSizeInAZone()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-dropsize")));
        const ViewId target = f.openSnapped(RectI{8, 8, 388, 784});
        QVERIFY(target.isValid());
        const RectI smaller{8, 8, 300, 600};
        QVERIFY(f.comp.setViewGeometry(target, f.comp.frameToContentGeometry(target, smaller)));
        QVERIFY(f.open(1, "app.dropsize", 300, 200));
        const ViewId dropped = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(dropped, true);
        QVERIFY(f.comp.setViewGeometry(dropped, RectI{700, 300, 300, 200}));
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(1, 720, 310);
        QVERIFY(f.comp.beginInteractiveMove(dropped));
        f.comp.injectPointerMotionAbsolute(2, 100, 20);
        QCOMPARE(f.comp.interactiveGrab().tabDropTarget, target);
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QVERIFY(f.settle());
        QVERIFY(f.comp.views().hot(dropped)->tabGroup.isValid());
        QCOMPARE(f.comp.viewFrameGeometry(f.comp.shownTabFor(target)), smaller);
    }

    /// The user makes a window narrower than its zone. A click on the title bar and a cancelled move keep that size.
    void testCancelledMoveKeepsTheSizeInAZone_data()
    {
        QTest::addColumn<bool>("moves");
        QTest::newRow("a click") << false;
        QTest::newRow("a cancelled move") << true;
    }
    void testCancelledMoveKeepsTheSizeInAZone()
    {
        QFETCH(bool, moves);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zoneclick")));
        const ViewId view = f.openSnapped(RectI{8, 8, 388, 784});
        QVERIFY(view.isValid());
        const RectI smaller{8, 8, 300, 784};
        QVERIFY(f.comp.setViewGeometry(view, f.comp.frameToContentGeometry(view, smaller)));
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(1, 100, 20);
        QVERIFY(f.comp.beginInteractiveMove(view));
        if (moves) {
            f.comp.injectPointerMotionAbsolute(2, 130, 60);
        }
        QVERIFY(f.settle());
        f.comp.endInteractiveGrab(/*cancelled=*/moves);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(view), smaller);
    }

    /// The gap at the edge of the screen changes while the user moves a window of a zone. A cancelled move gives it its
    /// zone of now.
    void testCancelledMoveOfAZoneTakesTheZoneOfNow_data()
    {
        QTest::addColumn<bool>("holdsAgain");
        QTest::newRow("one move") << false;
        QTest::newRow("the user holds the window again at once") << true;
    }
    void testCancelledMoveOfAZoneTakesTheZoneOfNow()
    {
        QFETCH(bool, holdsAgain);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zonecancel")));
        const RectI frame{8, 8, 588, 784};
        const ViewId view = f.openSnapped(frame);
        QVERIFY(view.isValid());
        f.comp.injectPointerMotionAbsolute(1, 100, 20);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.comp.injectPointerMotionAbsolute(2, 110, 60);
        QVERIFY(f.settle());
        f.placement->runtime()->settings()->setOuterGap(24);
        QVERIFY(f.settle());
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        if (holdsAgain) {
            // The answer to the first move comes during the second one.
            QVERIFY(f.comp.beginInteractiveMove(view));
            QVERIFY(f.settle());
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        }
        QVERIFY(f.settle());
        auto* const tracker = f.placement->runtime()->windowTracker();
        const QString zone = tracker->getZoneForWindow(f.placement->canonicalIdForView(view));
        QVERIFY(!zone.isEmpty());
        const QRect now = tracker->zoneGeometryRect(zone, QStringLiteral("OUT-1"));
        QCOMPARE(now.x(), 24);
        QCOMPARE(f.comp.viewFrameGeometry(view), (RectI{now.x(), now.y(), now.width(), now.height()}));
    }

    /// A layout takes the window to the second output during a move, and that output goes away.
    void testCancelledMoveLeavesNoWindowOnALostOutput()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.lostcancel", "Cancel", 400, 300));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(view, RectI{100, 100, 400, 300}));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 400, 300, window.lastConfigureSerial));
        const LayoutTransactionTarget target{.view = view, .targetGeometry = RectI{1400, 100, 600, 400}};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        f.comp.injectPointerMotionAbsolute(1, 150, 110);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 600, 400, window.lastConfigureSerial));
        QVERIFY(!f.comp.layoutTransactions().hasActiveTransaction());
        f.comp.injectPointerMotionAbsolute(2, 170, 120);
        QCOMPARE(f.comp.views().hot(view)->output, f.firstOutput);
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(f.comp.views().hot(view)->output, f.firstOutput);
        const RectI frame = f.comp.views().hot(view)->geometry;
        QVERIFY(frame.x < f.firstArea.right() && frame.right() > f.firstArea.x);
    }

    /// The engine leaves a window out of the layout while the user holds it. A cancelled move and a click give it its
    /// tile of now.
    void testCancelledMoveOfATileTakesTheTileOfNow_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::addColumn<QString>("change");
        QTest::addColumn<int>("windows");
        QTest::addColumn<bool>("isClick");
        const QString closes = QStringLiteral("closes");
        const QString opens = QStringLiteral("opens");
        const QString gap = QStringLiteral("gap");
        QTest::newRow("tiling, a window closes") << false << closes << 2 << false;
        QTest::newRow("tiling, a window opens") << false << opens << 2 << false;
        QTest::newRow("tiling, the gap changes") << false << gap << 2 << false;
        QTest::newRow("scrolling, a window closes") << true << closes << 2 << false;
        QTest::newRow("scrolling, a window opens") << true << opens << 2 << false;
        QTest::newRow("scrolling, the gap changes") << true << gap << 2 << false;
        QTest::newRow("scrolling, the gap of one window changes") << true << gap << 1 << false;
        QTest::newRow("scrolling, the gap of one window changes, held again")
            << true << QStringLiteral("gap, held again") << 1 << false;
        QTest::newRow("scrolling, a larger minimum of one window") << true << QStringLiteral("minimum") << 1 << false;
        QTest::newRow("click, tiling, a window closes") << false << closes << 2 << true;
        QTest::newRow("click, scrolling, a window closes") << true << closes << 2 << true;
        QTest::newRow("click, scrolling, the gap changes") << true << gap << 2 << true;
        QTest::newRow("click, scrolling, the gap of one window changes") << true << gap << 1 << true;
    }
    void testCancelledMoveOfATileTakesTheTileOfNow()
    {
        QFETCH(bool, scrolling);
        QFETCH(QString, change);
        QFETCH(int, windows);
        QFETCH(bool, isClick);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tilecancel")));
        QVERIFY(scrolling ? f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Scroll)
                          : f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile,
                                                          "p6-test-split"));
        for (int i = 0; i < windows; ++i) {
            QVERIFY(f.open(static_cast<std::size_t>(i), "app.tilecancel", 300, 200));
        }
        const ViewId view = f.comp.stackingOrder().back();
        const RectI tile = f.comp.views().hot(view)->geometry;
        f.comp.injectPointerMotionAbsolute(1, tile.x + 50, tile.y + 20);
        QVERIFY(f.comp.beginInteractiveMove(view));
        if (!isClick) {
            f.comp.injectPointerMotionAbsolute(2, tile.x + 60, tile.y + 60);
        }
        QVERIFY(f.settle());
        if (change == QStringLiteral("opens")) {
            QVERIFY(f.open(static_cast<std::size_t>(windows), "app.tilecancel", 300, 200));
        } else if (change == QStringLiteral("closes")) {
            f.windows[0].destroy();
        } else if (change == QStringLiteral("minimum")) {
            xdg_toplevel_set_min_size(f.windows[0].toplevel, tile.width + 200, 0);
            wl_surface_commit(f.windows[0].surface);
        } else {
            f.placement->runtime()->settings()->setOuterGap(24);
        }
        QVERIFY(f.settle());
        f.comp.endInteractiveGrab(/*cancelled=*/!isClick);
        if (change == QStringLiteral("gap, held again")) {
            // The answer to the first move comes during the second one.
            QVERIFY(f.comp.beginInteractiveMove(view));
            QVERIFY(f.settle());
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        }
        QVERIFY(f.settle());
        QVERIFY(change == QStringLiteral("opens") || f.comp.views().hot(view)->geometry != tile);
        f.checkLayout(scrolling, view);
    }

    /// A client asks for a move of its window, and the window gets the focus with that. The strip scrolls to it.
    void testClickOnAColumnOutsideTheScreen()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-farclick")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Scroll));
        std::array<ViewId, 4> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.farclick", 300, 200));
            views[i] = f.comp.stackingOrder().back();
        }
        const auto isOnScreen = [&f](ViewId view) {
            const RectI g = f.comp.views().hot(view)->geometry;
            return g.x >= 0 && g.y >= 0 && g.right() <= 1200 && g.bottom() <= 800;
        };
        const auto outside = std::find_if_not(views.begin(), views.end(), isOnScreen);
        QVERIFY(outside != views.end());
        const ViewId far = *outside;
        f.comp.injectPointerMotionAbsolute(1, 300, 300);
        QVERIFY(f.comp.beginInteractiveMove(far));
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QVERIFY(f.settle());
        QVERIFY(isOnScreen(far));
        f.checkLayout(/*scrolling=*/true, far);
    }

    /// The client draws one more frame of its old size, and the user presses the border and moves nothing. The size
    /// that the compositor asked for stays.
    void testPressOnTheBorderKeepsTheRequest()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.press", "Press", 400, 300));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(view, RectI{200, 100, 600, 400}));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 400, 300, 0));
        f.comp.injectPointerMotionAbsolute(1, 590, 390);
        QVERIFY(f.comp.beginInteractiveResize(view, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT));
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        f.client.pump(f.comp);
        QCOMPARE(window.lastConfigureWidth, 600);
        QCOMPARE(window.lastConfigureHeight, 400);
    }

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
        clickView(client, comp, viewA);
        xdg_activation_token_v1_set_serial(tokenObj, client.lastButtonSerial, client.seat);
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

    void testActivationNeedsUserAction_data()
    {
        QTest::addColumn<QString>("proof");
        QTest::addColumn<int>("policy");
        QTest::addColumn<bool>("focused");
        const auto row = [](const char* name, const char* proof, FocusStealingPrevention policy, bool focused) {
            QTest::newRow(name) << QString::fromLatin1(proof) << static_cast<int>(policy) << focused;
        };
        // Qt's alert() asks for its token with no serial.
        row("no serial", "none", FocusStealingPrevention::Low, false);
        row("no serial, no prevention", "none", FocusStealingPrevention::None, true);
        row("serial that no event had", "invented", FocusStealingPrevention::Low, false);
        row("serial of another client", "foreign", FocusStealingPrevention::Low, false);
        row("keyboard focus of another client", "foreign focus", FocusStealingPrevention::Low, false);
        row("serial from before other input", "old", FocusStealingPrevention::Low, false);
        row("serial from before a click on another title bar", "title bar", FocusStealingPrevention::Low, false);
        row("serial from before a right click on another title bar", "title bar, right", FocusStealingPrevention::Low,
            false);
        row("click", "click", FocusStealingPrevention::Low, true);
        row("key", "key", FocusStealingPrevention::Low, true);
        // Firefox and Chromium give the serial of the keyboard focus, and Qt that of the pointer enter.
        row("keyboard focus", "keyboard", FocusStealingPrevention::Low, true);
        row("pointer enter", "pointer", FocusStealingPrevention::Low, true);
        row("click, medium", "click", FocusStealingPrevention::Medium, false);
        row("click, high", "click", FocusStealingPrevention::High, false);
    }

    /// A window that is not active gets the focus only when its client shows that the user acted. Without that it
    /// becomes urgent.
    void testActivationNeedsUserAction()
    {
        QFETCH(const QString, proof);
        QFETCH(const int, policy);
        QFETCH(const bool, focused);
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        comp.setClockOverrideNs(1'000'000'000ULL);
        FocusConfig focus = comp.input().focusConfig();
        focus.focusStealingPrevention = static_cast<FocusStealingPrevention>(policy);
        comp.setFocusConfig(focus);

        TestClient client;
        TestClient other;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QVERIFY(other.connect(comp.display().socketName(), comp));
        TestToplevel win;
        TestToplevel active;
        QVERIFY(win.create(client, comp, "app.alert", "Alert", 400, 300));
        QVERIFY(active.create(other, comp, "app.active", "Active", 400, 300));
        const ViewId alertView = comp.stackingOrder().at(0);
        const ViewId activeView = comp.stackingOrder().at(1);
        QVERIFY(comp.setViewGeometry(alertView, RectI{50, 100, 400, 300}));
        QVERIFY(comp.setViewGeometry(activeView, RectI{700, 100, 400, 300}));
        std::array<std::uint32_t, 2> otherKeySerials{};
        wl_keyboard* const otherKeyboard = listenToKeys(other, otherKeySerials);
        const auto otherKeyboardGuard = qScopeGuard([otherKeyboard] {
            wl_keyboard_destroy(otherKeyboard);
        });
        std::array<std::uint32_t, 2> keySerials{};
        wl_keyboard* const keyboard = listenToKeys(client, keySerials);
        const auto keyboardGuard = qScopeGuard([keyboard] {
            wl_keyboard_destroy(keyboard);
        });
        client.pump(comp);

        // The user acts in the other window first, then in this one. Another window is active when the request comes.
        clickView(other, comp, activeView);
        client.pump(comp);
        comp.focusView(activeView);
        comp.focusView(alertView);
        clickView(client, comp, alertView);
        comp.injectKey(2, 30 /* KEY_A */, true);
        comp.injectKey(2, 30 /* KEY_A */, false);
        client.pump(comp);
        comp.focusView(activeView);
        if (proof.startsWith(QLatin1String("title bar"))) {
            const std::uint32_t button = proof == QLatin1String("title bar") ? 272 /* BTN_LEFT */ : 273 /* BTN_RIGHT */;
            comp.setViewServerDecorations(activeView, true);
            const RectI frame = comp.viewFrameGeometry(activeView);
            QVERIFY(frame.y < comp.views().hot(activeView)->geometry.y);
            comp.injectPointerMotionAbsolute(3, frame.x + frame.width / 2.0,
                                             (frame.y + comp.views().hot(activeView)->geometry.y) / 2.0);
            comp.injectPointerButton(3, button, true);
            comp.injectPointerButton(3, button, false);
        }
        if (proof == QLatin1String("old") || proof == QLatin1String("foreign")) {
            // One click in the other window is enough.
            clickView(other, comp, activeView);
        }
        client.pump(comp);
        other.pump(comp);
        QVERIFY(client.lastButtonSerial != 0 && other.lastButtonSerial != 0);
        QVERIFY(client.pointerEnterSerial != 0 && keySerials[0] != 0 && keySerials[1] != 0);
        QCOMPARE(comp.activeView(), activeView);

        std::string token;
        xdg_activation_token_v1* const tokenObj = xdg_activation_v1_get_activation_token(client.activation);
        static const xdg_activation_token_v1_listener kListener = {
            .done =
                [](void* data, xdg_activation_token_v1*, const char* value) {
                    *static_cast<std::string*>(data) = value;
                },
        };
        xdg_activation_token_v1_add_listener(tokenObj, &kListener, &token);
        if (proof == QLatin1String("invented")) {
            xdg_activation_token_v1_set_serial(tokenObj, 0, client.seat);
        } else if (proof == QLatin1String("foreign")) {
            xdg_activation_token_v1_set_serial(tokenObj, other.lastButtonSerial, client.seat);
        } else if (proof == QLatin1String("foreign focus")) {
            QVERIFY(otherKeySerials[0] != 0);
            xdg_activation_token_v1_set_serial(tokenObj, otherKeySerials[0], client.seat);
        } else if (proof == QLatin1String("key")) {
            xdg_activation_token_v1_set_serial(tokenObj, keySerials[1], client.seat);
        } else if (proof == QLatin1String("keyboard")) {
            xdg_activation_token_v1_set_serial(tokenObj, keySerials[0], client.seat);
        } else if (proof == QLatin1String("pointer")) {
            xdg_activation_token_v1_set_serial(tokenObj, client.pointerEnterSerial, client.seat);
        } else if (proof != QLatin1String("none")) {
            xdg_activation_token_v1_set_serial(tokenObj, client.lastButtonSerial, client.seat);
        }
        xdg_activation_token_v1_set_surface(tokenObj, win.surface);
        xdg_activation_token_v1_commit(tokenObj);
        client.pump(comp);
        QVERIFY(!token.empty());
        xdg_activation_v1_activate(client.activation, token.c_str(), win.surface);
        client.pump(comp);

        QCOMPARE(comp.activeView(), focused ? alertView : activeView);
        QCOMPARE(comp.views().hot(alertView)->urgent, !focused);
        xdg_activation_token_v1_destroy(tokenObj);
    }

    void testNewWindowGetsTheFocusOnce_data()
    {
        QTest::addColumn<QString>("request");
        QTest::addColumn<int>("policy");
        QTest::addColumn<bool>("focused");
        const auto row = [](const char* name, const char* request, FocusStealingPrevention policy, bool focused) {
            QTest::newRow(name) << QString::fromLatin1(request) << static_cast<int>(policy) << focused;
        };
        row("first request", "first", FocusStealingPrevention::Low, true);
        row("request before the window maps", "before map", FocusStealingPrevention::Low, true);
        row("request before the window maps, extreme", "before map", FocusStealingPrevention::Extreme, false);
        row("high, from the active program, before the map", "active before map", FocusStealingPrevention::High, true);
        row("high, from the active program, then its own", "active, own", FocusStealingPrevention::High, true);
        row("locked session", "locked", FocusStealingPrevention::Low, true);
        row("window shown again", "shown again", FocusStealingPrevention::Low, true);
        row("second request", "second", FocusStealingPrevention::Low, false);
        row("request after the window had the focus", "had focus", FocusStealingPrevention::Low, false);
        row("first request comes late", "late", FocusStealingPrevention::Low, false);
        row("medium, the user gives no input", "first", FocusStealingPrevention::Medium, true);
        row("medium, the user types", "typing", FocusStealingPrevention::Medium, false);
        row("medium, second request after a refused one", "refused", FocusStealingPrevention::Medium, false);
        row("high", "first", FocusStealingPrevention::High, false);
        row("extreme", "first", FocusStealingPrevention::Extreme, false);
    }

    /// Qt and Firefox ask for the focus with no serial when they show a window. A program that the user starts must not
    /// open behind the window that is active.
    void testNewWindowGetsTheFocusOnce()
    {
        QFETCH(const QString, request);
        QFETCH(const int, policy);
        QFETCH(const bool, focused);
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        std::uint64_t nowNs = 10'000'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        FocusConfig focus = comp.input().focusConfig();
        focus.focusStealingPrevention = static_cast<FocusStealingPrevention>(policy);
        comp.setFocusConfig(focus);

        TestClient other;
        TestClient client;
        QVERIFY(other.connect(comp.display().socketName(), comp));
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel active;
        QVERIFY(active.create(other, comp, "app.active", "Active", 400, 300));
        const ViewId activeView = comp.stackingOrder().at(0);
        TestToplevel win;
        QVERIFY(win.createUnmapped(client, comp, "app.new", "New"));
        const ViewId newView = comp.stackingOrder().at(1);

        clickView(other, comp, activeView);
        QVERIFY(other.lastButtonSerial != 0);
        nowNs += 2'000'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        const auto requestFocus = [&](bool fromActive = false) {
            TestClient& source = fromActive ? other : client;
            std::string token;
            xdg_activation_token_v1* const tokenObj = xdg_activation_v1_get_activation_token(source.activation);
            static const xdg_activation_token_v1_listener kListener = {
                .done =
                    [](void* data, xdg_activation_token_v1*, const char* value) {
                        *static_cast<std::string*>(data) = value;
                    },
            };
            xdg_activation_token_v1_add_listener(tokenObj, &kListener, &token);
            if (fromActive) {
                xdg_activation_token_v1_set_serial(tokenObj, other.lastButtonSerial, other.seat);
            }
            xdg_activation_token_v1_set_surface(tokenObj, fromActive ? active.surface : win.surface);
            xdg_activation_token_v1_commit(tokenObj);
            source.pump(comp);
            xdg_activation_v1_activate(client.activation, token.c_str(), win.surface);
            xdg_activation_token_v1_destroy(tokenObj);
            source.pump(comp);
            client.pump(comp);
        };
        if (request.startsWith(QLatin1String("active"))) {
            requestFocus(/*fromActive=*/true);
        }
        if (request == QLatin1String("before map") || request == QLatin1String("active, own")) {
            requestFocus();
        }
        if (request == QLatin1String("locked")) {
            comp.setSessionLocked(true);
        }
        QVERIFY(win.commitSize(client, comp, 400, 300, win.lastConfigureSerial));
        QVERIFY(comp.views().hot(newView)->mapped);
        if (request == QLatin1String("second")) {
            requestFocus();
            QCOMPARE(comp.activeView(), newView);
            comp.focusView(activeView);
        } else if (request == QLatin1String("had focus") || request == QLatin1String("shown again")) {
            comp.focusView(newView);
            comp.focusView(activeView);
        } else if (request == QLatin1String("late")) {
            nowNs += 60'000'000'000ULL;
            comp.setClockOverrideNs(nowNs);
        } else if (request == QLatin1String("typing") || request == QLatin1String("refused")) {
            comp.injectKey(1, 30 /* KEY_A */, true);
            comp.injectKey(1, 30 /* KEY_A */, false);
        }
        if (request == QLatin1String("refused")) {
            requestFocus();
            QVERIFY(comp.views().hot(newView)->urgent);
            nowNs += 2'000'000'000ULL;
            comp.setClockOverrideNs(nowNs);
        }
        if (request == QLatin1String("shown again")) {
            wl_surface_attach(win.surface, nullptr, 0, 0);
            wl_surface_commit(win.surface);
            client.pump(comp);
            QVERIFY(!comp.views().hot(newView)->mapped);
            wl_surface_commit(win.surface);
            client.pump(comp);
            QVERIFY(win.commitSize(client, comp, 400, 300, win.lastConfigureSerial));
            QVERIFY(comp.views().hot(newView)->mapped);
        }
        if (request != QLatin1String("before map") && !request.startsWith(QLatin1String("active"))) {
            QCOMPARE(comp.activeView(), activeView);
            requestFocus();
        }

        QCOMPARE(comp.activeView(), focused ? newView : activeView);
        QCOMPARE(comp.views().hot(newView)->urgent, !focused);
    }

    /// A request from before the first map counts for that map only.
    void testActivationBeforeMapCountsOnce()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel active;
        QVERIFY(f.openNormal(active));
        const ViewId activeView = f.onlyViewId();
        TestToplevel win;
        QVERIFY(win.createUnmapped(f.client, f.comp, "app.new", "New"));
        const ViewId newView = f.comp.stackingOrder().back();
        QVERIFY(newView != activeView);
        const SurfaceId surface = f.comp.views().hot(newView)->surface;
        f.comp.handleSurfaceActivationRequest(surface, SurfaceId{}, "app.new", /*byUserAction=*/false);
        QCOMPARE(f.comp.activeView(), activeView);
        QVERIFY(win.commitSize(f.client, f.comp, 400, 300, win.lastConfigureSerial));
        QCOMPARE(f.comp.activeView(), newView);

        f.comp.focusView(activeView);
        wl_surface_attach(win.surface, nullptr, 0, 0);
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        QVERIFY(win.commitSize(f.client, f.comp, 400, 300, win.lastConfigureSerial));
        QVERIFY(f.comp.views().hot(newView)->mapped);
        QCOMPARE(f.comp.activeView(), activeView);
        QVERIFY(!f.comp.views().hot(newView)->urgent);
    }

    /// A click on the tab of another client in the title bar is input for that client.
    void testClickOnATabMakesOtherSerialsOld()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId firstTab = f.onlyViewId();
        TestClient other;
        QVERIFY(other.connect(f.comp.display().socketName(), f.comp));
        TestToplevel otherWin;
        QVERIFY(otherWin.create(other, f.comp, "app.other", "Other", 400, 300));
        const ViewId secondTab = f.comp.stackingOrder().back();
        QVERIFY(secondTab != firstTab);
        for (const ViewId tab : {firstTab, secondTab}) {
            f.comp.setViewServerDecorations(tab, true);
            QVERIFY(f.comp.setViewGeometry(tab, StateFixture::kNormal));
        }
        const TabGroupId group = f.comp.createTabGroup(firstTab);
        QVERIFY(f.comp.addViewToTabGroup(group, secondTab));
        QVERIFY(f.comp.activateTabInGroup(group, firstTab));
        f.client.pump(f.comp);
        clickView(f.client, f.comp, firstTab);
        const std::uint32_t serial = f.client.lastButtonSerial;
        const SurfaceCold* const surface = f.comp.surfaces().cold(f.comp.views().hot(firstTab)->surface);
        wl_client* const client = wl_resource_get_client(surface->resource);
        QVERIFY(f.comp.seat().isRecentInputSerial(client, serial));
        RectI bar;
        std::vector<RectI> segments;
        QVERIFY(f.comp.computeTabIndicatorLayout(group, bar, segments));
        QCOMPARE(segments.size(), std::size_t{2});
        f.comp.injectPointerMotionAbsolute(2, segments[1].x + segments[1].width / 3.0,
                                           segments[1].y + segments[1].height / 2.0);
        f.comp.injectPointerButton(2, 272 /* BTN_LEFT */, true);
        f.comp.injectPointerButton(2, 272 /* BTN_LEFT */, false);
        QCOMPARE(f.comp.tabGroups().hot(group)->activeView, secondTab);
        QVERIFY(!f.comp.seat().isRecentInputSerial(client, serial));
    }

    /// Another window lies below the title bar. A right click on the title bar is not for it.
    void testRightClickOnTitleBarStaysOffTheWindowBelow()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel below;
        QVERIFY(f.openNormal(below));
        const ViewId belowView = f.onlyViewId();
        TestToplevel above;
        QVERIFY(above.create(f.client, f.comp, "app.above", "Above", 300, 200));
        const ViewId aboveView = f.comp.stackingOrder().back();
        QVERIFY(aboveView != belowView);
        f.comp.setViewServerDecorations(aboveView, true);
        QVERIFY(f.comp.setViewGeometry(aboveView, RectI{150, 200, 300, 200}));
        f.comp.focusView(aboveView);
        f.client.pump(f.comp);
        const RectI frame = f.comp.viewFrameGeometry(aboveView);
        QVERIFY(frame.y < 200);
        f.comp.injectPointerMotionAbsolute(1, 300, (frame.y + 200) / 2.0);
        f.client.lastButtonSerial = 0;
        f.comp.injectPointerButton(1, 273 /* BTN_RIGHT */, true);
        f.comp.injectPointerButton(1, 273 /* BTN_RIGHT */, false);
        f.client.pump(f.comp);
        QCOMPARE(f.client.lastButtonSerial, std::uint32_t{0});
        QCOMPARE(f.comp.activeView(), aboveView);
        // The button works again on the window itself.
        f.comp.injectPointerMotionAbsolute(2, 300, 300);
        f.comp.injectPointerButton(2, 273 /* BTN_RIGHT */, true);
        f.comp.injectPointerButton(2, 273 /* BTN_RIGHT */, false);
        f.client.pump(f.comp);
        QVERIFY(f.client.lastButtonSerial != 0);
    }

    /// Firefox gives the serial of its keyboard enter with each request. That one stays good as long as the window
    /// has the keyboard focus, after a lot of typing and after a click on a panel that takes no focus.
    void testKeyboardEnterSerialStaysGoodWithTheFocus()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel target;
        QVERIFY(f.openNormal(target));
        const ViewId targetView = f.onlyViewId();
        TestClient browser;
        QVERIFY(browser.connect(f.comp.display().socketName(), f.comp));
        TestToplevel win;
        QVERIFY(win.create(browser, f.comp, "app.browser", "Browser", 400, 300));
        const ViewId browserView = f.comp.stackingOrder().back();
        QVERIFY(browserView != targetView);
        QVERIFY(f.comp.setViewGeometry(browserView, RectI{700, 100, 400, 300}));
        std::array<std::uint32_t, 2> serials{};
        wl_keyboard* const keyboard = listenToKeys(browser, serials);
        const auto keyboardGuard = qScopeGuard([keyboard] {
            wl_keyboard_destroy(keyboard);
        });
        browser.pump(f.comp);
        f.comp.focusView(targetView);
        f.comp.focusView(browserView);
        browser.pump(f.comp);
        const std::uint32_t enterSerial = serials[0];
        QVERIFY(enterSerial != 0);
        // Another part of the client gets a keyboard of its own later. It sees the same enter.
        std::array<std::uint32_t, 2> laterSerials{};
        wl_keyboard* const later = listenToKeys(browser, laterSerials);
        const auto laterGuard = qScopeGuard([later] {
            wl_keyboard_destroy(later);
        });
        browser.pump(f.comp);
        QCOMPARE(laterSerials[0], enterSerial);

        const auto activates = [&] {
            std::string token;
            xdg_activation_token_v1* const request = xdg_activation_v1_get_activation_token(browser.activation);
            static const xdg_activation_token_v1_listener kListener = {
                .done =
                    [](void* data, xdg_activation_token_v1*, const char* value) {
                        *static_cast<std::string*>(data) = value;
                    },
            };
            xdg_activation_token_v1_add_listener(request, &kListener, &token);
            xdg_activation_token_v1_set_serial(request, enterSerial, browser.seat);
            xdg_activation_token_v1_set_surface(request, win.surface);
            xdg_activation_token_v1_commit(request);
            browser.pump(f.comp);
            // The browser gives the token to the other program, which activates its own window with it.
            xdg_activation_v1_activate(f.client.activation, token.c_str(), target.surface);
            f.client.pump(f.comp);
            xdg_activation_token_v1_destroy(request);
            return !token.empty() && f.comp.views().alive(browserView) && f.comp.activeView() == targetView;
        };
        for (int i = 0; i < 20; ++i) {
            f.comp.injectKey(2, 30 /* KEY_A */, true);
            f.comp.injectKey(2, 30 /* KEY_A */, false);
        }
        browser.pump(f.comp);
        QCOMPARE(serials[0], enterSerial);
        f.comp.injectPointerMotionAbsolute(3, 600, StateFixture::kPanelHeight / 2.0);
        f.comp.injectPointerButton(3, 272 /* BTN_LEFT */, true);
        f.comp.injectPointerButton(3, 272 /* BTN_LEFT */, false);
        QCOMPARE(f.comp.activeView(), browserView);
        QVERIFY(activates());

        // The browser lost the focus, and the user types in another window.
        TestToplevel third;
        QVERIFY(third.create(f.client, f.comp, "app.third", "Third", 400, 300));
        const ViewId thirdView = f.comp.stackingOrder().back();
        f.comp.focusView(thirdView);
        f.comp.injectKey(4, 30 /* KEY_A */, true);
        f.comp.injectKey(4, 30 /* KEY_A */, false);
        QVERIFY(!activates());
        QCOMPARE(f.comp.activeView(), thirdView);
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

    /// Each output waits for its own windows only, and a new layout replaces the targets of its own output.
    void testLayoutsOfTwoOutputsWaitOnTheirOwn()
    {
        ScopedTestEnv runtimeDir;
        QVERIFY(runtimeDir.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0},
                                      OutputSpec{.name = "OUT-2",
                                                 .width = 1200,
                                                 .height = 800,
                                                 .x = 1200,
                                                 .scale = 1.0,
                                                 .hasExplicitPosition = true}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        const std::uint64_t startNs = 10'000'000'000ULL;
        comp.setClockOverrideNs(startNs);
        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        std::array<TestToplevel, 3> windows;
        std::array<ViewId, 3> views;
        const std::array<RectI, 3> before{RectI{0, 0, 600, 800}, RectI{600, 0, 600, 800}, RectI{1200, 0, 600, 800}};
        for (std::size_t i = 0; i < windows.size(); ++i) {
            QVERIFY(windows[i].create(client, comp, "app.outputs", "Window", 600, 800));
            views[i] = comp.stackingOrder().back();
        }
        for (std::size_t i = 0; i < windows.size(); ++i) {
            QVERIFY(comp.setViewGeometry(views[i], before[i]));
        }
        client.pump(comp);
        const auto geometry = [&](std::size_t i) {
            return comp.views().hot(views[i])->geometry;
        };
        const auto lay = [&](std::initializer_list<std::pair<std::size_t, RectI>> places) {
            std::vector<LayoutTransactionTarget> targets;
            for (const auto& [i, rect] : places) {
                targets.push_back(LayoutTransactionTarget{views[i], rect});
            }
            const std::uint64_t id = comp.beginLayoutTransaction(targets);
            client.pump(comp);
            return id;
        };
        const LayoutTransactionManager& layouts = comp.layoutTransactions();

        // The layout of the second output leaves the first one waiting, and is done before it.
        const RectI wideA{0, 0, 800, 800};
        const RectI narrowB{800, 0, 400, 800};
        const RectI wideC{1200, 0, 900, 800};
        const std::uint64_t first = lay({{0, wideA}, {1, narrowB}});
        QVERIFY(windows[0].commitSize(client, comp, 800, 800, windows[0].lastConfigureSerial));
        comp.setClockOverrideNs(startNs + 150'000'000ULL);
        const std::uint64_t second = lay({{2, wideC}});
        QVERIFY(first != 0 && second != 0 && first != second);
        QVERIFY(layouts.isActive(first));
        QVERIFY(layouts.isActive(second));
        QCOMPARE(comp.views().hot(views[0])->pendingGeometry, wideA);
        QVERIFY(windows[2].commitSize(client, comp, 900, 800, windows[2].lastConfigureSerial));
        QVERIFY(!layouts.isActive(second));
        QVERIFY(layouts.isActive(first));
        QCOMPARE(geometry(2), wideC);
        QCOMPARE(geometry(0), before[0]);
        QVERIFY(windows[1].commitSize(client, comp, 400, 800, windows[1].lastConfigureSerial));
        QVERIFY(!layouts.hasActiveTransaction());
        QCOMPARE(geometry(0), wideA);
        QCOMPARE(geometry(1), narrowB);
        QCOMPARE(layouts.timedOutCount(), std::uint64_t{0});

        // Each layout has its own deadline.
        const std::uint64_t late = lay({{0, before[0]}, {1, before[1]}});
        comp.setClockOverrideNs(startNs + 300'000'000ULL);
        const std::uint64_t later = lay({{2, before[2]}});
        comp.setClockOverrideNs(startNs + 360'000'000ULL);
        comp.applyCommits();
        QVERIFY(!layouts.isActive(late));
        QVERIFY(layouts.isActive(later));
        QCOMPARE(layouts.timedOutCount(), std::uint64_t{1});
        QCOMPARE(geometry(0), before[0]);
        QCOMPARE(geometry(2), wideC);

        // A layout that takes a window to the other output replaces the targets there. The first output goes on.
        const std::uint64_t old = lay({{0, wideA}, {1, narrowB}});
        const RectI besideC{2100, 0, 300, 800};
        const std::uint64_t moves = lay({{1, besideC}, {2, RectI{1200, 0, 900, 700}}});
        QVERIFY(!layouts.isActive(later));
        QVERIFY(layouts.isActive(old));
        QVERIFY(layouts.isActive(moves));
        QCOMPARE(layouts.entryFor(views[1])->targetGeometry, besideC);
        QVERIFY(windows[0].commitSize(client, comp, 800, 800, windows[0].lastConfigureSerial));
        QVERIFY(!layouts.isActive(old));
        QCOMPARE(geometry(0), wideA);

        // A new layout of the output replaces the one that waits there.
        const std::uint64_t replaces = lay({{2, before[2]}});
        QVERIFY(!layouts.isActive(moves));
        QVERIFY(!layouts.entryFor(views[1]));
        QVERIFY(layouts.isActive(replaces));

        // A scrolled strip keeps columns outside its output: below all outputs, or for the most part on the next one.
        const OutputId out1 = comp.outputByName("OUT-1");
        const OutputId out2 = comp.outputByName("OUT-2");
        const auto strip = [&](std::size_t i, RectI rect, OutputId output) {
            const LayoutTransactionTarget target{.view = views[i], .targetGeometry = rect, .output = output};
            const std::uint64_t id = comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
            client.pump(comp);
            return id;
        };
        const std::uint64_t parked = strip(0, RectI{0, 5000, 500, 700}, out1);
        const std::uint64_t otherParked = strip(2, RectI{1200, 5000, 500, 700}, out2);
        QVERIFY(layouts.isActive(parked));
        QVERIFY(layouts.isActive(otherParked));
        const std::uint64_t straddles = strip(0, RectI{960, 0, 600, 700}, out1);
        QVERIFY(!layouts.isActive(parked));
        QVERIFY(layouts.isActive(otherParked));
        QVERIFY(layouts.hasTransactionOn(out1));
        const std::uint64_t beside = strip(2, RectI{1200, 0, 700, 600}, out2);
        QVERIFY(!layouts.isActive(otherParked));
        QVERIFY(layouts.isActive(straddles));
        // A new layout of the first output replaces the column that is on the second one for the most part.
        const std::uint64_t next = strip(1, RectI{0, 0, 420, 800}, out1);
        QVERIFY(!layouts.isActive(straddles));
        QVERIFY(layouts.isActive(beside));
        // Without an output from the caller, a target outside all of them belongs to the output of its view.
        const std::uint64_t unnamed = strip(2, RectI{1200, 5000, 640, 640}, OutputId{});
        QVERIFY(!layouts.isActive(beside));
        QVERIFY(layouts.isActive(next));
        QCOMPARE(layouts.entryFor(views[2])->output, out2);
        QVERIFY(layouts.isActive(unnamed));
    }

    /// A strip keeps columns outside its output, and a free window can reach over the edge of its own. Their layouts
    /// leave the ones of the other output waiting.
    void testLayoutOfAStripWaitsBesideTheOtherOutput()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-striplayouts")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Scroll, ""));
        QVERIFY(f.settle());
        std::array<ViewId, 3> columns;
        for (std::size_t i = 0; i < columns.size(); ++i) {
            QVERIFY(f.open(i, "app.striplayouts", 300, 200));
            columns[i] = f.comp.stackingOrder().back();
        }
        const OutputId out1 = f.comp.outputByName("OUT-1");
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(f.open(3, "app.striplayouts.free", 300, 200));
        const ViewId free = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewFloating(free, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToOutput(free, out2));
        QVERIFY(f.settle());
        // The second column begins near the right edge, so most of it is on the next output.
        f.comp.focusView(columns.front());
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(free)->output, out2);

        const LayoutTransactionManager& layouts = f.comp.layoutTransactions();
        auto* const strip = f.placement->runtime()->scrollingService();
        const LayoutTransactionTarget other{.view = free, .targetGeometry = RectI{1500, 100, 400, 300}};
        const std::uint64_t otherId =
            f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&other, 1), 60'000'000'000ULL);
        QVERIFY(layouts.isActive(otherId));
        const auto resizeColumn = [&](double width) {
            strip->setColumnWidthProportion(QStringLiteral("OUT-1"), width);
            QCoreApplication::processEvents();
            return layouts.activeTransactionId();
        };
        const std::uint64_t stripId = resizeColumn(0.9);
        QVERIFY(stripId != otherId);
        QVERIFY(layouts.isActive(otherId));
        bool beside = false;
        for (const ViewId column : columns) {
            if (const LayoutTransactionEntry* const entry = layouts.entryFor(column)) {
                QCOMPARE(entry->output, out1);
                beside = beside || f.comp.outputForFrame(entry->targetGeometry) == out2;
            }
        }
        QVERIFY(beside);
        const std::uint64_t nextId = resizeColumn(0.8);
        QVERIFY(!layouts.isActive(stripId));
        QVERIFY(layouts.isActive(nextId));
        QVERIFY(layouts.isActive(otherId));
        QVERIFY(f.settle());

        // The user makes the free window larger, until most of it is on the output of the strip.
        const RectI place = f.comp.views().hot(free)->geometry;
        f.comp.focusView(columns.back());
        QVERIFY(f.settle());
        const std::uint64_t waiting = resizeColumn(0.7);
        QVERIFY(layouts.isActive(waiting));
        const double y = place.y + place.height / 2.0;
        f.comp.injectPointerMotionAbsolute(100, place.x + 1.0, y);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(free, XDG_TOPLEVEL_RESIZE_EDGE_LEFT, BTN_LEFT));
        QVERIFY(!f.comp.interactiveGrab().handledByPlacement);
        f.comp.injectPointerMotionAbsolute(110, 301.0, y);
        QVERIFY(layouts.isActive(waiting));
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        const RectI wide = f.comp.views().hot(free)->geometry;
        QCOMPARE(wide.width, place.width + place.x - 300);
        QCOMPARE(f.comp.outputForFrame(wide), out1);
        QVERIFY(layouts.isActive(waiting));
        QVERIFY(!layouts.entryFor(free));
        QVERIFY(f.settle());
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

        // The status over IPC has the state of the scrolling screens.
        PhosphorIpc::IpcRouter statusRouter;
        QVERIFY(placement.ipcHost()->registerOn(statusRouter));
        const QVariantMap ipcStatus = statusRouter.invoke(QStringLiteral("placement"), QStringLiteral("status"), {})
                                          .toJsonObject()
                                          .toVariantMap();
        QVERIFY(ipcStatus.value(QStringLiteral("running")).toBool());
        QVERIFY(ipcStatus.value(QStringLiteral("scrollingEnabled")).toBool());
        QVERIFY(ipcStatus.value(QStringLiteral("scrollingScreens")).toStringList().contains(QStringLiteral("OUT-1")));
        /// The state that the answer gives, or nothing for an error.
        const auto toggleFloating = [&](ViewId view) -> std::optional<bool> {
            const QJsonValue floating = statusRouter
                                            .invoke(QStringLiteral("placement"), QStringLiteral("toggleFloating"),
                                                    {QString::fromStdString(comp.views().cold(view)->stableId)})
                                            .toJsonObject()
                                            .value(QStringLiteral("floating"));
            return floating.isBool() ? std::optional(floating.toBool()) : std::nullopt;
        };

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
        QCOMPARE(toggleFloating(viewB), true);
        QVERIFY(settleClients());
        QVERIFY(comp.views().hot(viewB)->floating);
        QVERIFY(scrollEngine->isWindowFloatingInScroll(canonB));
        QVERIFY(comp.setViewFullscreen(viewB, false));
        QVERIFY(settleClients());
        QVERIFY(comp.views().hot(viewB)->floating);
        QVERIFY(scrollEngine->isWindowFloatingInScroll(canonB));
        QCOMPARE(parseStrip().value(QLatin1String("columns")).toArray().size(), 2);

        // 9. Unfloat restores slot. Closing windows cleans strip and tilingService cache.
        QCOMPARE(toggleFloating(viewB), false);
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
        QVERIFY(placement.ipcHost()->registerOn(router));
        QVERIFY(router.registerTarget(QStringLiteral("windows"), &windowsTarget));
        QVERIFY(router.registerTarget(QStringLiteral("workspaces"), &workspacesTarget));
        auto unregisterTargets = qScopeGuard([&router, &placement]() {
            placement.ipcHost()->unregister();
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
        const QVariantMap status =
            router.invoke(QStringLiteral("placement"), QStringLiteral("status"), {}).toJsonObject().toVariantMap();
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

    void testMaximizedGoesBackAfterFullscreenOnAnotherOutput_data()
    {
        QTest::addColumn<bool>("perOutput");
        QTest::addColumn<bool>("maximizedFromStart");
        QTest::newRow("one row of workspaces") << false << false;
        QTest::newRow("a row for each output") << true << false;
        QTest::newRow("no geometry of its own") << true << true;
    }

    /// The client of a maximized window makes it fullscreen on the second output. Leaving fullscreen goes back to
    /// the first output, unless the user moved the window since.
    void testMaximizedGoesBackAfterFullscreenOnAnotherOutput()
    {
        QFETCH(const bool, perOutput);
        QFETCH(const bool, maximizedFromStart);
        StateFixture f;
        QVERIFY(f.init());
        if (perOutput) {
            f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
            f.client.pump(f.comp);
        }
        TestToplevel win;
        if (maximizedFromStart) {
            QVERIFY(f.openWithState(win, [](xdg_toplevel* tl) {
                xdg_toplevel_set_maximized(tl);
            }));
        } else {
            QVERIFY(f.openNormal(win));
            xdg_toplevel_set_maximized(win.toplevel);
            f.client.pump(f.comp);
            QVERIFY(f.commitAtConfigure(win));
        }
        const RectI maximized = f.onlyView()->geometry;
        const auto fullscreenOnSecond = [&f, &win] {
            xdg_toplevel_set_fullscreen(win.toplevel, f.secondWlOutput);
            f.client.pump(f.comp);
            return f.commitAtConfigure(win) && f.onOutputAt(1280) && f.comp.isViewFullscreen(f.onlyViewId());
        };
        const auto leave = [&f, &win] {
            xdg_toplevel_unset_fullscreen(win.toplevel);
            f.client.pump(f.comp);
            return f.commitAtConfigure(win) && win.lastConfigureMaximized && !win.lastConfigureFullscreen;
        };

        QVERIFY(fullscreenOnSecond());
        QVERIFY(leave());
        QVERIFY(f.onOutputAt(0));
        QCOMPARE(f.onlyView()->geometry, maximized);
        QVERIFY(!perOutput || f.onOwnOutputWorkspace());

        // Fullscreen on its own output first, and then on the second one.
        xdg_toplevel_set_fullscreen(win.toplevel, nullptr);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(fullscreenOnSecond());
        QVERIFY(leave());
        QVERIFY(f.onOutputAt(0));
        QCOMPARE(f.onlyView()->geometry, maximized);

        // An unmap ends both states, and the window opens again on the first output.
        QVERIFY(fullscreenOnSecond());
        QVERIFY(f.unmapAndCommitAgain(win));
        QVERIFY(f.onOutputAt(0));
        xdg_toplevel_set_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        QCOMPARE(f.onlyView()->geometry, maximized);

        // The user moves the fullscreen window away and back, so the second output is its own.
        QVERIFY(fullscreenOnSecond());
        QVERIFY(f.comp.moveViewToOutput(f.onlyViewId(), f.firstOutput));
        QVERIFY(f.comp.moveViewToOutput(f.onlyViewId(), f.secondOutputId));
        f.client.pump(f.comp);
        QVERIFY(leave());
        QVERIFY(f.onOutputAt(1280));
        const auto startAgain = [&] {
            const bool moved = f.comp.moveViewToOutput(f.onlyViewId(), f.firstOutput);
            f.client.pump(f.comp);
            return moved && f.commitAtConfigure(win) && f.onlyView()->geometry == maximized && fullscreenOnSecond();
        };
        const auto layOut = [&f](const RectI& rect) {
            const LayoutTransactionTarget target{.view = f.onlyViewId(), .targetGeometry = rect, .placeFrame = rect};
            (void)f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
            f.client.pump(f.comp);
        };

        if (perOutput) {
            // The user moves it to another workspace of the second output.
            const WorkspaceId other = f.comp.createWorkspace("other", f.secondOutputId);
            for (const bool pins : {false, true}) {
                QVERIFY(startAgain());
                QVERIFY(pins ? f.comp.setViewWorkspaces(f.onlyViewId(), std::span<const WorkspaceId>(&other, 1))
                             : f.comp.moveViewToWorkspace(f.onlyViewId(), other));
                QVERIFY(leave());
                QVERIFY(f.onOutputAt(1280));
                QCOMPARE(f.onlyView()->workspace, other);
                // The place without the state is on that output too.
                xdg_toplevel_unset_maximized(win.toplevel);
                f.client.pump(f.comp);
                if (!maximizedFromStart) {
                    QVERIFY(f.commitAtConfigure(win));
                }
                QVERIFY(f.onOutputAt(1280));
                QCOMPARE(f.onlyView()->workspace, other);
                xdg_toplevel_set_maximized(win.toplevel);
                f.client.pump(f.comp);
                QVERIFY(f.commitAtConfigure(win));
            }
            // A list with no workspace in it changes nothing.
            QVERIFY(startAgain());
            QVERIFY(!f.comp.setViewWorkspaces(f.onlyViewId(), {}));
        } else {
            // All outputs show the same row, so another workspace does not choose an output.
            QVERIFY(startAgain());
            QVERIFY(f.comp.moveViewToWorkspace(f.onlyViewId(), f.comp.createWorkspace("other")));
        }
        QVERIFY(leave());
        QVERIFY(f.onOutputAt(0));
        QCOMPARE(f.onlyView()->geometry, maximized);

        // A layout moves it away and back.
        QVERIFY(startAgain());
        layOut(RectI{0, 40, 600, 500});
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.onOutputAt(0));
        layOut(RectI{1300, 40, 600, 500});
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.onOutputAt(1280));
        QVERIFY(leave());
        QVERIFY(f.onOutputAt(1280));

        // A layout gives it a place on the second output. That place follows it home.
        QVERIFY(startAgain());
        layOut(RectI{1300, 40, 600, 500});
        QVERIFY(leave());
        QVERIFY(f.onOutputAt(0));
        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.onOutputAt(0));
        QVERIFY(f.frameInsideOwnOutput());

        // The window opens again with both states, with fullscreen on the second output.
        const RectI own = f.onlyView()->geometry;
        QVERIFY(f.unmapAndCommitAgain(win, [&f](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
            xdg_toplevel_set_fullscreen(tl, f.secondWlOutput);
        }));
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.onOutputAt(1280));
        QVERIFY(leave());
        QCOMPARE(f.onlyView()->geometry, maximized);
        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QCOMPARE(f.onlyView()->geometry, own);
    }

    /// The windows of an output that goes away, and the places that their states go back to, move to the output that
    /// is left.
    void testOutputRemovalBringsWindows()
    {
        enum class State {
            Normal,
            Maximized,
            Fullscreen,
            FullscreenOverMaximized
        };
        for (const State state : {State::Normal, State::Maximized, State::Fullscreen, State::FullscreenOverMaximized}) {
            StateFixture f;
            QVERIFY(f.init());
            TestToplevel win;
            QVERIFY(win.create(f.client, f.comp, "app.removal", "Removal", 400, 300));
            const ViewId vid = f.onlyViewId();
            QVERIFY(f.comp.setViewGeometry(vid, RectI{2100, 400, 400, 300}));
            f.client.pump(f.comp);
            if (state == State::Maximized || state == State::FullscreenOverMaximized) {
                QVERIFY(f.comp.setViewMaximized(vid, true));
            }
            if (state == State::Fullscreen || state == State::FullscreenOverMaximized) {
                QVERIFY(f.comp.setViewFullscreen(vid, true));
            }
            f.client.pump(f.comp);
            QVERIFY(f.onOutputAt(1280));

            QVERIFY(f.comp.removeOutput(f.secondOutputId));
            f.client.pump(f.comp);
            QVERIFY(f.onOutputAt(0));
            if (state == State::Fullscreen || state == State::FullscreenOverMaximized) {
                QCOMPARE(f.onlyView()->geometry, f.firstArea);
                QCOMPARE(win.lastConfigureHeight, f.firstArea.height);
                QVERIFY(f.comp.setViewFullscreen(vid, false));
            }
            if (state == State::Maximized || state == State::FullscreenOverMaximized) {
                QCOMPARE(f.comp.viewFrameGeometry(vid), f.usable);
                QVERIFY(f.comp.setViewMaximized(vid, false));
            }
            // The same place in the output, moved up as far as its lower edge needs.
            QCOMPARE(f.onlyView()->geometry, (RectI{820, 350, 400, 300}));
            QVERIFY(f.frameInsideOwnOutput());

            // The output comes back, and the window with it. The state of the window can change in between.
            const bool stateAgain = state == State::Maximized;
            if (stateAgain) {
                QVERIFY(f.comp.setViewMaximized(vid, true));
            }
            const OutputId back = f.comp.addOutput(StateFixture::secondSpec());
            f.client.pump(f.comp);
            QCOMPARE(f.onlyView()->output, back);
            if (stateAgain) {
                QCOMPARE(f.comp.viewFrameGeometry(vid), f.comp.outputs().hot(back)->workArea());
                QVERIFY(f.comp.setViewMaximized(vid, false));
            }
            QCOMPARE(f.onlyView()->geometry, (RectI{2100, 400, 400, 300}));

            // A window that the user moved in between stays.
            QVERIFY(f.comp.removeOutput(back));
            QVERIFY(f.comp.moveViewToOutput(vid, f.firstOutput));
            QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
            QCOMPARE(f.onlyView()->output, f.firstOutput);
        }
    }

    void testRemovalWithAFullscreenGuest_data()
    {
        QTest::addColumn<bool>("perOutput");
        QTest::addColumn<bool>("homeGoes");
        QTest::addColumn<bool>("leaveFirst");
        QTest::newRow("the other output goes") << false << false << false;
        QTest::newRow("the home goes") << false << true << false;
        QTest::newRow("the home goes, and fullscreen ends before it is back") << false << true << true;
        QTest::newRow("the other output goes, a row for each") << true << false << false;
        QTest::newRow("the home goes, a row for each") << true << true << false;
        QTest::newRow("the home goes, and fullscreen ends before it is back, a row for each") << true << true << true;
    }

    /// A maximized window of the first output is fullscreen on the second one when one of the two goes away.
    void testRemovalWithAFullscreenGuest()
    {
        QFETCH(const bool, perOutput);
        QFETCH(const bool, homeGoes);
        QFETCH(const bool, leaveFirst);
        StateFixture f;
        QVERIFY(f.init());
        if (perOutput) {
            f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
            f.client.pump(f.comp);
        }
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId vid = f.onlyViewId();
        const RectI own = f.onlyView()->geometry;
        OutputSpec homeSpec{.name = f.comp.outputs().cold(f.firstOutput)->name,
                            .width = f.firstArea.width,
                            .height = f.firstArea.height,
                            .x = f.firstArea.x,
                            .y = f.firstArea.y,
                            .scale = 1.0,
                            .hasExplicitPosition = true};
        QVERIFY(f.comp.setViewMaximized(vid, true));
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        xdg_toplevel_set_fullscreen(win.toplevel, f.secondWlOutput);
        f.client.pump(f.comp);
        QVERIFY(f.commitAtConfigure(win));
        QVERIFY(f.onOutputAt(1280));

        QVERIFY(f.comp.removeOutput(homeGoes ? f.firstOutput : f.secondOutputId));
        f.client.pump(f.comp);
        // It stays fullscreen, on the output that is left.
        QVERIFY(f.onOutputAt(homeGoes ? 1280 : 0));
        QVERIFY(f.comp.isViewFullscreen(vid));
        QCOMPARE(f.onlyView()->geometry, f.comp.outputs().hot(f.onlyView()->output)->logicalGeometry);
        const auto leaveStates = [&] {
            (void)f.comp.setViewFullscreen(vid, false);
            (void)f.comp.setViewMaximized(vid, false);
            return !f.comp.isViewFullscreen(vid) && !f.comp.isViewMaximized(vid);
        };
        if (leaveFirst) {
            QVERIFY(leaveStates());
            QVERIFY(f.onOutputAt(homeGoes ? 1280 : 0));
            QVERIFY(f.frameInsideOwnOutput());
        }
        QVERIFY(f.comp.addOutput(homeGoes ? homeSpec : StateFixture::secondSpec()).isValid());
        f.client.pump(f.comp);
        if (!leaveFirst) {
            // Only leaving fullscreen goes home.
            QVERIFY(f.comp.isViewFullscreen(vid));
            QVERIFY(f.onOutputAt(homeGoes ? 1280 : 0));
            QVERIFY(leaveStates());
        }
        // With a row for each output, the window stays with its workspace.
        QVERIFY(f.onOutputAt(perOutput && homeGoes ? 1280 : 0));
        QVERIFY(f.frameInsideOwnOutput());
        if (!perOutput) {
            QCOMPARE(f.onlyView()->geometry, own);
        }
    }

    void testFullscreenGuestKeepsItsHome_data()
    {
        QTest::addColumn<QString>("sequence");
        for (const char* const name :
             {"third output", "third output, from the second", "third output, and back", "home is off",
              "home is off, with a third output", "covered output", "names its own output",
              "both go, the second comes first", "place on the second output"}) {
            QTest::newRow(name) << QString::fromLatin1(name);
        }
    }

    /// The output of a maximized window is the one that it had before its client made it fullscreen somewhere else.
    /// It goes back there after each of these output changes.
    void testFullscreenGuestKeepsItsHome()
    {
        QFETCH(const QString, sequence);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId vid = f.onlyViewId();
        const RectI own = f.onlyView()->geometry;
        const RectI ownFrame = f.comp.viewFrameGeometry(vid);
        QVERIFY(f.comp.setViewMaximized(vid, true));
        const OutputSpec homeSpec{.name = "OUT-1", .width = 1280, .height = 650, .hasExplicitPosition = true};
        OutputSpec thirdSpec{.name = "OUT-3", .width = 1280, .height = 720, .x = 2560, .hasExplicitPosition = true};
        const auto fullscreenOn = [&](OutputId output) {
            return f.comp.setViewFullscreen(vid, true, /*forceConfigure=*/false, output)
                && f.onlyView()->output == output
                && f.onlyView()->geometry == f.comp.outputs().hot(output)->logicalGeometry;
        };
        OutputId home = f.firstOutput;
        if (sequence.startsWith(QLatin1String("third output"))) {
            const OutputId third = f.comp.addOutput(thirdSpec);
            if (sequence == QLatin1String("third output, from the second")) {
                QVERIFY(fullscreenOn(f.secondOutputId));
            }
            QVERIFY(f.comp.removeOutput(home));
            const OutputId other = f.onlyView()->output == third ? f.secondOutputId : third;
            const OutputId refuge = f.onlyView()->output;
            QVERIFY(fullscreenOn(other));
            const bool back = sequence == QLatin1String("third output, and back");
            if (back) {
                QVERIFY(fullscreenOn(refuge));
            }
            home = f.comp.addOutput(homeSpec);
            QCOMPARE(f.onlyView()->output, back ? home : other);
        } else if (sequence == QLatin1String("home is off")) {
            QVERIFY(fullscreenOn(f.secondOutputId));
            QVERIFY(f.comp.setOutputEnabled(home, false));
            QVERIFY(f.comp.removeOutput(f.secondOutputId));
            QVERIFY(f.comp.setOutputEnabled(home, true));
            QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
            QCOMPARE(f.onlyView()->output, home);
        } else if (sequence == QLatin1String("home is off, with a third output")) {
            const OutputId third = f.comp.addOutput(thirdSpec);
            QVERIFY(fullscreenOn(f.secondOutputId));
            QVERIFY(f.comp.setOutputEnabled(home, false));
            QVERIFY(f.comp.removeOutput(f.secondOutputId));
            QCOMPARE(f.onlyView()->output, third);
            QVERIFY(f.comp.setOutputEnabled(home, true));
        } else if (sequence == QLatin1String("place on the second output")) {
            QVERIFY(fullscreenOn(f.secondOutputId));
            const RectI area = f.onlyView()->geometry;
            const LayoutTransactionTarget target{
                .view = vid,
                .targetGeometry = area,
                .placeFrame = RectI{ownFrame.x + area.x, ownFrame.y + area.y, ownFrame.width, ownFrame.height}};
            (void)f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
            f.client.pump(f.comp);
            QCOMPARE(f.onlyView()->preMaximizedGeometry.x, own.x + area.x);
            QVERIFY(f.comp.removeOutput(home));
            home = f.comp.addOutput(homeSpec);
        } else if (sequence == QLatin1String("covered output")) {
            thirdSpec.x = 1280;
            QVERIFY(f.comp.addOutput(thirdSpec).isValid());
            QVERIFY(fullscreenOn(f.secondOutputId));
            QVERIFY(f.comp.removeOutput(f.secondOutputId));
            QCOMPARE(f.onlyView()->output, home);
            QCOMPARE(f.onlyView()->geometry, f.firstArea);
        } else if (sequence == QLatin1String("names its own output")) {
            QVERIFY(fullscreenOn(f.secondOutputId));
            QVERIFY(fullscreenOn(home));
            QVERIFY(f.comp.removeOutput(home));
            QCOMPARE(f.onlyView()->output, f.secondOutputId);
            home = f.comp.addOutput(homeSpec);
            QCOMPARE(f.onlyView()->output, home);
            QVERIFY(fullscreenOn(f.secondOutputId));
        } else {
            QVERIFY(fullscreenOn(f.secondOutputId));
            QVERIFY(f.comp.removeOutput(home));
            QVERIFY(f.comp.removeOutput(f.secondOutputId));
            const OutputId second = f.comp.addOutput(StateFixture::secondSpec());
            home = f.comp.addOutput(homeSpec);
            QCOMPARE(f.onlyView()->output, second);
        }
        QVERIFY(f.comp.isViewFullscreen(vid));
        QVERIFY(f.comp.setViewFullscreen(vid, false));
        QCOMPARE(f.onlyView()->output, home);
        // An output that comes back has no panel, so its work area is larger than before.
        QCOMPARE(f.onlyView()->geometry, f.comp.outputs().hot(home)->workArea());
        QVERIFY(f.comp.setViewMaximized(vid, false));
        QCOMPARE(f.onlyView()->geometry, own);
    }

    /// The hotplug of the DRM backend adds the output at the right edge, and then applies the stored places.
    void testWindowReturnsToTheStoredPlaceOfItsOutput()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(win.create(f.client, f.comp, "app.removal", "Removal", 400, 300));
        const ViewId vid = f.onlyViewId();
        const RectI own{1400, 100, 400, 300};
        QVERIFY(f.comp.setViewGeometry(vid, own));
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        QVERIFY(f.onOutputAt(0));
        {
            const OutputChangeScope changes(f.comp);
            OutputSpec spec = StateFixture::secondSpec();
            spec.x = 5000;
            const OutputId back = f.comp.addOutput(spec);
            QVERIFY(f.comp.setOutputPosition(back, 1280, 0));
        }
        QVERIFY(f.onOutputAt(1280));
        QCOMPARE(f.onlyView()->geometry, own);
    }

    /// Only a move by the user ends the return of a window, not the click that focuses it.
    void testClickOnTitleBarKeepsTheReturn()
    {
        for (const bool drag : {false, true}) {
            StateFixture f;
            QVERIFY(f.init());
            TestToplevel win;
            QVERIFY(f.openNormal(win));
            const ViewId vid = f.onlyViewId();
            f.comp.setViewServerDecorations(vid, true);
            QVERIFY(f.comp.setViewGeometry(vid, RectI{1400, 100, 400, 300}));
            f.client.pump(f.comp);
            QVERIFY(f.comp.removeOutput(f.secondOutputId));
            const RectI frame = f.comp.viewFrameGeometry(vid);
            QVERIFY(frame.y < f.onlyView()->geometry.y);
            const double x = frame.x + frame.width / 2.0;
            const double y = (frame.y + f.onlyView()->geometry.y) / 2.0;
            f.comp.injectPointerMotionAbsolute(1, x, y);
            f.comp.injectPointerButton(1, 272 /* BTN_LEFT */, true);
            QCOMPARE(f.comp.interactiveGrab().kind, InteractiveGrabKind::Move);
            if (drag) {
                f.comp.injectPointerMotionAbsolute(2, x + 30, y + 30);
            }
            f.comp.injectPointerButton(3, 272 /* BTN_LEFT */, false);
            QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
            QVERIFY(f.onOutputAt(drag ? 0 : 1280));
        }
    }

    /// The output goes away during a drag that began on it. The window has a place on the output that is left.
    void testOutputRemovalEndsADragThatBeganThere()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId vid = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(vid, RectI{1400, 100, 400, 300}));
        f.client.pump(f.comp);
        f.comp.injectPointerMotionAbsolute(1, 1600, 200);
        QVERIFY(f.comp.beginInteractiveMove(vid, 272 /* BTN_LEFT */));
        f.comp.injectPointerMotionAbsolute(2, 600, 200);
        QVERIFY(f.onOutputAt(0));
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        QCOMPARE(f.comp.interactiveGrab().kind, InteractiveGrabKind::None);
        QVERIFY(f.onOutputAt(0));
        QVERIFY(f.frameInsideOwnOutput());
        QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
        QCOMPARE(f.onlyView()->geometry, (RectI{1400, 100, 400, 300}));
    }

    /// The user moves a tab group, and shows its other tab. The group stays.
    void testMovedTabGroupStays()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel first;
        TestToplevel second;
        QVERIFY(first.create(f.client, f.comp, "app.first", "First", 400, 300));
        const ViewId firstTab = f.comp.stackingOrder().back();
        QVERIFY(second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        const ViewId secondTab = f.comp.stackingOrder().back();
        QVERIFY(firstTab != secondTab);
        for (const ViewId tab : {firstTab, secondTab}) {
            QVERIFY(f.comp.setViewGeometry(tab, RectI{1400, 100, 400, 300}));
        }
        const TabGroupId group = f.comp.createTabGroup(firstTab);
        QVERIFY(f.comp.addViewToTabGroup(group, secondTab));
        QVERIFY(f.comp.activateTabInGroup(group, firstTab));
        f.client.pump(f.comp);
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        QVERIFY(f.comp.moveViewToOutput(firstTab, f.firstOutput));
        QVERIFY(f.comp.activateTabInGroup(group, secondTab));
        f.client.pump(f.comp);
        QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
        QCOMPARE(f.comp.views().hot(secondTab)->output, f.firstOutput);
    }

    void testHiddenTabGoesWhereItsGroupGoes_data()
    {
        QTest::addColumn<QString>("sequence");
        for (const char* const name :
             {"group moved away before", "group moved to a third output before", "group moved there before",
              "group moved on its output", "tab joins a group that stays", "tab joins a group that waits"}) {
            QTest::newRow(name) << QString::fromLatin1(name);
        }
    }

    /// A hidden tab does not move with its group. The second output goes away, the tab shows, and the output comes
    /// back.
    void testHiddenTabGoesWhereItsGroupGoes()
    {
        QFETCH(const QString, sequence);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel first;
        TestToplevel second;
        QVERIFY(first.create(f.client, f.comp, "app.first", "First", 400, 300));
        const ViewId firstTab = f.comp.stackingOrder().back();
        QVERIFY(second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        const ViewId secondTab = f.comp.stackingOrder().back();
        const RectI onFirst{100, 100, 400, 300};
        const RectI onSecond{1400, 100, 400, 300};
        const RectI elsewhere{1700, 300, 400, 300};
        const RectI onThird{3100, 100, 400, 300};
        const bool joins = sequence.startsWith(QLatin1String("tab joins"));
        const bool third = sequence == QLatin1String("group moved to a third output before");
        const bool stays = third || sequence == QLatin1String("group moved away before")
            || sequence == QLatin1String("tab joins a group that stays");
        const bool there = sequence == QLatin1String("group moved there before");
        const bool waits = sequence == QLatin1String("tab joins a group that waits");
        QVERIFY(f.comp.setViewGeometry(firstTab, there || (joins && stays) ? onFirst : onSecond));
        QVERIFY(f.comp.setViewGeometry(secondTab, there || waits ? onFirst : onSecond));
        const TabGroupId group = f.comp.createTabGroup(firstTab);
        if (!joins) {
            QVERIFY(f.comp.addViewToTabGroup(group, secondTab));
            QVERIFY(f.comp.activateTabInGroup(group, firstTab));
            f.client.pump(f.comp);
            QVERIFY(f.comp.setViewGeometry(firstTab, stays ? onFirst : there ? onSecond : elsewhere));
        }
        QCOMPARE(f.comp.views().hot(firstTab)->output, stays ? f.firstOutput : f.secondOutputId);
        OutputId ownOutput = f.firstOutput;
        if (third) {
            ownOutput = f.comp.addOutput(
                OutputSpec{.name = "OUT-3", .width = 1280, .height = 720, .x = 3000, .hasExplicitPosition = true});
            QVERIFY(f.comp.setViewGeometry(firstTab, onThird));
        }
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        if (!joins) {
            QCOMPARE(f.comp.views().hot(secondTab)->output, f.comp.views().hot(firstTab)->output);
        }
        if (joins) {
            QVERIFY(f.comp.addViewToTabGroup(group, secondTab));
        }
        QVERIFY(f.comp.activateTabInGroup(group, secondTab));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(secondTab)->output, ownOutput);
        const OutputId back = f.comp.addOutput(StateFixture::secondSpec());
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(secondTab)->output, stays ? ownOutput : back);
        const RectI place = third ? onThird : stays ? onFirst : there || waits ? onSecond : elsewhere;
        // A tab that joins shares the frame of the window, with the gap of the indicator in it.
        QCOMPARE(joins ? f.comp.viewFrameGeometry(secondTab) : f.comp.views().hot(secondTab)->geometry, place);
    }

    void testOnlyOutputsThatAreOffLeft_data()
    {
        QTest::addColumn<bool>("goesOn");
        QTest::addColumn<bool>("grabbed");
        QTest::newRow("another output comes") << false << false;
        QTest::newRow("another output comes during a move") << false << true;
        QTest::newRow("the output goes on") << true << false;
    }

    /// The panel of a laptop is off, and its monitor goes away. The next output that is on gets the windows.
    void testOnlyOutputsThatAreOffLeft()
    {
        QFETCH(const bool, goesOn);
        QFETCH(const bool, grabbed);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId vid = f.onlyViewId();
        const RectI own{1400, 100, 400, 300};
        QVERIFY(f.comp.setViewGeometry(vid, own));
        QVERIFY(f.comp.setOutputEnabled(f.firstOutput, false));
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        f.client.pump(f.comp);
        const OutputSpec thirdSpec{.name = "OUT-3",
                                   .width = 1280,
                                   .height = 720,
                                   .x = 3000,
                                   .hasExplicitPosition = true};
        {
            // The stored state of this output is "off", so it takes nothing.
            const OutputChangeScope changes(f.comp);
            OutputSpec offSpec = thirdSpec;
            offSpec.name = "OUT-4";
            offSpec.x = 5000;
            QVERIFY(f.comp.setOutputEnabled(f.comp.addOutput(offSpec), false));
        }
        if (grabbed) {
            QVERIFY(f.comp.beginInteractiveMove(vid));
        }
        OutputId next = f.firstOutput;
        if (goesOn) {
            QVERIFY(f.comp.setOutputEnabled(next, true));
        } else {
            next = f.comp.addOutput(thirdSpec);
        }
        if (grabbed) {
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        }
        f.client.pump(f.comp);
        QCOMPARE(f.onlyView()->output, next);
        QVERIFY(f.frameInsideOwnOutput());
        const OutputId back = f.comp.addOutput(StateFixture::secondSpec());
        QCOMPARE(f.onlyView()->output, back);
        QCOMPARE(f.onlyView()->geometry, own);
    }

    /// A group moved from the second output to a third one with only its shown tab. The second output goes away.
    void testHiddenTabGetsTheWorkspaceOfItsGroup()
    {
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        const OutputId third = f.comp.addOutput(
            OutputSpec{.name = "OUT-3", .width = 1280, .height = 720, .x = 3000, .hasExplicitPosition = true});
        TestToplevel first;
        TestToplevel second;
        QVERIFY(first.create(f.client, f.comp, "app.first", "First", 400, 300));
        const ViewId firstTab = f.comp.stackingOrder().back();
        QVERIFY(second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        const ViewId secondTab = f.comp.stackingOrder().back();
        for (const ViewId tab : {firstTab, secondTab}) {
            QVERIFY(f.comp.moveViewToOutput(tab, f.secondOutputId));
        }
        const TabGroupId group = f.comp.createTabGroup(firstTab);
        QVERIFY(f.comp.addViewToTabGroup(group, secondTab));
        QVERIFY(f.comp.activateTabInGroup(group, firstTab));
        f.client.pump(f.comp);
        QVERIFY(f.comp.moveViewToOutput(firstTab, third));
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        QVERIFY(f.comp.activateTabInGroup(group, secondTab));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(secondTab)->output, third);
        QCOMPARE(f.comp.views().hot(secondTab)->workspace, f.comp.views().hot(firstTab)->workspace);
        QVERIFY(f.comp.isViewVisibleOnActiveWorkspace(secondTab));
    }

    /// A toplevel without a buffer has no place to go back to. It still needs an output that is on.
    void testUnmappedViewLeavesTheOutputThatIsOff()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId vid = f.onlyViewId();
        QVERIFY(f.comp.moveViewToOutput(vid, f.secondOutputId));
        wl_surface_attach(win.surface, nullptr, 0, 0);
        wl_surface_commit(win.surface);
        f.client.pump(f.comp);
        const ViewHot* const vh = f.comp.views().hot(vid);
        QVERIFY(vh);
        QVERIFY(!vh->mapped);
        QCOMPARE(vh->output, f.secondOutputId);
        QVERIFY(f.comp.setOutputEnabled(f.firstOutput, false));
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        const OutputId third = f.comp.addOutput(
            OutputSpec{.name = "OUT-3", .width = 1280, .height = 720, .x = 3000, .hasExplicitPosition = true});
        QCOMPARE(f.comp.views().hot(vid)->output, third);
    }

    /// The user drags a tab out of its group with one motion, and releases it there. The tab stays, and the other one
    /// returns.
    void testTornOffTabStays()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel first;
        TestToplevel second;
        QVERIFY(first.create(f.client, f.comp, "app.first", "First", 400, 300));
        const ViewId firstTab = f.comp.stackingOrder().back();
        QVERIFY(second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        const ViewId secondTab = f.comp.stackingOrder().back();
        for (const ViewId tab : {firstTab, secondTab}) {
            QVERIFY(f.comp.setViewGeometry(tab, RectI{1400, 100, 400, 300}));
        }
        const TabGroupId group = f.comp.createTabGroup(firstTab);
        QVERIFY(f.comp.addViewToTabGroup(group, secondTab));
        f.client.pump(f.comp);
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        RectI bar;
        std::vector<RectI> segments;
        QVERIFY(f.comp.computeTabIndicatorLayout(group, bar, segments));
        QCOMPARE(segments.size(), std::size_t{2});
        const double x = segments[1].x + segments[1].width / 2.0;
        const double y = segments[1].y + segments[1].height / 2.0;
        f.comp.injectPointerMotionAbsolute(1, x, y);
        f.comp.injectPointerButton(2, 272 /* BTN_LEFT */, true);
        QCOMPARE(f.comp.interactiveGrab().kind, InteractiveGrabKind::TabTearOff);
        f.comp.injectPointerMotionAbsolute(3, x + 40.0, y + 40.0);
        QCOMPARE(f.comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        f.comp.injectPointerButton(4, 272 /* BTN_LEFT */, false);
        const OutputId back = f.comp.addOutput(StateFixture::secondSpec());
        QCOMPARE(f.comp.views().hot(secondTab)->output, f.firstOutput);
        QCOMPARE(f.comp.views().hot(firstTab)->output, back);
    }

    /// The user drags a tab out of its group while its client is late. The size that the compositor asked for stays.
    void testTornOffTabKeepsTheRequest()
    {
        StateFixture f;
        QVERIFY(f.init());
        std::array<TestToplevel, 2> windows;
        std::array<ViewId, 2> tabs;
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            QVERIFY(windows[i].create(f.client, f.comp, "app.latetab", "Tab", 400, 300));
            tabs[i] = f.comp.stackingOrder().back();
            QVERIFY(f.comp.setViewGeometry(tabs[i], RectI{200, 100, 400, 300}));
        }
        const TabGroupId group = f.comp.createTabGroup(tabs[0]);
        QVERIFY(f.comp.addViewToTabGroup(group, tabs[1]));
        QVERIFY(f.comp.activateTabInGroup(group, tabs[1]));
        f.client.pump(f.comp);
        QVERIFY(windows[1].commitSize(f.client, f.comp, 400, 300, windows[1].lastConfigureSerial));
        QVERIFY(f.comp.setViewGeometry(tabs[1], RectI{200, 100, 600, 400}));
        f.client.pump(f.comp);
        QVERIFY(windows[1].commitSize(f.client, f.comp, 400, 300, 0));
        RectI bar;
        std::vector<RectI> segments;
        QVERIFY(f.comp.computeTabIndicatorLayout(group, bar, segments));
        const double x = segments[1].x + segments[1].width / 2.0;
        const double y = segments[1].y + segments[1].height / 2.0;
        f.comp.injectPointerMotionAbsolute(1, x, y);
        f.comp.injectPointerButton(2, BTN_LEFT, true);
        QCOMPARE(f.comp.interactiveGrab().kind, InteractiveGrabKind::TabTearOff);
        f.comp.injectPointerMotionAbsolute(3, x + 40.0, y + 40.0);
        QCOMPARE(f.comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        f.comp.injectPointerButton(4, BTN_LEFT, false);
        f.client.pump(f.comp);
        // The window has the 18 px of the bars again.
        const RectI own = f.comp.ownGeometry(tabs[1]);
        QCOMPARE((RectI{0, 0, own.width, own.height}), (RectI{0, 0, 618, 400}));
        QCOMPARE(windows[1].lastConfigureWidth, 618);
        QCOMPARE(windows[1].lastConfigureHeight, 400);
    }

    /// A guest that something moved to a third output belongs there. It returns to that one, not to its first output.
    void testWindowReturnsToTheOutputItWasMovedTo()
    {
        StateFixture f;
        QVERIFY(f.init());
        const OutputSpec thirdSpec{.name = "OUT-3",
                                   .width = 1000,
                                   .height = 700,
                                   .x = 3000,
                                   .y = 0,
                                   .hasExplicitPosition = true};
        const OutputId third = f.comp.addOutput(thirdSpec);
        TestToplevel win;
        QVERIFY(win.create(f.client, f.comp, "app.removal", "Removal", 400, 300));
        const ViewId vid = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(vid, RectI{1400, 100, 400, 300}));
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        QVERIFY(f.onOutputAt(0));
        const RectI own{3100, 100, 400, 300};
        QVERIFY(f.comp.setViewGeometry(vid, own));
        QVERIFY(f.onOutputAt(3000));
        QVERIFY(f.comp.removeOutput(third));
        QVERIFY(f.onOutputAt(0));
        QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
        QVERIFY(f.onOutputAt(0));
        QVERIFY(f.comp.addOutput(thirdSpec).isValid());
        QVERIFY(f.onOutputAt(3000));
        QCOMPARE(f.onlyView()->geometry, own);
    }

    /// With a row for each output the windows stay with their workspace, also after a change to one row.
    void testRowForEachOutputKeepsTheWindows()
    {
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        TestToplevel win;
        QVERIFY(win.create(f.client, f.comp, "app.removal", "Removal", 400, 300));
        QVERIFY(f.comp.setViewGeometry(f.onlyViewId(), RectI{1400, 100, 400, 300}));
        QVERIFY(f.onOwnOutputWorkspace());
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        QVERIFY(f.onOutputAt(0));
        QVERIFY(f.onOwnOutputWorkspace());
        const OutputId back = f.comp.addOutput(StateFixture::secondSpec());
        QVERIFY(f.onOutputAt(0));
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::GlobalSync);
        QVERIFY(f.comp.removeOutput(back));
        QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
        QVERIFY(f.onOutputAt(0));

        // The other way: the return belongs to the one row, and ends with it.
        QVERIFY(f.comp.setViewGeometry(f.onlyViewId(), RectI{1400, 100, 400, 300}));
        QVERIFY(f.comp.removeOutput(f.comp.outputByName("OUT-2")));
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::GlobalSync);
        QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
        QVERIFY(f.onOutputAt(0));
    }

    /// All outputs go away with a row for each output. The window is on the output that has its workspace now.
    void testAllOutputsRemovedAndBackWithARowForEach()
    {
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        QVERIFY(f.onOutputAt(0));
        QVERIFY(f.comp.removeOutput(f.firstOutput));
        QVERIFY(f.onOutputAt(1280));
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        QVERIFY(f.comp.addOutput(OutputSpec{.name = "OUT-1", .width = 1280, .height = 650, .hasExplicitPosition = true})
                    .isValid());
        QVERIFY(f.onOutputAt(0));
        QVERIFY(f.frameInsideOwnOutput());
        QVERIFY(f.onOwnOutputWorkspace());
        QVERIFY(f.comp.isViewVisibleOnActiveWorkspace(f.onlyViewId()));
    }

    /// All outputs come back in one change, as when all monitors wake up. The window is where its output is.
    void testAllOutputsBackInOneChange()
    {
        for (const bool perOutput : {false, true}) {
            StateFixture f;
            QVERIFY(f.init());
            if (perOutput) {
                f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
            }
            TestToplevel win;
            QVERIFY(f.openNormal(win));
            QVERIFY(f.comp.removeOutput(f.firstOutput));
            QVERIFY(f.onOutputAt(1280));
            QVERIFY(f.comp.removeOutput(f.secondOutputId));
            {
                // With one row the names are new ones, so no output is the one that the window had.
                const OutputChangeScope changes(f.comp);
                OutputSpec first{.name = "OUT-1", .width = 1280, .height = 650, .hasExplicitPosition = true};
                OutputSpec second = StateFixture::secondSpec();
                if (!perOutput) {
                    first.name = "OUT-3";
                    second.name = "OUT-4";
                }
                QVERIFY(f.comp.addOutput(first).isValid());
                QVERIFY(f.comp.addOutput(second).isValid());
            }
            QVERIFY(f.onOutputAt(0));
            QVERIFY(f.frameInsideOwnOutput());
        }
    }

    /// The output comes back while the user holds the window. The window stays in the hand of the user, and it
    /// returns only when the user gives up the move.
    void testOutputReturnsDuringADrag()
    {
        for (const bool cancelled : {false, true}) {
            StateFixture f;
            QVERIFY(f.init());
            TestToplevel win;
            QVERIFY(f.openNormal(win));
            const ViewId vid = f.onlyViewId();
            const RectI own{1400, 100, 400, 300};
            QVERIFY(f.comp.setViewGeometry(vid, own));
            f.client.pump(f.comp);
            QVERIFY(f.comp.removeOutput(f.secondOutputId));
            f.comp.injectPointerMotionAbsolute(1, 300, 200);
            QVERIFY(f.comp.beginInteractiveMove(vid, 272 /* BTN_LEFT */));
            f.comp.injectPointerMotionAbsolute(2, 340, 240);
            const RectI held = f.onlyView()->geometry;
            QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
            QCOMPARE(f.onlyView()->geometry, held);
            f.comp.endInteractiveGrab(cancelled);
            QCOMPARE(f.onlyView()->geometry, cancelled ? own : held);
            QVERIFY(f.onOutputAt(cancelled ? 1280 : 0));
        }
    }

    /// The same with the window over a third output at that moment. The user gives up the move.
    void testOutputReturnsWhileTheWindowIsOverAThirdOne()
    {
        StateFixture f;
        QVERIFY(f.init());
        QVERIFY(f.comp
                    .addOutput(OutputSpec{.name = "OUT-3",
                                          .width = 1000,
                                          .height = 700,
                                          .x = 3000,
                                          .y = 0,
                                          .hasExplicitPosition = true})
                    .isValid());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const ViewId vid = f.onlyViewId();
        const RectI own{1400, 100, 400, 300};
        QVERIFY(f.comp.setViewGeometry(vid, own));
        f.client.pump(f.comp);
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        QVERIFY(f.onOutputAt(0));
        f.comp.injectPointerMotionAbsolute(1, 300, 200);
        QVERIFY(f.comp.beginInteractiveMove(vid, 272 /* BTN_LEFT */));
        f.comp.injectPointerMotionAbsolute(2, 3500, 300);
        QVERIFY(f.onOutputAt(3000));
        QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
        QVERIFY(f.onOutputAt(3000));
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(f.onlyView()->geometry, own);
        QVERIFY(f.onOutputAt(1280));
    }

    /// The output comes back with its stored state "off", and an output manager turns it on later.
    void testWindowReturnsWhenItsOutputIsEnabled()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        const RectI own{1400, 100, 400, 300};
        QVERIFY(f.comp.setViewGeometry(f.onlyViewId(), own));
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        OutputId back;
        {
            const OutputChangeScope changes(f.comp);
            back = f.comp.addOutput(StateFixture::secondSpec());
            QVERIFY(f.comp.setOutputEnabled(back, false));
        }
        QVERIFY(f.onOutputAt(0));
        QVERIFY(f.comp.setOutputEnabled(back, true));
        QCOMPARE(f.onlyView()->geometry, own);
    }

    /// Both outputs go away, as when all monitors sleep, and come back one after the other.
    void testAllOutputsRemovedAndBack()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        QVERIFY(f.comp.removeOutput(f.firstOutput));
        QVERIFY(f.onOutputAt(1280));
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
        QVERIFY(f.onOutputAt(1280));
        QVERIFY(f.frameInsideOwnOutput());
        QVERIFY(f.comp.addOutput(OutputSpec{.name = "OUT-1", .width = 1280, .height = 650, .hasExplicitPosition = true})
                    .isValid());
        QVERIFY(f.onOutputAt(0));
        QCOMPARE(f.onlyView()->geometry, StateFixture::kNormal);
    }

    /// A layout that already gives the window a place on the other output is not disturbed.
    void testOutputRemovalKeepsWaitingLayout()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(win.create(f.client, f.comp, "app.removal", "Removal", 400, 300));
        QVERIFY(f.comp.setViewGeometry(f.onlyViewId(), RectI{1400, 100, 400, 300}));
        f.client.pump(f.comp);
        const RectI tile{40, 60, 700, 500};
        const LayoutTransactionTarget target{f.onlyViewId(), tile};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        f.client.pump(f.comp);
        const int configures = win.configureCount;
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        f.client.pump(f.comp);
        QCOMPARE(win.configureCount, configures);
        QVERIFY(f.commitAtConfigure(win));
        QCOMPARE(f.onlyView()->geometry, tile);
    }

    /// The shutdown removes the outputs one after the other. The windows keep their places for the session store.
    void testShutdownMovesNoWindow()
    {
        int moves = 0;
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openNormal(win));
        PlacementObserver observer{};
        observer.userData = &moves;
        observer.onViewGeometryChanged = [](void* data, ViewId, const RectI&) {
            ++*static_cast<int*>(data);
        };
        f.comp.setPlacementObserver(observer);
        f.comp.shutdown();
        QCOMPARE(moves, 0);
    }

    void testOutputRemovalKeepsUnmappedWindowWithoutSize()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        QVERIFY(f.openUnmapped(win, [](xdg_toplevel*) { }));
        QVERIFY(f.comp.removeOutput(f.firstOutput));
        f.client.pump(f.comp);
        QVERIFY(f.onlyView()->geometry.isEmpty());
        QVERIFY(f.answerZeroWithOwnSize(win));
        QVERIFY(f.onOutputAt(1280));
    }

    /// The windows go to an output that shows them.
    void testOutputRemovalSkipsDisabledOutput()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs;
        for (const char* const name : {"OUT-1", "OUT-2", "OUT-3"}) {
            specs.push_back(OutputSpec{.name = name,
                                       .width = 1000,
                                       .height = 700,
                                       .x = static_cast<std::int32_t>(specs.size()) * 1000,
                                       .y = 0,
                                       .hasExplicitPosition = true});
        }
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "app.removal", "Removal", 400, 300));
        const ViewId vid = comp.stackingOrder().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{1100, 100, 400, 300}));
        QVERIFY(comp.setOutputEnabled(comp.outputByName("OUT-1"), false));
        QVERIFY(comp.removeOutput(comp.outputByName("OUT-2")));
        QCOMPARE(comp.views().hot(vid)->output, comp.outputByName("OUT-3"));
        QCOMPARE(comp.views().hot(vid)->geometry, (RectI{2100, 100, 400, 300}));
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

    void testMoveToOutputBeforeMapKeepsClientSize_data()
    {
        QTest::addColumn<bool>("byWorkspace");
        QTest::addColumn<bool>("afterConfigure");
        QTest::addColumn<bool>("ssd");
        QTest::addColumn<bool>("underCursor");
        for (const bool byWorkspace : {false, true}) {
            for (const bool afterConfigure : {false, true}) {
                for (const bool ssd : {false, true}) {
                    QTest::addRow("%s, %s, %s", byWorkspace ? "workspace" : "output",
                                  afterConfigure ? "after the configure" : "before the configure",
                                  ssd ? "server decorations" : "no decorations")
                        << byWorkspace << afterConfigure << ssd << false;
                }
            }
            QTest::addRow("%s, placement under the pointer", byWorkspace ? "workspace" : "output")
                << byWorkspace << false << true << true;
        }
    }

    /// A window that goes to another output before it has a size keeps the choice of its size. It opens inside the
    /// work area of that output.
    void testMoveToOutputBeforeMapKeepsClientSize()
    {
        QFETCH(const bool, byWorkspace);
        QFETCH(const bool, afterConfigure);
        QFETCH(const bool, ssd);
        QFETCH(const bool, underCursor);
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        if (underCursor) {
            // The pointer is on the first output.
            WindowBehaviorConfig behavior = f.comp.windowBehaviorConfig();
            behavior.floatingPlacement = FloatingPlacementPolicy::UnderCursor;
            f.comp.setWindowBehaviorConfig(behavior);
            f.comp.injectPointerMotionAbsolute(1, 300.0, 300.0);
        }
        f.client.pump(f.comp);
        const auto move = [&f, byWorkspace] {
            const ViewId vid = f.onlyViewId();
            return byWorkspace ? f.comp.moveViewToWorkspace(vid, f.comp.activeWorkspaceForOutput(f.secondOutputId))
                               : f.comp.moveViewToOutput(vid, f.secondOutputId);
        };
        TestToplevel win;
        bool moved = false;
        QVERIFY(f.openUnmapped(
            win,
            [&](xdg_toplevel*) {
                f.client.pump(f.comp);
                moved = afterConfigure || move();
            },
            ssd));
        if (afterConfigure) {
            // The client draws for the configure that it has, so it gets no other one.
            const int configures = win.configureCount;
            moved = move();
            f.client.pump(f.comp);
            QCOMPARE(win.configureCount, configures);
        }
        QVERIFY(moved);
        QVERIFY(f.onlyView()->geometry.isEmpty());
        QVERIFY(f.answerZeroWithOwnSize(win));
        QVERIFY(f.onOutputAt(1280));
        QVERIFY(f.onOwnOutputWorkspace());
    }

    /// The same with a state that the client asks for first: leaving it lets the client choose its size.
    void testMoveToOutputBeforeInitialStateKeepsClientSize()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel win;
        bool moved = false;
        QVERIFY(f.openWithState(win, [&f, &moved](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
            f.client.pump(f.comp);
            moved = f.comp.moveViewToOutput(f.onlyViewId(), f.secondOutputId);
        }));
        QVERIFY(moved);
        QVERIFY(win.lastConfigureMaximized);
        QVERIFY(f.onOutputAt(1280));
        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(f.answerZeroWithOwnSize(win));
        QVERIFY(f.onOutputAt(1280));
    }

    /// The user chooses the output, and the window ends its state before the first buffer. The pointer is on the other
    /// output, and the placement under the pointer does not take the window there.
    void testMoveInAStateBeforeMapKeepsTheOutput()
    {
        StateFixture f;
        QVERIFY(f.init());
        WindowBehaviorConfig behavior = f.comp.windowBehaviorConfig();
        behavior.floatingPlacement = FloatingPlacementPolicy::UnderCursor;
        f.comp.setWindowBehaviorConfig(behavior);
        f.comp.injectPointerMotionAbsolute(1, 300.0, 300.0);
        TestToplevel win;
        QVERIFY(f.openUnmapped(win, [](xdg_toplevel* tl) {
            xdg_toplevel_set_maximized(tl);
        }));
        QVERIFY(win.lastConfigureMaximized);
        QVERIFY(f.comp.moveViewToOutput(f.onlyViewId(), f.secondOutputId));
        xdg_toplevel_unset_maximized(win.toplevel);
        f.client.pump(f.comp);
        QVERIFY(f.answerZeroWithOwnSize(win));
        QVERIFY(f.onOutputAt(1280));
    }

    /// The user chooses a workspace of the output that the window has before it maps.
    void testMoveToWorkspaceBeforeMapKeepsTheWorkspace()
    {
        enum class Choice {
            Other,
            OtherByList,
            Same
        };
        for (const Choice choice : {Choice::Other, Choice::OtherByList, Choice::Same}) {
            StateFixture f;
            QVERIFY(f.init());
            f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
            WindowBehaviorConfig behavior = f.comp.windowBehaviorConfig();
            behavior.floatingPlacement = FloatingPlacementPolicy::UnderCursor;
            f.comp.setWindowBehaviorConfig(behavior);
            f.comp.injectPointerMotionAbsolute(1, 300.0, 300.0);
            TestToplevel active;
            QVERIFY(f.openNormal(active));
            const ViewId activeView = f.onlyViewId();
            QVERIFY(f.comp.moveViewToOutput(activeView, f.secondOutputId));
            f.comp.focusView(activeView);
            TestToplevel win;
            QVERIFY(win.createUnmapped(f.client, f.comp, "app.new", "New", [](xdg_toplevel*) { }));
            const ViewId vid = f.comp.stackingOrder().back();
            QVERIFY(vid != activeView);
            f.comp.setViewServerDecorations(vid, true);
            f.client.pump(f.comp);
            QCOMPARE(f.comp.views().hot(vid)->output, f.secondOutputId);
            const WorkspaceId other = choice == Choice::Same ? f.comp.views().hot(vid)->workspace
                                                             : f.comp.createWorkspace("other", f.secondOutputId);
            QVERIFY(choice == Choice::OtherByList
                        ? f.comp.setViewWorkspaces(vid, std::span<const WorkspaceId>(&other, 1))
                        : f.comp.moveViewToWorkspace(vid, other));
            QVERIFY(win.commitSize(f.client, f.comp, 400, 300, win.lastConfigureSerial));
            QVERIFY(f.comp.views().hot(vid)->mapped);
            QCOMPARE(f.comp.views().hot(vid)->output, f.secondOutputId);
            QCOMPARE(f.comp.views().hot(vid)->workspace, other);
        }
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
        const RectI left = comp.outputs().hot(comp.outputs().ids().front())->logicalGeometry;
        QCOMPARE(comp.views().hot(v2)->geometry.intersected(left), comp.views().hot(v2)->geometry);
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

    /// The engine asks the compositor to move the window that the user chose in
    /// Snap Assist. The window can be on another output than the zone.
    void testSnapAssistMovesTheChosenWindow()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{
            OutputSpec{.name = "OUT-1", .width = 1280, .height = 720, .x = 0, .y = 0, .hasExplicitPosition = true},
            OutputSpec{.name = "OUT-2", .width = 1280, .height = 720, .x = 1280, .y = 0, .hasExplicitPosition = true},
        })));
        const auto shutdownGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.enableInProcessOverlays = false;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        auto* const rt = placement.runtime();
        const QString zone1 = QStringLiteral("{f662f5dc-2cd4-5e84-ab20-6ebe1ecc72f6}");
        const QString zone2 = QStringLiteral("{5fd86566-d4ed-5a4f-b476-45453a66cac2}");
        const QString layoutId = rt->layoutService()->createLayoutFromJson(QStringLiteral(R"({
            "id": "{537947fe-f93c-5e3d-8432-65d22045e2bb}", "name": "Halves", "zones": [
                {"id": "{f662f5dc-2cd4-5e84-ab20-6ebe1ecc72f6}", "zoneNumber": 1,
                 "relativeGeometry": {"x": 0, "y": 0, "width": 0.5, "height": 1}},
                {"id": "{5fd86566-d4ed-5a4f-b476-45453a66cac2}", "zoneNumber": 2,
                 "relativeGeometry": {"x": 0.5, "y": 0, "width": 0.5, "height": 1}}]})"));
        QVERIFY(!layoutId.isEmpty());
        rt->layoutService()->assignLayoutToScreen(QStringLiteral("OUT-1"), layoutId);
        rt->layoutService()->assignLayoutToScreen(QStringLiteral("OUT-2"), layoutId);
        QCoreApplication::processEvents();

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel win;
        QVERIFY(win.create(client, comp, "org.phosphor.assist", "Chosen", 400, 300));
        TestToplevel other;
        QVERIFY(other.create(client, comp, "org.phosphor.other", "Other", 400, 300));
        const auto pump = [&]() {
            for (int i = 0; i < 4; ++i) {
                client.pump(comp);
                comp.applyCommits();
                QCoreApplication::processEvents();
            }
        };
        pump();
        const ViewId vid = comp.stackingOrder().at(0);
        const ViewId otherVid = comp.stackingOrder().at(1);
        const QString windowId = placement.canonicalIdForView(vid);
        QVERIFY(comp.moveViewToOutput(otherVid, comp.outputByName("OUT-2")));
        pump();
        QCOMPARE(comp.views().hot(vid)->output, comp.outputByName("OUT-1"));

        const QRect zone = rt->windowTracker()->zoneGeometryRect(zone2, QStringLiteral("OUT-2"));
        QVERIFY(zone.isValid());
        QString offeredScreen;
        PhosphorProtocol::EmptyZoneList offeredZones;
        PhosphorProtocol::SnapAssistCandidateList offeredWindows;
        placement.snapAssistHandler()->setEnabled(true);
        placement.snapAssistHandler()->setBeforeShowHook(
            [&](const QString& screen, const PhosphorProtocol::EmptyZoneList& zones,
                const PhosphorProtocol::SnapAssistCandidateList& windows, qreal /*scale*/) {
                offeredScreen = screen;
                offeredZones = zones;
                offeredWindows = windows;
            });
        rt->windowTracker()->requestMoveSpecificWindowToZone(windowId, zone2, zone);
        pump();

        QCOMPARE(rt->windowTracker()->service()->zoneForWindow(windowId), zone2);
        QCOMPARE(rt->windowTracker()->service()->screenForWindow(windowId), QStringLiteral("OUT-2"));
        // The window takes the zone when the client draws the size that it got.
        QVERIFY(win.commitSize(client, comp, win.lastConfigureWidth, win.lastConfigureHeight, win.lastConfigureSerial));
        pump();
        const RectI frame = comp.viewFrameGeometry(vid);
        QCOMPARE(QRect(frame.x, frame.y, frame.width, frame.height), zone);

        // The other window can take the zone that is still empty.
        QTRY_COMPARE(offeredScreen, QStringLiteral("OUT-2"));
        QCOMPARE(offeredZones.size(), 1);
        QCOMPARE(offeredZones[0].zoneId, zone1);
        QCOMPARE(offeredWindows.size(), 1);
        QCOMPARE(offeredWindows[0].windowId, placement.canonicalIdForView(otherVid));

        // A window that closed cannot move. Snap Assist then closes.
        QSignalSpy dismissed(rt->overlayControlService(),
                             &PhosphorEngineRuntime::OverlayControlService::snapAssistDismissed);
        rt->windowTracker()->requestMoveSpecificWindowToZone(QStringLiteral("org.phosphor.gone|gone"), zone1, zone);
        QTRY_COMPARE(dismissed.count(), 1);
        other.destroy();
        win.destroy();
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
                                                       std::string_view, bool) {
            auto* const m = static_cast<ModePlacer*>(userData);
            m->comp->syncAllViewTiledStates();
            (void)m->comp->setViewGeometry(m->view, RectI{30, 30, 640, 480});
            return true;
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

    /// A tiled window goes with its output, floats on the other one, and takes its tile again when the output comes
    /// back.
    void testTiledWindowReturnsWithItsOutput()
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
        opts.appDirectoryName = QStringLiteral("phosphor-test-p6-output-return");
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

        QVERIFY(scrollEngine->isWindowTiled(placement.canonicalIdForView(vid)));

        const auto takeConfigure = [&] {
            return win.commitSize(client, comp, win.lastConfigureWidth, win.lastConfigureHeight,
                                  win.lastConfigureSerial);
        };
        QVERIFY(takeConfigure());
        const RectI tile = comp.views().hot(vid)->geometry;
        QVERIFY(comp.removeOutput(narrow));
        for (int round = 0; round < 4; ++round) {
            QCoreApplication::processEvents();
            client.pump(comp);
            comp.applyCommits();
        }
        QCOMPARE(comp.views().hot(vid)->output, comp.outputByName("OUT-1"));
        QVERIFY(scrollEngine->hasParked(placement.canonicalIdForView(vid), QStringLiteral("OUT-2")));

        // The output comes back. The compositor returns the window, and the engines take that for the return of a
        // window that the user did not touch.
        QTRY_VERIFY(!placement.screenChangeHandler()->isScreenChangeInProgress());
        const OutputId back = comp.addOutput(
            OutputSpec{.name = "OUT-2", .width = 1280, .height = 720, .x = 0, .y = 0, .hasExplicitPosition = true});
        QCOMPARE(comp.views().hot(vid)->output, back);
        for (int round = 0; round < 4; ++round) {
            QCoreApplication::processEvents();
            client.pump(comp);
            comp.applyCommits();
        }
        QTRY_VERIFY(!placement.screenChangeHandler()->isScreenChangeInProgress());
        QCOMPARE(comp.views().hot(vid)->output, back);
        QVERIFY(!comp.views().hot(vid)->floating);
        QVERIFY(scrollEngine->isWindowTiled(placement.canonicalIdForView(vid)));
        QVERIFY(takeConfigure());
        QCOMPARE(comp.views().hot(vid)->geometry, tile);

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

    void testTheOtherTabsAreNoWindowsOfTheDesktop_data()
    {
        QTest::addColumn<bool>("floating");
        QTest::newRow("in no zone") << false;
        QTest::newRow("floating") << true;
    }
    /// The engine has one window for a tab group, so its lists do not have the other tabs.
    void testTheOtherTabsAreNoWindowsOfTheDesktop()
    {
        QFETCH(const bool, floating);
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        Compositor comp;
        std::vector<OutputSpec> specs = {
            OutputSpec{.name = "OUT-1", .width = 1920, .height = 1080, .x = 0, .y = 0, .scale = 1.0},
        };
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p6-tabrows"));
        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = QStringLiteral("phosphor-p6-tabrows-test");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto stopPlacement = qScopeGuard([&placement]() {
            placement.stop();
        });

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        TestToplevel first;
        TestToplevel second;
        TestToplevel third;
        QVERIFY(first.create(client, comp, "org.example.first", "First", 640, 480));
        const ViewId firstTab = comp.stackingOrder().back();
        QVERIFY(second.create(client, comp, "org.example.second", "Second", 640, 480));
        const ViewId secondTab = comp.stackingOrder().back();
        QVERIFY(third.create(client, comp, "org.example.third", "Third", 640, 480));
        const ViewId thirdTab = comp.stackingOrder().back();
        QVERIFY(firstTab != secondTab && secondTab != thirdTab);
        const auto skipsTaskbar = [&](ViewId view) {
            QCoreApplication::processEvents();
            const QString id = QString::fromStdString(comp.views().cold(view)->stableId);
            const auto meta = placement.runtime()->windowRegistry()->metadata(id);
            return meta && meta->skipTaskbar.value_or(false);
        };
        const auto rows = [&] {
            QCoreApplication::processEvents();
            QStringList ids;
            for (const auto& row : placement.runtime()->windowTracker()->getWindowStatesForDesktop(QString(), 1)) {
                ids.append(row.windowId);
            }
            return ids;
        };
        const QString secondId = placement.canonicalIdForView(secondTab);
        const QString thirdId = placement.canonicalIdForView(thirdTab);
        // "Snap all" and the snap assist take the windows that this accepts.
        const auto canGoToAZone = [&](const QString& windowId) {
            QCoreApplication::processEvents();
            return placement.runtime()->windowTracker()->isWindowEligibleForPlacement(windowId,
                                                                                      QStringLiteral("OUT-1"));
        };
        PhosphorZones::AssignmentEntry snapping;
        snapping.mode = PhosphorZones::AssignmentEntry::Snapping;
        placement.runtime()->layoutManager()->setAssignmentEntryDirect(QStringLiteral("OUT-1"), 0, QString(), snapping);
        for (const ViewId view : {firstTab, secondTab, thirdTab}) {
            placement.runtime()->windowTracker()->setWindowFloating(placement.canonicalIdForView(view), floating);
        }
        QVERIFY(!skipsTaskbar(secondTab));
        QVERIFY(rows().contains(secondId));
        QVERIFY(canGoToAZone(secondId));

        const TabGroupId group = comp.createTabGroup(firstTab);
        QVERIFY(comp.addViewToTabGroup(group, secondTab));
        QVERIFY(comp.addViewToTabGroup(group, thirdTab));
        client.pump(comp);
        QVERIFY(!skipsTaskbar(firstTab));
        QVERIFY(skipsTaskbar(secondTab));
        QVERIFY(skipsTaskbar(thirdTab));
        QVERIFY(!rows().contains(secondId));
        QVERIFY(!rows().contains(thirdId));
        QVERIFY(canGoToAZone(placement.canonicalIdForView(firstTab)));
        QVERIFY(!canGoToAZone(secondId));

        // The first tab leaves, and the engine takes the second one for the group.
        QVERIFY(comp.removeViewFromTabGroup(firstTab));
        client.pump(comp);
        QVERIFY(!skipsTaskbar(firstTab));
        QVERIFY(!skipsTaskbar(secondTab));
        QVERIFY(skipsTaskbar(thirdTab));
        QVERIFY(rows().contains(secondId));
        QVERIFY(!rows().contains(thirdId));
        QVERIFY(canGoToAZone(secondId));
        QVERIFY(!canGoToAZone(thirdId));

        // Only one tab stays, and it is a window again.
        QVERIFY(comp.removeViewFromTabGroup(secondTab));
        client.pump(comp);
        QVERIFY(!skipsTaskbar(thirdTab));
        QVERIFY(rows().contains(thirdId));
        QVERIFY(canGoToAZone(thirdId));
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
        QCOMPARE(meta->windowType, PhosphorProtocol::WindowType::Normal);

        // A modal dialog is a dialog for the engines too, and a window again without it.
        const auto windowType = [&placement, &expectedStable] {
            QCoreApplication::processEvents();
            const auto now = placement.runtime()->windowRegistry()->metadata(expectedStable);
            return now ? now->windowType : PhosphorProtocol::WindowType::Unknown;
        };
        QVERIFY(client.wmDialog != nullptr);
        xdg_dialog_v1* const dialog = xdg_wm_dialog_v1_get_xdg_dialog(client.wmDialog, win.toplevel);
        xdg_dialog_v1_set_modal(dialog);
        client.pump(comp);
        QCOMPARE(windowType(), PhosphorProtocol::WindowType::Dialog);
        xdg_dialog_v1_destroy(dialog);
        client.pump(comp);
        QCOMPARE(windowType(), PhosphorProtocol::WindowType::Normal);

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

    /// The engine gives a window that leaves its zone only a size, with 0,0 as its position. The
    /// window stays where the user drops it.
    void testDragOutOfAZoneKeepsTheDropPosition_data()
    {
        QTest::addColumn<bool>("grouped");
        QTest::newRow("one window") << false;
        QTest::newRow("the second tab of a group") << true;
    }
    void testDragOutOfAZoneKeepsTheDropPosition()
    {
        QFETCH(bool, grouped);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-dragout")));
        auto* const rt = f.placement->runtime();
        const QString layoutId =
            rt->layoutService()->createLayout(QStringLiteral("DragOutTwoCol"), QStringLiteral("columns"));
        QVERIFY(!layoutId.isEmpty());
        rt->layoutService()->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 0, layoutId, QString());
        rt->layoutService()->applyAssignmentChanges();
        const QJsonArray zones = QJsonDocument::fromJson(rt->layoutService()->getLayout(layoutId).toUtf8())
                                     .object()
                                     .value(QStringLiteral("zones"))
                                     .toArray();
        QVERIFY(!zones.isEmpty());
        const QString zone = zones.at(zones.size() - 1).toObject().value(QStringLiteral("id")).toString();

        QVERIFY(f.open(0, "app.dragout", 300, 200));
        const ViewId vid = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewGeometry(vid, RectI{150, 160, 300, 200}));
        QVERIFY(f.settle());
        const QString canonicalId = f.placement->canonicalIdForView(vid);
        const RectI free = f.comp.viewFrameGeometry(vid);

        auto* const snap = rt->windowTracker()->snapEngine();
        QVERIFY(snap);
        // Snap it, with its free frame recorded first, as a snap key does.
        snap->recordFreeFrameBeforeUserSnap(canonicalId, QStringLiteral("OUT-1"));
        snap->commitSnap(canonicalId, zone, QStringLiteral("OUT-1"));
        QVERIFY(f.settle());
        const QString snappedZone = rt->windowTracker()->getZoneForWindow(canonicalId);
        QCOMPARE(snappedZone, zone);
        ViewId shown = vid;
        if (grouped) {
            QVERIFY(f.open(1, "app.dragout.tab", 300, 200));
            shown = f.comp.stackingOrder().back();
            const TabGroupId gid = f.comp.createTabGroup(vid);
            QVERIFY(f.comp.addViewToTabGroup(gid, shown));
            QVERIFY(f.comp.activateTabInGroup(gid, shown));
            QVERIFY(f.settle());
        }
        QVERIFY(f.comp.setViewGeometry(shown, RectI{700, 100, 480, 600}));
        QVERIFY(f.settle());

        // Drag it out by its right part, with no trigger held.
        f.comp.injectPointerMotionAbsolute(100, 1100.0, 120.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveMove(shown, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(102, 1000.0, 260.0);
        f.comp.injectPointerMotionAbsolute(103, 900.0, 320.0);
        const RectI dropped = f.comp.viewFrameGeometry(shown);
        // The window keeps its zone and the frame of a tile until the user drops it.
        QVERIFY(f.comp.isViewTiled(shown));
        f.comp.injectPointerButton(104, BTN_LEFT, false);
        QVERIFY(f.settle());

        QVERIFY(rt->windowTracker()->getZoneForWindow(canonicalId).isEmpty());
        QVERIFY(!f.comp.isViewTiled(shown));
        const RectI after = f.comp.viewFrameGeometry(shown);
        QCOMPARE(after.width, free.width);
        QCOMPARE(after.height, free.height);
        QCOMPARE(after.y, dropped.y);
        QVERIFY2(
            after.contains(900, 320),
            qPrintable(QStringLiteral("%1,%2 %3x%4").arg(after.x).arg(after.y).arg(after.width).arg(after.height)));
    }

    /// The engine refuses the settings that nothing applies here, and takes the others.
    void testEngineHasNoSettingWithoutAnEffect()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-unapplied")));
        auto* const service = f.placement->runtime()->settingsService();
        QVERIFY(service != nullptr);
        const QStringList keys = service->getSettingKeys();
        for (const char* const name :
             {"showWindowBorder", "windowBorderWidth", "windowBorderColorActiveRaw", "hideWindowTitleBars",
              "windowOpacity", "windowTintColorRaw", "focusFadeDuration", "decorationMinimumWindowWidth",
              "animationMinimumWindowWidth", "openEditorShortcut", "workspaceFocusUpShortcut",
              "workspaceMoveToMonitorRightShortcut", "workspaceFocusSlot1Shortcut", "workspaceMoveSlot9Shortcut"}) {
            QVERIFY2(!keys.contains(QLatin1String(name)), name);
        }
        QVERIFY(!service->setSetting(QStringLiteral("windowBorderWidth"), 9));
        QVERIFY(service->setSetting(QStringLiteral("innerGap"), 9));
    }

    /// The workspaces of the compositor come and go, so a window rule keeps the number that the user gave. With a fixed
    /// count, the rule follows its workspace.
    void testDynamicWorkspacesHoldTheWindowRules()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-renumber")));
        auto* const rules = f.placement->runtime()->ruleService();
        QVERIFY(rules != nullptr);
        for (const bool dynamic : {true, false}) {
            f.comp.setWorkspaceConfig(WorkspaceConfig{.dynamic = dynamic, .count = 1});
            const WorkspaceId removed = f.comp.createWorkspace(dynamic ? "Gone A" : "Gone B");
            QVERIFY(f.comp.createWorkspace(dynamic ? "Stays A" : "Stays B").isValid());
            QVERIFY(f.settle());
            QVERIFY(f.comp.removeWorkspace(removed));
            QVERIFY(f.settle());
            QCOMPARE(rules->windowRulesHeldOnRenumber(), dynamic);
        }
    }

    /// A workspace that changes from tiling to scrolling places the windows that it has, and gives
    /// the bar the cells of the strip, with no new window.
    void testTilingToScrollingPlacesTheOpenWindows()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-modes")));
        const WorkspaceId ws = f.comp.activeWorkspace();
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.mode.a", 300, 200));
        QVERIFY(f.open(1, "app.mode.b", 300, 200));
        QVERIFY(f.open(2, "app.mode.c", 300, 200));
        auto* const rt = f.placement->runtime();
        const QString screen = QStringLiteral("OUT-1");
        const auto count = [](const QString& json) {
            return QJsonDocument::fromJson(json.toUtf8()).array().size();
        };
        QTRY_COMPARE(count(rt->tilingService()->currentTilesJson(screen)), 3);
        std::vector<RectI> tiled;
        for (const ViewId vid : f.comp.views().ids()) {
            tiled.push_back(f.comp.views().hot(vid)->geometry);
        }
        const ViewId focused = f.comp.views().ids().front();
        f.comp.focusView(focused);
        // The strip starts at the window that opens first, the lowest one. So the window with the focus is not it.
        f.comp.raiseView(focused);
        QVERIFY(f.settle());

        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Scroll));
        QVERIFY(f.settle());
        QVERIFY(rt->scrollingService()->scrollingScreens().contains(screen));
        const QJsonObject strip =
            QJsonDocument::fromJson(rt->scrollingService()->stripModelJson(screen).toUtf8()).object();
        QCOMPARE(strip.value(QLatin1String("columns")).toArray().size(), 3);
        QVERIFY(count(rt->scrollingService()->visibleStripJson(screen)) > 0);
        std::vector<RectI> scrolled;
        for (const ViewId vid : f.comp.views().ids()) {
            scrolled.push_back(f.comp.views().hot(vid)->geometry);
        }
        QVERIFY(scrolled != tiled);
        // The strip shows the column of the window that has the focus.
        QCOMPARE(f.comp.activeView(), focused);
        // A column that does not show is parked outside the output.
        const RectI shown = f.comp.views().hot(focused)->geometry;
        QCOMPARE(shown.intersected(RectI{0, 0, 1200, 800}), shown);

        // And back.
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QTRY_COMPARE(count(rt->tilingService()->currentTilesJson(screen)), 3);
    }

    /// The mode of a workspace can change while another workspace shows. Its windows take their places when it shows.
    void testModeChangeOfAHiddenWorkspace()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hidden-mode")));
        auto* const rt = f.placement->runtime();
        const QString screen = QStringLiteral("OUT-1");
        const auto tiles = [&]() {
            return QJsonDocument::fromJson(rt->tilingService()->currentTilesJson(screen).toUtf8()).array().size();
        };
        const auto columns = [&]() {
            return QJsonDocument::fromJson(rt->scrollingService()->stripModelJson(screen).toUtf8())
                .object()
                .value(QLatin1String("columns"))
                .toArray()
                .size();
        };
        const WorkspaceId ws = f.comp.activeWorkspace();
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.hidden.a", 300, 200));
        QVERIFY(f.open(1, "app.hidden.b", 300, 200));
        QTRY_COMPARE(tiles(), 2);
        const WorkspaceId other = f.comp.createWorkspace("Other");
        const auto changeWhileHidden = [&](WorkspaceLayoutMode mode, std::string_view script) {
            return f.comp.activateWorkspace(other) && f.settle() && f.comp.setWorkspaceLayoutMode(ws, mode, script)
                && f.settle() && f.comp.activateWorkspace(ws) && f.settle();
        };
        QVERIFY(changeWhileHidden(WorkspaceLayoutMode::Scroll, {}));
        QCOMPARE(columns(), 2);
        QVERIFY(changeWhileHidden(WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QCOMPARE(tiles(), 2);

        // A plain switch announces nothing twice.
        QVERIFY(f.comp.activateWorkspace(other));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateWorkspace(ws));
        QVERIFY(f.settle());
        QCOMPARE(tiles(), 2);
    }

    /// A window that is fullscreen while the mode changes has its place in the new mode afterward.
    void testModeChangeWithAFullscreenWindow()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-fullscreen-mode")));
        auto* const rt = f.placement->runtime();
        const QString screen = QStringLiteral("OUT-1");
        const WorkspaceId ws = f.comp.activeWorkspace();
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.fsmode.a", 300, 200));
        QVERIFY(f.open(1, "app.fsmode.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewFullscreen(b, true));
        QVERIFY(f.settle());

        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Scroll));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry.width, 1200);
        QVERIFY(f.comp.setViewFullscreen(b, false));
        QVERIFY(f.settle());
        const auto strip = QJsonDocument::fromJson(rt->scrollingService()->stripModelJson(screen).toUtf8()).object();
        QCOMPARE(strip.value(QLatin1String("columns")).toArray().size(), 2);

        // And back, with the window fullscreen again.
        QVERIFY(f.comp.setViewFullscreen(b, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewFullscreen(b, false));
        QVERIFY(f.settle());
        QCOMPARE(QJsonDocument::fromJson(rt->tilingService()->currentTilesJson(screen).toUtf8()).array().size(), 2);
        QVERIFY(f.comp.views().hot(b)->geometry.width < 700);
    }

    /// A window that is minimized while the mode changes has its place in the new mode when it comes back.
    void testModeChangeWithAMinimizedWindow()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-minimized-mode")));
        auto* const rt = f.placement->runtime();
        const QString screen = QStringLiteral("OUT-1");
        const WorkspaceId ws = f.comp.activeWorkspace();
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.minmode.a", 300, 200));
        QVERIFY(f.open(1, "app.minmode.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        const auto columns = [&]() {
            return QJsonDocument::fromJson(rt->scrollingService()->stripModelJson(screen).toUtf8())
                .object()
                .value(QLatin1String("columns"))
                .toArray()
                .size();
        };
        QVERIFY(f.comp.setViewMinimized(b, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Scroll));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMinimized(b, false));
        QVERIFY(f.settle());
        QCOMPARE(columns(), 2);

        QVERIFY(f.comp.setViewMinimized(b, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMinimized(b, false));
        QVERIFY(f.settle());
        QCOMPARE(QJsonDocument::fromJson(rt->tilingService()->currentTilesJson(screen).toUtf8()).array().size(), 2);
    }

    /// The state of a hidden first tab says nothing about its group: the tab that shows has the place.
    void testTabGroupFollowsTheTabThatShows()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tab-state")));
        auto* const rt = f.placement->runtime();
        const WorkspaceId ws = f.comp.activeWorkspace();
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Scroll));
        QVERIFY(f.settle());
        std::array<ViewId, 3> views;
        const std::array<const char*, 3> apps{"app.tabstate.a", "app.tabstate.b", "app.tabstate.c"};
        for (std::size_t i = 0; i < 3; ++i) {
            QVERIFY(f.open(i, apps[i], 300, 200));
            views[i] = f.comp.stackingOrder().back();
        }
        const TabGroupId gid = f.comp.createTabGroup(views[0]);
        QVERIFY(f.comp.addViewToTabGroup(gid, views[1]));
        QVERIFY(f.comp.activateTabInGroup(gid, views[0]));
        QVERIFY(f.settle());
        const int column = f.comp.views().hot(views[0])->geometry.width;
        QVERIFY(column < 1200);

        // The first tab leaves fullscreen while the other tab shows.
        QVERIFY(f.comp.setViewFullscreen(views[0], true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateTabInGroup(gid, views[1]));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewFullscreen(views[0], false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(views[1])->geometry.width, column);

        // The engine names the group by its first tab, and the tab that shows gets the focus.
        f.comp.focusView(views[2]);
        Q_EMIT rt->windowTracker()->activateWindowRequested(f.placement->canonicalIdForView(views[0]));
        QCOMPARE(f.comp.activeView(), views[1]);

        // The first tab is minimized and hidden. The group opens in the new mode with the tab that shows.
        QVERIFY(f.comp.activateTabInGroup(gid, views[0]));
        QVERIFY(f.comp.setViewMinimized(views[0], true));
        QVERIFY(f.comp.activateTabInGroup(gid, views[1]));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QCOMPARE(QJsonDocument::fromJson(rt->tilingService()->currentTilesJson(QStringLiteral("OUT-1")).toUtf8())
                     .array()
                     .size(),
                 2);
    }

    static bool isInside(const RectI& inner, const RectI& outer)
    {
        return inner.x >= outer.x && inner.y >= outer.y && inner.right64() <= outer.right64()
            && inner.bottom64() <= outer.bottom64();
    }

    /// The indicator of a group is in a gap beside the window. The frame of the group stays, and the window gives the
    /// room, also when it is maximized, on another output, or when another tab shows.
    void testTabIndicatorHasAGapBesideTheWindow_data()
    {
        QTest::addColumn<bool>("chips");
        QTest::addColumn<bool>("maximized");
        QTest::addColumn<bool>("onSecondOutput");
        QTest::newRow("bar") << false << false << false;
        QTest::newRow("chips") << true << false << false;
        QTest::newRow("bar, maximized") << false << true << false;
        QTest::newRow("chips, maximized") << true << true << false;
        QTest::newRow("chips, second output") << true << false << true;
        QTest::newRow("chips, maximized on the second output") << true << true << true;
    }
    void testTabIndicatorHasAGapBesideTheWindow()
    {
        QFETCH(bool, chips);
        QFETCH(bool, maximized);
        QFETCH(bool, onSecondOutput);
        StateFixture f;
        QVERIFY(f.init());
        TabIndicatorConfig config;
        config.style = chips ? TabIndicatorStyle::Chips : TabIndicatorStyle::Bar;
        config.edge = chips ? TabIndicatorEdge::Top : TabIndicatorEdge::Left;
        f.comp.setTabIndicatorConfig(config);
        const std::int32_t left = chips ? 0 : 18;
        const std::int32_t top = chips ? 35 : 0;
        const RectI place{onSecondOutput ? 1500 : 200, 100, 400, 300};
        TestToplevel first;
        TestToplevel second;
        QVERIFY(first.create(f.client, f.comp, "app.first", "First", 400, 300));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        const ViewId b = f.comp.stackingOrder().back();
        for (const ViewId tab : {a, b}) {
            QVERIFY(f.comp.setViewGeometry(tab, place));
        }
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(a, true));
        }
        f.client.pump(f.comp);
        const RectI frame = f.comp.views().hot(a)->geometry;
        QCOMPARE(frame == place, !maximized);

        const auto hasGap = [&](TabGroupId group, ViewId shown, const RectI& around) {
            RectI bar;
            std::vector<RectI> segments;
            QCOMPARE(f.comp.viewFrameGeometry(shown), around);
            const RectI content = f.comp.views().hot(shown)->geometry;
            QCOMPARE(content, (RectI{around.x + left, around.y + top, around.width - left, around.height - top}));
            QVERIFY(f.comp.computeTabIndicatorLayout(group, bar, segments));
            QVERIFY(isInside(bar, around));
            QVERIFY(isInside(bar, f.comp.viewDamageBounds(shown, content)));
            QVERIFY(!bar.intersects(content));
            QCOMPARE(chips ? bar.y - around.y : bar.x - around.x, 2);
            QCOMPARE(chips ? content.y - bar.bottom64() : content.x - bar.right64(), chips ? 5 : 12);
        };
        const TabGroupId group = f.comp.createTabGroup(a);
        QCOMPARE(f.comp.views().hot(a)->geometry, frame);
        QVERIFY(f.comp.addViewToTabGroup(group, b));
        f.client.pump(f.comp);
        hasGap(group, a, frame);
        if (QTest::currentTestFailed()) {
            return;
        }
        QVERIFY(f.comp.activateTabInGroup(group, b));
        f.client.pump(f.comp);
        hasGap(group, b, place);
        if (QTest::currentTestFailed()) {
            return;
        }
        QVERIFY(f.comp.activateTabInGroup(group, a));
        f.client.pump(f.comp);
        hasGap(group, a, frame);
        if (QTest::currentTestFailed()) {
            return;
        }

        // A fullscreen tab has the whole output and no indicator. It returns to the gap.
        const RectI output = f.comp.outputs().hot(f.comp.views().hot(a)->output)->logicalGeometry;
        QVERIFY(f.comp.setViewFullscreen(a, true));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(a)->geometry, output);
        RectI bar;
        std::vector<RectI> segments;
        QVERIFY(!f.comp.computeTabIndicatorLayout(group, bar, segments));
        QVERIFY(f.comp.setViewFullscreen(a, false));
        f.client.pump(f.comp);
        hasGap(group, a, frame);
        if (QTest::currentTestFailed()) {
            return;
        }

        // No indicator, no gap.
        config.enabled = false;
        f.comp.setTabIndicatorConfig(config);
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(a)->geometry, frame);
        config.enabled = true;
        f.comp.setTabIndicatorConfig(config);
        f.client.pump(f.comp);
        hasGap(group, a, frame);
        if (QTest::currentTestFailed()) {
            return;
        }

        // The group ends. The window has its whole frame again, also in the place that it returns to.
        QVERIFY(f.comp.removeViewFromTabGroup(b));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(b)->geometry, place);
        QCOMPARE(f.comp.views().hot(a)->geometry, frame);
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(a, false));
            f.client.pump(f.comp);
            QCOMPARE(f.comp.views().hot(a)->geometry, place);
        }
    }

    /// The group starts and ends while a tab is fullscreen. The place that the tab returns to follows.
    void testFullscreenTabReturnsToThePlaceOfNow()
    {
        StateFixture f;
        QVERIFY(f.init());
        const RectI place{200, 100, 400, 300};
        TestToplevel first;
        TestToplevel second;
        QVERIFY(first.create(f.client, f.comp, "app.first", "First", 400, 300));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        const ViewId b = f.comp.stackingOrder().back();
        for (const ViewId tab : {a, b}) {
            QVERIFY(f.comp.setViewGeometry(tab, place));
        }
        QVERIFY(f.comp.setViewFullscreen(a, true));
        f.client.pump(f.comp);
        const TabGroupId group = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(group, b));
        QVERIFY(f.comp.setViewFullscreen(a, false));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{218, 100, 382, 300}));
        QVERIFY(f.comp.setViewFullscreen(a, true));
        f.client.pump(f.comp);
        QVERIFY(f.comp.removeViewFromTabGroup(b));
        QVERIFY(f.comp.setViewFullscreen(a, false));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(a)->geometry, place);
    }

    /// A tab that leaves its group by a drag has the whole size of the group each time.
    void testTabDraggedOutHasItsWholeSize()
    {
        ChipFixture f;
        const RectI place{200, 100, 400, 300};
        QVERIFY(f.open(place));
        for (int round = 0; round < 3; ++round) {
            QCOMPARE(f.content(f.a), (RectI{200, 135, 400, 265}));
            const QPointF chip = f.chip(1);
            f.press(chip, BTN_LEFT);
            f.comp.injectPointerMotionAbsolute(3, chip.x() + 200, chip.y() + 200);
            QVERIFY(!f.comp.views().hot(f.b)->tabGroup.isValid());
            f.comp.injectPointerButton(4, BTN_LEFT, false);
            f.client.pump(f.comp);
            QCOMPARE(f.content(f.b).width, place.width);
            QCOMPARE(f.content(f.b).height, place.height);
            QCOMPARE(f.content(f.a), place);
            QVERIFY(f.join());
        }
    }

    /// A hidden tab keeps its frame when the settings of the indicator change.
    void testHiddenTabFollowsTheIndicatorSettings()
    {
        ChipFixture f;
        const RectI place{200, 100, 400, 300};
        QVERIFY(f.open(place));
        TabIndicatorConfig wide = ChipFixture::chips();
        wide.chipGapPx += 10;
        f.comp.setTabIndicatorConfig(wide);
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{200, 145, 400, 255}));
        QCOMPARE(f.content(f.b), (RectI{200, 145, 400, 255}));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.b), place);
        QCOMPARE(f.content(f.a), place);
    }

    /// The indicator is a part of the window that shows. A window behind the gap gets no focus and no press.
    void testPointerOverTheIndicatorIsOverItsWindow()
    {
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        TestToplevel behind;
        QVERIFY(behind.create(f.client, f.comp, "app.behind", "Behind", 700, 500));
        const ViewId back = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewGeometry(back, RectI{100, 60, 700, 500}));
        f.client.pump(f.comp);
        f.comp.raiseView(f.a);
        f.comp.focusView(f.a);
        const SurfaceId backSurface = f.comp.views().hot(back)->surface;

        f.comp.injectPointerMotionAbsolute(1, 150, 300);
        QCOMPARE(f.comp.input().pointerFocus(), backSurface);
        f.comp.setFocusPolicy(FocusPolicy::FollowMouse);
        const QPointF chip = f.chip(1);
        f.comp.injectPointerMotionAbsolute(2, chip.x(), chip.y());
        QVERIFY(!f.comp.input().pointerFocus().isValid());
        QCOMPARE(f.comp.activeView(), f.a);
        f.comp.setFocusPolicy(FocusPolicy::Click);
        for (const std::uint32_t button : {BTN_RIGHT, BTN_MIDDLE}) {
            f.press(chip, button);
            f.comp.injectPointerButton(3, button, false);
            QCOMPARE(f.comp.activeView(), f.a);
            QCOMPARE(f.comp.stackingOrder().back(), f.a);
            QCOMPARE(f.content(f.a).height, 265);
        }

        // Also when the window behind has its title bar there.
        f.comp.setViewServerDecorations(back, true);
        const std::int32_t titleBar = f.comp.decorationStyle().resolvedTitleBarHeight();
        QVERIFY(titleBar > 0);
        QVERIFY(f.comp.setViewGeometry(back, RectI{100, static_cast<std::int32_t>(chip.y()) + titleBar / 2, 700, 400}));
        f.client.pump(f.comp);
        f.press(chip, BTN_LEFT);
        f.comp.injectPointerButton(3, BTN_LEFT, false);
        QCOMPARE(f.comp.activeView(), f.b);

        // The space between two chips is a part of the indicator.
        QVERIFY(f.comp.activateTabInGroup(f.group, f.a));
        RectI bar;
        std::vector<RectI> segments;
        QVERIFY(f.comp.computeTabIndicatorLayout(f.group, bar, segments));
        QVERIFY(segments[1].x - segments[0].right64() > 1);
        f.press(QPointF(segments[0].right64() + 1, chip.y()), BTN_LEFT);
        f.comp.injectPointerButton(3, BTN_LEFT, false);
        QCOMPARE(f.comp.activeView(), f.a);

        // The tap of a pen shows the tab.
        const RectI outputs = f.firstArea;
        f.comp.injectTabletToolProximity(1, 1, true, chip.x() / outputs.width, chip.y() / outputs.height, 4);
        f.comp.injectPointerMotionAbsolute(4, chip.x(), chip.y());
        f.comp.injectTabletToolTip(1, true, 5);
        f.comp.injectTabletToolTip(1, false, 6);
        QCOMPARE(f.comp.activeView(), f.b);

        // The window behind has tabs in its title bar at the same point. The chip above gets the press.
        TestToplevel hidden;
        QVERIFY(hidden.create(f.client, f.comp, "app.hidden", "Hidden", 700, 400));
        const ViewId hiddenView = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(hiddenView, true);
        const TabGroupId lower = f.comp.createTabGroup(back);
        QVERIFY(f.comp.addViewToTabGroup(lower, hiddenView));
        f.client.pump(f.comp);
        f.comp.raiseView(f.b);
        f.comp.focusView(f.b);
        TabGroupId hitGroup;
        ViewId hitTab;
        for (const std::size_t index : {0, 1}) {
            const QPointF at = f.chip(index);
            QVERIFY(f.comp.hitTestTabIndicator(at.x(), at.y(), hitGroup, hitTab));
            QCOMPARE(hitGroup, f.group);
            QCOMPARE(hitTab, index == 0 ? f.a : f.b);
        }
        QVERIFY(f.comp.removeViewFromTabGroup(hiddenView));
        hidden.destroy();
        f.client.pump(f.comp);

        // A window above the group covers the indicator.
        f.comp.raiseView(back);
        f.comp.focusView(back);
        f.press(f.chip(0), BTN_LEFT);
        f.comp.injectPointerButton(3, BTN_LEFT, false);
        QCOMPARE(f.comp.activeView(), back);
    }

    /// A window with a border and no title bar has a band for the resize around it, and the chips are above that band.
    void testChipIsAboveTheResizeBorder()
    {
        ChipFixture f;
        QVERIFY(f.init());
        DecorationStyle style = f.comp.decorationStyle();
        style.titleBarHeight = 0;
        f.comp.setDecorationStyle(style);
        WindowBehaviorConfig behavior = f.comp.windowBehaviorConfig();
        behavior.resizeBorderPx = 16;
        f.comp.setWindowBehaviorConfig(behavior);
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        QVERIFY(f.first.create(f.client, f.comp, "app.first", "First", 400, 300));
        f.a = f.comp.stackingOrder().back();
        QVERIFY(f.second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        f.b = f.comp.stackingOrder().back();
        for (const ViewId tab : {f.a, f.b}) {
            f.comp.setViewServerDecorations(tab, true);
            QVERIFY(f.comp.setViewGeometry(tab, RectI{200, 100, 400, 300}));
        }
        f.client.pump(f.comp);
        QVERIFY(f.join());
        RectI bar;
        std::vector<RectI> segments;
        QVERIFY(f.comp.computeTabIndicatorLayout(f.group, bar, segments));
        const QPointF low(segments[1].x + 20.0, segments[1].bottom() - 1.0);
        ViewId decorated;
        QCOMPARE(f.comp.hitTestDecoration(low.x(), low.y(), decorated), DecorationHitPart::ResizeTop);
        f.press(low, BTN_LEFT);
        f.comp.injectPointerButton(3, BTN_LEFT, false);
        QCOMPARE(f.comp.activeView(), f.b);
        // The rest of the band still resizes.
        QVERIFY(f.comp.beginInteractiveResize(f.b, XDG_TOPLEVEL_RESIZE_EDGE_TOP));
        f.comp.endInteractiveGrab(/*cancelled=*/true);
    }

    /// The other tab closes while the pointer moves or resizes the window that shows. The frame does not jump.
    void testGroupEndsDuringAGrab_data()
    {
        QTest::addColumn<bool>("resize");
        QTest::newRow("move") << false;
        QTest::newRow("resize") << true;
    }
    void testGroupEndsDuringAGrab()
    {
        QFETCH(bool, resize);
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        f.comp.injectPointerMotionAbsolute(1, 590, 390);
        QVERIFY(resize ? f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT)
                       : f.comp.beginInteractiveMove(f.a));
        f.comp.injectPointerMotionAbsolute(2, 610, 390);
        f.client.pump(f.comp);
        f.second.destroy();
        f.client.pump(f.comp);
        QVERIFY(!f.comp.views().hot(f.a)->tabGroup.isValid());
        f.comp.injectPointerMotionAbsolute(3, 630, 390);
        f.client.pump(f.comp);
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), resize ? (RectI{200, 100, 440, 300}) : (RectI{240, 100, 400, 300}));
    }

    /// A window gets a tab while a resize waits for its client. The rest of the resize keeps the frame of the group.
    void testGroupStartsDuringAResize()
    {
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, f.first.lastConfigureSerial));
        f.comp.injectPointerMotionAbsolute(1, 590, 390);
        QVERIFY(f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT));
        f.comp.injectPointerMotionAbsolute(2, 610, 390);
        QVERIFY(f.comp.layoutTransactions().entryFor(f.a) != nullptr);
        QVERIFY(f.join());
        QCOMPARE(f.comp.layoutTransactions().entryFor(f.a)->targetGeometry, (RectI{200, 135, 420, 265}));
        f.comp.injectPointerMotionAbsolute(3, 630, 390);
        f.client.pump(f.comp);
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QCOMPARE(f.comp.viewFrameGeometry(f.a), (RectI{200, 100, 440, 300}));
    }

    /// A client that keeps its minimum size does not grow each time that its window gets and loses a tab.
    /// A client with steps for its size, as a terminal has, does not shrink either.
    void testClientSizeStaysOverEachGroup_data()
    {
        QTest::addColumn<int>("minimum");
        QTest::addColumn<int>("step");
        QTest::addColumn<QString>("oldFrame");
        for (const char* const oldFrame : {"none", "before the acknowledgement", "with the acknowledgement"}) {
            QTest::addRow("a minimum size, old frame: %s", oldFrame) << 300 << 1 << QString::fromLatin1(oldFrame);
            QTest::addRow("steps, old frame: %s", oldFrame) << 1 << 20 << QString::fromLatin1(oldFrame);
        }
    }
    void testClientSizeStaysOverEachGroup()
    {
        QFETCH(int, minimum);
        QFETCH(int, step);
        QFETCH(QString, oldFrame);
        ChipFixture f;
        QVERIFY(f.init());
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        QVERIFY(f.first.create(f.client, f.comp, "app.first", "First", 400, 300, [minimum](xdg_toplevel* toplevel) {
            xdg_toplevel_set_min_size(toplevel, 400, minimum);
        }));
        f.a = f.comp.stackingOrder().back();
        QVERIFY(f.second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        f.b = f.comp.stackingOrder().back();
        for (const ViewId tab : {f.a, f.b}) {
            QVERIFY(f.comp.setViewGeometry(tab, RectI{200, 100, 400, 300}));
        }
        f.client.pump(f.comp);
        int drawn = 300;
        const auto answer = [&] {
            const int height = std::max(f.first.lastConfigureHeight, minimum);
            // The client can draw one more frame of its old size first.
            const std::uint32_t serial = oldFrame.startsWith(QStringLiteral("with")) ? f.first.lastConfigureSerial : 0;
            if (oldFrame != QStringLiteral("none") && !f.first.commitSize(f.client, f.comp, 400, drawn, serial)) {
                return false;
            }
            drawn = height - height % step;
            return f.first.commitSize(f.client, f.comp, 400, height - height % step, f.first.lastConfigureSerial);
        };
        for (int round = 0; round < 3; ++round) {
            QVERIFY(f.join());
            QVERIFY(answer());
            QCOMPARE(f.content(f.a), (RectI{200, 135, 400, step > 1 ? 260 : 300}));
            // Also the place that a session keeps.
            QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{200, 100, 400, 300}));
            QVERIFY(f.comp.removeViewFromTabGroup(f.b));
            f.client.pump(f.comp);
            QVERIFY(answer());
            QCOMPARE(f.content(f.a), (RectI{200, 100, 400, 300}));
        }
        // A new width that the client chooses leaves the height of the group.
        QVERIFY(f.join());
        QVERIFY(answer());
        QVERIFY(f.first.commitSize(f.client, f.comp, 500, drawn, 0));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        QCOMPARE(f.first.lastConfigureHeight, 300);
        QCOMPARE(f.first.lastConfigureWidth, 500);
    }

    /// The client keeps its minimum size in the group, and then changes this minimum. The frame of the group stays
    /// until the client changes its size. A size that it chooses stays when the group ends.
    void testMinimumChangesInAGroup_data()
    {
        QTest::addColumn<int>("minimum");
        QTest::addColumn<bool>("minimumFirst");
        QTest::addColumn<int>("height");
        QTest::addColumn<int>("place");
        QTest::newRow("smaller, in one commit") << 100 << false << 200 << 235;
        QTest::newRow("smaller, one commit later") << 100 << true << 200 << 235;
        QTest::newRow("larger, in one commit") << 400 << false << 400 << 435;
        QTest::newRow("the size stays") << 100 << true << 300 << 300;
    }
    void testMinimumChangesInAGroup()
    {
        QFETCH(int, minimum);
        QFETCH(bool, minimumFirst);
        QFETCH(int, height);
        QFETCH(int, place);
        ChipFixture f;
        QVERIFY(f.init());
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        QVERIFY(f.first.create(f.client, f.comp, "app.first", "First", 400, 300, [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_min_size(toplevel, 400, 300);
        }));
        f.a = f.comp.stackingOrder().back();
        QVERIFY(f.second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        f.b = f.comp.stackingOrder().back();
        for (const ViewId tab : {f.a, f.b}) {
            QVERIFY(f.comp.setViewGeometry(tab, RectI{200, 100, 400, 300}));
        }
        f.client.pump(f.comp);
        QVERIFY(f.join());
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, f.first.lastConfigureSerial));
        xdg_toplevel_set_min_size(f.first.toplevel, 400, minimum);
        if (minimumFirst) {
            QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, 0));
        }
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, height, 0));
        QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{200, 100, 400, place}));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{200, 100, 400, place}));
    }

    /// A client with steps for its size keeps the frame of its group when the user moves or maximizes the window.
    void testStepsStayOverAMoveAndAMaximize_data()
    {
        QTest::addColumn<bool>("maximize");
        QTest::newRow("move") << false;
        QTest::newRow("maximize") << true;
    }
    void testStepsStayOverAMoveAndAMaximize()
    {
        QFETCH(bool, maximize);
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 260, f.first.lastConfigureSerial));
        if (maximize) {
            f.comp.setViewMaximized(f.a, true);
            f.client.pump(f.comp);
            const int width = f.first.lastConfigureWidth;
            const int height = f.first.lastConfigureHeight;
            QVERIFY(width > 400);
            QVERIFY(f.first.commitSize(f.client, f.comp, width, height, f.first.lastConfigureSerial));
            f.comp.setViewMaximized(f.a, false);
            f.client.pump(f.comp);
            // The client draws one more frame of the old area with the acknowledgement.
            QVERIFY(f.first.commitSize(f.client, f.comp, width, height, f.first.lastConfigureSerial));
            QVERIFY(f.first.commitSize(f.client, f.comp, 400, 260, 0));
        } else {
            f.comp.injectPointerMotionAbsolute(1, 400, 200);
            QVERIFY(f.comp.beginInteractiveMove(f.a));
            f.comp.injectPointerMotionAbsolute(2, 440, 200);
            f.comp.endInteractiveGrab(/*cancelled=*/false);
            f.client.pump(f.comp);
        }
        const int x = maximize ? 200 : 240;
        QCOMPARE(f.content(f.a), (RectI{x, 135, 400, 260}));
        QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{x, 100, 400, 300}));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{x, 100, 400, 300}));
    }

    /// The client refuses the smaller size of the group and names no minimum. It chooses another size later.
    void testClientRefusesTheSizeOfAGroup()
    {
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, f.first.lastConfigureSerial));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, 0));
        QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{200, 100, 400, 300}));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 200, 0));
        QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{200, 100, 400, 235}));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{200, 100, 400, 235}));
    }

    /// The user gives a tab a new size, and its client goes back to its minimum. The old frame of the group is gone.
    /// A resize that the user cancels brings the old frame back.
    void testGroupTakesTheSizeOfAResize_data()
    {
        QTest::addColumn<bool>("cancelled");
        QTest::newRow("resized") << false;
        QTest::newRow("cancelled") << true;
    }
    void testGroupTakesTheSizeOfAResize()
    {
        QFETCH(bool, cancelled);
        ChipFixture f;
        QVERIFY(f.init());
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        QVERIFY(f.first.create(f.client, f.comp, "app.first", "First", 400, 300, [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_min_size(toplevel, 400, 300);
        }));
        f.a = f.comp.stackingOrder().back();
        QVERIFY(f.second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        f.b = f.comp.stackingOrder().back();
        for (const ViewId tab : {f.a, f.b}) {
            QVERIFY(f.comp.setViewGeometry(tab, RectI{200, 100, 400, 300}));
        }
        f.client.pump(f.comp);
        QVERIFY(f.join());
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, f.first.lastConfigureSerial));
        f.comp.injectPointerMotionAbsolute(1, 400, 390);
        QVERIFY(f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM));
        f.comp.injectPointerMotionAbsolute(2, 400, 590);
        f.client.pump(f.comp);
        QCOMPARE(f.first.lastConfigureHeight, 500);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 500, f.first.lastConfigureSerial));
        f.comp.endInteractiveGrab(cancelled);
        f.client.pump(f.comp);
        QCOMPARE(f.first.lastConfigureHeight, cancelled ? 300 : 500);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, cancelled ? 300 : 500, f.first.lastConfigureSerial));
        QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{200, 100, 400, cancelled ? 300 : 535}));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, 0));
        QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{200, 100, 400, cancelled ? 300 : 335}));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{200, 100, 400, cancelled ? 300 : 335}));
    }

    /// A layout gives the group a smaller frame than the minimum of the client. The frame of the layout counts, and not
    /// the target with the minimum in it, also while the layout waits.
    void testGroupHasTheFrameOfItsLayout()
    {
        ChipFixture f;
        QVERIFY(f.openWithMinimum(300));
        const LayoutTransactionTarget large{.view = f.a,
                                            .targetGeometry = {200, 135, 400, 465},
                                            .placeFrame = {200, 100, 400, 500}};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&large, 1)) != 0);
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 465, f.first.lastConfigureSerial));
        QCOMPARE(f.ownPlace(), (RectI{200, 100, 400, 500}));
        const LayoutTransactionTarget small{.view = f.a,
                                            .targetGeometry = {200, 135, 400, 265},
                                            .placeFrame = {200, 100, 400, 300}};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&small, 1)) != 0);
        f.client.pump(f.comp);
        QCOMPARE(f.first.lastConfigureHeight, 300);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, f.first.lastConfigureSerial));
        QCOMPARE(f.ownPlace(), (RectI{200, 100, 400, 300}));
        QCOMPARE(f.comp.ownFrame(f.a), (RectI{200, 100, 400, 300}));
        QCOMPARE(f.endGroup(), (RectI{200, 100, 400, 300}));
    }

    /// A tab gets a title bar while it is in a group. Its content stays, and the next frame has the title bar too.
    void testDecorationsOfATabCanChange()
    {
        ChipFixture f;
        QVERIFY(f.openWithMinimum(100));
        f.comp.setViewServerDecorations(f.a, true);
        f.client.pump(f.comp);
        const RectI content = f.content(f.a);
        const RectI frame = f.comp.viewFrameGeometry(f.a);
        QVERIFY(frame.height > content.height);
        DecorationStyle style = f.comp.decorationStyle();
        style.titleBarHeight += 30;
        f.comp.setDecorationStyle(style);
        f.client.pump(f.comp);
        const RectI own = f.comp.ownFrame(f.a);
        QCOMPARE(own.height - f.comp.placeFrame(f.a, f.content(f.a)).height, 35);
        QCOMPARE(f.comp.viewFrameGeometry(f.a).height, frame.height + 30);
    }

    /// The group ends during a resize that the user cancels. The window has its size from before the resize, also when
    /// its client drew another size than the one asked for.
    void testCancelledResizeAfterTheGroupEnds_data()
    {
        QTest::addColumn<int>("minimum");
        QTest::newRow("no minimum") << 100;
        QTest::newRow("minimum") << 300;
    }
    void testCancelledResizeAfterTheGroupEnds()
    {
        QFETCH(int, minimum);
        ChipFixture f;
        QVERIFY(f.openWithMinimum(minimum));
        f.comp.injectPointerMotionAbsolute(1, 400, 390);
        QVERIFY(f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM));
        f.comp.injectPointerMotionAbsolute(2, 400, 555);
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, f.first.lastConfigureHeight, f.first.lastConfigureSerial));
        f.second.destroy();
        f.client.pump(f.comp);
        QVERIFY(!f.comp.views().hot(f.a)->tabGroup.isValid());
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{200, 100, 400, 300}));
    }

    /// The client draws one more frame of its old size, and the window becomes maximized or fullscreen before the
    /// answer. The place that it returns to is the one asked for.
    void testStateBeforeTheAnswerOfATab_data()
    {
        QTest::addColumn<bool>("fullscreen");
        QTest::newRow("maximized") << false;
        QTest::newRow("fullscreen") << true;
    }
    void testStateBeforeTheAnswerOfATab()
    {
        QFETCH(bool, fullscreen);
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, 0));
        const auto setState = [&](bool on) {
            fullscreen ? f.comp.setViewFullscreen(f.a, on) : f.comp.setViewMaximized(f.a, on);
            f.client.pump(f.comp);
        };
        setState(true);
        setState(false);
        QCOMPARE(f.first.lastConfigureHeight, 265);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 265, f.first.lastConfigureSerial));
        QCOMPARE(f.ownPlace(), (RectI{200, 100, 400, 300}));
        QCOMPARE(f.endGroup(), (RectI{200, 100, 400, 300}));
    }

    /// The compositor moves a tab and asks for no size. The next size is the choice of the client, also in a commit
    /// that acknowledges something else.
    void testMovedTabGivesNoAnswer()
    {
        ChipFixture f;
        QVERIFY(f.openWithMinimum(100));
        QVERIFY(f.comp.setViewGeometry(f.a, RectI{250, 135, 400, 265}));
        f.comp.focusView(f.b);
        f.client.pump(f.comp);
        f.comp.focusView(f.a);
        f.client.pump(f.comp);
        QVERIFY(f.first.lastConfigureSerial != f.first.lastAckedConfigureSerial);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 200, f.first.lastConfigureSerial));
        QCOMPARE(f.ownPlace(), (RectI{250, 100, 400, 235}));
    }

    /// The output of a group goes away, the group ends, and the output comes back. The window has its own size there.
    void testGroupEndsWhileItsOutputIsAway()
    {
        ChipFixture f;
        QVERIFY(f.openWithMinimum(300));
        QVERIFY(f.comp.moveViewToOutput(f.a, f.secondOutputId));
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, f.first.lastConfigureSerial));
        QCOMPARE(f.ownPlace().height, 300);
        QVERIFY(f.comp.removeOutput(f.secondOutputId));
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, f.first.lastConfigureSerial));
        QCOMPARE(f.endGroup().height, 300);
        const OutputId back = f.comp.addOutput(StateFixture::secondSpec());
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(f.a)->output, back);
        QCOMPARE(f.content(f.a).height, 300);
    }

    /// An X11 client takes the size of the group, or it asks for its old size again. Only another size is its choice.
    void testX11ClientInAGroup()
    {
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        const RectI place{200, 100, 400, 300};
        const ViewId a = f.comp.createXwaylandView(SurfaceId{}, place, "First", "org.test.a", ViewSizeHints{});
        const ViewId b = f.comp.createXwaylandView(SurfaceId{}, place, "Second", "org.test.b", ViewSizeHints{});
        for (const ViewId view : {a, b}) {
            f.comp.setViewServerDecorations(view, false);
            f.comp.setXwaylandViewMapped(view, true);
            QVERIFY(f.comp.setViewGeometry(view, place));
        }
        QVERIFY(f.comp.addViewToTabGroup(f.comp.createTabGroup(a), b));
        const RectI content = f.comp.views().hot(a)->geometry;
        QCOMPARE(content, (RectI{200, 135, 400, 265}));
        const auto size = [&](int height) {
            f.comp.updateXwaylandViewGeometryFromClient(a, RectI{200, 135, 400, height});
            return f.comp.placeWithoutTabs(a, f.comp.views().hot(a)->geometry).height;
        };
        QCOMPARE(size(265), 300);
        QCOMPARE(size(300), 300);
        QCOMPARE(size(200), 235);
        QCOMPARE(size(300), 335);
    }

    /// An X11 window takes each size that it gets. A tab with a minimum keeps it when it shows again and when the group
    /// ends, and the other tab has the size of the layout.
    void testX11TabKeepsItsMinimum()
    {
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        const RectI place{200, 100, 400, 500};
        ViewSizeHints hints;
        hints.minHeight = 400;
        const ViewId a = f.comp.createXwaylandView(SurfaceId{}, place, "First", "org.test.a", hints);
        const ViewId b = f.comp.createXwaylandView(SurfaceId{}, place, "Second", "org.test.b", ViewSizeHints{});
        for (const ViewId view : {a, b}) {
            f.comp.setViewServerDecorations(view, false);
            f.comp.setXwaylandViewMapped(view, true);
            QVERIFY(f.comp.setViewGeometry(view, place));
        }
        const TabGroupId group = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(group, b));
        const LayoutTransactionTarget small{.view = a,
                                            .targetGeometry = {200, 135, 400, 265},
                                            .placeFrame = {200, 100, 400, 300}};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&small, 1)) != 0);
        QVERIFY(!f.comp.layoutTransactions().hasActiveTransaction());
        const auto height = [&](ViewId view) {
            return f.comp.views().hot(view)->geometry.height;
        };
        QCOMPARE(height(a), 400);
        QVERIFY(f.comp.activateTabInGroup(group, b));
        QCOMPARE(height(b), 265);
        QVERIFY(f.comp.activateTabInGroup(group, a));
        QCOMPARE(height(a), 400);
        QCOMPARE(f.comp.ownFrame(a).height, 300);
        // The first size that the client chooses after the layout is its own, and it needs no notify before it.
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&small, 1)) != 0);
        f.comp.updateXwaylandViewGeometryFromClient(a, RectI{200, 135, 400, 600});
        QCOMPARE(f.comp.ownFrame(a).height, 635);
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&small, 1)) != 0);
        QVERIFY(f.comp.removeViewFromTabGroup(b));
        QCOMPARE(height(a), 400);
        QCOMPARE(height(b), 300);
    }

    /// An X11 tab with a minimum leaves a state. It has its minimum and never less, and its
    /// place stays.
    void testX11TabReturnsWithItsMinimum_data()
    {
        QTest::addColumn<QString>("from");
        QTest::addColumn<bool>("endsInState");
        QTest::newRow("maximized") << QStringLiteral("maximized") << false;
        QTest::newRow("fullscreen") << QStringLiteral("fullscreen") << false;
        QTest::newRow("maximized, the group ends in the state") << QStringLiteral("maximized") << true;
        QTest::newRow("fullscreen, the group ends in the state") << QStringLiteral("fullscreen") << true;
    }
    void testX11TabReturnsWithItsMinimum()
    {
        QFETCH(QString, from);
        QFETCH(bool, endsInState);
        X11TabFixture f;
        ViewSizeHints hints;
        hints.minHeight = 400;
        QVERIFY(f.open(400, hints));
        QVERIFY(f.join());
        QCOMPARE(f.height(), 400);
        const auto setState = [&](bool on) {
            return from == QStringLiteral("fullscreen") ? f.comp.setViewFullscreen(f.a, on)
                                                        : f.comp.setViewMaximized(f.a, on);
        };
        if (endsInState) {
            // The frame of the group is smaller than the minimum too.
            const LayoutTransactionTarget small{.view = f.a,
                                                .targetGeometry = {200, 135, 400, 265},
                                                .placeFrame = {200, 100, 400, 300}};
            QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&small, 1)) != 0);
        }
        QVERIFY(setState(true));
        // The place in the group is smaller than the minimum.
        QVERIFY(f.comp.activateTabInGroup(f.group, f.b));
        QVERIFY(f.comp.activateTabInGroup(f.group, f.a));
        if (endsInState) {
            QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        }
        QVERIFY(setState(false));
        QCOMPARE(f.height(), 400);
        QCOMPARE(f.comp.ownFrame(f.a).height, 400);
    }

    /// A layout gives a tab a frame that is smaller than its minimum, while the tab is fullscreen or becomes maximized.
    /// The frame counts after the state, and not the minimum.
    void testStateKeepsTheFrameOfALayout_data()
    {
        QTest::addColumn<bool>("x11");
        QTest::newRow("a layout for a fullscreen X11 tab") << true;
        QTest::newRow("a state in an open layout") << false;
    }
    void testStateKeepsTheFrameOfALayout()
    {
        QFETCH(bool, x11);
        if (x11) {
            X11TabFixture f;
            ViewSizeHints hints;
            hints.minHeight = 400;
            QVERIFY(f.open(500, hints));
            QVERIFY(f.join());
            QVERIFY(f.comp.setViewFullscreen(f.a, true));
            const LayoutTransactionTarget small{.view = f.a,
                                                .targetGeometry = {200, 135, 400, 265},
                                                .placeFrame = {200, 100, 400, 300}};
            (void)f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&small, 1));
            QVERIFY(f.comp.setViewFullscreen(f.a, false));
            QCOMPARE(f.height(), 400);
            QCOMPARE(f.comp.ownFrame(f.a).height, 300);
            QVERIFY(f.comp.activateTabInGroup(f.group, f.b));
            QCOMPARE(f.comp.views().hot(f.b)->geometry.height, 265);
            return;
        }
        ChipFixture f;
        QVERIFY(f.openWithMinimum(400));
        const auto layout = [&f](int height) {
            const LayoutTransactionTarget target{.view = f.a,
                                                 .targetGeometry = {200, 135, 400, height - 35},
                                                 .placeFrame = {200, 100, 400, height}};
            const bool began = f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0;
            f.client.pump(f.comp);
            return began;
        };
        QVERIFY(layout(500));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 465, f.first.lastConfigureSerial));
        QVERIFY(layout(300));
        QVERIFY(f.comp.layoutTransactions().entryFor(f.a) != nullptr);
        QVERIFY(f.comp.setViewMaximized(f.a, true));
        f.client.pump(f.comp);
        QVERIFY(f.comp.setViewMaximized(f.a, false));
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 400, f.first.lastConfigureSerial));
        QCOMPARE(f.comp.ownFrame(f.a).height, 300);
        QCOMPARE(f.endGroup().height, 300);
    }

    /// The group ends during a move that the user cancels. The window has its place from before the move, also when a
    /// state begins or ends during the move, or when its client answers late.
    void testCancelledMoveAfterTheGroupEnds_data()
    {
        QTest::addColumn<QString>("during");
        QTest::newRow("a state begins") << QStringLiteral("begins");
        QTest::newRow("a state ends, X11") << QStringLiteral("ends");
        QTest::newRow("the client answers") << QStringLiteral("answers");
    }
    void testCancelledMoveAfterTheGroupEnds()
    {
        QFETCH(QString, during);
        if (during == QStringLiteral("ends")) {
            X11TabFixture f;
            ViewSizeHints hints;
            hints.minHeight = 280;
            QVERIFY(f.open(300, hints));
            QVERIFY(f.comp.setViewMaximized(f.a, true));
            QVERIFY(f.join());
            f.comp.injectPointerMotionAbsolute(1, 300, 200);
            QVERIFY(f.comp.beginInteractiveMove(f.a));
            QVERIFY(f.comp.setViewMaximized(f.a, false));
            QCOMPARE(f.height(), 280);
            QVERIFY(f.comp.removeViewFromTabGroup(f.b));
            f.comp.endInteractiveGrab(/*cancelled=*/true);
            QCOMPARE(f.comp.views().hot(f.a)->geometry, (RectI{200, 100, 400, 300}));
            return;
        }
        const bool answers = during == QStringLiteral("answers");
        ChipFixture f;
        if (answers) {
            QVERIFY(f.open(RectI{200, 100, 400, 300}));
        } else {
            QVERIFY(f.openWithMinimum(400));
        }
        f.comp.injectPointerMotionAbsolute(1, 300, 200);
        QVERIFY(f.comp.beginInteractiveMove(f.a));
        if (answers) {
            // The client chooses a size between the content and the frame of the group.
            QVERIFY(f.first.commitSize(f.client, f.comp, 400, 280, f.first.lastConfigureSerial));
        } else {
            QVERIFY(f.comp.setViewMaximized(f.a, true));
            f.client.pump(f.comp);
        }
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        if (!answers) {
            QVERIFY(f.comp.setViewMaximized(f.a, false));
        }
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{200, 100, 400, 300}));
    }

    /// A window becomes maximized during its resize, and its group ends before the user lets go. Its place has the size
    /// of the resize, without the gap of the indicator.
    void testGroupOfAMaximizedWindowEndsInItsResize()
    {
        ChipFixture f;
        QVERIFY(f.openWithMinimum(100));
        f.comp.injectPointerMotionAbsolute(1, 400, 390);
        QVERIFY(f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM));
        f.comp.injectPointerMotionAbsolute(2, 400, 490);
        f.client.pump(f.comp);
        QCOMPARE(f.first.lastConfigureHeight, 365);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 365, f.first.lastConfigureSerial));
        QVERIFY(f.comp.setViewMaximized(f.a, true));
        f.client.pump(f.comp);
        f.second.destroy();
        f.client.pump(f.comp);
        QVERIFY(!f.comp.views().hot(f.a)->tabGroup.isValid());
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QVERIFY(f.comp.setViewMaximized(f.a, false));
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{200, 100, 400, 400}));
    }

    /// The place of a tab is lower than its client allows. The user drags its right border, the window becomes
    /// maximized, the group ends, and the pointer moves again. The height of the place stays.
    void testMotionAfterTheGroupEndsKeepsTheOtherSide()
    {
        ChipFixture f;
        QVERIFY(f.openWithMinimum(400));
        f.comp.injectPointerMotionAbsolute(1, 590, 300);
        QVERIFY(f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT));
        f.comp.injectPointerMotionAbsolute(2, 690, 300);
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, 500, 400, f.first.lastConfigureSerial));
        QVERIFY(f.comp.setViewMaximized(f.a, true));
        f.client.pump(f.comp);
        f.second.destroy();
        f.client.pump(f.comp);
        QVERIFY(!f.comp.views().hot(f.a)->tabGroup.isValid());
        f.comp.injectPointerMotionAbsolute(3, 700, 300);
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QCOMPARE(f.comp.views().hot(f.a)->preMaximizedGeometry.height, 300);
    }

    /// The scale of Xwayland changes, and with it the minimum of an X11 tab. The window manager gives the window its
    /// new minimum. The client chose nothing, so the place stays.
    void testScaleOfXwaylandIsNoChoiceOfATab()
    {
        X11TabFixture f;
        ViewSizeHints hints;
        hints.minHeight = 200;
        QVERIFY(f.open(400, hints));
        QVERIFY(f.join());
        QCOMPARE(f.height(), 365);
        hints.minHeight = 800;
        QVERIFY(f.comp.setXwaylandViewSizeHints(f.a, hints));
        RectI limited = f.comp.views().hot(f.a)->geometry;
        limited.height = 800;
        f.comp.updateXwaylandViewGeometryFromClient(f.a, limited);
        QCOMPARE(f.comp.ownFrame(f.a).height, 400);
        hints.minHeight = 200;
        QVERIFY(f.comp.setXwaylandViewSizeHints(f.a, hints));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        QCOMPARE(f.height(), 400);
    }

    /// An X11 window with a minimum becomes maximized during a press on its border, and its group ends. The user chose
    /// no size, so the window has its old place.
    void testGroupOfAMaximizedX11WindowEndsInItsResize()
    {
        X11TabFixture f;
        ViewSizeHints hints;
        hints.minHeight = 400;
        QVERIFY(f.open(400, hints));
        QVERIFY(f.join());
        QCOMPARE(f.height(), 400);
        f.comp.injectPointerMotionAbsolute(1, 400, 530);
        QVERIFY(f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM));
        QVERIFY(f.comp.setViewMaximized(f.a, true));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QVERIFY(f.comp.setViewMaximized(f.a, false));
        QCOMPARE(f.comp.views().hot(f.a)->geometry, (RectI{200, 100, 400, 400}));
    }

    /// A layout gives a tab a place that is smaller than the minimum of its client, and waits for the client. The place
    /// stays when the user presses the border, and when the output goes away and comes back.
    void testOpenLayoutOfASmallTabKeepsItsPlace_data()
    {
        QTest::addColumn<QString>("during");
        QTest::newRow("press on the border") << QStringLiteral("press");
        QTest::newRow("the group ends during a press, cancelled") << QStringLiteral("end");
        QTest::newRow("the output goes away") << QStringLiteral("output");
    }
    void testOpenLayoutOfASmallTabKeepsItsPlace()
    {
        QFETCH(QString, during);
        ChipFixture f;
        QVERIFY(f.openWithMinimum(400));
        const int left = during == QStringLiteral("output") ? 1500 : 200;
        const auto layout = [&](int width, int height) {
            const LayoutTransactionTarget target{.view = f.a,
                                                 .targetGeometry = {left, 135, width, height - 35},
                                                 .placeFrame = {left, 100, width, height}};
            const bool began = f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0;
            f.client.pump(f.comp);
            return began;
        };
        QVERIFY(layout(500, 500));
        QVERIFY(f.first.commitSize(f.client, f.comp, 500, 465, f.first.lastConfigureSerial));
        QVERIFY(layout(400, 300));
        QVERIFY(f.comp.layoutTransactions().entryFor(f.a) != nullptr);
        if (during == QStringLiteral("output")) {
            QVERIFY(f.comp.removeOutput(f.secondOutputId));
            f.client.pump(f.comp);
            QVERIFY(f.first.commitSize(f.client, f.comp, 400, 400, f.first.lastConfigureSerial));
            QVERIFY(f.comp.addOutput(StateFixture::secondSpec()).isValid());
        } else {
            f.comp.injectPointerMotionAbsolute(1, 400, 530);
            QVERIFY(f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM));
            if (during == QStringLiteral("end")) {
                QVERIFY(f.comp.removeViewFromTabGroup(f.b));
                f.comp.endInteractiveGrab(/*cancelled=*/true);
                f.client.pump(f.comp);
                // A Wayland client applies its minimum of 400 itself.
                QCOMPARE(f.first.lastConfigureWidth, 400);
                QCOMPARE(f.first.lastConfigureHeight, 300);
                return;
            }
            f.comp.endInteractiveGrab(/*cancelled=*/false);
        }
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 400, f.first.lastConfigureSerial));
        QCOMPARE(f.comp.ownFrame(f.a).height, 300);
    }

    /// The client answers the group during a move that the user cancels, and then chooses a size. The size counts.
    void testCancelledMoveKeepsTheAnswerOfTheClient()
    {
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 400}));
        f.comp.injectPointerMotionAbsolute(1, 300, 200);
        QVERIFY(f.comp.beginInteractiveMove(f.a));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 365, f.first.lastConfigureSerial));
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        f.client.pump(f.comp);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 300, 0));
        QCOMPARE(f.endGroup().height, 335);
    }

    /// An X11 window with a minimum gets or loses its tab during a grab, and the user cancels. It has its minimum, and
    /// what the indicator takes counts once.
    void testX11TabKeepsItsMinimumInAGrab_data()
    {
        QTest::addColumn<bool>("resize");
        QTest::addColumn<bool>("starts");
        QTest::newRow("move, the group starts") << false << true;
        QTest::newRow("move, the group ends") << false << false;
        QTest::newRow("resize, the group starts") << true << true;
        QTest::newRow("resize, the group ends") << true << false;
    }
    void testX11TabKeepsItsMinimumInAGrab()
    {
        QFETCH(bool, resize);
        QFETCH(bool, starts);
        X11TabFixture f;
        ViewSizeHints hints;
        hints.minHeight = 400;
        QVERIFY(f.open(400, hints));
        if (!starts) {
            QVERIFY(f.join());
            // The layout gives the group a frame that is smaller than the minimum.
            const LayoutTransactionTarget small{.view = f.a,
                                                .targetGeometry = {200, 135, 400, 265},
                                                .placeFrame = {200, 100, 400, 300}};
            QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&small, 1)) != 0);
            QCOMPARE(f.height(), 400);
        }
        f.comp.injectPointerMotionAbsolute(1, 590, 390);
        QVERIFY(resize ? f.comp.beginInteractiveResize(f.a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT)
                       : f.comp.beginInteractiveMove(f.a));
        f.comp.injectPointerMotionAbsolute(2, 610, 390);
        QVERIFY(starts ? f.join() : f.comp.removeViewFromTabGroup(f.b));
        QCOMPARE(f.height(), 400);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(f.height(), 400);
        QCOMPARE(f.comp.views().hot(f.a)->geometry.width, 400);
    }

    /// An X11 client with steps for its size takes the size of each group, or asks for its old size again. Its window
    /// has the same size after each group.
    void testX11TabWithStepsKeepsItsSize_data()
    {
        QTest::addColumn<bool>("refuses");
        QTest::newRow("takes the size") << false;
        QTest::newRow("asks for the old size") << true;
    }
    void testX11TabWithStepsKeepsItsSize()
    {
        QFETCH(bool, refuses);
        X11TabFixture f;
        ViewSizeHints hints;
        hints.minHeight = 20;
        hints.baseHeight = 20;
        hints.heightInc = 20;
        QVERIFY(f.open(300, hints));
        for (int round = 0; round < 3; ++round) {
            QVERIFY(f.join());
            QCOMPARE(f.height(), 260);
            RectI answer = f.comp.views().hot(f.a)->geometry;
            f.comp.updateXwaylandViewGeometryFromClient(f.a, answer);
            if (refuses) {
                answer.height = 300;
                f.comp.updateXwaylandViewGeometryFromClient(f.a, answer);
            }
            QCOMPARE(f.comp.ownFrame(f.a).height, 300);
            QVERIFY(f.comp.removeViewFromTabGroup(f.b));
            QCOMPARE(f.height(), 300);
        }
    }

    /// A window that is lower than the strip of the indicator does not grow with each group.
    void testWindowLowerThanItsIndicatorStays()
    {
        X11TabFixture f;
        QVERIFY(f.open(20, ViewSizeHints{}));
        for (int round = 0; round < 3; ++round) {
            QVERIFY(f.join());
            QCOMPARE(f.height(), 1);
            QCOMPARE(f.comp.ownFrame(f.a).height, 20);
            QVERIFY(f.comp.removeViewFromTabGroup(f.b));
            QCOMPARE(f.height(), 20);
        }
    }

    /// An X11 tab does not answer a layout in time. The first size that its client chooses after that is its own.
    void testX11TabChoosesASizeAfterALateLayout()
    {
        X11TabFixture f;
        QVERIFY(f.open(300, ViewSizeHints{}));
        QVERIFY(f.join());
        XwaylandHooks hooks;
        hooks.onBeginTransactionConfigure = [](void*, ViewId, const RectI&, bool, std::uint64_t* serial) {
            *serial = 7;
            return true;
        };
        f.comp.setXwaylandHooks(hooks);
        const auto noHooks = qScopeGuard([&f] {
            f.comp.setXwaylandHooks(XwaylandHooks{});
        });
        const LayoutTransactionTarget target{.view = f.a,
                                             .targetGeometry = {200, 135, 400, 465},
                                             .placeFrame = {200, 100, 400, 500}};
        LayoutTransactionManager& layouts = f.comp.layoutTransactions();
        QVERIFY(layouts.beginTransaction(f.comp, std::span<const LayoutTransactionTarget>(&target, 1), 1000, 1000)
                != 0);
        QVERIFY(layouts.entryFor(f.a) != nullptr);
        QVERIFY(layouts.tryComplete(f.comp, 5000));
        QCOMPARE(f.height(), 465);
        f.comp.updateXwaylandViewGeometryFromClient(f.a, RectI{200, 135, 400, 600});
        QCOMPARE(f.comp.ownFrame(f.a).height, 635);
    }

    /// The client draws one more frame of its old size, and the user moves the window. The size that the compositor
    /// asked for stays, also when the user cancels the move.
    void testMoveKeepsTheRequest_data()
    {
        QTest::addColumn<bool>("moves");
        QTest::addColumn<bool>("cancelled");
        QTest::newRow("a press that the user cancels") << false << true;
        QTest::newRow("a move that the user cancels") << true << true;
        QTest::newRow("a move") << true << false;
    }
    void testMoveKeepsTheRequest()
    {
        QFETCH(bool, moves);
        QFETCH(bool, cancelled);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.move", "Move", 400, 300));
        const ViewId view = f.onlyViewId();
        QVERIFY(f.comp.setViewGeometry(view, RectI{200, 100, 600, 400}));
        f.client.pump(f.comp);
        QVERIFY(window.commitSize(f.client, f.comp, 400, 300, 0));
        f.comp.injectPointerMotionAbsolute(1, 300, 200);
        QVERIFY(f.comp.beginInteractiveMove(view));
        if (moves) {
            f.comp.injectPointerMotionAbsolute(2, 330, 220);
        }
        const RectI place = moves ? RectI{230, 120, 600, 400} : RectI{200, 100, 600, 400};
        QCOMPARE(f.comp.ownFrame(view), f.comp.placeFrame(view, place));
        f.comp.endInteractiveGrab(cancelled);
        f.client.pump(f.comp);
        QCOMPARE(window.lastConfigureWidth, 600);
        QCOMPARE(window.lastConfigureHeight, 400);
        const RectI end = cancelled ? RectI{200, 100, 600, 400} : place;
        QCOMPARE(f.comp.ownFrame(view), f.comp.placeFrame(view, end));
    }

    /// The client chooses a new width and after that a new height. Each of them stays when the group ends.
    void testClientChoosesBothSidesInAGroup()
    {
        ChipFixture f;
        QVERIFY(f.init());
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        QVERIFY(f.first.create(f.client, f.comp, "app.first", "First", 400, 300, [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_min_size(toplevel, 100, 100);
        }));
        f.a = f.comp.stackingOrder().back();
        QVERIFY(f.second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        f.b = f.comp.stackingOrder().back();
        for (const ViewId tab : {f.a, f.b}) {
            QVERIFY(f.comp.setViewGeometry(tab, RectI{200, 100, 400, 300}));
        }
        f.client.pump(f.comp);
        QVERIFY(f.join());
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 265, f.first.lastConfigureSerial));
        QVERIFY(f.first.commitSize(f.client, f.comp, 500, 265, 0));
        QVERIFY(f.first.commitSize(f.client, f.comp, 500, 100, 0));
        QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{200, 100, 500, 135}));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{200, 100, 500, 135}));
    }

    /// A tab with steps for its size shows in a group that is larger now. It acknowledges with a frame of its old size
    /// and draws the new one after that. The group keeps its size.
    void testLateAnswerToALargerGroup()
    {
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 260, f.first.lastConfigureSerial));
        QVERIFY(f.comp.activateTabInGroup(f.group, f.b));
        QVERIFY(f.comp.setViewGeometry(f.b, RectI{200, 135, 400, 465}));
        f.client.pump(f.comp);
        QVERIFY(f.second.commitSize(f.client, f.comp, 400, 465, f.second.lastConfigureSerial));
        QVERIFY(f.comp.activateTabInGroup(f.group, f.a));
        f.client.pump(f.comp);
        QCOMPARE(f.first.lastConfigureHeight, 465);
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 260, f.first.lastConfigureSerial));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 460, 0));
        QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{200, 100, 400, 500}));
    }

    /// The client of a tab makes its window smaller without a request. The window keeps this size when the group ends.
    void testClientChoosesASizeInAGroup()
    {
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 265, f.first.lastConfigureSerial));
        QVERIFY(f.first.commitSize(f.client, f.comp, 400, 150, 0));
        QCOMPARE(f.comp.placeWithoutTabs(f.a, f.content(f.a)), (RectI{200, 100, 400, 185}));
        QVERIFY(f.comp.removeViewFromTabGroup(f.b));
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), (RectI{200, 100, 400, 185}));
    }

    /// The group of a maximized or fullscreen window ends while the user moves the window, and the user cancels. The
    /// window fills its area, and its own place has no gap either.
    void testGroupEndsDuringACancelledGrabOfAState_data()
    {
        QTest::addColumn<bool>("fullscreen");
        QTest::addColumn<bool>("bars");
        QTest::newRow("maximized with chips") << false << false;
        QTest::newRow("maximized with bars") << false << true;
        QTest::newRow("fullscreen") << true << false;
    }
    void testGroupEndsDuringACancelledGrabOfAState()
    {
        QFETCH(bool, fullscreen);
        QFETCH(bool, bars);
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        if (bars) {
            f.comp.setTabIndicatorConfig(TabIndicatorConfig{});
        }
        const auto setState = [&](bool on) {
            fullscreen ? f.comp.setViewFullscreen(f.a, on) : f.comp.setViewMaximized(f.a, on);
            f.client.pump(f.comp);
        };
        setState(true);
        const RectI frame = f.comp.viewFrameGeometry(f.a);
        QVERIFY(frame.width > 400);
        QVERIFY(f.comp.beginInteractiveMove(f.a));
        f.second.destroy();
        f.client.pump(f.comp);
        QVERIFY(!f.comp.views().hot(f.a)->tabGroup.isValid());
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        f.client.pump(f.comp);
        QCOMPARE(f.content(f.a), frame);
        setState(false);
        QCOMPARE(f.content(f.a), (RectI{200, 100, 400, 300}));
    }

    /// The title bar of a window has its tabs, so the group needs no gap. A tab without a title bar in the same group
    /// has one, and the frame of the group stays when the other tab shows.
    void testTabsInATitleBarNeedNoGap()
    {
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel first;
        TestToplevel second;
        QVERIFY(first.create(f.client, f.comp, "app.first", "First", 400, 300));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(second.create(f.client, f.comp, "app.second", "Second", 400, 300));
        const ViewId b = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(a, true);
        for (const ViewId tab : {a, b}) {
            QVERIFY(f.comp.setViewGeometry(tab, RectI{200, 150, 400, 300}));
        }
        f.client.pump(f.comp);
        const RectI frame = f.comp.viewFrameGeometry(a);
        const TabGroupId group = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(group, b));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{200, 150, 400, 300}));
        QVERIFY(f.comp.activateTabInGroup(group, b));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.viewFrameGeometry(b), frame);
        QCOMPARE(f.comp.views().hot(b)->geometry.x, frame.x + 18);
        QVERIFY(f.comp.activateTabInGroup(group, a));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.viewFrameGeometry(a), frame);
    }

    /// The tile, the column and the zone of a group keep their size. The windows inside give the room for the
    /// indicator and get it back when the group ends.
    void testTabIndicatorHasAGapInEachLayout_data()
    {
        QTest::addColumn<int>("mode");
        QTest::newRow("tiling") << 0;
        QTest::newRow("scrolling") << 1;
        QTest::newRow("snapping") << 2;
    }
    void testTabIndicatorHasAGapInEachLayout()
    {
        QFETCH(int, mode);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabgap")));
        auto* const rt = f.placement->runtime();
        const WorkspaceId ws = f.comp.activeWorkspace();
        QString zone;
        if (mode == 0) {
            QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        } else if (mode == 1) {
            QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Scroll));
        } else {
            const QString layoutId =
                rt->layoutService()->createLayout(QStringLiteral("TabGapTwoCol"), QStringLiteral("columns"));
            rt->layoutService()->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 0, layoutId, QString());
            rt->layoutService()->applyAssignmentChanges();
            zone = QJsonDocument::fromJson(rt->layoutService()->getLayout(layoutId).toUtf8())
                       .object()
                       .value(QStringLiteral("zones"))
                       .toArray()
                       .at(0)
                       .toObject()
                       .value(QStringLiteral("id"))
                       .toString();
        }
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.tabgap.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        if (mode == 2) {
            rt->windowTracker()->snapEngine()->commitSnap(f.placement->canonicalIdForView(a), zone,
                                                          QStringLiteral("OUT-1"));
        }
        QVERIFY(f.settle());
        const RectI frame = f.comp.viewFrameGeometry(a);
        const RectI alone = f.comp.views().hot(a)->geometry;
        QVERIFY(f.open(1, "app.tabgap.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.settle());

        const TabGroupId group = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(group, b));
        QVERIFY(f.settle());
        for (const ViewId shown : {b, a}) {
            QVERIFY(f.comp.activateTabInGroup(group, shown));
            QVERIFY(f.settle());
            RectI bar;
            std::vector<RectI> segments;
            QVERIFY(f.comp.computeTabIndicatorLayout(group, bar, segments));
            const RectI content = f.comp.views().hot(shown)->geometry;
            QCOMPARE(f.comp.viewFrameGeometry(shown), frame);
            QCOMPARE(content, (RectI{alone.x + 18, alone.y, alone.width - 18, alone.height}));
            QVERIFY(isInside(bar, frame));
            QVERIFY(!bar.intersects(content));
        }
        // The setting makes the gap larger.
        auto* const settings = rt->settings();
        const int gap = settings->scrollingTabIndicatorGap();
        settings->setScrollingTabIndicatorGap(gap + 4);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry.x, alone.x + 22);
        settings->setScrollingTabIndicatorGap(gap);
        QVERIFY(f.settle());

        f.windows[1].destroy();
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, alone);
    }

    /// A window in a zone has the decorations of a tile. Its frame stays when the border gets wider or narrower, and a
    /// border of the user counts in both states.
    void testSnappedWindowHasTheFrameOfATile_data()
    {
        QTest::addColumn<int>("border");
        QTest::addColumn<QString>("state");
        QTest::addColumn<QString>("end");
        QTest::newRow("leaves the zone") << 1 << QString() << QStringLiteral("unsnap");
        QTest::newRow("floats") << 1 << QString() << QStringLiteral("float");
        QTest::newRow("maximized") << 1 << QStringLiteral("maximized") << QStringLiteral("unsnap");
        QTest::newRow("border of the user") << 5 << QString() << QStringLiteral("unsnap");
    }
    void testSnappedWindowHasTheFrameOfATile()
    {
        QFETCH(int, border);
        QFETCH(QString, state);
        QFETCH(QString, end);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-snapframe")));
        auto* const rt = f.placement->runtime();
        const QString zone = f.assignColumns();
        QVERIFY(!zone.isEmpty());
        DecorationStyle style = f.comp.decorationStyle();
        style.borderWidth = border;
        f.comp.setDecorationStyle(style);
        QVERIFY(f.open(0, "app.snapframe", 300, 200));
        const ViewId vid = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(vid, true);
        QVERIFY(f.comp.setViewGeometry(vid, RectI{150, 160, 300, 200}));
        QVERIFY(f.settle());
        const RectI frame = f.comp.viewFrameGeometry(vid);
        const RectI content = f.comp.views().hot(vid)->geometry;
        QVERIFY(!f.comp.isViewTiled(vid));
        QCOMPARE(content.x - frame.x, border);

        const bool maximized = !state.isEmpty();
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(vid, true));
            QVERIFY(f.settle());
        }
        const QString id = f.placement->canonicalIdForView(vid);
        auto* const snap = rt->windowTracker()->snapEngine();
        snap->commitSnap(id, zone, QStringLiteral("OUT-1"));
        QVERIFY(f.settle());
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(vid, false));
            QVERIFY(f.settle());
        }
        const int tiledBorder = border == 1 ? 2 : border;
        QVERIFY(f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
        QCOMPARE(f.comp.views().hot(vid)->geometry.x - frame.x, tiledBorder);
        QCOMPARE(f.windows[0].lastConfigureWidth, frame.width - 2 * tiledBorder);

        if (end == QStringLiteral("float")) {
            QVERIFY(f.comp.setViewFloating(vid, true));
        }
        snap->uncommitSnap(id);
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
        QCOMPARE(f.comp.views().hot(vid)->geometry, content);
    }

    /// No layout places a window in a zone again, so the end of a move gives a window in a state its area and its
    /// output, as it does for a floating window.
    void testMoveOfASnappedWindowInAState_data()
    {
        QTest::addColumn<bool>("fullscreen");
        QTest::addColumn<double>("dropX");
        QTest::newRow("maximized to the other output") << false << 1500.0;
        QTest::newRow("fullscreen to the other output") << true << 1500.0;
        QTest::newRow("maximized on its output") << false << 400.0;
        QTest::newRow("fullscreen on its output") << true << 400.0;
    }
    void testMoveOfASnappedWindowInAState()
    {
        QFETCH(bool, fullscreen);
        QFETCH(double, dropX);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-snapstate")));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        const ViewId vid = f.openSnapped(RectI{0, 0, 600, 800});
        QVERIFY(vid.isValid());
        const OutputId first = f.comp.views().hot(vid)->output;
        const auto setState = [&](bool on) {
            return fullscreen ? f.comp.setViewFullscreen(vid, on) : f.comp.setViewMaximized(vid, on);
        };
        QVERIFY(setState(true));
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(100, 300.0, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveMove(vid, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, dropX, 300.0);
        QVERIFY(f.settle());
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        QVERIFY(f.settle());

        const bool moves = dropX > 1200.0;
        const RectI area = moves ? RectI{1200, 0, 1000, 700} : RectI{0, 0, 1200, 800};
        QCOMPARE(f.comp.views().hot(vid)->output, moves ? second : first);
        const RectI own = f.comp.views().hot(vid)->geometry;
        QCOMPARE(fullscreen ? own : f.comp.viewFrameGeometry(vid), area);
        QVERIFY(setState(false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(vid)->output, moves ? second : first);
        QCOMPARE(f.comp.viewFrameGeometry(vid).intersected(area), f.comp.viewFrameGeometry(vid));
    }

    /// The engine places only the windows in view again when an output changes. The others stay on their output.
    void testSnappedWindowOnAHiddenWorkspaceStaysOnItsOutput()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-snaphidden")));
        const ViewId vid = f.openSnapped(RectI{600, 0, 600, 800});
        QVERIFY(vid.isValid());
        const WorkspaceId ws1 = f.comp.activeWorkspace();
        const WorkspaceId ws2 = f.comp.createWorkspace("second");
        QVERIFY(f.comp.activateWorkspace(ws2));
        QVERIFY(f.settle());
        QVERIFY(f.comp.resizeOutput(f.comp.views().hot(vid)->output, 800, 600, 1.0));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateWorkspace(ws1));
        QVERIFY(f.settle());
        const RectI frame = f.comp.viewFrameGeometry(vid);
        QCOMPARE(frame.intersected(RectI{0, 0, 800, 600}), frame);
    }

    /// A window on every workspace has its zone on one of them. The border changes with the workspace, and the frame
    /// does not.
    void testStickySnappedWindowKeepsItsFrame()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-snapsticky")));
        // The left zone of the layout. The engine gives the window this place on each return.
        const RectI frame{8, 8, 388, 784};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        const WorkspaceId ws1 = f.comp.activeWorkspace();
        const WorkspaceId ws2 = f.comp.createWorkspace("second");
        QVERIFY(f.comp.setViewSticky(vid, true));
        QVERIFY(f.settle());
        for (const WorkspaceId ws : {ws2, ws1, ws2, ws1}) {
            QVERIFY(f.comp.activateWorkspace(ws));
            QVERIFY(f.settle());
            QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
            QCOMPARE(f.comp.isViewTiled(vid), ws == ws1);
            QCOMPARE(f.comp.views().hot(vid)->geometry.x - frame.x, ws == ws1 ? 2 : 1);
        }
    }

    /// The engine keeps the zone of a window when the user turns the placement off. The window floats then, and it has
    /// the frame of a floating window until snapping runs again.
    void testZoneWithoutSnappingGivesNoTileFrame_data()
    {
        QTest::addColumn<QString>("way");
        QTest::newRow("the workspace is off") << QStringLiteral("workspace");
        QTest::newRow("snapping is off") << QStringLiteral("setting");
        QTest::newRow("snapping is off on the screen") << QStringLiteral("screen");
        QTest::newRow("a rule turns snapping off") << QStringLiteral("rule");
    }
    void testZoneWithoutSnappingGivesNoTileFrame()
    {
        QFETCH(QString, way);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-snapoff")));
        const RectI frame{0, 0, 600, 800};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        auto* const settings = f.placement->runtime()->settings();
        const auto disableScreen = [&](bool off) {
            settings->setDisabledMonitors(PhosphorZones::AssignmentEntry::Snapping,
                                          off ? QStringList{QStringLiteral("OUT-1")} : QStringList{});
            return true;
        };
        auto* const rules = f.placement->runtime()->ruleService();
        const QString rulesOn = rules->getAllRules();
        QString rulesOff;
        if (way == QLatin1String("rule")) {
            disableScreen(true);
            rulesOff = rules->getAllRules();
            disableScreen(false);
            QVERIFY(rulesOff != rulesOn);
            QVERIFY(f.settle());
            QVERIFY(f.comp.isViewTiled(vid));
        }
        const auto setSnapping = [&](bool on) {
            if (way == QLatin1String("screen")) {
                return disableScreen(!on);
            }
            if (way == QLatin1String("rule")) {
                return rules->setAllRules(on ? rulesOn : rulesOff);
            }
            if (way == QLatin1String("workspace")) {
                return f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                                     on ? WorkspaceLayoutMode::Snap : WorkspaceLayoutMode::Off);
            }
            // With snapping off, the screen would take the next mode that the settings allow.
            settings->setAutotileEnabled(false);
            settings->setScrollingEnabled(false);
            settings->setSnappingEnabled(on);
            return true;
        };
        QVERIFY(setSnapping(false));
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
        QCOMPARE(f.comp.views().hot(vid)->geometry.x, 1);
        QVERIFY(setSnapping(true));
        QVERIFY(f.settle());
        QVERIFY(
            !f.placement->runtime()->windowTracker()->getZoneForWindow(f.placement->canonicalIdForView(vid)).isEmpty());
        QVERIFY(f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.views().hot(vid)->geometry.x - f.comp.viewFrameGeometry(vid).x, 2);
    }

    /// A hidden maximized tab of a floating group shows after the group gets a zone. Its place gets the border once.
    void testMaximizedTabOfASnappedGroupKeepsItsPlace()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-snapmaxtab")));
        const RectI frame{8, 8, 388, 784};
        const QString zone = f.assignColumns();
        QVERIFY(!zone.isEmpty());
        std::array<ViewId, 2> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.snapmaxtab", 300, 200));
            views[i] = f.comp.stackingOrder().back();
            f.comp.setViewServerDecorations(views[i], true);
        }
        const TabGroupId group = f.comp.createTabGroup(views[0]);
        QVERIFY(f.comp.addViewToTabGroup(group, views[1]));
        QVERIFY(f.comp.activateTabInGroup(group, views[1]));
        QVERIFY(f.comp.setViewMaximized(views[1], true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateTabInGroup(group, views[0]));
        QVERIFY(f.settle());
        f.placement->runtime()->windowTracker()->snapEngine()->commitSnap(f.placement->canonicalIdForView(views[0]),
                                                                          zone, QStringLiteral("OUT-1"));
        QVERIFY(f.comp.setViewGeometry(views[0], f.comp.frameToContentGeometry(views[0], frame)));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateTabInGroup(group, views[1]));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(views[1], false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(views[1]), frame);
    }

    /// The managed screens are those of the workspace in view. A window of the other workspace has no part in it.
    void testWorkspaceSwitchKeepsAHiddenWindow_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::newRow("tiling") << false;
        QTest::newRow("scrolling") << true;
    }
    void testWorkspaceSwitchKeepsAHiddenWindow()
    {
        QFETCH(bool, scrolling);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hiddenfit")));
        f.step = 10;
        QVERIFY(f.open(0, "app.hiddenfit", 800, 600));
        const ViewId vid = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(vid, true);
        QVERIFY(f.settle());
        const WorkspaceId first = f.comp.activeWorkspace();
        const WorkspaceId second = f.comp.createWorkspace("second");
        QVERIFY(f.comp.setWorkspaceLayoutMode(second,
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile));
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));
        const RectI before = f.comp.views().hot(vid)->geometry;
        const auto sawOneSize = [&f] {
            const auto& log = f.windows[0].configureLog;
            return std::all_of(log.cbegin(), log.cend(), [&log](const auto& configure) {
                return configure.width == log.front().width && configure.height == log.front().height;
            });
        };
        f.windows[0].configureLog.clear();
        for (int trip = 0; trip < 3; ++trip) {
            QVERIFY(f.comp.activateWorkspace(second));
            QVERIFY(f.settle());
            QCOMPARE(f.comp.views().hot(vid)->geometry, before);
            QVERIFY(f.comp.activateWorkspace(first));
            QVERIFY(f.settle());
            QCOMPARE(f.comp.views().hot(vid)->geometry, before);
        }

        // The hidden window gets another workspace while the tiled one shows.
        const WorkspaceId third = f.comp.createWorkspace("third");
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateWorkspace(second));
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToWorkspace(vid, third));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.activeWorkspace(), second);
        QCOMPARE(f.comp.views().hot(vid)->geometry, before);
        QVERIFY(f.comp.activateWorkspace(third));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(vid)->geometry, before);
        QVERIFY(sawOneSize());
    }

    /// A tag view shows a window in a zone of another workspace, and the user turns snapping off.
    void testWindowOfATagViewFollowsSnapping()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tagzone")));
        const RectI frame{8, 8, 588, 784};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        const std::array<std::string, 1> tags{"look"};
        QVERIFY(f.comp.setViewTags(vid, tags));
        QVERIFY(f.comp.activateWorkspace(f.comp.createWorkspace("second")));
        QVERIFY(f.comp.setActiveTags(tags));
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewVisibleOnActiveWorkspace(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
        // With snapping off, the screen would take the next mode that the settings allow.
        f.placement->runtime()->settings()->setAutotileEnabled(false);
        f.placement->runtime()->settings()->setScrollingEnabled(false);
        f.placement->runtime()->settings()->setSnappingEnabled(false);
        QVERIFY(f.settle());
        QVERIFY(
            !f.placement->runtime()->windowTracker()->getZoneForWindow(f.placement->canonicalIdForView(vid)).isEmpty());
        QVERIFY(!f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
    }

    /// The first tab holds the zone of the group. The group goes to another output while another tab shows, and leaves
    /// the zone. Then the first tab shows again.
    void testTabThatLosesItsZoneFillsTheGroup_data()
    {
        QTest::addColumn<bool>("maximized");
        QTest::addColumn<bool>("shownTabLeaves");
        QTest::addColumn<bool>("zoneIsLate");
        QTest::newRow("normal") << false << false << false;
        QTest::newRow("maximized") << true << false << false;
        QTest::newRow("the shown tab leaves") << false << true << false;
        // The engine takes the zone while the first tab gets its place.
        QTest::newRow("normal, late zone") << false << false << true;
        QTest::newRow("maximized, late zone") << true << false << true;
        QTest::newRow("the shown tab leaves, late zone") << false << true << true;
    }
    void testTabThatLosesItsZoneFillsTheGroup()
    {
        QFETCH(bool, maximized);
        QFETCH(bool, shownTabLeaves);
        QFETCH(bool, zoneIsLate);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-lostzone")));
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        // The controller collects the crossings for a short time after a new output.
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        const ViewId first = f.openSnapped(RectI{8, 8, 588, 784});
        QVERIFY(first.isValid());
        const QString zone =
            f.placement->runtime()->windowTracker()->getZoneForWindow(f.placement->canonicalIdForView(first));
        const TabGroupId group = f.comp.createTabGroup(first);
        ViewId shown;
        for (std::size_t i = 1; i < 3; ++i) {
            QVERIFY(f.open(i, "app.lostzone", 300, 200));
            shown = f.comp.stackingOrder().back();
            f.comp.setViewServerDecorations(shown, true);
            QVERIFY(f.comp.addViewToTabGroup(group, shown));
            QVERIFY(f.settle());
        }
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(first, true));
            QVERIFY(f.settle());
        }
        QVERIFY(f.comp.activateTabInGroup(group, shown));
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToOutput(shown, out2));
        QVERIFY(f.settle());
        QVERIFY(f.comp.views().hot(first)->output != out2);
        const auto zoneOfFirst = [&] {
            return f.placement->runtime()->windowTracker()->getZoneForWindow(f.placement->canonicalIdForView(first));
        };
        QCOMPARE(zoneOfFirst(), QString());
        QVERIFY(!f.comp.isViewTiled(shown));
        if (zoneIsLate) {
            f.placement->runtime()->windowTracker()->snapEngine()->commitSnap(f.placement->canonicalIdForView(first),
                                                                              zone, QStringLiteral("OUT-1"));
            QVERIFY(f.settle());
            QVERIFY(f.comp.isViewTiled(shown));
        }
        const RectI place = f.comp.viewFrameGeometry(shown);

        if (shownTabLeaves) {
            QVERIFY(f.comp.removeViewFromTabGroup(shown));
        } else {
            QVERIFY(f.comp.activateTabInGroup(group, first));
        }
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(first)->output, out2);
        QCOMPARE(zoneOfFirst(), QString());
        QVERIFY(!f.comp.isViewTiled(first));
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(first, false));
            QVERIFY(f.settle());
        }
        QCOMPARE(f.comp.viewFrameGeometry(first), place);
    }

    /// Snapping is off on the first screen. A group goes to a zone of the second one, and then its hidden tab shows.
    void testTabThatShowsInAZoneFillsIt_data()
    {
        QTest::addColumn<bool>("maximized");
        QTest::newRow("normal") << false;
        QTest::newRow("maximized") << true;
    }
    void testTabThatShowsInAZoneFillsIt()
    {
        QFETCH(bool, maximized);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zonetab")));
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        f.placement->runtime()->settings()->setDisabledMonitors(PhosphorZones::AssignmentEntry::Snapping,
                                                                {QStringLiteral("OUT-1")});
        const QString zone = f.assignColumns(QStringLiteral("OUT-2"));
        QVERIFY(!zone.isEmpty());
        std::array<ViewId, 2> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.zonetab", 300, 200));
            views[i] = f.comp.stackingOrder().back();
            f.comp.setViewServerDecorations(views[i], true);
            QVERIFY(f.comp.setViewGeometry(views[i], RectI{100, 100, 300, 200}));
            QVERIFY(f.settle());
        }
        const TabGroupId group = f.comp.createTabGroup(views[0]);
        QVERIFY(f.comp.addViewToTabGroup(group, views[1]));
        QVERIFY(f.comp.activateTabInGroup(group, views[1]));
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(views[1], true));
        }
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateTabInGroup(group, views[0]));
        QVERIFY(f.settle());
        QVERIFY(f.comp.views().hot(views[1])->output != out2);

        const RectI frame{1208, 8, 488, 684};
        f.placement->runtime()->windowTracker()->snapEngine()->commitSnap(f.placement->canonicalIdForView(views[0]),
                                                                          zone, QStringLiteral("OUT-2"));
        QVERIFY(f.comp.setViewGeometry(views[0], f.comp.frameToContentGeometry(views[0], frame)));
        QVERIFY(f.settle());
        QCoreApplication::processEvents();
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(views[0]));
        const RectI place = f.comp.viewFrameGeometry(views[0]);

        f.windows[1].configureLog.clear();
        QVERIFY(f.comp.activateTabInGroup(group, views[1]));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(views[1])->output, out2);
        // The client gets the size for the border of the zone at once.
        QVERIFY(!f.windows[1].configureLog.empty());
        for (const auto& configure : f.windows[1].configureLog) {
            QCOMPARE(configure.width, f.windows[1].lastConfigureWidth);
            QCOMPARE(configure.height, f.windows[1].lastConfigureHeight);
        }
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(views[1], false));
            QVERIFY(f.settle());
        }
        QVERIFY(f.comp.isViewTiled(views[1]));
        QCOMPARE(f.comp.viewFrameGeometry(views[1]), place);
    }

    /// The engine gives a window a zone and then its geometry. The client gets one size, and the frame fills the zone,
    /// also when the window comes from an output without snapping.
    void testSnapSendsOneSize_data()
    {
        QTest::addColumn<QString>("screen");
        QTest::addColumn<bool>("maximized");
        QTest::newRow("on its output") << QStringLiteral("OUT-1") << false;
        QTest::newRow("on another output") << QStringLiteral("OUT-2") << false;
        QTest::newRow("a maximized window on its output") << QStringLiteral("OUT-1") << true;
    }
    void testSnapSendsOneSize()
    {
        QFETCH(QString, screen);
        QFETCH(bool, maximized);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-onesize")));
        QVERIFY(f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0}).isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        if (screen == QStringLiteral("OUT-2")) {
            f.placement->runtime()->settings()->setDisabledMonitors(PhosphorZones::AssignmentEntry::Snapping,
                                                                    {QStringLiteral("OUT-1")});
        }
        const QString zone = f.assignColumns(screen);
        QVERIFY(!zone.isEmpty());
        QVERIFY(f.open(0, "app.onesize", 300, 200));
        const ViewId vid = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(vid, true);
        QVERIFY(f.comp.setViewGeometry(vid, RectI{100, 100, 300, 200}));
        QVERIFY(!maximized || f.comp.setViewMaximized(vid, true));
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));

        f.windows[0].configureLog.clear();
        f.placement->runtime()->snapService()->moveWindowToZoneOnScreen(f.placement->canonicalIdForView(vid), zone,
                                                                        screen);
        QVERIFY(f.settle());
        if (!maximized) {
            QVERIFY(!f.windows[0].configureLog.empty());
            for (const auto& configure : f.windows[0].configureLog) {
                QCOMPARE(configure.width, f.windows[0].lastConfigureWidth);
                QCOMPARE(configure.height, f.windows[0].lastConfigureHeight);
            }
        } else if (f.comp.isViewMaximized(vid)) {
            QVERIFY(f.comp.setViewMaximized(vid, false));
            QVERIFY(f.settle());
        }
        QVERIFY(f.comp.isViewTiled(vid));
        const QRect rect = f.placement->runtime()->windowTracker()->zoneGeometryRect(zone, screen);
        QCOMPARE(f.comp.viewFrameGeometry(vid), (RectI{rect.x(), rect.y(), rect.width(), rect.height()}));
    }

    /// A workspace changes from snapping to tiling. The window in a zone goes to its tile with one size.
    void testZoneThatBecomesATileSendsOneSize_data()
    {
        QTest::addColumn<bool>("byRule");
        QTest::newRow("assignment") << false;
        QTest::newRow("rule") << true;
    }
    void testZoneThatBecomesATileSendsOneSize()
    {
        QFETCH(bool, byRule);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zonetotile")));
        const ViewId vid = f.openSnapped(RectI{8, 8, 388, 784});
        QVERIFY(vid.isValid());
        auto* const rules = f.placement->runtime()->ruleService();
        const QString snaps = rules->getAllRules();
        auto* const layouts = f.placement->runtime()->layoutService();
        const auto tile = [&]() {
            layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 1, QString(),
                                        QStringLiteral("p6-test-split"));
        };
        if (byRule) {
            tile();
            const QString tiles = rules->getAllRules();
            QVERIFY(tiles != snaps);
            QVERIFY(rules->setAllRules(snaps));
            QVERIFY(f.settle());
            QVERIFY(f.comp.views().hot(vid)->hasZoneFrame);
            QCOMPARE(f.comp.viewFrameGeometry(vid), (RectI{8, 8, 388, 784}));
            f.windows[0].configureLog.clear();
            QVERIFY(rules->setAllRules(tiles));
        } else {
            f.windows[0].configureLog.clear();
            tile();
            layouts->applyAssignmentChanges();
        }
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), (RectI{0, 0, 1200, 800}));
        QVERIFY(!f.windows[0].configureLog.empty());
        for (const auto& configure : f.windows[0].configureLog) {
            QCOMPARE(configure.width, f.windows[0].lastConfigureWidth);
            QCOMPARE(configure.height, f.windows[0].lastConfigureHeight);
        }
    }

    /// The placement of a hidden workspace goes off and on while a tiled workspace shows. The window keeps its frame.
    void testHiddenZoneFollowsItsWorkspace()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hiddenzone")));
        const RectI frame{8, 8, 388, 784};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        const WorkspaceId first = f.comp.activeWorkspace();
        const WorkspaceId second = f.comp.createWorkspace("second");
        QVERIFY(f.comp.setWorkspaceLayoutMode(second, WorkspaceLayoutMode::Autotile));
        for (const bool on : {false, true}) {
            QVERIFY(f.comp.activateWorkspace(second));
            QVERIFY(f.settle());
            QVERIFY(f.comp.setWorkspaceLayoutMode(first, on ? WorkspaceLayoutMode::Snap : WorkspaceLayoutMode::Off));
            QVERIFY(f.settle());
            QVERIFY(f.comp.activateWorkspace(first));
            QVERIFY(f.settle());
            QCOMPARE(f.comp.isViewTiled(vid), on);
            QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
        }
    }

    /// The user chooses tiling without an algorithm. The engine lets the window go, and its frame is that of a free
    /// one.
    void testZoneWithoutAnAlgorithmGivesNoTileFrame()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zonenone")));
        const RectI frame{8, 8, 388, 784};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        auto* const layouts = f.placement->runtime()->layoutService();
        layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 1, QString(), QStringLiteral("none"));
        layouts->applyAssignmentChanges();
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
    }

    /// A window in a zone unmaps. It has no zone when it maps again, and its place keeps its frame.
    void testUnmappedWindowLeavesTheFrameOfItsZone_data()
    {
        QTest::addColumn<bool>("maximized");
        QTest::newRow("normal") << false;
        QTest::newRow("maximized") << true;
    }
    void testUnmappedWindowLeavesTheFrameOfItsZone()
    {
        QFETCH(bool, maximized);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zoneunmap")));
        const RectI frame{8, 8, 388, 784};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        QVERIFY(f.comp.views().hot(vid)->hasZoneFrame);
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(vid, true));
            QVERIFY(f.settle());
        }
        wl_surface_attach(f.windows[0].surface, nullptr, 0, 0);
        wl_surface_commit(f.windows[0].surface);
        f.client.pump(f.comp);
        QVERIFY(f.comp.views().alive(vid));
        QVERIFY(!f.comp.views().hot(vid)->mapped);
        QVERIFY(!f.comp.views().hot(vid)->hasZoneFrame);
        QVERIFY(!f.comp.isViewMaximized(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
    }

    /// An X11 window in a zone unmaps. The client gets the size without the frame of the zone, for its next map.
    /// It gets no size over its maximum.
    void testUnmappedX11WindowLeavesTheFrameOfItsZone_data()
    {
        QTest::addColumn<int>("maxWidth");
        QTest::newRow("free size") << 0;
        QTest::newRow("maximum") << 384;
    }
    void testUnmappedX11WindowLeavesTheFrameOfItsZone()
    {
        QFETCH(int, maxWidth);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zonex11unmap")));
        const QString zone = f.assignColumns();
        QVERIFY(!zone.isEmpty());
        const RectI frame{8, 8, 388, 784};
        ViewSizeHints hints;
        hints.maxWidth = maxWidth;
        const ViewId vid =
            f.comp.createXwaylandView(SurfaceId{}, RectI{100, 100, 300, 200}, "Snapped", "org.test.snapped", hints);
        f.comp.setViewServerDecorations(vid, true);
        f.comp.setXwaylandViewMapped(vid, true);
        QVERIFY(f.settle());
        f.placement->runtime()->windowTracker()->snapEngine()->commitSnap(f.placement->canonicalIdForView(vid), zone,
                                                                          QStringLiteral("OUT-1"));
        QVERIFY(f.comp.setViewGeometry(vid, f.comp.frameToContentGeometry(vid, frame)));
        QVERIFY(f.settle());
        QVERIFY(f.comp.views().hot(vid)->hasZoneFrame);
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
        RectI asked;
        XwaylandHooks hooks;
        hooks.userData = &asked;
        hooks.onViewConfigure = [](void* userData, ViewId, const RectI& geometry, bool) {
            *static_cast<RectI*>(userData) = geometry;
        };
        f.comp.setXwaylandHooks(hooks);
        const auto unhook = qScopeGuard([&f]() {
            f.comp.setXwaylandHooks(XwaylandHooks{});
        });
        f.comp.setXwaylandViewMapped(vid, false);
        QVERIFY(!f.comp.views().hot(vid)->hasZoneFrame);
        QCOMPARE(f.comp.viewFrameGeometry(vid), (RectI{8, 8, maxWidth > 0 ? 386 : 388, 784}));
        QCOMPARE(asked, f.comp.views().hot(vid)->geometry);
    }

    /// A window unmaps before it draws the size of its first zone. It keeps the frame that the zone gave it.
    void testWindowUnmapsBeforeItFillsItsZone_data()
    {
        QTest::addColumn<bool>("maximized");
        QTest::newRow("normal") << false;
        QTest::newRow("maximized") << true;
    }
    void testWindowUnmapsBeforeItFillsItsZone()
    {
        QFETCH(bool, maximized);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zoneopenunmap")));
        const QString zone = f.assignColumns();
        QVERIFY(!zone.isEmpty() && f.open(0, "app.openunmap", 300, 200));
        const ViewId vid = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(vid, true);
        QVERIFY(f.settle());
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(vid, true));
            QVERIFY(f.settle());
        }
        f.placement->runtime()->snapService()->moveWindowToZoneOnScreen(f.placement->canonicalIdForView(vid), zone,
                                                                        QStringLiteral("OUT-1"));
        QCoreApplication::processEvents();
        const LayoutTransactionEntry* const entry = f.comp.layoutTransactions().entryFor(vid);
        QVERIFY(entry != nullptr);
        const RectI frame = entry->placeFrame;
        QVERIFY(!frame.isEmpty());
        QVERIFY(f.comp.views().hot(vid)->hasZoneFrame);
        wl_surface_attach(f.windows[0].surface, nullptr, 0, 0);
        wl_surface_commit(f.windows[0].surface);
        f.client.pump(f.comp);
        QVERIFY(!f.comp.views().hot(vid)->mapped);
        QVERIFY(!f.comp.views().hot(vid)->hasZoneFrame);
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
    }

    /// Two sessions never use one window ID twice. The engine and the saved projects find a window by it.
    void testWindowIdsOfTwoSessionsDiffer()
    {
        std::set<std::string> ids;
        for (int start = 0; start < 2; ++start) {
            ModeFixture f;
            QVERIFY(f.init(QStringLiteral("phosphor-test-p6-sessionids")));
            QVERIFY(f.open(0, "app.first", 300, 200));
            const ViewCold* const vc = f.comp.views().cold(f.comp.stackingOrder().back());
            QVERIFY(vc != nullptr);
            QVERIFY2(vc->stableId.starts_with("phosphor-view-"), vc->stableId.c_str());
            QVERIFY2(ids.insert(vc->stableId).second, vc->stableId.c_str());
            // The foreign toplevel protocols allow 32 bytes for an identifier.
            QVERIFY(vc->stableId.size() <= 32);
            QCOMPARE(f.comp.viewIdFromStableId(vc->stableId), f.comp.stackingOrder().back());
        }
    }

    /// The first window of a session is of another application than the first one of the last session. It does not
    /// take the place of that window. The application itself gets its place back.
    void testAnOldPlaceGoesToItsApplication()
    {
        const RectI place{420, 160, 640, 420};
        QByteArray session;
        {
            ModeFixture f;
            QVERIFY(f.init(QStringLiteral("phosphor-test-p6-sessionapps")));
            f.chooseTiling(1, /*forTheSession=*/false);
            QVERIFY(f.open(0, "app.first", 300, 200));
            const ViewId vid = f.comp.stackingOrder().back();
            f.floatWindow(vid);
            QVERIFY(f.settle());
            QVERIFY(f.moveWindowTo(vid, place));
            session = f.endSession();
        }
        // The file of a version whose IDs start again in each session.
        QJsonArray records = ModeFixture::recordsOf(session, QStringLiteral("app.first"));
        QCOMPARE(records.size(), 1);
        const QString oldId = records.at(0).toObject().value(QLatin1String("windowId")).toString();
        QVERIFY2(!oldId.isEmpty(), session.constData());
        session.replace(oldId.section(QLatin1Char('|'), -1).toUtf8(), "phosphor-view-1");
        QJsonObject root = QJsonDocument::fromJson(session).object();
        QJsonObject tracking = root.value(QLatin1String("WindowTracking")).toObject();
        tracking.insert(QStringLiteral("ManagedFrames"),
                        QJsonObject{{QStringLiteral("phosphor-view-1"), QJsonArray{0, 0, 300, 200}}});
        root.insert(QStringLiteral("WindowTracking"), tracking);
        session = QJsonDocument(root).toJson();

        ModeFixture f;
        f.session = session;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-sessionapps")));
        f.chooseTiling(1, /*forTheSession=*/false);
        QVERIFY(f.open(0, "app.second", 300, 200));
        const ViewId second = f.comp.stackingOrder().back();
        QVERIFY2(!f.comp.views().hot(second)->floating, "the window took the place of another application");
        QVERIFY(f.open(1, "app.first", 300, 200));
        const ViewId first = f.comp.stackingOrder().back();
        QVERIFY(f.comp.views().hot(first)->floating);
        QCOMPARE(f.comp.viewFrameGeometry(first), place);
        const QByteArray next = f.endSession();
        QVERIFY2(!next.contains("phosphor-view-1\""), next.constData());
        QCOMPARE(ModeFixture::recordsOf(next, QStringLiteral("app.first")).size(), 1);
    }

    /// The engine forgets a window that closed without a notice when the first window opens. A window that opens
    /// again in the session gets its place back, and it does not take another one.
    void testTheFirstWindowEndsTheEntriesOfClosedOnes()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-sessionprune")));
        f.chooseTiling(1, /*forTheSession=*/false);
        auto* const tracker = f.placement->runtime()->windowTracker();
        const QString gone = QStringLiteral("phosphor-view-gone");
        f.reportWindow(gone);
        QVERIFY(tracker->frameGeometry(gone).isValid());

        QVERIFY(f.open(0, "app.first", 300, 200));
        const ViewId first = f.comp.stackingOrder().back();
        QVERIFY2(!tracker->frameGeometry(gone).isValid(), "the entry of a closed window stays");
        f.floatWindow(first);
        QVERIFY(f.settle());
        const RectI place{420, 160, 640, 420};
        QVERIFY(f.moveWindowTo(first, place));

        QVERIFY(f.open(1, "app.second", 300, 200));
        f.windows[0].destroy();
        QVERIFY(f.settle());
        QVERIFY(f.open(2, "app.first", 300, 200));
        const ViewId again = f.comp.stackingOrder().back();
        QVERIFY(f.comp.views().hot(again)->floating);
        QCOMPARE(f.comp.viewFrameGeometry(again), place);

        // The next session: the engine forgets the closed window before it places the first one.
        ModeFixture next;
        next.session = f.endSession();
        QVERIFY(next.init(QStringLiteral("phosphor-test-p6-sessionprune")));
        next.chooseTiling(1, /*forTheSession=*/false);
        auto* const nextTracker = next.placement->runtime()->windowTracker();
        next.reportWindow(gone);
        QList<bool> goneWhenPlaced;
        connect(nextTracker, &PhosphorEngineRuntime::WindowTracker::applyGeometryRequested, nextTracker,
                [&goneWhenPlaced, nextTracker, gone]() {
                    goneWhenPlaced.append(!nextTracker->frameGeometry(gone).isValid());
                });
        QVERIFY(next.open(0, "app.first", 300, 200));
        QVERIFY(!goneWhenPlaced.isEmpty());
        QVERIFY2(!goneWhenPlaced.contains(false), "the engine placed the window before it forgot the closed one");
    }

    /// Placement starts again with an open window, so the engine knows the open windows at once.
    void testAStartWithOpenWindowsEndsTheEntriesOfClosedOnes()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-startprune")));
        QVERIFY(f.open(0, "app.first", 300, 200));
        f.placement->stop();
        QFile file(f.sessionPath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
        file.close();
        QJsonObject tracking = root.value(QLatin1String("WindowTracking")).toObject();
        tracking.insert(QStringLiteral("ManagedFrames"),
                        QJsonObject{{QStringLiteral("phosphor-view-1"), QJsonArray{0, 0, 300, 200}}});
        root.insert(QStringLiteral("WindowTracking"), tracking);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QVERIFY(file.write(QJsonDocument(root).toJson()) > 0);
        file.close();
        QVERIFY(f.placement->start());
        const QByteArray next = f.endSession();
        QVERIFY2(!next.contains("phosphor-view-1\""), next.constData());
    }

    /// A second window of an application that a rule floats gets the size of the first one, and nothing less.
    void testAWindowThatARuleFloatsGetsTheWholeSize()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-rulefloatsize")));
        f.chooseTiling(1, /*forTheSession=*/true);
        PhosphorRules::Rule rule;
        rule.id = QUuid::createUuid();
        rule.name = QStringLiteral("float");
        rule.match = PhosphorRules::MatchExpression::makeLeaf(
            PhosphorRules::Field::AppId, PhosphorRules::Operator::Equals, QVariant(QStringLiteral("app.free")));
        rule.actions = {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::Float), {}}};
        PhosphorRules::RuleSet rules;
        (void)rules.setRules({rule});
        QVERIFY(f.placement->runtime()->ruleService()->setAllRules(
            QString::fromUtf8(QJsonDocument(rules.toJson()).toJson(QJsonDocument::Compact))));
        QVERIFY(f.settle());
        const RectI place{420, 160, 640, 420};
        for (std::size_t i = 0; i < 2; ++i) {
            TestToplevel& w = f.windows[i];
            QVERIFY(w.createUnmapped(f.client, f.comp, "app.free", "app.free"));
            const ViewId vid = f.comp.stackingOrder().back();
            f.comp.setViewServerDecorations(vid, true);
            QVERIFY(w.commitSize(f.client, f.comp, 500, 300, w.lastConfigureSerial));
            QVERIFY(f.settle());
            QVERIFY(f.comp.views().hot(vid)->floating);
            if (i == 0) {
                QVERIFY(f.moveWindowTo(vid, place));
                // The engine takes the size of an open window from its record, which a save brings up to date.
                f.placement->runtime()->windowTracker()->saveStateNow();
            }
            const RectI frame = f.comp.viewFrameGeometry(vid);
            QCOMPARE(QSize(frame.width, frame.height), QSize(place.width, place.height));
        }
    }

    /// An application has two windows. The user makes one float and does not move it. After each restart, one floats
    /// and one is a tile. The windows of one application look the same to the engine, so it can be the other one.
    void testAFloatThatNeverMovedStaysOverRestarts_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::addColumn<int>("floated");
        QTest::addColumn<bool>("tiledAgain");
        QTest::addColumn<int>("floating");
        for (const bool scrolling : {false, true}) {
            const char* const mode = scrolling ? "scrolling" : "tiling";
            QTest::addRow("%s, the first window floats", mode) << scrolling << 0 << false << 1;
            QTest::addRow("%s, the second window floats", mode) << scrolling << 1 << false << 1;
            QTest::addRow("%s, tiled again before the end", mode) << scrolling << 0 << true << 0;
            QTest::addRow("%s, the second one tiled again", mode) << scrolling << 1 << true << 0;
        }
    }
    void testAFloatThatNeverMovedStaysOverRestarts()
    {
        QFETCH(const bool, scrolling);
        QFETCH(const int, floated);
        QFETCH(const bool, tiledAgain);
        QFETCH(const int, floating);
        QByteArray session;
        for (int start = 0; start < 3; ++start) {
            ModeFixture f;
            f.session = session;
            QVERIFY(f.init(QStringLiteral("phosphor-test-p6-sessionunmoved")));
            if (scrolling) {
                auto* const layouts = f.placement->runtime()->layoutService();
                layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 2, QString(), QString());
                layouts->applyAssignmentChanges();
            } else {
                f.chooseTiling(1, /*forTheSession=*/false);
            }
            std::array<ViewId, 2> views;
            for (std::size_t i = 0; i < views.size(); ++i) {
                QVERIFY(f.open(i, "app.twice", 300, 200));
                views[i] = f.comp.stackingOrder().back();
            }
            if (start == 0) {
                const ViewId chosen = views[static_cast<std::size_t>(floated)];
                f.floatWindow(chosen);
                QVERIFY(f.settle());
                QVERIFY(f.comp.views().hot(chosen)->floating);
                if (tiledAgain) {
                    f.placement->runtime()->windowTracker()->saveStateNow();
                    f.placement->runtime()->windowTracker()->setWindowFloating(f.placement->canonicalIdForView(chosen),
                                                                               false);
                    QVERIFY(f.settle());
                }
            }
            int count = 0;
            for (const ViewId view : views) {
                const bool isFloating = f.comp.views().hot(view)->floating;
                QCOMPARE(f.comp.isViewTiled(view), !isFloating);
                count += isFloating ? 1 : 0;
            }
            QCOMPARE(count, floating);
            session = f.endSession();
        }
    }

    /// The application has one window, which floats and never moves.
    void testTheOnlyWindowFloatsAgainWithoutAPosition()
    {
        QByteArray session;
        for (int start = 0; start < 3; ++start) {
            ModeFixture f;
            f.session = session;
            QVERIFY(f.init(QStringLiteral("phosphor-test-p6-sessiononly")));
            f.chooseTiling(1, /*forTheSession=*/false);
            QVERIFY(f.open(0, "app.only", 300, 200));
            const ViewId vid = f.comp.stackingOrder().back();
            if (start == 0) {
                f.floatWindow(vid);
                QVERIFY(f.settle());
            }
            QVERIFY(f.comp.views().hot(vid)->floating);
            session = f.endSession();
        }
    }

    void testFloatingFrameStaysOverRestarts_data()
    {
        QTest::addColumn<bool>("hasTitleBar");
        QTest::newRow("with a title bar") << true;
        QTest::newRow("without a title bar") << false;
    }

    /// A floating window has the same frame after each restart.
    void testFloatingFrameStaysOverRestarts()
    {
        QFETCH(const bool, hasTitleBar);
        QByteArray session;
        RectI frame;
        for (int start = 0; start < 4; ++start) {
            ModeFixture f;
            f.session = session;
            QVERIFY(f.init(QStringLiteral("phosphor-test-p6-sessionframe")));
            f.chooseTiling(1, /*forTheSession=*/false);
            TestToplevel& w = f.windows[0];
            QVERIFY(w.createUnmapped(f.client, f.comp, "app.free", "app.free"));
            const ViewId vid = f.comp.stackingOrder().back();
            f.comp.setViewServerDecorations(vid, hasTitleBar);
            QVERIFY(w.commitSize(f.client, f.comp, 500, 300, w.lastConfigureSerial));
            QVERIFY(f.settle());
            QCOMPARE(f.comp.views().hot(vid)->geometry.y - f.comp.viewFrameGeometry(vid).y > 10, hasTitleBar);
            if (start == 0) {
                f.floatWindow(vid);
                QVERIFY(f.settle());
                frame = RectI{420, 160, 640, 420};
                QVERIFY(f.moveWindowTo(vid, frame));
            }
            QVERIFY(f.comp.views().hot(vid)->floating);
            QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
            session = f.endSession();
        }
    }

    /// A window gets its free place back and unmaps before it draws that size. It keeps the free place.
    void testWindowUnmapsBeforeItLeavesItsZone()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zoneleaveunmap")));
        const ViewId vid = f.openSnapped(RectI{8, 8, 388, 784});
        QVERIFY(vid.isValid());
        auto* const tracker = f.placement->runtime()->windowTracker();
        const QString id = f.placement->canonicalIdForView(vid);
        const RectI free{500, 100, 302, 240};
        tracker->snapEngine()->uncommitSnap(id);
        Q_EMIT tracker->applyGeometryRequested(id, free.x, free.y, free.width, free.height, QString(),
                                               QStringLiteral("OUT-1"), false, 0);
        QVERIFY(f.comp.layoutTransactions().entryFor(vid) != nullptr);
        QVERIFY(!f.comp.views().hot(vid)->hasZoneFrame);
        wl_surface_attach(f.windows[0].surface, nullptr, 0, 0);
        wl_surface_commit(f.windows[0].surface);
        f.client.pump(f.comp);
        QVERIFY(!f.comp.views().hot(vid)->mapped);
        QCOMPARE(f.comp.viewFrameGeometry(vid), free);
    }

    /// The first tab of a group in a zone unmaps while a resize of another window waits for it. It keeps the whole
    /// frame that the resize gave it, with the room of the chips.
    void testTabUnmapsDuringAResizeOfItsZone()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zonetabresize")));
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        const ViewId first = f.openSnapped(RectI{8, 8, 388, 784});
        QVERIFY(first.isValid());
        f.comp.setViewServerDecorations(first, false);
        QVERIFY(f.open(1, "app.second", 300, 200));
        const ViewId second = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(second, false);
        const TabGroupId group = f.comp.createTabGroup(first);
        QVERIFY(f.comp.addViewToTabGroup(group, second));
        QVERIFY(f.comp.activateTabInGroup(group, first));
        QVERIFY(f.settle());
        QVERIFY(f.comp.views().hot(first)->hasZoneFrame);
        RectI frame = f.comp.ownFrame(first);
        RectI content = f.comp.views().hot(first)->geometry;
        QVERIFY(content.y - frame.y > 30);
        frame.width -= 50;
        content.width -= 50;
        const LayoutTransactionTarget smaller{.view = first, .targetGeometry = content, .resizing = true};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&smaller, 1)) != 0);
        QVERIFY(f.comp.layoutTransactions().entryFor(first) != nullptr);
        wl_surface_attach(f.windows[0].surface, nullptr, 0, 0);
        wl_surface_commit(f.windows[0].surface);
        f.client.pump(f.comp);
        QVERIFY(!f.comp.views().hot(first)->mapped);
        QCOMPARE(f.comp.ownFrame(first), frame);
    }

    /// The first tab of a group is an X11 window without a title bar, and it unmaps. The client gets the room of the
    /// chips back, for its next map.
    void testUnmappedX11TabGetsTheRoomOfTheChips_data()
    {
        QTest::addColumn<bool>("inZone");
        QTest::newRow("free") << false;
        QTest::newRow("in a zone") << true;
    }
    void testUnmappedX11TabGetsTheRoomOfTheChips()
    {
        QFETCH(bool, inZone);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-zonex11tab")));
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        const QString zone = f.assignColumns();
        QVERIFY(!zone.isEmpty());
        std::array<ViewId, 2> tabs;
        for (ViewId& tab : tabs) {
            tab = f.comp.createXwaylandView(SurfaceId{}, RectI{100, 100, 300, 300}, "Tab", "org.test.tab",
                                            ViewSizeHints{});
            f.comp.setViewServerDecorations(tab, false);
            f.comp.setXwaylandViewMapped(tab, true);
        }
        QVERIFY(f.settle());
        if (inZone) {
            f.placement->runtime()->windowTracker()->snapEngine()->commitSnap(f.placement->canonicalIdForView(tabs[0]),
                                                                              zone, QStringLiteral("OUT-1"));
        }
        const TabGroupId group = f.comp.createTabGroup(tabs[0]);
        QVERIFY(f.comp.addViewToTabGroup(group, tabs[1]));
        QVERIFY(f.comp.activateTabInGroup(group, tabs[0]));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(tabs[0])->hasZoneFrame, inZone);
        const RectI frame = f.comp.ownFrame(tabs[0]);
        QVERIFY(f.comp.views().hot(tabs[0])->geometry.height < frame.height - 30);
        struct Asked
        {
            ViewId view;
            RectI geometry;
        } asked{.view = tabs[0], .geometry = {}};
        XwaylandHooks hooks;
        hooks.userData = &asked;
        hooks.onViewConfigure = [](void* userData, ViewId view, const RectI& geometry, bool) {
            if (auto* const last = static_cast<Asked*>(userData); last->view == view) {
                last->geometry = geometry;
            }
        };
        f.comp.setXwaylandHooks(hooks);
        const auto unhook = qScopeGuard([&f]() {
            f.comp.setXwaylandHooks(XwaylandHooks{});
        });
        f.comp.setXwaylandViewMapped(tabs[0], false);
        QCOMPARE(f.comp.ownFrame(tabs[0]), frame);
        QCOMPARE(asked.geometry, f.comp.views().hot(tabs[0])->geometry);
    }

    /// A maximized X11 window unmaps, and it stays maximized for its next map. It gets its area without the room of the
    /// chips. A layout that is open gives it its output, and a place outside of the outputs does not count.
    void testUnmappedX11WindowKeepsItsMaximizedArea_data()
    {
        QTest::addColumn<QString>("way");
        QTest::newRow("tab") << QStringLiteral("tab");
        QTest::newRow("open layout on another output") << QStringLiteral("other");
        QTest::newRow("open layout without a place") << QStringLiteral("other, no place");
        QTest::newRow("open layout off the screen") << QStringLiteral("parked");
    }
    void testUnmappedX11WindowKeepsItsMaximizedArea()
    {
        QFETCH(QString, way);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-x11maxunmap")));
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        const OutputId first = f.comp.primaryOutput();
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QVERIFY(f.open(0, "app.waits", 300, 200));
        const ViewId waits = f.comp.stackingOrder().back();
        std::array<ViewId, 2> tabs;
        for (ViewId& tab : tabs) {
            tab = f.comp.createXwaylandView(SurfaceId{}, RectI{100, 100, 300, 300}, "Tab", "org.test.tab",
                                            ViewSizeHints{});
            f.comp.setViewServerDecorations(tab, false);
            f.comp.setXwaylandViewMapped(tab, true);
        }
        const ViewId vid = tabs[0];
        QVERIFY(f.comp.setViewMaximized(vid, true));
        QVERIFY(f.settle());
        RectI area = f.comp.views().hot(vid)->geometry;

        struct Asked
        {
            ViewId view;
            RectI geometry;
        } asked{.view = vid, .geometry = area};
        XwaylandHooks hooks;
        hooks.userData = &asked;
        hooks.onViewConfigure = [](void* userData, ViewId view, const RectI& geometry, bool) {
            if (auto* const last = static_cast<Asked*>(userData); last->view == view) {
                last->geometry = geometry;
            }
        };
        f.comp.setXwaylandHooks(hooks);
        const auto unhook = qScopeGuard([&f]() {
            f.comp.setXwaylandHooks(XwaylandHooks{});
        });
        OutputId output = first;
        if (way != QStringLiteral("tab")) {
            LayoutTransactionTarget target{.view = vid,
                                           .targetGeometry = {0, 5000, 600, 800},
                                           .placeFrame = {0, 5000, 600, 800},
                                           .output = first};
            if (way.startsWith(QStringLiteral("other"))) {
                output = second;
                area = RectI{1200, 0, 1000, 700};
                target.targetGeometry = area;
                target.placeFrame = way == QStringLiteral("other") ? RectI{1300, 50, 300, 300} : RectI{};
                target.output = {};
            }
            // The other window does not answer, so the layout stays open.
            const std::array<LayoutTransactionTarget, 2> targets{
                target,
                LayoutTransactionTarget{.view = waits,
                                        .targetGeometry = {0, 0, 500, 700},
                                        .placeFrame = {0, 0, 500, 700}},
            };
            QVERIFY(f.comp.beginLayoutTransaction(targets) != 0);
            QVERIFY(f.comp.layoutTransactions().entryFor(vid) != nullptr);
            QCOMPARE(asked.geometry, target.targetGeometry);
        } else {
            const TabGroupId group = f.comp.createTabGroup(vid);
            QVERIFY(f.comp.addViewToTabGroup(group, tabs[1]));
            QVERIFY(f.comp.activateTabInGroup(group, vid));
            QVERIFY(f.settle());
            QVERIFY(f.comp.isViewMaximized(vid));
            QVERIFY(f.comp.views().hot(vid)->geometry.height < area.height - 30);
        }
        f.comp.setXwaylandViewMapped(vid, false);
        QVERIFY(f.comp.isViewMaximized(vid));
        QCOMPARE(f.comp.views().hot(vid)->output, output);
        QCOMPARE(f.comp.views().hot(vid)->geometry, area);
        QCOMPARE(asked.geometry, area);
        // The client answers the last configure, and the window manager reports the unmap again.
        f.comp.updateXwaylandViewGeometryFromClient(vid, asked.geometry);
        QCOMPARE(f.comp.views().hot(vid)->output, output);
        f.comp.setXwaylandViewMapped(vid, false);
        f.comp.setXwaylandViewMapped(vid, true);
        QCOMPARE(f.comp.views().hot(vid)->output, output);
        QCOMPARE(f.comp.views().hot(vid)->geometry, area);

        // The window goes back to a place on its output.
        QVERIFY(f.comp.setViewMaximized(vid, false));
        QCoreApplication::processEvents();
        QCOMPARE(f.comp.outputForFrame(f.comp.views().hot(vid)->geometry), output);
    }

    /// A maximized X11 window unmaps, and it stays maximized for its next map. Then it fills its area again, without
    /// the room of the chips. A layout that is open gives it its output, and a place outside of the outputs does not
    /// count.
    void testX11WindowFillsItsAreaWhenItMapsAgain_data()
    {
        QTest::addColumn<QString>("way");
        QTest::newRow("tab") << QStringLiteral("tab");
        QTest::newRow("open layout on another output") << QStringLiteral("other");
        QTest::newRow("open layout without a place") << QStringLiteral("other, no place");
        QTest::newRow("open layout off the screen") << QStringLiteral("parked");
        QTest::newRow("finished layout off the screen") << QStringLiteral("finished");
    }
    void testX11WindowFillsItsAreaWhenItMapsAgain()
    {
        QFETCH(QString, way);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-x11maxunmap")));
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        const OutputId first = f.comp.primaryOutput();
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QVERIFY(f.open(0, "app.waits", 300, 200));
        const ViewId waits = f.comp.stackingOrder().back();
        std::array<ViewId, 2> tabs;
        for (ViewId& tab : tabs) {
            tab = f.comp.createXwaylandView(SurfaceId{}, RectI{100, 100, 300, 300}, "Tab", "org.test.tab",
                                            ViewSizeHints{});
            f.comp.setViewServerDecorations(tab, false);
            f.comp.setXwaylandViewMapped(tab, true);
        }
        const ViewId vid = tabs[0];
        QVERIFY(f.comp.setViewMaximized(vid, true));
        QVERIFY(f.settle());
        RectI area = f.comp.views().hot(vid)->geometry;

        struct Asked
        {
            ViewId view;
            RectI geometry;
        } asked{.view = vid, .geometry = area};
        XwaylandHooks hooks;
        hooks.userData = &asked;
        hooks.onViewConfigure = [](void* userData, ViewId view, const RectI& geometry, bool) {
            if (auto* const last = static_cast<Asked*>(userData); last->view == view) {
                last->geometry = geometry;
            }
        };
        f.comp.setXwaylandHooks(hooks);
        const auto unhook = qScopeGuard([&f]() {
            f.comp.setXwaylandHooks(XwaylandHooks{});
        });
        OutputId output = first;
        if (way != QStringLiteral("tab")) {
            LayoutTransactionTarget target{.view = vid,
                                           .targetGeometry = {0, 5000, 600, 800},
                                           .placeFrame = {0, 5000, 600, 800},
                                           .output = first};
            if (way.startsWith(QStringLiteral("other"))) {
                output = second;
                area = RectI{1200, 0, 1000, 700};
                target.targetGeometry = area;
                target.placeFrame = way == QStringLiteral("other") ? RectI{1300, 50, 300, 300} : RectI{};
                target.output = {};
            }
            // The other window does not answer, so the layout stays open.
            const std::array<LayoutTransactionTarget, 2> targets{
                target,
                LayoutTransactionTarget{.view = waits,
                                        .targetGeometry = {0, 0, 500, 700},
                                        .placeFrame = {0, 0, 500, 700}},
            };
            const bool finishes = way == QStringLiteral("finished");
            QVERIFY(f.comp.beginLayoutTransaction(std::span(targets).first(finishes ? 1 : 2)) != 0);
            QCOMPARE(f.comp.layoutTransactions().entryFor(vid) == nullptr, finishes);
            QCOMPARE(asked.geometry, target.targetGeometry);
        } else {
            const TabGroupId group = f.comp.createTabGroup(vid);
            QVERIFY(f.comp.addViewToTabGroup(group, tabs[1]));
            QVERIFY(f.comp.activateTabInGroup(group, vid));
            QVERIFY(f.settle());
            QVERIFY(f.comp.isViewMaximized(vid));
            QVERIFY(f.comp.views().hot(vid)->geometry.height < area.height - 30);
        }
        f.comp.setXwaylandViewMapped(vid, false);
        QVERIFY(f.comp.isViewMaximized(vid));
        QCOMPARE(f.comp.views().hot(vid)->output, output);
        // The client answers the last configure, and the window manager reports the unmap again.
        f.comp.updateXwaylandViewGeometryFromClient(vid, asked.geometry);
        QCOMPARE(f.comp.views().hot(vid)->output, output);
        f.comp.setXwaylandViewMapped(vid, false);
        f.comp.setXwaylandViewMapped(vid, true);
        QCOMPARE(f.comp.views().hot(vid)->output, output);
        QCOMPARE(f.comp.views().hot(vid)->geometry, area);
        QCOMPARE(asked.geometry, area);

        // The window goes back to a place on its output.
        QVERIFY(f.comp.setViewMaximized(vid, false));
        QCoreApplication::processEvents();
        QCOMPARE(f.comp.views().hot(vid)->output, output);
    }

    /// The client of an unmapped maximized X11 window asks for the whole screen. That is its place only when the client
    /// also removes the state.
    void testX11WindowAsksForTheWholeAreaWhileUnmapped_data()
    {
        QTest::addColumn<bool>("stateEnds");
        QTest::newRow("the state stays") << false;
        QTest::newRow("the state ends") << true;
    }
    void testX11WindowAsksForTheWholeAreaWhileUnmapped()
    {
        QFETCH(bool, stateEnds);
        X11TabFixture f;
        QVERIFY(f.open(300, ViewSizeHints{}));
        const RectI place = f.comp.views().hot(f.a)->geometry;
        QVERIFY(f.comp.setViewMaximized(f.a, true));
        const RectI area = f.comp.views().hot(f.a)->geometry;
        f.comp.setXwaylandViewMapped(f.a, false);
        QCOMPARE(f.comp.placeOfState(f.a), place);
        f.comp.setPlaceOfUnmappedState(f.a, area, stateEnds);
        QCOMPARE(f.comp.placeOfState(f.a), stateEnds ? area : place);
        // Outside of the screens, only the size counts.
        f.comp.setPlaceOfUnmappedState(f.a, RectI{0, 9000, 350, 250}, stateEnds);
        QCOMPARE(f.comp.placeOfState(f.a), stateEnds ? (RectI{area.x, area.y, 350, 250}) : place);
        f.comp.setXwaylandViewMapped(f.a, true);
        QCOMPARE(f.comp.views().hot(f.a)->geometry, area);
    }

    /// A free window leaves fullscreen on a hidden workspace while a tiled one shows. It keeps its size.
    void testHiddenWindowThatLeavesFullscreenKeepsItsSize_data()
    {
        QTest::addColumn<RectI>("place");
        QTest::newRow("in the screen") << RectI{100, 100, 800, 600};
        QTest::newRow("at the edge of the screen") << RectI{1, 100, 800, 600};
    }
    void testHiddenWindowThatLeavesFullscreenKeepsItsSize()
    {
        QFETCH(RectI, place);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hiddenfs")));
        QVERIFY(f.open(0, "app.hiddenfs", 800, 600));
        const ViewId vid = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(vid, true);
        QVERIFY(f.comp.setViewGeometry(vid, place));
        QVERIFY(f.settle());
        const RectI before = f.comp.views().hot(vid)->geometry;
        const WorkspaceId first = f.comp.activeWorkspace();
        const WorkspaceId second = f.comp.createWorkspace("second");
        QVERIFY(f.comp.setWorkspaceLayoutMode(second, WorkspaceLayoutMode::Autotile));
        for (int trip = 0; trip < 2; ++trip) {
            QVERIFY(f.comp.setViewFullscreen(vid, true));
            QVERIFY(f.settle());
            QVERIFY(f.comp.activateWorkspace(second));
            QVERIFY(f.settle());
            QVERIFY(f.comp.setViewFullscreen(vid, false));
            QVERIFY(f.settle());
            QVERIFY(f.comp.activateWorkspace(first));
            QVERIFY(f.settle());
            QCOMPARE(f.comp.views().hot(vid)->geometry, before);
        }
    }

    /// The user drags a window from its zone over an output without snapping, and cancels. It fills its zone again.
    void testCancelledMoveOverAnOutputWithoutSnapping()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-canceloff")));
        QVERIFY(f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0}).isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        auto* const settings = f.placement->runtime()->settings();
        settings->setDisabledMonitors(PhosphorZones::AssignmentEntry::Snapping, {QStringLiteral("OUT-2")});
        const RectI frame{8, 8, 388, 784};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        f.comp.injectPointerMotionAbsolute(1, 100, 20);
        QVERIFY(f.comp.beginInteractiveMove(vid));
        f.comp.injectPointerMotionAbsolute(2, 1600, 60);
        QVERIFY(f.settle());
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
        Q_EMIT f.placement->runningLayoutModesChanged();
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
    }

    /// Snapping goes off while the workspace of a window in a zone is hidden. The window has the same frame when it
    /// shows.
    void testSnappingGoesOffForAHiddenWindow()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hiddensnapoff")));
        const RectI frame{8, 8, 588, 784};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        const WorkspaceId first = f.comp.activeWorkspace();
        const WorkspaceId second = f.comp.createWorkspace("second");
        QVERIFY(f.comp.activateWorkspace(second));
        QVERIFY(f.settle());
        auto* const settings = f.placement->runtime()->settings();
        settings->setAutotileEnabled(false);
        settings->setScrollingEnabled(false);
        settings->setSnappingEnabled(false);
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateWorkspace(first));
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
    }

    /// The engine cannot write its rules, so a workspace cannot go off. The caller learns of it, and a later try works.
    void testOffThatTheEngineCannotSave()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offunsaved")));
        const ViewId vid = f.openSnapped(RectI{0, 0, 600, 800});
        QVERIFY(vid.isValid());
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        auto* const settings = f.placement->runtime()->settings();
        const auto isOff = [&] {
            return !settings->disabledDesktops(PhosphorZones::AssignmentEntry::Snapping).isEmpty();
        };
        const auto writeRules = [&](const QByteArray& text) {
            QFile file(settings->rulesFilePath());
            return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
        };
        const auto readRules = [&] {
            QFile file(settings->rulesFilePath());
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        const QByteArray broken = QByteArrayLiteral("{ broken");
        const QByteArray before = readRules();
        QVERIFY(!before.isEmpty());
        QVERIFY(writeRules(broken));
        QVERIFY(!ipc.setLayoutMode({}, QStringLiteral("off")));
        QVERIFY(f.settle());
        QVERIFY(!isOff());
        QVERIFY(f.comp.isViewTiled(vid));
        // The same call again, after the engine has read the repaired file.
        QVERIFY(writeRules(before));
        QTRY_VERIFY(ipc.setLayoutMode({}, QStringLiteral("off")));
        QVERIFY(f.settle());
        QVERIFY(isOff());
        QVERIFY(!f.comp.isViewTiled(vid));
        // The end of Off that the engine cannot save is not lost either.
        const QByteArray off = readRules();
        QVERIFY(writeRules(broken));
        QVERIFY(!ipc.setLayoutMode({}, QStringLiteral("default")));
        QVERIFY(isOff());
        QVERIFY(writeRules(off));
        QTRY_VERIFY(ipc.setLayoutMode({}, QStringLiteral("default")));
        QVERIFY(!isOff());
    }

    /// While the reload of the engine files is off, config.reload reads the rules of the engine too.
    void testConfigReloadReadsTheRulesOfTheEngine()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-readrules")));
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        auto* const settings = f.placement->runtime()->settings();
        PhosphorConfigManager config(f.env.dir.filePath(QStringLiteral("own-config.json")));
        ConfigIpcTarget ipc(&config, &f.comp, nullptr, nullptr, nullptr);
        ipc.setPlacementController(f.placement.get());
        f.placement->setEngineFileReloadEnabled(false);

        // Another program turns snapping off on the second workspace.
        PhosphorEngineRuntime::Settings writer;
        QCOMPARE(writer.rulesFilePath(), settings->rulesFilePath());
        QVERIFY(writer.setDisabledDesktops(Mode::Snapping, {QStringLiteral("OUT-1/2")}));
        QTest::qWait(500);
        QVERIFY(settings->disabledDesktops(Mode::Snapping).isEmpty());
        (void)ipc.reload();
        QCOMPARE(settings->disabledDesktops(Mode::Snapping).size(), 1);
        QVERIFY(writer.setDisabledDesktops(Mode::Snapping, {}));
        QTest::qWait(500);
        QCOMPARE(settings->disabledDesktops(Mode::Snapping).size(), 1);
        // This one reads only the files of the engine.
        QSignalSpy reloaded(&ipc, &ConfigIpcTarget::reloaded);
        QVERIFY(ipc.reloadEngine());
        QCOMPARE(reloaded.count(), 0);
        QVERIFY(settings->disabledDesktops(Mode::Snapping).isEmpty());

        // A new start of the engine keeps the switch.
        f.placement->stop();
        QVERIFY(f.placement->start());
        QVERIFY(!f.placement->runtime()->isFileReloadEnabled());
        f.placement->setEngineFileReloadEnabled(true);
        QVERIFY(f.placement->runtime()->isFileReloadEnabled());
    }

    void testModeThatTheEngineCannotSave_data()
    {
        QTest::addColumn<QString>("from");
        QTest::addColumn<QString>("to");
        QTest::newRow("a mode") << QStringLiteral("default") << QStringLiteral("scroll");
        QTest::newRow("another mode") << QStringLiteral("scroll") << QStringLiteral("snap");
        QTest::newRow("no own mode") << QStringLiteral("scroll") << QStringLiteral("default");
        QTest::newRow("off") << QStringLiteral("scroll") << QStringLiteral("off");
        QTest::newRow("the end of off") << QStringLiteral("off") << QStringLiteral("default");
    }

    /// A refused mode changes nothing: not the engine, and not the gestures of the touchpad. The same mode works after
    /// the repair of the file.
    void testModeThatTheEngineCannotSave()
    {
        QFETCH(const QString, from);
        QFETCH(const QString, to);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-modeunsaved")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        auto* const layouts = f.placement->runtime()->layoutManager();
        const QString screen = f.placement->screenIdForOutput(f.comp.primaryOutput());
        const QString path = f.placement->runtime()->settings()->rulesFilePath();
        const auto readRules = [&] {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        const auto writeRules = [&](const QByteArray& text) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
        };
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("snap")));
        QVERIFY(ipc.setLayoutMode({}, from));
        QVERIFY(f.settle());
        const WorkspaceLayoutMode stored = f.comp.workspaceLayoutMode(workspace);
        const WorkspaceLayoutMode running = f.placement->runningLayoutMode(workspace);
        const bool explicitBefore = layouts->hasExplicitAssignment(screen, 1, {});
        const auto gestures = f.placement->placementModeForScreen(screen);
        const QByteArray good = readRules();
        QVERIFY(!good.isEmpty());

        QVERIFY(writeRules(QByteArrayLiteral("{ broken")));
        QVERIFY(!ipc.setLayoutMode({}, to));
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), stored);
        QCOMPARE(f.placement->runningLayoutMode(workspace), running);
        QCOMPARE(layouts->hasExplicitAssignment(screen, 1, {}), explicitBefore);
        QCOMPARE(f.placement->placementModeForScreen(screen), gestures);

        QVERIFY(writeRules(good));
        const QByteArray action = QByteArrayLiteral("layout-mode ") + to.toUtf8();
        f.comp.executeBindAction(std::string_view(action.constData(), static_cast<std::size_t>(action.size())));
        QVERIFY(f.comp.workspaceLayoutMode(workspace) != stored);
        QVERIFY(readRules() != good);
        QCOMPARE(layouts->hasExplicitAssignment(screen, 1, {}), to != QStringLiteral("default"));
        if (to == QStringLiteral("scroll")) {
            QCOMPARE(f.placement->runningLayoutMode(workspace), WorkspaceLayoutMode::Scroll);
        } else if (to == QStringLiteral("snap")) {
            QCOMPARE(f.placement->runningLayoutMode(workspace), WorkspaceLayoutMode::Snap);
        } else if (to == QStringLiteral("off")) {
            QCOMPARE(f.placement->runningLayoutMode(workspace), WorkspaceLayoutMode::Default);
            QCOMPARE(f.placement->placementModeForScreen(screen),
                     PhosphorEngine::TouchpadGestures::PlacementMode::None);
        }
    }

    /// The settings turn scrolling off for a workspace that scrolls. The gestures act on the mode that runs then.
    void testGesturesFollowTheRunningMode()
    {
        using GestureMode = PhosphorEngine::TouchpadGestures::PlacementMode;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-gesturemode")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const QString screen = f.placement->screenIdForOutput(f.comp.primaryOutput());
        auto* const settings = f.placement->runtime()->settings();
        settings->setSnappingEnabled(true);
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        QVERIFY(f.settle());
        QCOMPARE(f.placement->placementModeForScreen(screen), GestureMode::Scroll);
        settings->setScrollingEnabled(false);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Scroll);
        QCOMPARE(f.placement->placementModeForScreen(screen), GestureMode::Snap);
        settings->setSnappingEnabled(false);
        QVERIFY(f.settle());
        QCOMPARE(f.placement->placementModeForScreen(screen), GestureMode::None);
    }

    void testStoredModeThatTheEngineCannotSave_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("off") << QStringLiteral("off");
        QTest::newRow("scroll") << QStringLiteral("scroll");
        QTest::newRow("default") << QStringLiteral("default");
    }

    /// A stored mode comes back while the rules file is broken, and a monitor is new. The user chooses the same mode to
    /// save it.
    void testStoredModeThatTheEngineCannotSave()
    {
        QFETCH(const QString, mode);
        const bool off = mode == QStringLiteral("off");
        const bool scroll = mode == QStringLiteral("scroll");
        const WorkspaceLayoutMode stored = off ? WorkspaceLayoutMode::Off
            : scroll                           ? WorkspaceLayoutMode::Scroll
                                               : WorkspaceLayoutMode::Default;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-storedunsaved")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("snap")));
        QFile file(f.placement->runtime()->settings()->rulesFilePath());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray good = file.readAll();
        file.close();
        const auto write = [&](const QByteArray& text) {
            const bool written =
                file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            file.close();
            return written;
        };
        QVERIFY(write(QByteArrayLiteral("{ broken")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, stored, {}, /*chosen=*/false));
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), stored);
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        QVERIFY(f.comp.removeOutput(second));
        QVERIFY(f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0}).isValid());
        QVERIFY(f.settle());
        for (int i = 0; i < 2; ++i) {
            QVERIFY(!ipc.setLayoutMode({}, mode));
            QCOMPARE(f.comp.workspaceLayoutMode(workspace), stored);
        }
        QVERIFY(write(good));
        QVERIFY(ipc.setLayoutMode({}, mode));
        const QString screen = f.placement->screenIdForOutput(f.comp.primaryOutput());
        // "Off" keeps the assignment for later, and "default" has none.
        QCOMPARE(f.placement->runtime()->layoutManager()->hasExplicitAssignment(screen, 1, {}), off || scroll);
        QCOMPARE(f.placement->runningLayoutMode(workspace) == WorkspaceLayoutMode::Scroll, scroll);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll() != good);
    }

    /// The user turned snapping off for the workspace in the settings. A refused "off" must not make that entry the
    /// one of the workspace, or the next mode would delete it.
    void testRefusedOffKeepsTheEntryOfTheUser()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-ownentry")));
        constexpr auto kMode = PhosphorZones::AssignmentEntry::Snapping;
        auto* const settings = f.placement->runtime()->settings();
        const QStringList own{f.placement->screenIdForOutput(f.comp.primaryOutput()) + QStringLiteral("/1")};
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("scroll")));
        QVERIFY(settings->setDisabledDesktops(kMode, own));
        QFile file(settings->rulesFilePath());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray good = file.readAll();
        file.close();
        const auto write = [&](const QByteArray& text) {
            const bool written =
                file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            file.close();
            return written;
        };
        QVERIFY(write(QByteArrayLiteral("{ broken")));
        QVERIFY(!ipc.setLayoutMode({}, QStringLiteral("off")));
        QVERIFY(write(good));
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("default")));
        QCOMPARE(settings->disabledDesktops(kMode), own);
    }

    /// The user switches the mode for this session only. A new monitor must not end that, and a choice of the saved
    /// mode must end it.
    void testNewMonitorKeepsTheSwitchOfTheSession()
    {
        using Entry = PhosphorZones::AssignmentEntry;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-sessionswitch")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const QString screen = f.placement->screenIdForOutput(f.comp.primaryOutput());
        auto* const layouts = f.placement->runtime()->layoutManager();
        f.placement->runtime()->settings()->setSessionOnlyLayoutSwitches(true);
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        {
            const PhosphorZones::LayoutRegistry::LayoutSwitchScope scope(layouts);
            Entry entry = layouts->assignmentWriteSeed(screen, 1, {});
            entry.mode = Entry::Snapping;
            layouts->setAssignmentEntryDirect(screen, 1, {}, entry);
        }
        QVERIFY(f.settle());
        QCOMPARE(layouts->modeForScreen(screen, 1, {}), Entry::Snapping);
        QVERIFY(f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0}).isValid());
        QVERIFY(f.settle());
        QCOMPARE(layouts->modeForScreen(screen, 1, {}), Entry::Snapping);
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        QCOMPARE(layouts->modeForScreen(screen, 1, {}), Entry::Scrolling);
    }

    void testPartOfOffIsCleanedUp_data()
    {
        QTest::addColumn<QString>("next");
        QTest::newRow("another mode") << QStringLiteral("default");
        QTest::newRow("the same mode") << QStringLiteral("scroll");
    }

    /// The file breaks after the engine saved the first of the three lists. The next choice removes that entry.
    void testPartOfOffIsCleanedUp()
    {
        QFETCH(const QString, next);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-partoff")));
        constexpr auto kMode = PhosphorZones::AssignmentEntry::Autotile;
        auto* const settings = f.placement->runtime()->settings();
        QFile file(settings->rulesFilePath());
        const auto write = [&](const QByteArray& text) {
            const bool written =
                file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            file.close();
            return written;
        };
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("scroll")));
        QByteArray saved;
        const auto once = connect(settings, &PhosphorEngineRuntime::Settings::disabledDesktopsChanged, settings, [&] {
            if (saved.isEmpty() && file.open(QIODevice::ReadOnly)) {
                saved = file.readAll();
                file.close();
                (void)write(QByteArrayLiteral("{ broken"));
            }
        });
        QVERIFY(!ipc.setLayoutMode({}, QStringLiteral("off")));
        QVERIFY(disconnect(once));
        QVERIFY(!saved.isEmpty());
        QCOMPARE(settings->disabledDesktops(kMode).size(), 1);
        QCOMPARE(f.comp.workspaceLayoutMode(f.comp.activeWorkspace()), WorkspaceLayoutMode::Scroll);
        QVERIFY(write(saved));
        QVERIFY(ipc.setLayoutMode({}, next));
        QVERIFY(settings->disabledDesktops(kMode).isEmpty());
    }

    /// The file breaks after the engine saved the new mode, so it cannot remove the entries of "off". The workspace
    /// stays off, and the same choice after the repair turns it on.
    void testRefusedEndOfOffIsCleanedUp()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-partend")));
        constexpr auto kMode = PhosphorZones::AssignmentEntry::Autotile;
        auto* const settings = f.placement->runtime()->settings();
        QFile file(settings->rulesFilePath());
        const auto write = [&](const QByteArray& text) {
            const bool written =
                file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            file.close();
            return written;
        };
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("off")));
        QCOMPARE(settings->disabledDesktops(kMode).size(), 1);
        const auto* const layouts = f.placement->runtime()->layoutManager();
        const auto before = layouts->assignmentEntryForScreen(QStringLiteral("OUT-1"), 1, {});
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray saved = file.readAll();
        file.close();
        QVERIFY(write(QByteArrayLiteral("{ broken")));
        QVERIFY(!ipc.setLayoutMode({}, QStringLiteral("scroll")));
        QVERIFY(layouts->assignmentEntryForScreen(QStringLiteral("OUT-1"), 1, {}) == before);
        QCOMPARE(settings->disabledDesktops(kMode).size(), 1);
        QCOMPARE(f.comp.workspaceLayoutMode(f.comp.activeWorkspace()), WorkspaceLayoutMode::Off);
        QVERIFY(write(saved));
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("off")));
        QCOMPARE(settings->disabledDesktops(kMode).size(), 1);
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("scroll")));
        QVERIFY(settings->disabledDesktops(kMode).isEmpty());
    }

    /// "Off" with a key acts on the part of a split monitor that the user works in.
    void testOffOnOnePartOfTheMonitor()
    {
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offpart"), 0.5));
        f.placement->runtime()->settings()->setDefaultAutotileAlgorithm(QStringLiteral("p6-test-split"));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        const ViewId inLeft = f.openAt(0, RectI{100, 100, 200, 200});
        const ViewId inRight = f.openAt(1, RectI{800, 100, 200, 200});
        QVERIFY(inLeft.isValid() && inRight.isValid());
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("autotile")));
        QVERIFY(f.settle());
        QCOMPARE(f.heldPart(inLeft), f.left);
        QCOMPARE(f.heldPart(inRight), f.right);
        QTRY_VERIFY(f.settle() && f.comp.viewFrameGeometry(inLeft).height > 400
                    && f.comp.viewFrameGeometry(inRight).height > 400);
        const RectI leftTile = f.comp.viewFrameGeometry(inLeft);
        const RectI rightTile = f.comp.viewFrameGeometry(inRight);
        const auto modes = [&] {
            QStringList list;
            for (const QVariant& part : ipc.layoutMode({}).value(QStringLiteral("parts")).toList()) {
                list.append(part.toMap().value(QStringLiteral("layoutMode")).toString());
            }
            return list;
        };
        const QString on = QStringLiteral("autotile");
        const QString off = QStringLiteral("off");
        QCOMPARE(modes(), (QStringList{on, on}));

        // The active window names the part, and not the pointer.
        f.comp.focusView(inRight);
        f.comp.injectPointerMotionAbsolute(1, 100, 100);
        f.comp.executeBindAction("layout-mode off");
        QVERIFY(f.settle());
        QCOMPARE(modes(), (QStringList{on, off}));
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Autotile);
        const RectI moved{820, 300, 250, 220};
        QVERIFY(f.comp.setViewGeometry(inRight, moved));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(inRight)->geometry, moved);
        QCOMPARE(f.comp.viewFrameGeometry(inLeft), leftTile);
        // Another mode in the left part keeps the right one off.
        f.comp.focusView(inLeft);
        f.comp.executeBindAction("layout-mode scroll");
        QVERIFY(f.settle());
        QCOMPARE(modes(), (QStringList{QStringLiteral("scroll"), off}));
        QCOMPARE(f.comp.views().hot(inRight)->geometry, moved);
        f.comp.executeBindAction("layout-mode autotile");
        QVERIFY(f.settle());
        QCOMPARE(modes(), (QStringList{on, off}));

        // The next mode in a part that is off turns it on, with the mode of the workspace.
        f.comp.focusView(inRight);
        f.comp.executeBindAction("layout-mode-next");
        QVERIFY(f.settle());
        QCOMPARE(modes(), (QStringList{on, on}));
        QTRY_VERIFY(f.settle() && f.comp.viewFrameGeometry(inRight) == rightTile);

        // Without an active window, the pointer names the part.
        f.comp.focusView({});
        f.comp.executeBindAction("layout-mode off");
        QCOMPARE(modes(), (QStringList{off, on}));
        // A call names the whole workspace, also with the mode that it has.
        QVERIFY(ipc.setLayoutMode({}, on));
        QCOMPARE(modes(), (QStringList{on, on}));
        QVERIFY(ipc.setLayoutMode({}, off));
        QCOMPARE(modes(), (QStringList{off, off}));
        QVERIFY(ipc.setLayoutMode({}, on));
        QCOMPARE(modes(), (QStringList{on, on}));
        for (const auto mode : {PhosphorZones::AssignmentEntry::Snapping, PhosphorZones::AssignmentEntry::Autotile,
                                PhosphorZones::AssignmentEntry::Scrolling}) {
            QCOMPARE(f.placement->runtime()->settings()->disabledDesktops(mode), QStringList());
        }
    }

    /// "Off" of a part lasts over a restart, and ends when the parts are different ones.
    void testOffOnOnePartLastsAsLongAsTheSplit_data()
    {
        QTest::addColumn<int>("parts");
        QTest::newRow("no split") << 0;
        QTest::newRow("three parts") << 3;
    }
    void testOffOnOnePartLastsAsLongAsTheSplit()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        QFETCH(const int, parts);
        const QString output = QStringLiteral("OUT-1");
        const QString name = QStringLiteral("phosphor-test-p6-offsplit");
        const auto splitOf = [&](int count) {
            PhosphorScreens::VirtualScreenConfig config{output, {}};
            for (int i = 0; i < count; ++i) {
                config.screens.append({PhosphorIdentity::VirtualScreenId::make(output, i), output,
                                       QStringLiteral("Part %1").arg(i), QRectF(double(i) / count, 0, 1.0 / count, 1),
                                       i});
            }
            return config;
        };
        ModeFixture f;
        QVERIFY(f.init(name));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const QString right = PhosphorIdentity::VirtualScreenId::make(output, 1);
        const QString own = right + QStringLiteral("/7");
        {
            auto* const settings = f.placement->runtime()->settings();
            QVERIFY(settings->setVirtualScreenConfig(output, splitOf(2)));
            settings->save();
            QVERIFY(f.settle());
            QVERIFY(settings->setDisabledDesktops(Mode::Snapping, {own}));
            QVERIFY(
                f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), right, WorkspaceLayoutMode::Off));
            QVERIFY(f.placement->isPartOff(workspace, right));
        }
        f.placement->stop();
        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = name;
        f.placement = std::make_unique<PlacementController>(&f.comp, opts);
        QVERIFY(f.placement->start());
        QVERIFY(f.settle());
        auto* const settings = f.placement->runtime()->settings();
        QCOMPARE(f.placement->partsOf(f.comp.primaryOutput()).size(), 2);
        QVERIFY(f.placement->isPartOff(workspace, right));
        QVERIFY(!f.placement->isPartOff(workspace, PhosphorIdentity::VirtualScreenId::make(output, 0)));

        // A border at another place keeps the parts.
        PhosphorScreens::VirtualScreenConfig moved = splitOf(2);
        moved.screens[0].region = QRectF(0, 0, 0.3, 1);
        moved.screens[1].region = QRectF(0.3, 0, 0.7, 1);
        QVERIFY(settings->setVirtualScreenConfig(output, moved));
        QVERIFY(f.settle());
        QVERIFY(f.placement->isPartOff(workspace, right));

        QVERIFY(settings->setVirtualScreenConfig(output, splitOf(parts)));
        QVERIFY(f.settle());
        QCOMPARE(f.placement->partsOf(f.comp.primaryOutput()).size(), parts);
        QVERIFY(!f.placement->isPartOff(workspace, right));
        // The entry of the user is not a part that is off, so it stays.
        QCOMPARE(settings->disabledDesktops(Mode::Snapping), QStringList{own});
        QCOMPARE(settings->disabledDesktops(Mode::Autotile), QStringList());
        QCOMPARE(settings->disabledDesktops(Mode::Scrolling), QStringList());
    }

    /// The file breaks after the engine saved the first list for a part. The next choice removes that entry.
    void testRefusedOffOfAPartIsCleanedUp()
    {
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offpartrefused"), 0.5));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        const QStringList own{f.left + QStringLiteral("/1")};
        QVERIFY(settings->setDisabledDesktops(PhosphorZones::AssignmentEntry::Snapping, own));
        QFile file(settings->rulesFilePath());
        const auto write = [&](const QByteArray& text) {
            const bool written =
                file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            file.close();
            return written;
        };
        QByteArray saved;
        const auto once = connect(settings, &PhosphorEngineRuntime::Settings::disabledDesktopsChanged, settings, [&] {
            if (saved.isEmpty() && file.open(QIODevice::ReadOnly)) {
                saved = file.readAll();
                file.close();
                (void)write(QByteArrayLiteral("{ broken"));
            }
        });
        const auto choose = [&](WorkspaceLayoutMode mode) {
            return f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.right, mode);
        };
        QVERIFY(!choose(WorkspaceLayoutMode::Off));
        QVERIFY(disconnect(once));
        QVERIFY(!saved.isEmpty());
        QVERIFY(!f.placement->isPartOff(workspace, f.right));
        QCOMPARE(settings->disabledDesktops(PhosphorZones::AssignmentEntry::Autotile).size(), 1);
        QVERIFY(write(saved));
        QVERIFY(choose(WorkspaceLayoutMode::Scroll));
        QVERIFY(settings->disabledDesktops(PhosphorZones::AssignmentEntry::Autotile).isEmpty());
        QCOMPARE(settings->disabledDesktops(PhosphorZones::AssignmentEntry::Snapping), own);
        // "Off" is refused in part once more and then saved. A choice on the other part leaves it alone.
        saved.clear();
        const auto again = connect(settings, &PhosphorEngineRuntime::Settings::disabledDesktopsChanged, settings, [&] {
            if (saved.isEmpty() && file.open(QIODevice::ReadOnly)) {
                saved = file.readAll();
                file.close();
                (void)write(QByteArrayLiteral("{ broken"));
            }
        });
        QVERIFY(!choose(WorkspaceLayoutMode::Off));
        QVERIFY(disconnect(again));
        QVERIFY(write(saved));
        QVERIFY(choose(WorkspaceLayoutMode::Off));
        QVERIFY(f.placement->isPartOff(workspace, f.right));
        QVERIFY(
            f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.left, WorkspaceLayoutMode::Autotile));
        QVERIFY(f.placement->isPartOff(workspace, f.right));
    }

    /// The file is broken, so a part stays off and the mode stays. The next choice of the same mode turns the part on,
    /// also when the workspace has another number then.
    void testRefusedEndOfOffOfAPartIsCleanedUp()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offendrefused"), 0.5));
        auto* const settings = f.placement->runtime()->settings();
        const WorkspaceId removed = f.comp.createWorkspace("removed");
        const WorkspaceId workspace = f.comp.createWorkspace("stays");
        QVERIFY(removed.isValid() && workspace.isValid() && f.settle());
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        QVERIFY(f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.right, WorkspaceLayoutMode::Off));
        QFile file(settings->rulesFilePath());
        const auto write = [&](const QByteArray& text) {
            const bool written =
                file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            file.close();
            return written;
        };
        const auto* const layouts = f.placement->runtime()->layoutManager();
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray saved = file.readAll();
        file.close();
        QVERIFY(write(QByteArrayLiteral("{ broken")));
        QVERIFY(!f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        QVERIFY(f.placement->isPartOff(workspace, f.right));
        // The mode and the end of "off" are one write, so the engine keeps the mode too.
        QCOMPARE(
            layouts->modeForScreen(QStringLiteral("OUT-1"), static_cast<int>(f.comp.workspacePosition(workspace)), {}),
            Mode::Scrolling);
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Scroll);
        QVERIFY(write(saved));
        f.placement->runtime()->layoutManager()->rereadRulesAfterFailure();
        const auto number = f.comp.workspacePosition(workspace);
        QVERIFY(f.comp.removeWorkspace(removed));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.workspacePosition(workspace), number - 1);
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        for (const Mode mode : {Mode::Snapping, Mode::Autotile, Mode::Scrolling}) {
            QCOMPARE(settings->disabledDesktops(mode), QStringList());
        }
    }

    void testRefusedModeKeyShowsTheReason_data()
    {
        QTest::addColumn<QString>("reason");
        QTest::addColumn<QByteArray>("key");
        QTest::addColumn<QString>("text");
        const QByteArray scroll = QByteArrayLiteral("layout-mode scroll");
        const QByteArray next = QByteArrayLiteral("layout-mode-next");
        const QByteArray off = QByteArrayLiteral("layout-mode off");
        const QString notSaved = QStringLiteral("Could not save the mode");
        const QString rule = QStringLiteral("A rule sets the mode");
        QTest::newRow("off in the settings")
            << QStringLiteral("settings") << scroll << QStringLiteral("Scrolling is off in the settings");
        QTest::newRow("off for the screen")
            << QStringLiteral("screen") << scroll << QStringLiteral("Scrolling is off for this screen");
        QTest::newRow("no other mode is on")
            << QStringLiteral("only snapping") << next << QStringLiteral("Tiling is off in the settings");
        QTest::newRow("a rule") << QStringLiteral("rule") << scroll << rule;
        QTest::newRow("a rule, next mode") << QStringLiteral("rule") << next << rule;
        QTest::newRow("a broken file") << QStringLiteral("file") << scroll << notSaved;
        QTest::newRow("a broken file, off") << QStringLiteral("file") << off << notSaved;
    }

    /// A key that cannot give the mode changes nothing, and the shell shows why. Without a shell, the log has it.
    void testRefusedModeKeyShowsTheReason()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        QFETCH(const QString, reason);
        QFETCH(const QByteArray, key);
        QFETCH(const QString, text);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-keyrefused")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const QString screen = f.placement->screenIdForOutput(f.comp.primaryOutput());
        auto* const settings = f.placement->runtime()->settings();
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        if (reason == QStringLiteral("settings")) {
            settings->setScrollingEnabled(false);
        } else if (reason == QStringLiteral("only snapping")) {
            settings->setScrollingEnabled(false);
            settings->setAutotileEnabled(false);
        } else if (reason == QStringLiteral("screen")) {
            QVERIFY(settings->setDisabledMonitors(Mode::Scrolling, {screen}));
        } else if (reason == QStringLiteral("rule")) {
            QVERIFY(f.placement->runtime()->ruleService()->addRule(modeRule(screen, QStringLiteral("snapping"))));
        } else {
            QFile file(settings->rulesFilePath());
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(file.write("{ broken") > 0);
        }
        QVERIFY(f.settle());
        QCOMPARE(f.placement->runningLayoutMode(workspace), WorkspaceLayoutMode::Snap);
        const std::string_view action(key.constData(), static_cast<std::size_t>(key.size()));

        QTest::ignoreMessage(
            QtWarningMsg,
            QRegularExpression(
                QStringLiteral("No shell shows the message: \"%1\"").arg(QRegularExpression::escape(text))));
        f.comp.executeBindAction(action);
        QTest::qWait(100);

        PhosphorIpc::IpcRouter shell;
        ShellDisplay display;
        QVERIFY(shell.registerTarget(QStringLiteral("osd"), &display));
        QVERIFY(shell.start(PhosphorIpc::IpcRouter::socketPathForApp(QStringLiteral("lambent"))));
        f.comp.executeBindAction(action);
        QTRY_COMPARE(display.shown, QStringList{QStringLiteral("info|") + text + QStringLiteral("|OUT-1")});
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Snap);
        QCOMPARE(f.placement->runningLayoutMode(workspace), WorkspaceLayoutMode::Snap);
        if (reason == QStringLiteral("rule")) {
            // The next mode ends "off" with the mode of the rule.
            f.comp.executeBindAction("layout-mode off");
            QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Off);
            f.comp.executeBindAction("layout-mode-next");
            QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Snap);
            QCOMPARE(f.placement->runningLayoutMode(workspace), WorkspaceLayoutMode::Snap);
        }
    }

    /// No default algorithm applies, so the key for tiling saves the mode, but the windows do not tile. The shell tells
    /// it. An algorithm, or no layout by the choice of the user, gives no text.
    void testModeKeyForTilingWithoutAnAlgorithm_data()
    {
        QTest::addColumn<QByteArray>("key");
        QTest::addColumn<QString>("algorithm");
        QTest::addColumn<QString>("setup");
        QTest::addColumn<QString>("toldOn"); ///< The output that gets the text
        QTest::addColumn<int>("engineTells"); ///< The messages of the engine for the key
        const QByteArray tiling = QByteArrayLiteral("layout-mode autotile");
        const QByteArray settingsMode = QByteArrayLiteral("layout-mode default");
        const QString first = QStringLiteral("OUT-1");
        const QString second = QStringLiteral("OUT-2");
        const QString bsp = QStringLiteral("bsp");
        const QString none;
        QTest::newRow("the key for tiling") << tiling << none << none << first << 0;
        QTest::newRow("the key for the next mode")
            << QByteArrayLiteral("layout-mode-next") << none << none << first << 0;
        QTest::newRow("the key for the mode of the settings") << settingsMode << none << none << first << 0;
        QTest::newRow("tiling is off in the settings")
            << settingsMode << none << QStringLiteral("tiling off") << none << 0;
        // The end of tiling gives the assignment of the settings snapping, and there is no layout for it.
        QTest::newRow("tiling goes off in the settings")
            << settingsMode << none << QStringLiteral("tiling goes off") << none << 1;
        QTest::newRow("tiling is off for the desktop")
            << settingsMode << none << QStringLiteral("desktop off") << none << 0;
        QTest::newRow("two outputs") << tiling << none << QStringLiteral("second") << first << 0;
        QTest::newRow("an algorithm") << tiling << bsp << none << none << 0;
        QTest::newRow("an algorithm on the output of the key only")
            << tiling << bsp << QStringLiteral("second") << second << 0;
        QTest::newRow("the key for snapping, and a rule tiles the other output")
            << QByteArrayLiteral("layout-mode snap") << none << QStringLiteral("rule") << none << 1;
        QTest::newRow("no layout by choice")
            << tiling << QString(PhosphorZones::NoTilingAlgorithm) << none << none << 0;
        QTest::newRow("the key for off") << QByteArrayLiteral("layout-mode off") << none << none << none << 0;
    }
    void testModeKeyForTilingWithoutAnAlgorithm()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        QFETCH(const QByteArray, key);
        QFETCH(const QString, algorithm);
        QFETCH(const QString, setup);
        QFETCH(const QString, toldOn);
        QFETCH(const int, engineTells);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-keynoalgorithm")));
        const bool hasSecondOutput = setup == QStringLiteral("second") || setup == QStringLiteral("rule");
        if (hasSecondOutput) {
            QVERIFY(f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0}).isValid());
        }
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const int number = static_cast<int>(f.comp.workspacePosition(workspace));
        auto* const layouts = f.placement->runtime()->layoutManager();
        auto* const settings = f.placement->runtime()->settings();
        settings->setSuppressDefaultLayoutAssignment(true);
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        const auto assign = [&](int desktop, Mode mode, const QString& name) {
            PhosphorZones::AssignmentEntry entry =
                layouts->assignmentWriteSeed(QStringLiteral("OUT-1"), desktop, QString());
            entry.mode = mode;
            entry.tilingAlgorithm = name;
            layouts->setAssignmentEntryDirect(QStringLiteral("OUT-1"), desktop, QString(), entry);
        };
        if (!algorithm.isEmpty()) {
            assign(number, Mode::Snapping, algorithm);
        }
        if (setup == QStringLiteral("tiling off")) {
            settings->setAutotileEnabled(false);
        }
        if (key == QByteArrayLiteral("layout-mode default")) {
            // All desktops tile, and the workspace has a mode of its own.
            assign(0, Mode::Autotile, {});
        }
        if (setup == QStringLiteral("tiling goes off")) {
            settings->setAutotileEnabled(false);
        } else if (setup == QStringLiteral("desktop off")) {
            QVERIFY(
                settings->setDisabledDesktops(Mode::Autotile, {QStringLiteral("OUT-1/") + QString::number(number)}));
        } else if (setup == QStringLiteral("rule")) {
            QVERIFY(f.placement->runtime()->ruleService()->addRule(
                modeRule(QStringLiteral("OUT-2"), QStringLiteral("autotile"))));
        }
        QVERIFY(f.settle());
        QCOMPARE(f.placement->runningLayoutMode(workspace), WorkspaceLayoutMode::Snap);
        PhosphorIpc::IpcRouter shell;
        ShellDisplay display;
        QVERIFY(shell.registerTarget(QStringLiteral("osd"), &display));
        QVERIFY(shell.start(PhosphorIpc::IpcRouter::socketPathForApp(QStringLiteral("lambent"))));
        const MissingLayoutMessages messages;
        f.comp.executeBindAction(std::string_view(key.constData(), static_cast<std::size_t>(key.size())));
        if (toldOn.isEmpty()) {
            QTest::qWait(100);
            QCOMPARE(display.shown, QStringList());
            QCOMPARE(messages.count, engineTells);
            // Where tiling is off, the engine tells that instead.
            const bool isOff = setup == QStringLiteral("tiling off") || setup == QStringLiteral("desktop off");
            QCOMPARE(messages.offCount, isOff ? 1 : 0);
            return;
        }
        QTRY_COMPARE(display.shown, QStringList{QStringLiteral("info|No layout for this mode|") + toldOn});
        QCOMPARE(f.placement->runningLayoutMode(workspace, toldOn), WorkspaceLayoutMode::Snap);
        QCOMPARE(messages.count, engineTells);
        // Another choice shows no text, so the engine tells it.
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        QVERIFY(f.settle());
        const int before = messages.count;
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Autotile));
        QCOMPARE(messages.count - before, hasSecondOutput && algorithm.isEmpty() ? 2 : 1);
    }

    /// The key turns a part on again that tiles without an algorithm. One text tells it.
    void testModeKeyForAPartWithoutAnAlgorithm()
    {
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-partnoalgorithm"), 0.5));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        QVERIFY(f.openAt(0, RectI{700, 100, 200, 200}).isValid());
        f.placement->runtime()->settings()->setSuppressDefaultLayoutAssignment(true);
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Autotile));
        QVERIFY(f.settle());
        f.comp.executeBindAction("layout-mode off");
        QVERIFY(f.settle());
        QVERIFY(f.placement->isPartOff(workspace, f.right));
        PhosphorIpc::IpcRouter shell;
        ShellDisplay display;
        QVERIFY(shell.registerTarget(QStringLiteral("osd"), &display));
        QVERIFY(shell.start(PhosphorIpc::IpcRouter::socketPathForApp(QStringLiteral("lambent"))));
        const MissingLayoutMessages messages;
        f.comp.executeBindAction("layout-mode-next");
        QVERIFY(!f.placement->isPartOff(workspace, f.right));
        QTRY_COMPARE(display.shown, QStringList{QStringLiteral("info|No layout for this mode|OUT-1")});
        QCOMPARE(messages.count, 0);
    }

    /// The line of a key has a script for a mode that takes none. Nothing changes, and the log names the script.
    void testModeKeyWithAWrongScript()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-keyscript")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        QVERIFY(f.settle());
        PhosphorIpc::IpcRouter shell;
        ShellDisplay display;
        QVERIFY(shell.registerTarget(QStringLiteral("osd"), &display));
        QVERIFY(shell.start(PhosphorIpc::IpcRouter::socketPathForApp(QStringLiteral("lambent"))));
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("a script that it cannot have: \"?foo")));
        f.comp.executeBindAction("layout-mode scroll foo");
        QTest::qWait(100);
        QCOMPARE(display.shown, QStringList());
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Snap);
    }

    /// The settings turned the desktop off for the mode that the workspace has. The key for this mode turns it on, and
    /// the entry of another desktop stays.
    void testModeKeyTurnsTheDesktopOn()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-keyon")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const QString screen = f.placement->screenIdForOutput(f.comp.primaryOutput());
        auto* const settings = f.placement->runtime()->settings();
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        const QString here = screen + QStringLiteral("/1");
        const QString other = screen + QStringLiteral("/2");
        QVERIFY(settings->setDisabledDesktops(Mode::Scrolling, {here, other}));
        QVERIFY(f.settle());
        QVERIFY(f.placement->runningLayoutMode(workspace) != WorkspaceLayoutMode::Scroll);
        f.comp.executeBindAction("layout-mode scroll");
        QCOMPARE(settings->disabledDesktops(Mode::Scrolling), QStringList{other});
        QCOMPARE(f.placement->runningLayoutMode(workspace), WorkspaceLayoutMode::Scroll);
    }

    /// The workspace shows on each monitor, and each one is off for the mode. A choice on one monitor turns on only
    /// that one, with a key or in the overview.
    void testModeOnOneMonitorKeepsTheOtherOff()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-keymonitor")));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid() && f.settle());
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        const QString here = QStringLiteral("OUT-1/1"), there = QStringLiteral("OUT-2/1");
        f.comp.injectPointerMotionAbsolute(1, 100, 100);
        for (const WorkspaceLayoutMode before : {WorkspaceLayoutMode::Scroll, WorkspaceLayoutMode::Snap}) {
            for (const bool isKey : {true, false}) {
                QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, before));
                QVERIFY(settings->setDisabledDesktops(Mode::Scrolling, {here, there}));
                QVERIFY(f.settle());
                if (isKey) {
                    f.comp.executeBindAction("layout-mode scroll");
                } else {
                    QVERIFY(f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), {},
                                                            WorkspaceLayoutMode::Scroll));
                }
                QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Scroll);
                QCOMPARE(settings->disabledDesktops(Mode::Scrolling), QStringList{there});
            }
        }
    }

    /// The overview shows the mode of its own monitor, and a choice that the monitor cannot get changes nothing.
    void testChoiceInTheOverviewIsForItsMonitor()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-viewmonitor")));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid() && f.settle());
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        QVERIFY(settings->setDisabledDesktops(Mode::Scrolling, {QStringLiteral("OUT-1/1"), QStringLiteral("OUT-2/1")}));
        QVERIFY(f.settle());
        OverviewModel model(f.placement.get(), &f.comp, second);
        OverviewModel::State state;
        state.selected = workspace;
        state.mode = QStringLiteral("snapping");
        model.setState(state);
        QSignalSpy returned(&model, &OverviewModel::modeChanged);
        model.pickMode(QStringLiteral("scrolling"));
        QCOMPARE(returned.count(), 0);
        QCOMPARE(f.placement->runningLayoutMode(workspace, second), WorkspaceLayoutMode::Scroll);
        QVERIFY(f.placement->runningLayoutMode(workspace) != WorkspaceLayoutMode::Scroll);

        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        QVERIFY(settings->setDisabledMonitors(Mode::Scrolling, {QStringLiteral("OUT-2")}));
        QVERIFY(!f.placement->chooseLayoutModeOn(workspace, second, {}, WorkspaceLayoutMode::Scroll));
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Snap);
        QCOMPARE(f.placement->runtime()->layoutManager()->modeForScreen(QStringLiteral("OUT-1"), 1, {}),
                 Mode::Snapping);
    }

    /// A part has a rule with only an algorithm. It uses the mode of its workspace, so each choice gives it the mode.
    void testChoiceOnAPartWithOnlyAnAlgorithm()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-partalgorithm"), 0.5));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const runtime = f.placement->runtime();
        runtime->settings()->setSuppressDefaultLayoutAssignment(true);
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        PhosphorRules::Rule rule;
        rule.id = QUuid::createUuid();
        rule.name = QStringLiteral("Algorithm");
        rule.enabled = true;
        rule.match = PhosphorEngineRules::ContextRuleBridge::makeContextMatch(f.right, 1, {});
        PhosphorRules::RuleAction action;
        action.type = QString(PhosphorEngineRules::ActionType::SetTilingAlgorithm);
        action.params.insert(QString(PhosphorEngineRules::ActionParam::Algorithm), QStringLiteral("p6-test-split"));
        rule.actions = {action};
        QVERIFY(runtime->ruleService()->addRule(
            QString::fromUtf8(QJsonDocument(rule.toJson()).toJson(QJsonDocument::Compact))));
        QVERIFY(f.settle());
        QVERIFY(runtime->layoutManager()->hasEnabledAssignment(f.right, 1, {}));
        QVERIFY(f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.right, WorkspaceLayoutMode::Snap));
        QCOMPARE(runtime->layoutManager()->modeForScreen(f.right, 1, {}), Mode::Snapping);
    }

    /// The next mode is the one that the workspace has, because no other one is on. It keeps the script of the user.
    void testNextModeKeepsTheScript()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-keyscript")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        settings->setScrollingEnabled(false);
        settings->setSnappingEnabled(false);
        const QString entry = f.placement->screenIdForOutput(f.comp.primaryOutput()) + QStringLiteral("/1");
        for (const WorkspaceLayoutMode mode : {WorkspaceLayoutMode::Autotile, WorkspaceLayoutMode::Luau}) {
            QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, mode, "p6-test-split"));
            QVERIFY(settings->setDisabledDesktops(Mode::Autotile, {entry}));
            QVERIFY(f.settle());
            f.comp.executeBindAction("layout-mode-next");
            QVERIFY(settings->disabledDesktops(Mode::Autotile).isEmpty());
            QVERIFY(f.comp.cycleWorkspaceLayoutMode(workspace));
            QCOMPARE(f.comp.workspaceLayoutMode(workspace), mode);
            QVERIFY(f.comp.workspaceLayoutScriptId(workspace) == "p6-test-split");
        }
    }

    /// Both parts are off for one mode only. The key for this mode turns on the part in use.
    void testModeKeyTurnsThePartOnForOneMode()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-keypart"), 0.5));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        QVERIFY(settings->setDisabledDesktops(Mode::Scrolling,
                                              {f.left + QStringLiteral("/1"), f.right + QStringLiteral("/1")}));
        QVERIFY(f.settle());
        f.comp.focusView({});
        f.comp.injectPointerMotionAbsolute(1, 900, 100);
        QCOMPARE(f.placement->partInUse(workspace, f.comp.primaryOutput()), f.right);
        f.comp.executeBindAction("layout-mode scroll");
        QCOMPARE(settings->disabledDesktops(Mode::Scrolling), QStringList{f.left + QStringLiteral("/1")});
    }

    /// A part that is off has a mode of its own. The key for the next mode turns it on with that mode.
    void testNextModeTurnsOnAPartWithItsOwnMode()
    {
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-keyownmode"), 0.5));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        QVERIFY(f.tilePart(f.right));
        f.comp.focusView({});
        f.comp.injectPointerMotionAbsolute(1, 900, 100);
        f.comp.executeBindAction("layout-mode off");
        QVERIFY(f.placement->isPartOff(workspace, f.right));
        f.comp.executeBindAction("layout-mode-next");
        QVERIFY(!f.placement->isPartOff(workspace, f.right));
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Scroll);
        QCOMPARE(f.placement->runtime()->layoutManager()->modeForScreen(f.right, 1, {}),
                 PhosphorZones::AssignmentEntry::Autotile);

        // Its own mode is off for this part. The part stays off, and the reason is not a rule.
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        auto* const settings = f.placement->runtime()->settings();
        f.comp.executeBindAction("layout-mode off");
        QVERIFY(settings->setDisabledMonitors(Mode::Autotile, {f.right}));
        QTest::ignoreMessage(
            QtWarningMsg,
            QRegularExpression(QStringLiteral("No shell shows the message: \"Tiling is off for this screen\"")));
        f.comp.executeBindAction("layout-mode-next");
        QTest::qWait(100);
        QVERIFY(f.placement->isPartOff(workspace, f.right));

        // The settings turn tiling off. The engine then gives the part snapping, and the key turns it on with that.
        QVERIFY(settings->setDisabledMonitors(Mode::Autotile, {}));
        settings->setAutotileEnabled(false);
        f.comp.executeBindAction("layout-mode-next");
        QVERIFY(!f.placement->isPartOff(workspace, f.right));
        QCOMPARE(f.placement->runningLayoutMode(workspace, f.right), WorkspaceLayoutMode::Snap);
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Scroll);
    }

    /// The next mode is one that is on in the settings and for the screen.
    void testNextModePassesOverAModeThatIsOff()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-keynext")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        settings->setScrollingEnabled(false);
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Autotile));
        for (const WorkspaceLayoutMode mode :
             {WorkspaceLayoutMode::Snap, WorkspaceLayoutMode::Autotile, WorkspaceLayoutMode::Snap}) {
            f.comp.executeBindAction("layout-mode-next");
            QCOMPARE(f.comp.workspaceLayoutMode(workspace), mode);
        }
        settings->setScrollingEnabled(true);
        QVERIFY(settings->setDisabledMonitors(PhosphorZones::AssignmentEntry::Autotile,
                                              {f.placement->screenIdForOutput(f.comp.primaryOutput())}));
        for (const WorkspaceLayoutMode mode :
             {WorkspaceLayoutMode::Scroll, WorkspaceLayoutMode::Snap, WorkspaceLayoutMode::Scroll}) {
            f.comp.executeBindAction("layout-mode-next");
            QCOMPARE(f.comp.workspaceLayoutMode(workspace), mode);
        }
        settings->setScrollingEnabled(false);
        settings->setAutotileEnabled(false);
        for (int i = 0; i < 2; ++i) {
            QVERIFY(f.comp.cycleWorkspaceLayoutMode(workspace));
            QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Snap);
        }
        // The workspace has no mode of its own, and it runs the only one that is on. The key saves nothing.
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Default));
        QCOMPARE(f.placement->runtime()->layoutManager()->modeForScreen(
                     f.placement->screenIdForOutput(f.comp.primaryOutput()), 1, {}),
                 PhosphorZones::AssignmentEntry::Snapping);
        f.comp.executeBindAction("layout-mode-next");
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Default);
    }

    /// The workspace shows on each monitor. A mode key on another monitor keeps a part that is off, and without an
    /// active window the monitor below the pointer takes the key.
    void testModeKeyOnAnotherMonitorKeepsThePartOff()
    {
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offtwo"), 0.5));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid() && f.settle());
        const WorkspaceId workspace = f.comp.activeWorkspace();
        QVERIFY(f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.right, WorkspaceLayoutMode::Off));
        QVERIFY(f.placement->isPartOff(workspace, f.right));
        f.comp.focusView({});
        f.comp.injectPointerMotionAbsolute(1, 1500, 100);
        for (const std::string_view key : {"layout-mode scroll", "layout-mode-next", "layout-mode default"}) {
            f.comp.executeBindAction(key);
            QVERIFY(f.settle());
            QVERIFY2(f.placement->isPartOff(workspace, f.right), key.data());
            QVERIFY(!f.placement->isPartOff(workspace, f.left));
        }
        QVERIFY(f.placement->chooseLayoutModeOn(workspace, second, {}, WorkspaceLayoutMode::Snap));
        QVERIFY(f.placement->isPartOff(workspace, f.right));
        // The monitor has no parts, so "off" there is for the whole workspace.
        f.comp.executeBindAction("layout-mode off");
        QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Off);
    }

    /// The last workspace goes away with its "off". The next workspace with that number does not get it.
    void testOffGoesWithTheLastWorkspace_data()
    {
        QTest::addColumn<bool>("isWhole");
        QTest::addColumn<bool>("isRepaired");
        QTest::addColumn<bool>("isAdded");
        QTest::newRow("one part") << false << false << false;
        QTest::newRow("whole workspace") << true << false << false;
        QTest::newRow("one part, after a repair of the file") << false << true << false;
        QTest::newRow("one part, and the repair turns off the other one") << false << true << true;
    }
    void testOffGoesWithTheLastWorkspace()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        QFETCH(const bool, isWhole);
        QFETCH(const bool, isRepaired);
        QFETCH(const bool, isAdded);
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offlast"), 0.5));
        auto* const settings = f.placement->runtime()->settings();
        const WorkspaceId last = f.comp.createWorkspace("last");
        QVERIFY(last.isValid() && f.settle());
        QCOMPARE(f.comp.orderedWorkspaces().back(), last);
        const QString number = QString::number(f.comp.workspacePosition(last));
        // The user turned off only snapping here, so this entry stays.
        const QString own = f.left + QLatin1Char('/') + number;
        const QString ownLater = QStringLiteral("OUT-1/") + QString::number(f.comp.workspacePosition(last) + 4);
        if (isWhole) {
            for (const Mode mode : {Mode::Snapping, Mode::Autotile, Mode::Scrolling}) {
                QVERIFY(settings->setDisabledDesktops(mode, {ownLater}));
            }
            QVERIFY(f.placement->chooseWorkspaceLayoutMode(last, WorkspaceLayoutMode::Off));
        } else {
            QVERIFY(settings->setDisabledDesktops(Mode::Snapping, {own}));
            QVERIFY(f.placement->chooseLayoutModeOn(last, f.comp.primaryOutput(), f.right, WorkspaceLayoutMode::Off));
        }
        QVERIFY(f.placement->isPartOff(last, f.right));
        if (isRepaired) {
            // The engine sees the broken file at a refused save. The user repairs it before the workspace goes away.
            const QString right = f.right + QLatin1Char('/') + number;
            if (isAdded) {
                for (const Mode mode : {Mode::Snapping, Mode::Autotile, Mode::Scrolling}) {
                    QVERIFY(settings->setDisabledDesktops(mode, {own, right}));
                }
            }
            QFile file(settings->rulesFilePath());
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QByteArray saved = file.readAll();
            file.close();
            if (isAdded) {
                // The engine does not know the entries of the other part. Only the repaired file has them.
                for (const Mode mode : {Mode::Snapping, Mode::Autotile, Mode::Scrolling}) {
                    QVERIFY(settings->setDisabledDesktops(mode, {right}));
                }
            }
            for (const QByteArray& text : {QByteArrayLiteral("{ broken"), saved}) {
                QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size());
                file.close();
                if (text != saved) {
                    QVERIFY(!f.placement->chooseWorkspaceLayoutMode(last, WorkspaceLayoutMode::Snap));
                }
            }
        }
        QVERIFY(f.comp.removeWorkspace(last));
        QVERIFY(f.settle());
        QCOMPARE(settings->disabledDesktops(Mode::Snapping),
                 isAdded ? QStringList() : QStringList{isWhole ? ownLater : own});
        QCOMPARE(settings->disabledDesktops(Mode::Autotile), isWhole ? QStringList{ownLater} : QStringList());
        QCOMPARE(settings->disabledDesktops(Mode::Scrolling), isWhole ? QStringList{ownLater} : QStringList());
    }

    /// After a restart, the workspaces that have a part that is off can come later. A spare workspace that comes and
    /// goes does not end their "off", but a workspace that showed ends it.
    void testOffWaitsForItsWorkspace()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offlater"), 0.5));
        auto* const settings = f.placement->runtime()->settings();
        const WorkspaceId first = f.comp.activeWorkspace();
        const std::size_t size = f.comp.orderedWorkspaces().size();
        const QString next = f.right + QLatin1Char('/') + QString::number(size + 1);
        const QString nextWhole = QStringLiteral("OUT-1/") + QString::number(size + 1);
        const QString later = f.right + QLatin1Char('/') + QString::number(size + 2);
        for (const Mode mode : {Mode::Snapping, Mode::Autotile, Mode::Scrolling}) {
            QVERIFY(settings->setDisabledDesktops(mode, {nextWhole, next, later}));
        }
        const WorkspaceId spare = f.comp.createWorkspace("spare");
        QVERIFY(spare.isValid() && f.settle());
        QVERIFY(f.placement->isPartOff(spare, f.right));
        QVERIFY(f.comp.removeWorkspace(spare));
        QVERIFY(f.settle());
        QCOMPARE(settings->disabledDesktops(Mode::Snapping), (QStringList{nextWhole, next, later}));

        const WorkspaceId used = f.comp.createWorkspace("used");
        QVERIFY(used.isValid() && f.settle());
        QVERIFY(f.comp.activateWorkspace(used));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateWorkspace(first));
        QVERIFY(f.settle());
        QVERIFY(f.comp.removeWorkspace(used));
        QVERIFY(f.settle());
        QCOMPARE(settings->disabledDesktops(Mode::Snapping), QStringList{later});
    }

    /// "Off" of the whole workspace names the monitor and its parts. After a restart the parts come on one by one, or
    /// another split turns them on, and no entry of the monitor stays.
    void testWholeOffEndsAfterARestart_data()
    {
        QTest::addColumn<QString>("end");
        for (const char* const end : {"each part", "default mode", "no split", "three parts"}) {
            QTest::newRow(end) << QString::fromLatin1(end);
        }
    }
    void testWholeOffEndsAfterARestart()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        QFETCH(const QString, end);
        const QString name = QStringLiteral("phosphor-test-p6-offwholerestart");
        const QString output = QStringLiteral("OUT-1");
        const auto splitOf = [&](int count) {
            PhosphorScreens::VirtualScreenConfig config{output, {}};
            for (int i = 0; i < count; ++i) {
                config.screens.append({PhosphorIdentity::VirtualScreenId::make(output, i), output, QString::number(i),
                                       QRectF(double(i) / count, 0, 1.0 / count, 1), i});
            }
            return config;
        };
        ModeFixture f;
        QVERIFY(f.init(name));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        QVERIFY(f.placement->runtime()->settings()->setVirtualScreenConfig(output, splitOf(2)));
        f.placement->runtime()->settings()->save();
        QVERIFY(f.settle());
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Off));
        f.placement->stop();
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Default)); // No session keeps "off".
        PlacementControllerOptions opts;
        opts.registerOnSessionBus = false;
        opts.appDirectoryName = name;
        f.placement = std::make_unique<PlacementController>(&f.comp, opts);
        QVERIFY(f.placement->start());
        QVERIFY(f.settle());
        auto* const settings = f.placement->runtime()->settings();
        const QStringList parts = f.placement->partsOf(f.comp.primaryOutput());
        QCOMPARE(parts.size(), 2);
        QCOMPARE(settings->disabledDesktops(Mode::Snapping).size(), 3);
        if (end == QStringLiteral("each part")) {
            for (const QString& part : parts) {
                QVERIFY(f.placement->isPartOff(workspace, part));
                QVERIFY(f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), part,
                                                        WorkspaceLayoutMode::Default));
                QVERIFY(!f.placement->isPartOff(workspace, part));
            }
        } else if (end == QStringLiteral("default mode")) {
            QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Default));
        } else {
            QVERIFY(settings->setVirtualScreenConfig(output, splitOf(end == QStringLiteral("no split") ? 0 : 3)));
        }
        QVERIFY(f.settle());
        for (const Mode mode : {Mode::Snapping, Mode::Autotile, Mode::Scrolling}) {
            QCOMPARE(settings->disabledDesktops(mode), QStringList());
        }
    }

    /// The end of "off" of the whole workspace is for the parts of a monitor that is away too.
    void testEndOfOffWhileTheSplitMonitorIsAway()
    {
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offaway"), 0.5));
        QVERIFY(f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0}).isValid());
        QVERIFY(f.settle());
        const WorkspaceId workspace = f.comp.activeWorkspace();
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Off));
        QVERIFY(f.placement->isPartOff(workspace, f.right));
        QVERIFY(f.comp.removeOutput(f.comp.primaryOutput()));
        QVERIFY(f.settle());
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Autotile));
        QVERIFY(!f.placement->isPartOff(workspace, f.left));
        QVERIFY(!f.placement->isPartOff(workspace, f.right));
    }

    /// The mode of the settings on a part that is off leaves what the user turned off on another monitor.
    void testDefaultModeOnAPartKeepsTheChoiceOfTheSettings()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offdefault"), 0.5));
        QVERIFY(f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0}).isValid());
        QVERIFY(f.settle());
        auto* const settings = f.placement->runtime()->settings();
        const QStringList own{QStringLiteral("OUT-2/1")};
        QVERIFY(settings->setDisabledDesktops(Mode::Snapping, own));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const auto choose = [&](WorkspaceLayoutMode mode) {
            return f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.right, mode);
        };
        QVERIFY(choose(WorkspaceLayoutMode::Off));
        QVERIFY(choose(WorkspaceLayoutMode::Default));
        QVERIFY(!f.placement->isPartOff(workspace, f.right));
        QCOMPARE(settings->disabledDesktops(Mode::Snapping), own);
    }

    /// The engine cannot save the end of "off" when the split changes. The next choice of a mode repairs it.
    void testRefusedSplitChangeIsRepairedByTheNextChoice_data()
    {
        QTest::addColumn<int>("parts");
        QTest::addColumn<bool>("isOffAgain");
        QTest::newRow("no split") << 0 << false;
        QTest::newRow("three parts") << 3 << false;
        QTest::newRow("three parts, off again") << 3 << true;
    }
    void testRefusedSplitChangeIsRepairedByTheNextChoice()
    {
        QFETCH(const int, parts);
        QFETCH(const bool, isOffAgain);
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offsplitrefused"), 0.5));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        QVERIFY(f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.right, WorkspaceLayoutMode::Off));
        if (isOffAgain) {
            // Another entry follows the one of the part. The engine does not write a list with only another order.
            const QString entry = f.right + QLatin1Char('/') + QString::number(f.comp.workspacePosition(workspace));
            for (const auto mode : {PhosphorZones::AssignmentEntry::Snapping, PhosphorZones::AssignmentEntry::Autotile,
                                    PhosphorZones::AssignmentEntry::Scrolling}) {
                QVERIFY(settings->setDisabledDesktops(mode, {entry, QStringLiteral("OUT-9/3")}));
            }
        }
        QFile file(settings->rulesFilePath());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray saved = file.readAll();
        file.close();
        const auto write = [&](const QByteArray& text) {
            const bool written =
                file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            file.close();
            return written;
        };
        QVERIFY(write(QByteArrayLiteral("{ broken")));
        const QString output = QStringLiteral("OUT-1");
        PhosphorScreens::VirtualScreenConfig changed{output, {}};
        for (int i = 0; i < parts; ++i) {
            changed.screens.append({PhosphorIdentity::VirtualScreenId::make(output, i), output, QString::number(i),
                                    QRectF(double(i) / parts, 0, 1.0 / parts, 1), i});
        }
        QVERIFY(f.placement->runtime()->screenManager()->setVirtualScreenConfig(output, changed));
        QVERIFY(f.settle());
        QVERIFY(!settings->disabledDesktops(PhosphorZones::AssignmentEntry::Snapping).isEmpty());
        if (isOffAgain) {
            // The part is off already, so this choice writes nothing and the broken file does not stop it.
            QVERIFY(
                f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.right, WorkspaceLayoutMode::Off));
        }
        QVERIFY(write(saved));
        if (isOffAgain) {
            // The user turns this part off again before the next choice, so that choice leaves it off.
            QVERIFY(f.placement->isPartOff(workspace, f.right));
            QVERIFY(
                f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.right, WorkspaceLayoutMode::Off));
            QVERIFY(f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.left,
                                                    WorkspaceLayoutMode::Autotile));
            QVERIFY(f.placement->isPartOff(workspace, f.right));
            return;
        }
        // The mode is for another part, and it repairs the lists of all of them.
        QVERIFY(
            f.placement->chooseLayoutModeOn(workspace, f.comp.primaryOutput(), f.left, WorkspaceLayoutMode::Autotile));
        for (const auto mode : {PhosphorZones::AssignmentEntry::Snapping, PhosphorZones::AssignmentEntry::Autotile,
                                PhosphorZones::AssignmentEntry::Scrolling}) {
            QCOMPARE(settings->disabledDesktops(mode), QStringList());
        }
    }

    /// The user repairs the rules file after a refused save, and the repaired file turns more off than the engine
    /// knows.
    void testRepairedFileCountsBeforeTheNextStep_data()
    {
        QTest::addColumn<QString>("step");
        for (const char* const step : {"split change", "same mode", "stored mode"}) {
            QTest::newRow(step) << QString::fromLatin1(step);
        }
    }
    void testRepairedFileCountsBeforeTheNextStep()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        QFETCH(const QString, step);
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offrepaired"), 0.5));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        const QString suffix = QLatin1Char('/') + QString::number(f.comp.workspacePosition(workspace));
        const bool isStored = step == QStringLiteral("stored mode");
        QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        if (isStored) {
            QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Off));
        }
        QFile file(settings->rulesFilePath());
        const auto write = [&](const QByteArray& text) {
            const bool written =
                file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            file.close();
            return written;
        };
        // "Off" can name a monitor that is away.
        const QString added = (isStored ? QStringLiteral("OUT-9") : f.left) + suffix;
        const QStringList known = settings->disabledDesktops(Mode::Snapping);
        QVERIFY(!known.contains(added));
        const auto turnOff = [&](const QStringList& entries) {
            return std::ranges::all_of(std::array{Mode::Snapping, Mode::Autotile, Mode::Scrolling}, [&](Mode mode) {
                return settings->setDisabledDesktops(mode, entries);
            });
        };
        QVERIFY(turnOff(known + QStringList{added}));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray repaired = file.readAll();
        file.close();
        QVERIFY(turnOff(known));
        // The engine sees the broken file at a refused save.
        QVERIFY(write(QByteArrayLiteral("{ broken")));
        QVERIFY(!f.placement->chooseWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Autotile));
        QVERIFY(write(repaired));
        QCOMPARE(settings->disabledDesktops(Mode::Snapping), known);
        if (step == QStringLiteral("split change")) {
            const QString output = QStringLiteral("OUT-1");
            PhosphorScreens::VirtualScreenConfig changed{output, {}};
            for (int i = 0; i < 3; ++i) {
                changed.screens.append({PhosphorIdentity::VirtualScreenId::make(output, i), output, QString::number(i),
                                        QRectF(double(i) / 3, 0, 1.0 / 3, 1), i});
            }
            QVERIFY(f.placement->runtime()->screenManager()->setVirtualScreenConfig(output, changed));
        } else if (isStored) {
            QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap, {}, /*chosen=*/false));
        } else {
            QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        }
        QVERIFY(f.settle());
        // The entries of the file count, so read it again if the step did not.
        f.placement->runtime()->layoutManager()->rereadRulesAfterFailure();
        for (const Mode mode : {Mode::Snapping, Mode::Autotile, Mode::Scrolling}) {
            QCOMPARE(settings->disabledDesktops(mode), QStringList());
        }
    }

    /// The settings turned the desktop off after the choice of its mode. The same mode over the socket turns it on.
    void testSameModeOverTheSocketTurnsTheDesktopOn()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-samemode")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        const QString entry = QStringLiteral("OUT-1/") + QString::number(f.comp.workspacePosition(workspace));
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        for (const Mode mode : {Mode::Snapping, Mode::Autotile, Mode::Scrolling}) {
            QVERIFY(settings->setDisabledDesktops(mode, {entry}));
        }
        // An apply of the stored mode is no choice, so the desktop stays off.
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap, {}, /*chosen=*/false));
        QCOMPARE(settings->disabledDesktops(Mode::Snapping), QStringList{entry});
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
        for (const Mode mode : {Mode::Snapping, Mode::Autotile, Mode::Scrolling}) {
            QCOMPARE(settings->disabledDesktops(mode), QStringList());
        }
    }

    /// The settings turned one part off for one mode. A choice of this mode over the socket turns it on, also when the
    /// workspace has the mode already.
    void testModeOverTheSocketTurnsOnAPartThatIsOffForItOnly()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-partonemode"), 0.5));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        const QString entry = f.right + QLatin1Char('/') + QString::number(f.comp.workspacePosition(workspace));
        for (const WorkspaceLayoutMode before : {WorkspaceLayoutMode::Snap, WorkspaceLayoutMode::Scroll}) {
            QVERIFY(f.placement->chooseWorkspaceLayoutMode(workspace, before));
            QVERIFY(settings->setDisabledDesktops(Mode::Snapping, {entry}));
            QVERIFY(f.settle());
            QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Snap));
            QCOMPARE(settings->disabledDesktops(Mode::Snapping), QStringList());
        }
    }

    /// Another program turned the placement of the workspace on. The mode "off" over the socket turns it off again.
    void testOffOverTheSocketIsNoRepeatAfterTheSettings()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offagain")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        auto* const settings = f.placement->runtime()->settings();
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Off));
        const QStringList off = settings->disabledDesktops(Mode::Snapping);
        QVERIFY(!off.isEmpty());
        QVERIFY(settings->setDisabledDesktops(Mode::Snapping, {}));
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Off));
        QCOMPARE(settings->disabledDesktops(Mode::Snapping), off);
    }

    /// A choice while the output is disabled has no effect yet. The same choice after that has it.
    void testModeOverTheSocketAfterTheOutputWasDisabled()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-outputaway")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const OutputId output = f.comp.primaryOutput();
        auto* const settings = f.placement->runtime()->settings();
        for (const WorkspaceLayoutMode mode : {WorkspaceLayoutMode::Off, WorkspaceLayoutMode::Snap}) {
            const bool isOff = mode == WorkspaceLayoutMode::Off;
            QVERIFY(
                f.comp.setWorkspaceLayoutMode(workspace, isOff ? WorkspaceLayoutMode::Snap : WorkspaceLayoutMode::Off));
            QVERIFY(f.settle());
            QCOMPARE(settings->disabledDesktops(Mode::Snapping).isEmpty(), isOff);
            QVERIFY(f.comp.setOutputEnabled(output, false));
            QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, mode));
            QVERIFY(f.comp.setOutputEnabled(output, true));
            QVERIFY(f.settle());
            QCOMPARE(settings->disabledDesktops(Mode::Snapping).isEmpty(), isOff);
            QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, mode));
            QCOMPARE(settings->disabledDesktops(Mode::Snapping).isEmpty(), !isOff);
        }
    }

    /// The same between two modes, two algorithms, and a mode and none. A repeat after that writes nothing.
    void testModeChangeOverTheSocketWhileAnOutputIsDisabled_data()
    {
        QTest::addColumn<QString>("before");
        QTest::addColumn<QString>("after");
        QTest::addColumn<QString>("algorithm");
        QTest::addColumn<bool>("hasOther");
        for (const bool hasOther : {false, true}) {
            const char* const outputs = hasOther ? "one of two outputs" : "the only output";
            QTest::addRow("snap to scroll, %s", outputs) << "snap" << "scroll" << QString() << hasOther;
            QTest::addRow("snap to default, %s", outputs) << "snap" << "default" << QString() << hasOther;
            QTest::addRow("off to snap, %s", outputs) << "off" << "snap" << QString() << hasOther;
            QTest::addRow("another algorithm, %s", outputs)
                << "autotile" << "autotile" << QStringLiteral("p6-test-split") << hasOther;
        }
    }
    void testModeChangeOverTheSocketWhileAnOutputIsDisabled()
    {
        using Entry = PhosphorZones::AssignmentEntry;
        QFETCH(const QString, before);
        QFETCH(const QString, after);
        QFETCH(const QString, algorithm);
        QFETCH(const bool, hasOther);
        const auto modeOf = [](const QString& name) {
            return name == QStringLiteral("snap")    ? WorkspaceLayoutMode::Snap
                : name == QStringLiteral("scroll")   ? WorkspaceLayoutMode::Scroll
                : name == QStringLiteral("autotile") ? WorkspaceLayoutMode::Autotile
                : name == QStringLiteral("off")      ? WorkspaceLayoutMode::Off
                                                     : WorkspaceLayoutMode::Default;
        };
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-outputmode")));
        OutputId output = f.comp.primaryOutput();
        QString screenId = QStringLiteral("OUT-1");
        if (hasOther) {
            output = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
            screenId = QStringLiteral("OUT-2");
            QVERIFY(output.isValid());
        }
        QVERIFY(f.settle());
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const int desktop = static_cast<int>(f.comp.workspacePosition(workspace));
        auto* const layouts = f.placement->runtime()->layoutManager();
        const auto choose = [&] {
            return f.comp.setWorkspaceLayoutMode(workspace, modeOf(after), algorithm.toStdString());
        };
        const auto hasMode = [&] {
            const Entry entry = layouts->exactContextEntry(screenId, desktop, QString());
            if (modeOf(after) == WorkspaceLayoutMode::Default) {
                return !layouts->hasExplicitAssignment(screenId, desktop, QString());
            }
            return layouts->exactContextDeclaresEngineMode(screenId, desktop, QString())
                && entry.mode
                == (after == QStringLiteral("snap")         ? Entry::Snapping
                        : after == QStringLiteral("scroll") ? Entry::Scrolling
                                                            : Entry::Autotile)
                && (algorithm.isEmpty() || entry.tilingAlgorithm == algorithm);
        };
        if (modeOf(before) == WorkspaceLayoutMode::Off) {
            // The workspace had another mode before "off".
            QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, WorkspaceLayoutMode::Scroll));
        }
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, modeOf(before)));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setOutputEnabled(output, false));
        QVERIFY(choose());
        QVERIFY(f.comp.setOutputEnabled(output, true));
        QVERIFY(f.settle());
        QVERIFY(!hasMode());
        QVERIFY(choose());
        QVERIFY(hasMode());
        QCOMPARE(f.placement->runtime()->settings()->disabledDesktops(Entry::Snapping), QStringList());
        QSignalSpy changes(f.placement.get(), &PlacementController::workspaceLayoutModeChanged);
        QVERIFY(choose());
        QCOMPARE(changes.count(), 0);
        QVERIFY(hasMode());
    }

    /// The rule of the workspace is off, or a switch for this session hides it. A choice over the socket then has its
    /// effect, and the next one is a repeat. A rule that the user switched off stays when the mode is the default one.
    void testModeOverTheSocketAfterARuleOrASwitch_data()
    {
        QTest::addColumn<QString>("before"); ///< The mode of the workspace
        QTest::addColumn<QString>("saved"); ///< The mode that something else saves after that
        QTest::addColumn<bool>("isRuleOff");
        QTest::addColumn<QString>("session"); ///< The mode for this session
        QTest::addColumn<QString>("chosen");
        QTest::addColumn<bool>("isForAllDesktops"); ///< The switch for this session is one for all desktops
        QTest::newRow("rule off, scroll") << "scroll" << "" << true << "" << "scroll" << false;
        QTest::newRow("rule off, snap") << "snap" << "" << true << "" << "snap" << false;
        QTest::newRow("rule off, default") << "scroll" << "" << true << "" << "default" << false;
        QTest::newRow("session, scroll") << "scroll" << "" << false << "snap" << "scroll" << false;
        QTest::newRow("session, default") << "default" << "" << false << "scroll" << "default" << false;
        QTest::newRow("rule off and session, default") << "scroll" << "" << true << "snap" << "default" << false;
        QTest::newRow("session hides another saved mode")
            << "scroll" << "snap" << false << "scroll" << "scroll" << false;
        QTest::newRow("session of all desktops, snap") << "snap" << "" << false << "scroll" << "snap" << true;
        QTest::newRow("session of all desktops, default") << "default" << "" << false << "scroll" << "default" << true;
    }
    void testModeOverTheSocketAfterARuleOrASwitch()
    {
        using Entry = PhosphorZones::AssignmentEntry;
        QFETCH(const QString, before);
        QFETCH(const QString, saved);
        QFETCH(const bool, isRuleOff);
        QFETCH(const QString, session);
        QFETCH(const QString, chosen);
        QFETCH(const bool, isForAllDesktops);
        const auto modeOf = [](const QString& name) {
            return name == QStringLiteral("snap")  ? WorkspaceLayoutMode::Snap
                : name == QStringLiteral("scroll") ? WorkspaceLayoutMode::Scroll
                                                   : WorkspaceLayoutMode::Default;
        };
        const auto engineModeOf = [](const QString& name) {
            return name == QStringLiteral("snap") ? Entry::Snapping : Entry::Scrolling;
        };
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-samerule")));
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const QString screen = QStringLiteral("OUT-1");
        const int desktop = static_cast<int>(f.comp.workspacePosition(workspace));
        auto* const runtime = f.placement->runtime();
        auto* const layouts = runtime->layoutManager();
        const auto assign = [&](const QString& mode, int number) {
            Entry entry = layouts->assignmentWriteSeed(screen, number, {});
            entry.mode = engineModeOf(mode);
            layouts->setAssignmentEntryDirect(screen, number, {}, entry);
        };
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, modeOf(before)));
        if (!saved.isEmpty()) {
            assign(saved, desktop);
            QCOMPARE(layouts->exactContextEntry(screen, desktop, {}).mode, engineModeOf(saved));
        }
        if (isRuleOff) {
            auto* const service = runtime->ruleService();
            const QJsonDocument stored = QJsonDocument::fromJson(service->getAllRules().toUtf8());
            const QJsonArray rules = stored.object().value(QLatin1StringView("rules")).toArray();
            for (const QJsonValue& rule : rules) {
                if (QJsonDocument(rule.toObject()).toJson().contains(screen.toUtf8())) {
                    QVERIFY(service->setRuleEnabled(rule.toObject().value(QLatin1StringView("id")).toString(), false));
                }
            }
            QVERIFY(layouts->hasExplicitAssignment(screen, desktop, {}));
            QVERIFY(!layouts->hasEnabledAssignment(screen, desktop, {}));
        }
        if (!session.isEmpty()) {
            runtime->settings()->setSessionOnlyLayoutSwitches(true);
            const PhosphorZones::LayoutRegistry::LayoutSwitchScope scope(layouts);
            const int number = isForAllDesktops ? 0 : desktop;
            assign(session, number);
            QVERIFY(layouts->hasSessionAssignment(screen, number, {}));
        }
        QVERIFY(f.settle());

        QSignalSpy applied(runtime->layoutService(), &PhosphorEngineRuntime::LayoutService::assignmentChangesApplied);
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, modeOf(chosen)));
        const bool isDefault = modeOf(chosen) == WorkspaceLayoutMode::Default;
        // The windows go to the places of the mode. A default over a rule that is off changes nothing for them.
        const bool isApplied = std::ranges::any_of(applied, [&](const QList<QVariant>& arguments) {
            return arguments.at(0).toStringList().contains(screen);
        });
        QCOMPARE(isApplied, !(isDefault && isRuleOff && session.isEmpty()));
        QCOMPARE(layouts->sessionAssignments().size(), 0);
        QCOMPARE(layouts->hasEnabledAssignment(screen, desktop, {}), !isDefault);
        if (isDefault) {
            QCOMPARE(layouts->hasExplicitAssignment(screen, desktop, {}), isRuleOff);
        } else {
            QCOMPARE(layouts->exactContextEntry(screen, desktop, {}).mode, engineModeOf(chosen));
            QCOMPARE(layouts->modeForScreen(screen, desktop, {}), engineModeOf(chosen));
        }
        QSignalSpy changes(f.placement.get(), &PlacementController::workspaceLayoutModeChanged);
        QVERIFY(f.comp.setWorkspaceLayoutMode(workspace, modeOf(chosen)));
        QCOMPARE(changes.count(), 0);
    }

    /// The workspace is off, so a change of the split moves no window.
    void testSplitChangeWhileOffMovesNoWindow_data()
    {
        QTest::addColumn<QString>("before");
        for (const char* const mode : {"snap", "autotile", "scroll"}) {
            QTest::newRow(mode) << QString::fromLatin1(mode);
        }
    }
    void testSplitChangeWhileOffMovesNoWindow()
    {
        QFETCH(const QString, before);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-offwhole")));
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        const ViewId view = f.openSnapped(RectI{8, 8, 588, 784});
        QVERIFY(view.isValid());
        QVERIFY(ipc.setLayoutMode({}, before));
        QVERIFY(f.settle());
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("off")));
        QVERIFY(f.settle());
        const RectI moved{420, 260, 300, 200};
        QVERIFY(f.comp.setViewGeometry(view, moved));
        QVERIFY(f.settle());
        const QString output = QStringLiteral("OUT-1");
        for (const int count : {2, 3, 0}) {
            PhosphorScreens::VirtualScreenConfig config{output, {}};
            for (int i = 0; i < count; ++i) {
                config.screens.append({PhosphorIdentity::VirtualScreenId::make(output, i), output, QString::number(i),
                                       QRectF(double(i) / count, 0, 1.0 / count, 1), i});
            }
            QVERIFY(f.placement->runtime()->screenManager()->setVirtualScreenConfig(output, config));
            QTest::qWait(600); // The engine lays out once more after its timer.
            QVERIFY(f.settle());
            QCOMPARE(f.comp.views().hot(view)->geometry, moved);
            for (const QString& part : f.placement->partsOf(f.comp.primaryOutput())) {
                QVERIFY(f.placement->isPartOff(f.comp.activeWorkspace(), part));
            }
        }
    }

    void testEndOfOffLaysOutTheWindows_data()
    {
        QTest::addColumn<QString>("before");
        QTest::addColumn<QString>("mode");
        QTest::addColumn<bool>("isHidden");
        QTest::addColumn<bool>("isRefusedFirst");
        const auto rows = [](const char* before, const char* mode, bool isHidden) {
            for (const bool isRefusedFirst : {false, true}) {
                QTest::addRow("%s, off, %s%s%s", before, mode, isHidden ? ", hidden" : "",
                              isRefusedFirst ? ", refused, then again" : "")
                    << QString::fromLatin1(before) << QString::fromLatin1(mode) << isHidden << isRefusedFirst;
            }
        };
        rows("scroll", "snap", false);
        rows("snap", "snap", false);
        rows("scroll", "snap", true);
        rows("snap", "snap", true);
        rows("scroll", "autotile", false);
        rows("autotile", "scroll", false);
    }

    /// The user moves a window while its workspace is off. The end of "off" gives it the place of the new mode, also
    /// after a refused choice.
    void testEndOfOffLaysOutTheWindows()
    {
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        QFETCH(const QString, before);
        QFETCH(const QString, mode);
        QFETCH(const bool, isHidden);
        QFETCH(const bool, isRefusedFirst);
        const bool snaps = mode == QStringLiteral("snap");
        const bool scrolls = mode == QStringLiteral("scroll");
        const Mode engineMode = snaps ? Mode::Snapping : scrolls ? Mode::Scrolling : Mode::Autotile;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-endofoff")));
        auto* const runtime = f.placement->runtime();
        auto* const settings = runtime->settings();
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const QString screen = f.placement->screenIdForOutput(f.comp.primaryOutput());
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        const ViewId vid = f.openSnapped(RectI{8, 8, 588, 784});
        QVERIFY(vid.isValid());
        const QString id = f.placement->canonicalIdForView(vid);
        const WorkspaceId second = f.comp.createWorkspace("second");
        if (snaps) {
            // The engine applies all zones once more 400 ms after its start. That must not hide a missing layout.
            QTest::qWait(600);
        }
        QVERIFY(ipc.setLayoutMode({}, before));
        QVERIFY(f.settle());
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("off")));
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));
        const RectI moved{420, 260, 300, 200};
        QVERIFY(f.comp.setViewGeometry(vid, moved));
        QVERIFY(f.settle());
        const QString number = QString::number(f.comp.workspacePosition(workspace));
        if (isHidden) {
            QVERIFY(f.comp.activateWorkspace(second));
            QVERIFY(f.settle());
        }
        if (isRefusedFirst) {
            QFile file(settings->rulesFilePath());
            const auto write = [&](const QByteArray& text) {
                const bool written =
                    file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
                file.close();
                return written;
            };
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QByteArray saved = file.readAll();
            file.close();
            const Mode modeBefore = runtime->layoutManager()->modeForScreen(screen, 1, {});
            QVERIFY(write(QByteArrayLiteral("{ broken")));
            QVERIFY(!ipc.setLayoutMode(number, mode));
            // A refused choice changes nothing in the engine.
            QCOMPARE(runtime->layoutManager()->modeForScreen(screen, 1, {}), modeBefore);
            QCOMPARE(settings->disabledDesktops(engineMode).size(), 1);
            QVERIFY(f.settle());
            QCOMPARE(f.comp.workspaceLayoutMode(workspace), WorkspaceLayoutMode::Off);
            QCOMPARE(f.placement->runningLayoutMode(workspace), WorkspaceLayoutMode::Default);
            QCOMPARE(f.comp.views().hot(vid)->geometry, moved);
            QVERIFY(write(saved));
        }
        QVERIFY(ipc.setLayoutMode(number, mode));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateWorkspace(workspace));
        QVERIFY(f.settle());
        QCOMPARE(f.placement->runningLayoutMode(workspace),
                 snaps         ? WorkspaceLayoutMode::Snap
                     : scrolls ? WorkspaceLayoutMode::Scroll
                               : WorkspaceLayoutMode::Autotile);
        if (snaps) {
            const QRect zone = runtime->windowTracker()->zoneGeometryRect(
                runtime->windowTracker()->getZoneForWindow(id), QStringLiteral("OUT-1"));
            QVERIFY(zone.isValid());
            QCOMPARE(f.comp.viewFrameGeometry(vid), (RectI{zone.x(), zone.y(), zone.width(), zone.height()}));
            return;
        }
        QTRY_VERIFY(f.settle() && f.comp.views().hot(vid)->geometry != moved);
        QCOMPARE(runtime->scrollEngine()->isWindowTracked(id), scrolls);
        QCOMPARE(runtime->autotileEngine()->isWindowTracked(id), !scrolls);
        f.checkLayout(scrolls, vid);
    }

    void testEndOfOffOutOfViewFollowsTheSettings_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::addColumn<QString>("monitorOff");
        QTest::addColumn<bool>("isScrollingOff");
        QTest::addColumn<bool>("snaps");
        const auto row = [](const char* mode, const char* monitorOff, bool isScrollingOff, bool snaps) {
            QTest::addRow("%s, turned off on the monitor: %s%s", mode, monitorOff,
                          isScrollingOff ? ", no scrolling in the settings" : "")
                << QString::fromLatin1(mode) << QString::fromLatin1(monitorOff) << isScrollingOff << snaps;
        };
        row("snap", "nothing", false, true);
        row("snap", "snap", false, false);
        row("scroll", "nothing", true, true);
        row("scroll", "snap", true, false);
        row("scroll", "scroll", false, true);
        row("scroll", "scroll", true, true);
        row("autotile", "autotile", false, true);
    }

    /// The end of "off" on a workspace out of view puts its window into the zone only where the engine snaps. The
    /// engine also snaps where the settings turn off the mode of the workspace.
    void testEndOfOffOutOfViewFollowsTheSettings()
    {
        QFETCH(const QString, mode);
        QFETCH(const QString, monitorOff);
        QFETCH(const bool, isScrollingOff);
        QFETCH(const bool, snaps);
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-endofoffset")));
        auto* const runtime = f.placement->runtime();
        auto* const settings = runtime->settings();
        const WorkspaceId workspace = f.comp.activeWorkspace();
        const QString number = QString::number(f.comp.workspacePosition(workspace));
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        const RectI zone{8, 8, 388, 784};
        const ViewId vid = f.openSnapped(zone);
        QVERIFY(vid.isValid());
        QCOMPARE(f.comp.viewFrameGeometry(vid), zone);
        const WorkspaceId second = f.comp.createWorkspace("second");
        // The engine applies all zones once more 400 ms after its start. That must not hide a missing layout.
        QTest::qWait(600);
        settings->setScrollingEnabled(!isScrollingOff);
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("off")));
        const RectI moved{420, 260, 300, 200};
        QVERIFY(f.comp.setViewGeometry(vid, moved));
        QVERIFY(f.settle());
        const RectI free = f.comp.viewFrameGeometry(vid);
        QVERIFY(f.comp.activateWorkspace(second));
        if (monitorOff != QStringLiteral("nothing")) {
            const Mode listed = monitorOff == QStringLiteral("snap") ? Mode::Snapping
                : monitorOff == QStringLiteral("scroll")             ? Mode::Scrolling
                                                                     : Mode::Autotile;
            QVERIFY(settings->setDisabledMonitors(listed, {QStringLiteral("OUT-1")}));
        }
        QVERIFY(f.settle());
        QVERIFY(ipc.setLayoutMode(number, mode));
        QVERIFY(f.settle());
        QCOMPARE(f.placement->runningLayoutMode(workspace),
                 snaps ? WorkspaceLayoutMode::Snap : WorkspaceLayoutMode::Default);
        // The window has its place before the user shows the workspace.
        QCOMPARE(f.comp.activeWorkspace(), second);
        QCOMPARE(f.comp.viewFrameGeometry(vid), snaps ? zone : free);
        QVERIFY(f.comp.activateWorkspace(workspace));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(vid), snaps ? zone : free);
    }

    /// The user repairs the file and adds an own entry in it. The first change of the workspace keeps the entry.
    void testRepairedRulesKeepTheEntryOfTheUser()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-repairentry")));
        constexpr auto kMode = PhosphorZones::AssignmentEntry::Snapping;
        auto* const settings = f.placement->runtime()->settings();
        const QString screen = f.placement->screenIdForOutput(f.comp.primaryOutput());
        const QString own = screen + QStringLiteral("/7");
        QVERIFY(settings->setDisabledDesktops(kMode, {own}));
        QFile file(settings->rulesFilePath());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray repaired = file.readAll();
        file.close();
        QVERIFY(settings->setDisabledDesktops(kMode, {}));

        const auto write = [&](const QByteArray& text) {
            const bool written =
                file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            file.close();
            return written;
        };
        QVERIFY(write(QByteArrayLiteral("{ broken")));
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        QVERIFY(!ipc.setLayoutMode({}, QStringLiteral("off")));
        QVERIFY(write(repaired));
        QVERIFY(ipc.setLayoutMode({}, QStringLiteral("off")));
        QVERIFY(settings->disabledDesktops(kMode).contains(own));
        QVERIFY(settings->disabledDesktops(kMode).contains(screen + QStringLiteral("/1")));
    }

    /// The first workspace of a window is off. The window has a zone on another one, to which it is pinned.
    void testZoneOnAPinnedWorkspaceGivesTheTileFrame()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-pinnedzone")));
        const WorkspaceId second = f.comp.createWorkspace("second");
        const QString zone = f.assignColumns(QStringLiteral("OUT-1"), 2);
        QVERIFY(!zone.isEmpty());
        QVERIFY(f.open(0, "app.pinnedzone", 300, 200));
        const ViewId vid = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(vid, true);
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Off));
        QVERIFY(f.comp.pinViewToWorkspace(vid, second));
        QVERIFY(f.comp.activateWorkspace(second));
        QVERIFY(f.settle());
        QVERIFY(f.comp.views().hot(vid)->workspace != second);
        f.placement->runtime()->windowTracker()->snapEngine()->commitSnap(f.placement->canonicalIdForView(vid), zone,
                                                                          QStringLiteral("OUT-1"));
        QVERIFY(f.settle());
        QVERIFY(
            !f.placement->runtime()->windowTracker()->getZoneForWindow(f.placement->canonicalIdForView(vid)).isEmpty());
        QVERIFY(f.comp.isViewTiled(vid));
    }

    /// The engine keeps the zone of a window on a hidden workspace when the window begins to float.
    void testFloatOfAHiddenSnappedWindowKeepsItsFrame()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-snaphiddenfloat")));
        const RectI frame{0, 0, 600, 800};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        QVERIFY(f.comp.activateWorkspace(f.comp.createWorkspace("second")));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewFloating(vid, true));
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
        QVERIFY(f.comp.setViewFloating(vid, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
    }

    /// A free resize of a window in a zone goes on after a state that begins and ends during it.
    void testResizeOfASnappedWindowGoesOnAfterAState()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-snapresize")));
        const ViewId vid = f.openSnapped(RectI{100, 100, 500, 400});
        QVERIFY(vid.isValid());
        f.comp.injectPointerMotionAbsolute(100, 600.0, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(vid, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, 620.0, 300.0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(vid, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(vid, false));
        QVERIFY(f.settle());
        const int before = f.comp.views().hot(vid)->geometry.width;
        f.comp.injectPointerMotionAbsolute(120, 660.0, 300.0);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(vid)->geometry.width, before + 40);
        f.comp.injectPointerButton(130, BTN_LEFT, false);
        QVERIFY(f.settle());
    }

    /// The shortcut for the focus does not show a minimized window again. A call that names the window does.
    void testFocusOfAZoneKeepsAMinimizedWindow()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-minfocus")));
        auto* const rt = f.placement->runtime();
        const QString layoutId =
            rt->layoutService()->createLayout(QStringLiteral("MinFocusTwoCol"), QStringLiteral("columns"));
        rt->layoutService()->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 0, layoutId, QString());
        rt->layoutService()->applyAssignmentChanges();
        const QJsonArray zones = QJsonDocument::fromJson(rt->layoutService()->getLayout(layoutId).toUtf8())
                                     .object()
                                     .value(QStringLiteral("zones"))
                                     .toArray();
        QVERIFY(zones.size() >= 2);
        auto* const wt = rt->windowTracker();
        std::array<ViewId, 2> views;
        std::array<QString, 2> ids;
        for (std::size_t i = 0; i < 2; ++i) {
            QVERIFY(f.open(i, i == 0 ? "app.minfocus.a" : "app.minfocus.b", 300, 200));
            views[i] = f.comp.stackingOrder().back();
            ids[i] = f.placement->canonicalIdForView(views[i]);
            const QString zone = zones.at(static_cast<qsizetype>(i)).toObject().value(QStringLiteral("id")).toString();
            wt->snapEngine()->commitSnap(ids[i], zone, QStringLiteral("OUT-1"));
            QVERIFY(f.settle());
        }
        const auto focusRight = [&]() {
            f.comp.focusView(views[0]);
            wt->snapEngine()->focusInDirection(QStringLiteral("right"), {ids[0], QStringLiteral("OUT-1")});
            return f.settle();
        };
        QVERIFY(focusRight());
        QCOMPARE(f.comp.activeView(), views[1]);

        QVERIFY(f.comp.setViewMinimized(views[1], true));
        QVERIFY(f.settle());
        QVERIFY(focusRight());
        QVERIFY(f.comp.views().hot(views[1])->minimized);
        QCOMPARE(f.comp.activeView(), views[0]);

        wt->activateWindow(ids[1]);
        QVERIFY(f.settle());
        QVERIFY(!f.comp.views().hot(views[1])->minimized);
        QCOMPARE(f.comp.activeView(), views[1]);
    }

    /// A step of the focus past the last tile shows the workspace beside it, but not behind the lock screen.
    void testFocusPastTheLastTileShowsTheNextWorkspace()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tilefocus")));
        f.chooseTiling(1, false);
        const WorkspaceId first = f.comp.activeWorkspace();
        QVERIFY(f.open(0, "app.tilefocus.a", 300, 200));
        const ViewId source = f.comp.stackingOrder().back();
        const WorkspaceId second = f.comp.createWorkspace("second");
        QVERIFY(f.comp.activateWorkspace(second));
        f.chooseTiling(2, false);
        QVERIFY(f.settle());
        QVERIFY(f.open(1, "app.tilefocus.b", 300, 200));
        const ViewId target = f.comp.stackingOrder().back();
        QVERIFY(f.comp.isViewTiled(source));
        QVERIFY(f.comp.isViewTiled(target));
        const auto focusRight = [&]() {
            f.comp.focusView(source);
            f.placement->runtime()->autotileEngine()->focusInDirection(
                QStringLiteral("right"), {f.placement->canonicalIdForView(source), QStringLiteral("OUT-1")});
            return f.settle();
        };

        QVERIFY(f.comp.activateWorkspace(first));
        QVERIFY(f.settle());
        f.comp.setSessionLocked(true);
        QVERIFY(focusRight());
        QCOMPARE(f.comp.activeWorkspace(), first);
        f.comp.setSessionLocked(false);
        QVERIFY(f.settle());

        QVERIFY(focusRight());
        QCOMPARE(f.comp.activeWorkspace(), second);
        QCOMPARE(f.comp.activeView(), target);
    }

    /// A tab that had a zone gives it up when it joins a group. The group follows the zone and the frame of its
    /// first tab, whichever tab shows.
    void testSnappedTabGroupHasOneZone()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabzone")));
        auto* const rt = f.placement->runtime();
        const QString layoutId =
            rt->layoutService()->createLayout(QStringLiteral("TabZoneTwoCol"), QStringLiteral("columns"));
        rt->layoutService()->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 0, layoutId, QString());
        rt->layoutService()->applyAssignmentChanges();
        const QJsonArray zones = QJsonDocument::fromJson(rt->layoutService()->getLayout(layoutId).toUtf8())
                                     .object()
                                     .value(QStringLiteral("zones"))
                                     .toArray();
        QVERIFY(zones.size() >= 2);
        const auto zone = [&zones](int index) {
            return zones.at(index).toObject().value(QStringLiteral("id")).toString();
        };
        auto* const wt = rt->windowTracker();
        std::array<ViewId, 2> views;
        std::array<QString, 2> ids;
        for (std::size_t i = 0; i < 2; ++i) {
            QVERIFY(f.open(i, i == 0 ? "app.tabzone.a" : "app.tabzone.b", 300, 200));
            views[i] = f.comp.stackingOrder().back();
            ids[i] = f.placement->canonicalIdForView(views[i]);
            wt->snapEngine()->commitSnap(ids[i], zone(static_cast<int>(i)), QStringLiteral("OUT-1"));
            QVERIFY(f.settle());
        }
        const TabGroupId gid = f.comp.createTabGroup(views[0]);
        QVERIFY(f.comp.addViewToTabGroup(gid, views[1]));
        QVERIFY(f.comp.activateTabInGroup(gid, views[1]));
        QVERIFY(f.settle());
        QCOMPARE(wt->getZoneForWindow(ids[0]), zone(0));
        QVERIFY(wt->getZoneForWindow(ids[1]).isEmpty());
        // Each tab has the frame of a tile, also the one that has no zone of its own.
        QVERIFY(f.comp.isViewTiled(views[0]));
        QVERIFY(f.comp.isViewTiled(views[1]));

        // The zone changes. The engine names the first tab, and the tab that shows gets the place.
        PhosphorProtocol::WindowGeometryEntry entry;
        entry.windowId = ids[0];
        entry.x = 40;
        entry.y = 60;
        entry.width = 500;
        entry.height = 600;
        entry.screenId = QStringLiteral("OUT-1");
        Q_EMIT wt->updatedWindowGeometriesReady({entry});
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(views[1]), (RectI{40, 60, 500, 600}));

        // The hidden first tab changes its title after a move. The tracker keeps the frame of the group.
        QVERIFY(f.comp.setViewGeometry(views[1], RectI{300, 120, 480, 400}));
        QVERIFY(f.settle());
        const RectI frame = f.comp.viewFrameGeometry(views[1]);
        xdg_toplevel_set_title(f.windows[0].toplevel, "New title");
        wl_surface_commit(f.windows[0].surface);
        QVERIFY(f.settle());
        QCOMPARE(wt->frameGeometry(ids[0]), QRect(frame.x, frame.y, frame.width, frame.height));
    }

    /// The engine keeps the row of the compositor through a create and a remove in one pass, a new order and a name.
    void testEngineFollowsTheDynamicRow()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-row")));
        WorkspaceConfig config;
        config.dynamic = true;
        f.comp.setWorkspaceConfig(config);
        auto* const desktops = f.placement->runtime()->virtualDesktopManager();
        const auto same = [&] {
            QStringList ids;
            for (const WorkspaceId wid : f.comp.orderedWorkspaces()) {
                ids.append(QString::fromStdString(f.comp.workspaces().cold(wid)->uuid));
            }
            return !ids.isEmpty() && desktops->desktopIds() == ids && desktops->desktopCount() == ids.size();
        };
        const auto row = [&] {
            const auto ids = f.comp.orderedWorkspaces();
            return std::vector<WorkspaceId>(ids.begin(), ids.end());
        };
        QVERIFY(f.settle());
        QVERIFY(same());
        // One window on each of three workspaces, and the spare.
        std::array<ViewId, 3> views;
        const std::array<const char*, 3> apps{"app.row.a", "app.row.b", "app.row.c"};
        for (std::size_t i = 0; i < 3; ++i) {
            QVERIFY(f.comp.activateWorkspace(row().back()));
            QVERIFY(f.open(i, apps[i], 300, 200));
            views[i] = f.comp.stackingOrder().back();
            QVERIFY(same());
        }
        QCOMPARE(row().size(), std::size_t{4});
        QVERIFY(f.comp.activateWorkspace(row().front()));
        QVERIFY(f.settle());

        // The second workspace goes away in the pass that makes a new spare.
        const WorkspaceId second = row()[1];
        QVERIFY(f.comp.moveViewToWorkspace(views[1], row().back()));
        f.comp.applyCommits();
        QVERIFY(!f.comp.workspaces().alive(second));
        QVERIFY(same());
        QVERIFY(f.settle());
        QVERIFY(same());

        // An empty workspace in the middle keeps the layout that the user gave its place. The mode of a workspace
        // goes with it.
        auto* const layouts = f.placement->runtime()->layoutService();
        const QString layoutId = layouts->createLayout(QStringLiteral("RowKeep"), QStringLiteral("columns"));
        QVERIFY(f.comp.activateWorkspace(row().back()));
        QVERIFY(f.comp.moveViewToWorkspace(views[2], row().back()));
        QVERIFY(f.settle());
        const WorkspaceId middle = row()[1];
        QCOMPARE(row().size(), std::size_t{4});
        layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 2, QString(), 0, layoutId, QString());
        layouts->applyAssignmentChanges();
        QVERIFY(f.placement->hasWorkspaceSettings(middle));
        const ViewId moved = f.comp.views().hot(views[1])->workspace == middle ? views[1] : views[2];
        QVERIFY(f.comp.moveViewToWorkspace(moved, row()[2]));
        QVERIFY(f.comp.activateWorkspace(row().front()));
        QVERIFY(f.settle());
        QVERIFY(f.comp.workspaces().alive(middle));
        layouts->clearAssignmentForScreenDesktop(QStringLiteral("OUT-1"), 2);
        layouts->applyAssignmentChanges();
        QVERIFY(f.comp.setWorkspaceLayoutMode(middle, WorkspaceLayoutMode::Autotile));
        QVERIFY(!f.placement->hasWorkspaceSettings(middle));
        QVERIFY(f.settle());
        QVERIFY(!f.comp.workspaces().alive(middle));
        QVERIFY(same());

        // Names in a new order, and a name alone, keep the count.
        config.names = {"One", "Two"};
        f.comp.setWorkspaceConfig(config);
        QVERIFY(f.settle());
        QVERIFY(same());
        config.names = {"Two", "One"};
        f.comp.setWorkspaceConfig(config);
        QVERIFY(f.settle());
        QVERIFY(same());
        QVERIFY(f.comp.setWorkspaceName(row().front(), "Three"));
        QVERIFY(f.settle());
        QCOMPARE(desktops->desktopNames().front(), QStringLiteral("Three"));

        // Several creates in one pass.
        config.names.clear();
        config.dynamic = false;
        config.count = 9;
        f.comp.setWorkspaceConfig(config);
        QVERIFY(same());
        QVERIFY(f.settle());
        QVERIFY(same());
    }

    /// The mode that IPC reports is the mode that places the windows, also on a workspace that has no mode of its
    /// own, and also after the user turns an engine off.
    void testIpcReportsTheModeThatRuns()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-running-mode")));
        const WorkspaceId ws = f.comp.activeWorkspace();
        WorkspacesIpcTarget ipc(&f.comp, f.placement.get(), nullptr);
        const QString number = QStringLiteral("1");
        const auto mode = [&](const char* key) {
            return ipc.layoutMode(number).value(QLatin1String(key)).toString();
        };
        const auto listed = [&]() {
            return ipc.list().first().toMap().value(QStringLiteral("layoutMode")).toString();
        };
        auto* const settings = f.placement->runtime()->settings();

        settings->setSnappingEnabled(true);
        QVERIFY(f.settle());
        QCOMPARE(mode("assignedMode"), QStringLiteral("default"));
        QCOMPARE(mode("mode"), QStringLiteral("snap"));
        QCOMPARE(listed(), QStringLiteral("snap"));

        QSignalSpy updates(&ipc, &WorkspacesIpcTarget::workspacesUpdated);
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QCOMPARE(mode("mode"), QStringLiteral("autotile"));
        QCOMPARE(listed(), QStringLiteral("autotile"));
        QVERIFY(!updates.isEmpty());

        settings->setAutotileEnabled(false);
        QVERIFY(f.settle());
        QCOMPARE(mode("assignedMode"), QStringLiteral("autotile"));
        QVERIFY2(mode("mode") != QLatin1String("autotile"), qPrintable(mode("mode")));
        QCOMPARE(listed(), mode("mode"));
    }

    /// A tab group is one tile in each managed mode, whichever of its tabs shows.
    void testTabGroupIsOneTile()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabtile")));
        auto* const rt = f.placement->runtime();
        const QString screen = QStringLiteral("OUT-1");
        const WorkspaceId ws = f.comp.activeWorkspace();
        const auto tiles = [&]() {
            return QJsonDocument::fromJson(rt->tilingService()->currentTilesJson(screen).toUtf8()).array().size();
        };
        const auto columns = [&]() {
            return QJsonDocument::fromJson(rt->scrollingService()->stripModelJson(screen).toUtf8())
                .object()
                .value(QLatin1String("columns"))
                .toArray()
                .size();
        };
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Scroll));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.tabtile.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabtile.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QTRY_COMPARE(columns(), 2);

        // The group is made in scrolling mode, then the workspace tiles.
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        QVERIFY(f.settle());
        QCOMPARE(columns(), 1);
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QCOMPARE(tiles(), 1);
        QVERIFY2(f.comp.views().hot(a)->geometry.width > 1000,
                 qPrintable(QString::number(f.comp.views().hot(a)->geometry.width)));

        // The other tab shows in the same tile, and a new window halves it for both.
        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.settle());
        QCOMPARE(tiles(), 1);
        QVERIFY(f.comp.views().hot(b)->geometry.width > 1000);
        QVERIFY(f.open(2, "app.tabtile.c", 300, 200));
        QCOMPARE(tiles(), 2);
        QVERIFY(f.comp.views().hot(b)->geometry.width < 700);
        QVERIFY(f.comp.isViewVisibleOnActiveWorkspace(b));

        // The first tab closes. The tab that stays has the tile.
        f.windows[0].destroy();
        QVERIFY(f.settle());
        QCOMPARE(tiles(), 2);
        QVERIFY(f.comp.views().hot(b)->geometry.width < 700);
    }

    /// The group moved to another output while its first tab was hidden. The first tab leaves the group and keeps the
    /// tile, and the other tiles keep their order.
    void testHiddenFirstTabKeepsTheTileOnAnotherOutput_data()
    {
        QTest::addColumn<bool>("outputChanges");
        QTest::newRow("no output changes") << false;
        QTest::newRow("an output comes") << true;
    }
    void testHiddenFirstTabKeepsTheTileOnAnotherOutput()
    {
        QFETCH(bool, outputChanges);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabfirst")));
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1200, 800, 60000, 1200, 0, 1.0});
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.placement->tilingHandler()->isManagedScreen(QStringLiteral("OUT-2")));
        // The controller holds back a change of the output until the new output settles.
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        std::array<ViewId, 3> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.tabfirst", 300, 200));
            views[i] = f.comp.stackingOrder().back();
        }
        const auto [first, shown, other] = views;
        const TabGroupId group = f.comp.createTabGroup(first);
        QVERIFY(f.comp.addViewToTabGroup(group, shown));
        QVERIFY(f.comp.activateTabInGroup(group, shown));
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToOutput(shown, out2));
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToOutput(other, out2));
        QVERIFY(f.settle());
        const auto tileOf = [&](ViewId view) {
            const QString json = f.placement->runtime()->tilingService()->currentTilesJson(QStringLiteral("OUT-2"));
            return json.indexOf(f.placement->canonicalIdForView(view));
        };
        QVERIFY(tileOf(first) >= 0);
        QVERIFY(tileOf(other) > tileOf(first));
        if (outputChanges) {
            QVERIFY(f.comp.addOutput(OutputSpec{"OUT-3", 1200, 800, 60000, 2400, 0, 1.0}).isValid());
            QVERIFY(f.placement->screenChangeHandler()->isScreenChangeInProgress());
        }
        QVERIFY(f.comp.removeViewFromTabGroup(first));
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->crossingAwaitsSettle(PhosphorCompositor::WindowId{first.raw}));
        QVERIFY(f.settle());
        QVERIFY(tileOf(first) >= 0);
        QVERIFY(tileOf(shown) >= 0);
        QVERIFY(tileOf(other) > tileOf(first));
        for (const ViewId view : views) {
            QCOMPARE(f.comp.views().hot(view)->output, out2);
        }
    }

    /// Each output has its own workspaces. A hidden tab that is not the first of its group leaves on another output,
    /// and gets a tile there.
    void testHiddenTabGetsATileOnAnotherOutput()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabrow")));
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        const OutputId out1 = f.comp.outputByName("OUT-1");
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1200, 800, 60000, 1200, 0, 1.0});
        for (const OutputId output : {out1, out2}) {
            QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspaceForOutput(output),
                                                  WorkspaceLayoutMode::Autotile, "p6-test-split"));
        }
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QVERIFY(f.placement->tilingHandler()->isManagedScreen(QStringLiteral("OUT-2")));
        QVERIFY(f.open(0, "app.tabrow", 300, 200));
        const ViewId shown = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabrow", 300, 200));
        const ViewId hidden = f.comp.stackingOrder().back();
        const TabGroupId group = f.comp.createTabGroup(shown);
        QVERIFY(f.comp.addViewToTabGroup(group, hidden));
        QVERIFY(f.settle());
        // The group begins on the first output, whichever output had the focus.
        QVERIFY(f.comp.moveViewToOutput(shown, out1));
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToOutput(shown, out2));
        QVERIFY(f.settle());
        QVERIFY(f.comp.removeViewFromTabGroup(hidden));
        QVERIFY(f.settle());
        const QString tiles = f.placement->runtime()->tilingService()->currentTilesJson(QStringLiteral("OUT-2"));
        QVERIFY2(tiles.contains(f.placement->canonicalIdForView(shown)), qPrintable(tiles));
        QVERIFY2(tiles.contains(f.placement->canonicalIdForView(hidden)), qPrintable(tiles));
        QCOMPARE(f.comp.views().hot(hidden)->output, out2);
        QCOMPARE(f.comp.views().hot(hidden)->workspace, f.comp.views().hot(shown)->workspace);
    }

    /// The engine knows a tab group by its first tab. What the user does with another tab changes the one tile of
    /// the group.
    void testShownTabActsForItsGroup()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabacts")));
        auto* const rt = f.placement->runtime();
        const QString screen = QStringLiteral("OUT-1");
        const WorkspaceId ws = f.comp.activeWorkspace();
        const auto tiles = [&]() {
            return QJsonDocument::fromJson(rt->tilingService()->currentTilesJson(screen).toUtf8()).array().size();
        };
        const auto width = [&](ViewId view) {
            return f.comp.views().hot(view)->geometry.width;
        };
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.tabacts.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabacts.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.settle());
        QVERIFY(f.open(2, "app.tabacts.c", 300, 200));
        QCOMPARE(tiles(), 2);

        // The group floats and tiles again as one window.
        QVERIFY(f.comp.setViewFloating(b, true));
        QVERIFY(f.settle());
        QCOMPARE(tiles(), 1);
        QVERIFY(f.comp.setViewFloating(b, false));
        QVERIFY(f.settle());
        QCOMPARE(tiles(), 2);

        // The engine shortcuts act on the window that has the focus.
        f.comp.focusView(b);
        QVERIFY(f.settle());
        QCOMPARE(rt->windowTracker()->lastActiveWindowId(), f.placement->canonicalIdForView(a));

        // A fullscreen tab keeps its size when the layout changes around it.
        QVERIFY(f.comp.setViewFullscreen(b, true));
        QVERIFY(f.settle());
        QCOMPARE(width(b), 1200);
        f.windows[2].destroy();
        QVERIFY(f.settle());
        QCOMPARE(width(b), 1200);
        QCOMPARE(f.comp.views().hot(b)->geometry.height, 800);

        // The first tab closes while the other one is fullscreen. The one that stays has the tile afterward.
        f.windows[0].destroy();
        QVERIFY(f.settle());
        QCOMPARE(width(b), 1200);
        QVERIFY(f.comp.setViewFullscreen(b, false));
        QVERIFY(f.settle());
        QCOMPARE(tiles(), 1);
        QVERIFY(width(b) > 1000);
    }

    /// The mode changes while the tab that shows is fullscreen or minimized. The group gets its place when the user
    /// shows another tab.
    void testTabGroupGetsAPlaceWithItsNextTab_data()
    {
        QTest::addColumn<bool>("minimized");
        QTest::newRow("fullscreen") << false;
        QTest::newRow("minimized") << true;
    }
    void testTabGroupGetsAPlaceWithItsNextTab()
    {
        QFETCH(bool, minimized);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabnext")));
        auto* const rt = f.placement->runtime();
        const WorkspaceId ws = f.comp.activeWorkspace();
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Scroll));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.tabnext.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabnext.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.open(2, "app.tabnext.c", 300, 200));
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        QVERIFY(minimized ? f.comp.setViewMinimized(a, true) : f.comp.setViewFullscreen(a, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());

        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.settle());
        QCOMPARE(QJsonDocument::fromJson(rt->tilingService()->currentTilesJson(QStringLiteral("OUT-1")).toUtf8())
                     .array()
                     .size(),
                 2);
        QVERIFY(f.comp.views().hot(b)->geometry.width < 700);
    }

    /// The layout changes around a fullscreen or minimized window. The window takes the tile that it has now.
    void testWindowTakesItsNewTileAfterAState_data()
    {
        testTabGroupGetsAPlaceWithItsNextTab_data();
    }
    void testWindowTakesItsNewTileAfterAState()
    {
        QFETCH(bool, minimized);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-newtile")));
        const WorkspaceId ws = f.comp.activeWorkspace();
        QVERIFY(f.comp.setWorkspaceLayoutMode(ws, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.newtile.a", 300, 200));
        QVERIFY(f.open(1, "app.newtile.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.comp.views().hot(b)->geometry.width < 700);
        const auto setState = [&](bool on) {
            return minimized ? f.comp.setViewMinimized(b, on) : f.comp.setViewFullscreen(b, on);
        };
        QVERIFY(setState(true));
        QVERIFY(f.settle());
        f.windows[0].destroy();
        QVERIFY(f.settle());
        QVERIFY(setState(false));
        QVERIFY(f.settle());
        QVERIFY2(f.comp.views().hot(b)->geometry.width > 1000,
                 qPrintable(QString::number(f.comp.views().hot(b)->geometry.width)));
    }

    /// The main window can only be one that has a tile.
    void testPromoteTakesAWindowWithATile()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-promote")));
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.promote.a", 300, 200));
        const ViewId tiled = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.promote.b", 300, 200));
        const ViewId floating = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewFloating(floating, true));
        f.comp.focusView(floating);
        QVERIFY(f.settle());
        const OutputId output = f.comp.outputs().ids().front();
        QVERIFY(f.placement->runPlacementAction(QStringLiteral("promote"), output));
        QCOMPARE(f.comp.activeView(), tiled);
        QVERIFY(f.comp.setViewFloating(tiled, true));
        QVERIFY(!f.placement->runPlacementAction(QStringLiteral("promote"), output));
    }

    /// The engine knows the workspace of an output before the user changes it there.
    void testEngineKnowsTheWorkspaceOfANewOutput()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-newoutput")));
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        const OutputId output =
            f.comp.addOutput(OutputSpec{.name = "OUT-2", .width = 1200, .height = 800, .x = 1200, .scale = 1.0});
        QVERIFY(output.isValid());
        QVERIFY(f.settle());
        const int shown = static_cast<int>(f.comp.workspacePosition(f.comp.activeWorkspaceForOutput(output)));
        QVERIFY(shown > 1);
        auto* const desktops = f.placement->runtime()->virtualDesktopManager();
        const QString screen = f.placement->screenIdForOutput(output);
        QCOMPARE(desktops->currentDesktopForScreen(screen), shown);

        // An output that is on again shows the workspace that it had.
        QVERIFY(f.comp.setOutputEnabled(output, false));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setOutputEnabled(output, true));
        QVERIFY(f.settle());
        QCOMPARE(desktops->currentDesktopForScreen(screen),
                 static_cast<int>(f.comp.workspacePosition(f.comp.activeWorkspaceForOutput(output))));
        QVERIFY(desktops->currentDesktopForScreen(screen) > 1);
    }

    /// The removal of the workspace that one output shows is no switch on a different output.
    void testRemovedWorkspaceSwitchesOneOutput()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-removeone")));
        f.comp.setWorkspaceConfig(WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput, .dynamic = false});
        const OutputId left = f.comp.outputs().ids().front();
        const OutputId right =
            f.comp.addOutput(OutputSpec{.name = "OUT-2", .width = 1200, .height = 800, .x = 1200, .scale = 1.0});
        QVERIFY(right.isValid());
        const WorkspaceId removed = f.comp.activeWorkspaceForOutput(right);
        const WorkspaceId second = f.comp.createWorkspace({}, left);
        QVERIFY(f.comp.createWorkspace({}, right).isValid());
        QVERIFY(f.comp.activateWorkspace(second, left));
        QVERIFY(f.settle());
        QVERIFY(f.comp.workspacePosition(removed) < f.comp.workspacePosition(second));

        auto* const desktops = f.placement->runtime()->virtualDesktopManager();
        const QString leftScreen = f.placement->screenIdForOutput(left);
        QSignalSpy switched(desktops, &PhosphorWorkspaces::VirtualDesktopManager::screenDesktopChanged);
        QVERIFY(f.comp.removeWorkspace(removed));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.activeWorkspaceForOutput(left), second);
        for (const QList<QVariant>& arguments : std::as_const(switched)) {
            QVERIFY(arguments.first().toString() != leftScreen);
        }
        QCOMPARE(desktops->currentDesktopForScreen(leftScreen), static_cast<int>(f.comp.workspacePosition(second)));
    }

    /// A new list of names moves a workspace, and a smaller row does not take its settings.
    void testNamesAndCountKeepTheSettings()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-namesettings")));
        WorkspaceConfig config{.dynamic = false, .count = 5};
        f.comp.setWorkspaceConfig(config);
        const std::vector<WorkspaceId> row(f.comp.orderedWorkspaces().begin(), f.comp.orderedWorkspaces().end());
        QCOMPARE(row.size(), std::size_t{5});
        QVERIFY(f.comp.setWorkspaceName(row[4], "mail"));
        QVERIFY(f.settle());
        auto* const layouts = f.placement->runtime()->layoutService();
        const QString layoutId = layouts->createLayout(QStringLiteral("NameKeep"), QStringLiteral("columns"));
        layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 4, QString(), 0, layoutId, QString());
        layouts->applyAssignmentChanges();
        QVERIFY(f.placement->hasWorkspaceSettings(row[3]));
        config.count = 3;
        f.comp.setWorkspaceConfig(config);
        QVERIFY(f.comp.workspaces().alive(row[3]));
        config.names = {"mail"};
        f.comp.setWorkspaceConfig(config);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.orderedWorkspaces().front(), row[4]);
        QVERIFY(f.placement->runtime()->layoutManager()->hasExplicitAssignment(
            f.placement->screenIdForOutput(f.comp.outputs().ids().front()), 5, QString()));
    }

    /// Only the fullscreen tab has the size of the output, and it has that size each time it shows.
    void testFullscreenTabKeepsItsSize_data()
    {
        QTest::addColumn<bool>("tiled");
        QTest::newRow("autotile") << true;
        QTest::newRow("no engine") << false;
    }
    void testFullscreenTabKeepsItsSize()
    {
        QFETCH(bool, tiled);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabfs")));
        if (tiled) {
            QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile,
                                                  "p6-test-split"));
            QVERIFY(f.settle());
        }
        QVERIFY(f.open(0, "app.tabfs.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabfs.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.open(2, "app.tabfs.c", 300, 200));
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        const RectI place = f.comp.views().hot(a)->geometry;
        const RectI frame = f.comp.viewFrameGeometry(a);
        QVERIFY(place.width < 1200);
        const auto geometryOf = [&](ViewId view) {
            return f.comp.views().hot(view)->geometry;
        };

        QVERIFY(f.comp.setViewFullscreen(a, true));
        QVERIFY(f.settle());
        QCOMPARE(geometryOf(a), (RectI{0, 0, 1200, 800}));
        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.settle());
        QCOMPARE(geometryOf(b), place);
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        QCOMPARE(geometryOf(a), (RectI{0, 0, 1200, 800}));
        QVERIFY(f.comp.setViewFullscreen(a, false));
        QVERIFY(f.settle());
        QCOMPARE(geometryOf(a), place);

        // A hidden tab that is fullscreen gives its size to no other tab when it closes.
        QVERIFY(f.comp.setViewFullscreen(b, true));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.tabGroups().hot(gid)->geometry, place);
        f.windows[1].destroy();
        QVERIFY(f.settle());
        QVERIFY(!f.comp.views().alive(b));
        // The group ended, and the gap of its indicator with it.
        QCOMPARE(geometryOf(a), frame);
    }

    /// A tab that opened fullscreen has no place, so the other tab keeps its own.
    void testTabThatOpenedFullscreenGivesNoPlace_data()
    {
        QTest::addColumn<bool>("leaves");
        QTest::addColumn<bool>("closes");
        QTest::newRow("still fullscreen") << false << false;
        QTest::newRow("its client chooses a size now") << true << false;
        QTest::newRow("closes while its client chooses a size") << true << true;
    }
    void testTabThatOpenedFullscreenGivesNoPlace()
    {
        QFETCH(bool, leaves);
        QFETCH(bool, closes);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabfsopen")));
        QVERIFY(f.open(0, "app.fsopen.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        const RectI place = f.comp.views().hot(a)->geometry;
        QVERIFY(f.windows[1].create(f.client, f.comp, "app.fsopen.b", "b", 1200, 800, [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_fullscreen(toplevel, nullptr);
        }));
        QVERIFY(f.settle());
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(b != a);
        QVERIFY(f.comp.isViewFullscreen(b));
        const TabGroupId gid = f.comp.createTabGroup(b);
        QVERIFY(f.comp.addViewToTabGroup(gid, a));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, place);
        if (leaves) {
            QVERIFY(f.comp.setViewFullscreen(b, false));
        }
        if (closes) {
            f.windows[1].destroy();
            QVERIFY(f.settle());
            QVERIFY(!f.comp.views().alive(b));
            QCOMPARE(f.comp.views().hot(a)->geometry, place);
            return;
        }
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, place);
        QCOMPARE(f.comp.tabGroups().hot(gid)->geometry, place);
    }

    /// A tab that left fullscreen commits one more frame of the old size: the group keeps its place.
    void testLateFrameOfATabDoesNotResizeItsGroup()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tablate")));
        QVERIFY(f.open(0, "app.tablate.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tablate.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(b);
        QVERIFY(f.comp.addViewToTabGroup(gid, a));
        QVERIFY(f.settle());
        const RectI frame = f.comp.viewFrameGeometry(b);
        QVERIFY(f.comp.setViewFullscreen(b, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewFullscreen(b, false));
        // No ack: the client had this frame ready before it read the configure.
        QVERIFY(f.windows[1].commitSize(f.client, f.comp, 1200, 800, 0));
        f.comp.applyCommits();
        QCOMPARE(f.comp.views().hot(b)->geometry.width, 1200);
        f.windows[1].destroy();
        QVERIFY(f.settle());
        QVERIFY(!f.comp.views().alive(b));
        QCOMPARE(f.comp.views().hot(a)->geometry, frame);
    }

    /// A fullscreen tab shows on the output that has its group now.
    void testFullscreenTabFollowsItsGroup()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabfsout")));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1600, 900, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        QVERIFY(f.open(0, "app.tabout.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabout.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        const RectI area{1200, 0, 1600, 900};
        const auto viewOf = [&](ViewId view) {
            return f.comp.views().hot(view);
        };

        // The group moves while the fullscreen tab is hidden.
        QVERIFY(f.comp.setViewFullscreen(a, true));
        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.comp.moveViewToOutput(b, second));
        QVERIFY(f.settle());
        const RectI place = viewOf(b)->geometry;
        QVERIFY(area.contains(place.x, place.y));
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        QCOMPARE(viewOf(a)->geometry, area);
        QCOMPARE(viewOf(a)->output, second);
        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.settle());
        QCOMPARE(viewOf(b)->geometry, place);
        QCOMPARE(viewOf(b)->output, second);
    }

    /// A maximized or fullscreen window that moves to another output has the size of its state there, and stays
    /// there when it leaves the state.
    void testWindowInAStateStaysOnItsNewOutput_data()
    {
        QTest::addColumn<bool>("fullscreen");
        QTest::addColumn<bool>("byWorkspace");
        QTest::newRow("fullscreen, moved to the output") << true << false;
        QTest::newRow("fullscreen, moved to a workspace of the output") << true << true;
        QTest::newRow("maximized, moved to the output") << false << false;
        QTest::newRow("maximized, moved to a workspace of the output") << false << true;
    }
    void testWindowInAStateStaysOnItsNewOutput()
    {
        QFETCH(bool, fullscreen);
        QFETCH(bool, byWorkspace);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-statemove")));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1600, 900, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        QVERIFY(f.open(0, "app.statemove", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        const RectI place = f.comp.views().hot(a)->geometry;
        QVERIFY(f.comp.views().hot(a)->output != second);
        const auto setState = [&](bool on) {
            return fullscreen ? f.comp.setViewFullscreen(a, on) : f.comp.setViewMaximized(a, on);
        };
        QVERIFY(setState(true));
        QVERIFY(f.settle());
        const RectI before = f.comp.views().hot(a)->geometry;
        QVERIFY(byWorkspace ? f.comp.moveViewToWorkspace(a, f.comp.activeWorkspaceForOutput(second))
                            : f.comp.moveViewToOutput(a, second));
        QVERIFY(f.settle());
        // The second output is 400 wider and 100 higher.
        QCOMPARE(f.comp.views().hot(a)->geometry,
                 (RectI{before.x + 1200, before.y, before.width + 400, before.height + 100}));
        QVERIFY(setState(false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->output, second);
        QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{place.x + 1200, place.y, place.width, place.height}));
    }

    /// A window that is fullscreen on another output still has its place on its old output, so a move to that
    /// output leaves the place alone.
    void testPlaceStaysWhenTheWindowComesBackToIt()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-fsback")));
        const OutputId first = f.comp.outputs().ids().front();
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1600, 900, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        QVERIFY(f.open(0, "app.fsback", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        constexpr RectI place{450, 300, 300, 200};
        QVERIFY(f.comp.setViewGeometry(a, place));
        QVERIFY(f.comp.setViewFullscreen(a, true, /*forceConfigure=*/false, second));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->output, second);
        QVERIFY(f.comp.moveViewToOutput(a, first));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{0, 0, 1200, 800}));
        QVERIFY(f.comp.setViewFullscreen(a, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, place);
    }

    /// A group whose tab opened fullscreen has no place, but it has an output.
    void testTabFollowsAGroupWithoutAPlace()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabnoplace")));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1600, 900, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        QVERIFY(f.open(0, "app.noplace.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        const RectI place = f.comp.views().hot(a)->geometry;
        QVERIFY(f.windows[1].create(f.client, f.comp, "app.noplace.b", "b", 1200, 800, [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_fullscreen(toplevel, nullptr);
        }));
        QVERIFY(f.settle());
        const ViewId b = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(b);
        QVERIFY(f.comp.addViewToTabGroup(gid, a));
        QVERIFY(f.comp.moveViewToOutput(b, second));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->output, second);
        QCOMPARE(f.comp.views().hot(a)->workspace, f.comp.activeWorkspaceForOutput(second));
        QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{place.x + 1200, place.y, place.width, place.height}));
    }

    /// On a floating workspace a maximized tab gives its place to its group, not its area, and follows the group.
    void testMaximizedTabGivesItsPlaceToItsGroup()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabmaxfloat")));
        QVERIFY(f.open(0, "app.tabmaxfloat.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabmaxfloat.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        const RectI place = f.comp.views().hot(a)->geometry;
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry, place);

        const RectI moved{place.x + 40, place.y + 30, place.width, place.height};
        QVERIFY(f.comp.setViewGeometry(b, moved));
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(a, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, moved);
    }

    /// The column of a maximized tab moves on a strip: the next tab gets the place that the column has now.
    void testMaximizedTabOnAStripGivesItsNewPlace_data()
    {
        QTest::addColumn<bool>("wholeArea");
        QTest::newRow("a column") << false;
        QTest::newRow("a column as large as the area") << true;
    }
    void testMaximizedTabOnAStripGivesItsNewPlace()
    {
        QFETCH(bool, wholeArea);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabmaxstrip")));
        QVERIFY(f.open(0, "app.tabmaxstrip.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabmaxstrip.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        // The engine of a strip gives the column its place, also while the tab is maximized.
        const RectI column = wholeArea ? f.comp.viewFrameGeometry(a) : RectI{50, 60, 520, 440};
        const LayoutTransactionTarget target{
            .view = a,
            .targetGeometry = f.comp.frameToContentGeometry(a, column),
            .placeFrame = column,
        };
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1),
                                              std::uint64_t{5'000'000'000})
                != 0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(b), column);
    }

    /// A client can resize its maximized window. The window still goes back to the place that it had before.
    void testResizeOfAMaximizedWindowKeepsItsPlace_data()
    {
        QTest::addColumn<bool>("cancels");
        QTest::newRow("cancel") << true;
        QTest::newRow("finish") << false;
    }
    void testResizeOfAMaximizedWindowKeepsItsPlace()
    {
        QFETCH(bool, cancels);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxgrip")));
        QVERIFY(f.open(0, "app.maxgrip.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        const RectI place = f.comp.views().hot(a)->geometry;
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        const RectI area = f.comp.views().hot(a)->geometry;
        const double x = area.x + area.width - 2.0;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, x - 200.0, 300.0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.views().hot(a)->geometry.width < area.width);
        if (cancels) {
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        } else {
            f.comp.injectPointerButton(120, BTN_LEFT, false);
        }
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(a, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, place);
    }

    /// The engine gives a maximized window a zone: the window goes back to the zone, not to its place before.
    void testMaximizedWindowGoesBackToItsZone_data()
    {
        QTest::addColumn<bool>("batch");
        QTest::addColumn<bool>("decorated");
        QTest::addColumn<RectI>("zone");
        QTest::addColumn<bool>("fullscreen");
        QTest::addColumn<bool>("maximized");
        QTest::addColumn<bool>("early");
        const RectI zone{600, 100, 500, 400};
        const RectI other{1300, 100, 500, 400};
        QTest::newRow("one window") << false << false << zone << false << true << false;
        QTest::newRow("a batch") << true << false << zone << false << true << false;
        QTest::newRow("one window with a border") << false << true << zone << false << true << false;
        QTest::newRow("a zone as large as the output")
            << false << false << RectI{0, 0, 1200, 800} << false << true << false;
        QTest::newRow("before the client commits") << false << true << zone << false << true << true;
        QTest::newRow("a fullscreen window") << false << true << zone << true << false << false;
        QTest::newRow("a fullscreen window in a batch") << true << true << zone << true << false << false;
        QTest::newRow("a fullscreen window that was maximized") << false << true << zone << true << true << false;
        QTest::newRow("a fullscreen window on another output") << false << true << other << true << false << false;
    }
    void testMaximizedWindowGoesBackToItsZone()
    {
        QFETCH(bool, batch);
        QFETCH(bool, decorated);
        QFETCH(RectI, zone);
        QFETCH(bool, fullscreen);
        QFETCH(bool, maximized);
        QFETCH(bool, early);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxzone")));
        QVERIFY(f.comp.addOutput(OutputSpec{"OUT-2", 1200, 800, 60000, 1200, 0, 1.0}).isValid());
        QVERIFY(f.open(0, "app.maxzone.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        if (decorated) {
            f.comp.setViewServerDecorations(a, true);
            QVERIFY(f.settle());
        }
        QVERIFY(f.comp.setViewMaximized(a, maximized));
        QVERIFY(f.comp.setViewFullscreen(a, fullscreen));
        QVERIFY(f.settle());
        const QString id = QString::fromStdString(f.comp.views().cold(a)->stableId);
        auto* const tracker = f.placement->runtime()->windowTracker();
        if (batch) {
            PhosphorProtocol::WindowGeometryEntry entry;
            entry.windowId = id;
            entry.x = zone.x;
            entry.y = zone.y;
            entry.width = zone.width;
            entry.height = zone.height;
            Q_EMIT tracker->applyGeometriesBatch({entry}, QString());
        } else {
            Q_EMIT tracker->applyGeometryRequested(id, zone.x, zone.y, zone.width, zone.height, QStringLiteral("zone"),
                                                   QString(), false, 0);
        }
        if (!early) {
            QVERIFY(f.settle());
        }
        if (fullscreen) {
            const int left = zone.x >= 1200 ? 1200 : 0;
            QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{left, 0, 1200, 800}));
        }
        QVERIFY(f.comp.setViewFullscreen(a, false));
        QVERIFY(f.comp.setViewMaximized(a, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(a), zone);
    }

    /// The engine moves a maximized window with the size that it has now. That size is not its place.
    void testMoveOfAMaximizedWindowKeepsItsPlace_data()
    {
        QTest::addColumn<bool>("grouped");
        QTest::addColumn<bool>("smaller");
        QTest::addColumn<bool>("fullscreen");
        QTest::newRow("a window") << false << false << false;
        QTest::newRow("the second tab of a group") << true << false << false;
        QTest::newRow("to a smaller output") << false << true << false;
        QTest::newRow("a fullscreen window") << false << false << true;
        QTest::newRow("a fullscreen tab to a smaller output") << true << true << true;
    }
    void testMoveOfAMaximizedWindowKeepsItsPlace()
    {
        QFETCH(bool, grouped);
        QFETCH(bool, smaller);
        QFETCH(bool, fullscreen);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxlive")));
        const int width = smaller ? 1000 : 1200;
        const int height = smaller ? 700 : 800;
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", width, height, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        QVERIFY(f.open(0, "app.maxlive.a", 300, 200));
        const ViewId first = f.comp.stackingOrder().back();
        ViewId shown = first;
        if (grouped) {
            QVERIFY(f.open(1, "app.maxlive.b", 300, 200));
            shown = f.comp.stackingOrder().back();
            const TabGroupId gid = f.comp.createTabGroup(first);
            QVERIFY(f.comp.addViewToTabGroup(gid, shown));
            QVERIFY(f.comp.activateTabInGroup(gid, shown));
            QVERIFY(f.settle());
        }
        const RectI place = f.comp.views().hot(shown)->geometry;
        QVERIFY(fullscreen ? f.comp.setViewFullscreen(shown, true) : f.comp.setViewMaximized(shown, true));
        QVERIFY(f.settle());
        const RectI area = f.comp.viewFrameGeometry(shown);
        // The engine knows a group by its first tab, and it limits the size to the output.
        Q_EMIT f.placement->runtime()->windowTracker()->applyGeometryRequested(
            QString::fromStdString(f.comp.views().cold(first)->stableId), area.x + 1200, area.y,
            std::min(area.width, width), std::min(area.height, height), QString(), QString(), false, 0);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(shown)->output, second);
        if (fullscreen) {
            QCOMPARE(f.comp.views().hot(shown)->geometry, (RectI{1200, 0, width, height}));
        }
        QVERIFY(fullscreen ? f.comp.setViewFullscreen(shown, false) : f.comp.setViewMaximized(shown, false));
        QVERIFY(f.settle());
        const RectI now = f.comp.views().hot(shown)->geometry;
        QCOMPARE(now.width, place.width);
        QCOMPARE(now.height, place.height);
        QVERIFY(now.x >= 1200);
    }

    /// A strip gives a maximized window with a border its column. The window has the frame of the column later.
    void testMaximizedWindowOnAStripKeepsItsFrame()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxframe")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Scroll));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.maxframe.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(a, true);
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(a));
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        const RectI column{50, 60, 520, 440};
        const LayoutTransactionTarget target{.view = a,
                                             .targetGeometry = f.comp.frameToContentGeometry(a, column),
                                             .placeFrame = column};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1),
                                              std::uint64_t{5'000'000'000})
                != 0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(a, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(a), column);
    }

    /// A maximized window with a border goes from a tiled output to one without tiles. Its border there is thinner.
    void testMaximizedWindowGetsAZoneOnAnotherOutput()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxother")));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1200, 800, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        const WorkspaceId free = f.comp.createWorkspace("Free");
        QVERIFY(f.comp.setWorkspaceLayoutMode(free, WorkspaceLayoutMode::Snap));
        QVERIFY(f.comp.activateWorkspace(free, second));
        QVERIFY(f.comp.activeWorkspaceForOutput(f.comp.outputs().ids().front()) != free);
        const WorkspaceId tiled = f.comp.activeWorkspaceForOutput(f.comp.outputs().ids().front());
        QVERIFY(f.comp.setWorkspaceLayoutMode(tiled, WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.maxother.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(a, true);
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(a));
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        // The tiling engine gives the window up before another engine places it.
        const QString id = f.placement->canonicalIdForView(a);
        QVERIFY(f.placement->tilingHandler()->isWindowTiled(id));
        Q_EMIT f.placement->runtime()->tilingService()->windowsUntiledOnScreen(QStringLiteral("OUT-1"), {id});
        QCoreApplication::processEvents();
        QVERIFY(!f.placement->tilingHandler()->isWindowTiled(id));
        const RectI zone{1300, 100, 500, 400};
        const LayoutTransactionTarget target{.view = a,
                                             .targetGeometry = f.comp.frameToContentGeometry(a, zone),
                                             .placeFrame = zone};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1),
                                              std::uint64_t{5'000'000'000})
                != 0);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->output, second);
        QVERIFY(f.comp.setViewMaximized(a, false));
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(a));
        QCOMPARE(f.comp.viewFrameGeometry(a), zone);
    }

    /// The user shows another tab during a resize and then cancels it: the group has its tile again.
    void testTabThatShowsInACancelledResizeHasTheTile()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabcancel")));
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.tabcancel.first", 300, 200));
        const ViewId first = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabcancel.second", 300, 200));
        const ViewId second = f.comp.stackingOrder().back();
        QVERIFY(f.open(2, "app.tabcancel.other", 300, 200));
        const ViewId other = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(first);
        QVERIFY(f.comp.addViewToTabGroup(gid, second));
        QVERIFY(f.comp.activateTabInGroup(gid, first));
        QVERIFY(f.settle());
        const RectI tile = f.comp.views().hot(first)->geometry;
        const RectI beside = f.comp.views().hot(other)->geometry;
        const bool right = beside.x > tile.x;
        const double x = right ? tile.x + tile.width : tile.x;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(
            first, right ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : XDG_TOPLEVEL_RESIZE_EDGE_LEFT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, x - 80.0, 300.0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.views().hot(first)->geometry.width != tile.width);
        QVERIFY(f.comp.activateTabInGroup(gid, second));
        QVERIFY(f.settle());
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(second)->geometry, tile);
        QCOMPARE(f.comp.views().hot(other)->geometry, beside);
    }

    /// The user resizes the tile of a group and cancels. The group has its whole tile, also when its clients round
    /// their size to steps.
    void testCancelledResizeKeepsTheTileOfAGroup()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-stepcancel")));
        f.comp.setTabIndicatorConfig(ChipFixture::chips());
        f.step = 37;
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.stepcancel.first", 300, 200));
        const ViewId first = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.stepcancel.second", 300, 200));
        const ViewId second = f.comp.stackingOrder().back();
        QVERIFY(f.open(2, "app.stepcancel.other", 300, 200));
        const ViewId other = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(first);
        QVERIFY(f.comp.addViewToTabGroup(gid, second));
        QVERIFY(f.comp.activateTabInGroup(gid, first));
        QVERIFY(f.settle());
        f.layOutAgain(/*scrolling=*/false, first);
        QVERIFY(f.settle());
        const RectI tile = f.comp.ownFrame(first);
        const RectI drawn = f.comp.viewFrameGeometry(first);
        QVERIFY(drawn.width < tile.width || drawn.height < tile.height);
        const bool right = f.comp.views().hot(other)->geometry.x > tile.x;
        const double x = right ? tile.x + tile.width : tile.x;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(
            first, right ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : XDG_TOPLEVEL_RESIZE_EDGE_LEFT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, x - 120.0, 300.0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.ownFrame(first).width != tile.width);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.ownFrame(first), tile);
        QCOMPARE(f.comp.viewFrameGeometry(first), drawn);
    }

    /// A window or a tab is maximized while the user resizes its tile, and the user cancels: the tile is its place.
    void testMaximizeInACancelledResizeKeepsThePlace_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::addColumn<bool>("grouped");
        QTest::addColumn<bool>("starts");
        QTest::newRow("a window on a strip") << true << false << false;
        QTest::newRow("a maximized tab shows on a strip") << true << true << false;
        QTest::newRow("a tiled window") << false << false << false;
        QTest::newRow("a maximized window that leaves the state") << true << false << true;
    }
    void testMaximizeInACancelledResizeKeepsThePlace()
    {
        QFETCH(bool, scrolling);
        QFETCH(bool, grouped);
        QFETCH(bool, starts);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxcancel")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                                              scrolling ? "" : "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.maxcancel.first", 300, 200));
        const ViewId first = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.maxcancel.other", 300, 200));
        const ViewId other = f.comp.stackingOrder().back();
        ViewId last = first;
        TabGroupId gid;
        if (grouped) {
            QVERIFY(f.open(2, "app.maxcancel.second", 300, 200));
            last = f.comp.stackingOrder().back();
            gid = f.comp.createTabGroup(first);
            QVERIFY(f.comp.addViewToTabGroup(gid, last));
            QVERIFY(f.comp.activateTabInGroup(gid, last));
            QVERIFY(f.comp.setViewMaximized(last, true));
            QVERIFY(f.comp.activateTabInGroup(gid, first));
        }
        f.comp.focusView(first);
        QVERIFY(f.settle());
        const RectI tile = f.comp.views().hot(first)->geometry;
        const bool right = scrolling || f.comp.views().hot(other)->geometry.x > tile.x;
        if (starts) {
            QVERIFY(f.comp.setViewMaximized(first, true));
            QVERIFY(f.settle());
        }
        const RectI start = f.comp.views().hot(first)->geometry;
        const double x = right ? start.x + start.width : start.x;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(
            first, right ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : XDG_TOPLEVEL_RESIZE_EDGE_LEFT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, right ? x - 80.0 : x + 80.0, 300.0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.views().hot(first)->geometry.width != start.width);
        if (grouped) {
            QVERIFY(f.comp.activateTabInGroup(gid, last));
        } else {
            QVERIFY(f.comp.setViewMaximized(first, !starts));
        }
        QVERIFY(f.settle());
        if (starts) {
            f.comp.injectPointerMotionAbsolute(115, x - 120.0, 300.0);
            QVERIFY(f.settle());
        }
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(last, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(last)->geometry, tile);
    }

    /// A window opens or closes while the user resizes a tile. The layout waits for the end of the resize.
    void testLayoutThatChangesInAResizeApplies_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::addColumn<bool>("closes");
        QTest::addColumn<bool>("cancels");
        for (const bool scrolling : {false, true}) {
            for (const bool closes : {false, true}) {
                for (const bool cancels : {false, true}) {
                    QTest::addRow("%s, %s, %s", scrolling ? "strip" : "tiles", closes ? "closes" : "opens",
                                  cancels ? "cancel" : "finish")
                        << scrolling << closes << cancels;
                }
            }
        }
    }
    void testLayoutThatChangesInAResizeApplies()
    {
        QFETCH(bool, scrolling);
        QFETCH(bool, closes);
        QFETCH(bool, cancels);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-openresize")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                                              scrolling ? "" : "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.openresize.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        const RectI alone = f.comp.views().hot(a)->geometry;
        QVERIFY(f.open(1, "app.openresize.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        f.comp.focusView(a);
        QVERIFY(f.settle());
        const RectI tile = f.comp.views().hot(a)->geometry;
        const bool right = scrolling || f.comp.views().hot(b)->geometry.x > tile.x;
        const double x = right ? tile.x + tile.width : tile.x;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(a, right ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : XDG_TOPLEVEL_RESIZE_EDGE_LEFT,
                                              BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, right ? x - 80.0 : x + 80.0, 300.0);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry.width, tile.width - 80);
        std::vector<ViewId> views{a};
        if (closes) {
            f.windows[1].destroy();
        } else {
            QVERIFY(f.open(2, "app.openresize.c", 300, 200));
            views.push_back(b);
            views.push_back(f.comp.stackingOrder().back());
        }
        QVERIFY(f.settle());
        if (cancels) {
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        } else {
            f.comp.injectPointerButton(120, BTN_LEFT, false);
        }
        QVERIFY(f.settle());
        std::vector<RectI> places;
        for (const ViewId view : views) {
            const RectI place = f.comp.views().hot(view)->geometry;
            QVERIFY(place.height > 200);
            for (const RectI& other : places) {
                QVERIFY(place.intersected(other).isEmpty());
            }
            places.push_back(place);
        }
        if (scrolling) {
            QCOMPARE(places[0].width, cancels ? tile.width : tile.width - 80);
            QCOMPARE(places.back().height, tile.height);
            return;
        }
        if (closes) {
            QCOMPARE(places[0], alone);
        }
        // The engine gives the same places again.
        f.placement->runtime()->tilingService()->retile(QStringLiteral("OUT-1"));
        QVERIFY(f.settle());
        for (std::size_t i = 0; i < views.size(); ++i) {
            QCOMPARE(f.comp.views().hot(views[i])->geometry, places[i]);
        }
    }

    /// The last column of a strip gets smaller while the column before it closes. The new width stays.
    void testResizeOfTheLastColumnKeepsItsWidth()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-lastcolumn")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Scroll, ""));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.lastcolumn.a", 300, 200));
        QVERIFY(f.open(1, "app.lastcolumn.b", 300, 200));
        QVERIFY(f.open(2, "app.lastcolumn.c", 300, 200));
        const ViewId c = f.comp.stackingOrder().back();
        f.comp.focusView(c);
        QVERIFY(f.settle());
        const RectI tile = f.comp.views().hot(c)->geometry;
        const double x = tile.x + tile.width;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(c, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, x - 80.0, 300.0);
        QVERIFY(f.settle());
        f.windows[1].destroy();
        QVERIFY(f.settle());
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        QVERIFY(f.settle());
        const RectI now = f.comp.views().hot(c)->geometry;
        QCOMPARE(now.width, tile.width - 80);
        f.placement->runtime()->scrollingService()->reapplyWindowGeometry(
            QString::fromStdString(f.comp.views().cold(c)->stableId));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(c)->geometry, now);
    }

    /// A cancelled move gives a maximized column of a strip its column back, not the area of the output.
    void testCancelledMoveOfAMaximizedColumn_data()
    {
        QTest::addColumn<bool>("hasColumn");
        QTest::newRow("the size of the column") << true;
        QTest::newRow("the maximized area") << false;
    }
    void testCancelledMoveOfAMaximizedColumn()
    {
        QFETCH(bool, hasColumn);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxcolumn")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Scroll, ""));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.maxcancel.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.maxcancel.b", 300, 200));
        f.comp.focusView(a);
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        if (hasColumn) {
            // The next layout of the strip gives the window its column.
            f.placement->runtime()->scrollingService()->reapplyWindowGeometry(
                QString::fromStdString(f.comp.views().cold(a)->stableId));
            QVERIFY(f.settle());
        }
        const RectI place = f.comp.views().hot(a)->geometry;
        QCOMPARE(place != (RectI{0, 0, 1200, 800}), hasColumn);
        f.comp.injectPointerMotionAbsolute(100, 300.0, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveMove(a, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, 400.0, 340.0);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QCOMPARE(f.comp.views().hot(a)->geometry, place);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, place);
    }

    /// A state begins and ends during a resize. The cancel gives the window the place from before the resize.
    void testStateInsideAResizeThenCancel()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-inside")));
        QVERIFY(f.open(0, "app.inside.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        f.placement->stop();
        const RectI place{200, 150, 500, 400};
        QVERIFY(f.comp.setViewGeometry(a, place));
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(100, 700.0, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, 620.0, 300.0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(a, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry.width, 420);
        f.comp.endInteractiveGrab(/*cancelled=*/true);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, place);
    }

    /// A window that opened maximized has no place of its own. It leaves the state during a resize.
    void testWindowWithoutAPlaceChoosesItsSizeAfterAResize_data()
    {
        QTest::addColumn<bool>("commits");
        QTest::addColumn<bool>("moves");
        QTest::addColumn<bool>("cancels");
        QTest::newRow("cancel") << false << false << true;
        QTest::newRow("finish") << false << false << false;
        QTest::newRow("cancel after a move") << false << true << true;
        QTest::newRow("finish after the client chose") << true << false << false;
        QTest::newRow("finish after the client chose and a move") << true << true << false;
        QTest::newRow("finish after a move") << false << true << false;
        QTest::newRow("cancel after the client chose") << true << false << true;
    }
    void testWindowWithoutAPlaceChoosesItsSizeAfterAResize()
    {
        QFETCH(bool, commits);
        QFETCH(bool, moves);
        QFETCH(bool, cancels);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-noplace")));
        f.placement->stop();
        TestToplevel& w = f.windows[0];
        QVERIFY(w.createUnmapped(f.client, f.comp, "app.noplace", "noplace", [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_maximized(toplevel);
        }));
        QVERIFY(w.commitSize(f.client, f.comp, 1200, 800, w.lastConfigureSerial));
        QVERIFY(f.settle());
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.comp.isViewMaximized(a));
        f.comp.injectPointerMotionAbsolute(100, 1100.0, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        QVERIFY(f.comp.setViewMaximized(a, false));
        f.client.pump(f.comp);
        if (commits) {
            QCOMPARE(w.lastConfigureWidth, 0);
            QVERIFY(w.commitSize(f.client, f.comp, 640, 480, w.lastConfigureSerial));
            f.comp.applyCommits();
            QCOMPARE(f.comp.views().hot(a)->geometry.width, 640);
        }
        if (moves) {
            // The first move after the client chose its size is the new start of the resize.
            f.comp.injectPointerMotionAbsolute(110, 1080.0, 300.0);
            f.comp.injectPointerMotionAbsolute(115, 1060.0, 300.0);
            f.client.pump(f.comp);
        }
        if (cancels) {
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        } else {
            f.comp.injectPointerButton(120, BTN_LEFT, false);
        }
        f.client.pump(f.comp);
        QVERIFY(!w.lastConfigureResizing);
        if (!commits) {
            QCOMPARE(w.lastConfigureWidth, 0);
            QCOMPARE(w.lastConfigureHeight, 0);
            QVERIFY(w.commitSize(f.client, f.comp, 640, 480, w.lastConfigureSerial));
            f.comp.applyCommits();
        }
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry.width, commits && moves ? 620 : 640);
        QCOMPARE(f.comp.views().hot(a)->geometry.height, 480);
    }

    /// The window leaves the state and takes a state again in one resize. It has the area of the new state.
    void testStateThatBeginsAgainInAResizeKeepsItsArea_data()
    {
        QTest::addColumn<bool>("fullscreen");
        QTest::addColumn<bool>("commits");
        QTest::addColumn<bool>("cancels");
        QTest::addColumn<bool>("moves");
        QTest::newRow("maximized, cancel") << false << false << true << false;
        QTest::newRow("fullscreen, cancel") << true << false << true << false;
        QTest::newRow("maximized, finish") << false << false << false << false;
        QTest::newRow("fullscreen, finish") << true << false << false << false;
        QTest::newRow("maximized after the client chose, finish") << false << true << false << false;
        QTest::newRow("fullscreen after the client chose, finish") << true << true << false << false;
        QTest::newRow("maximized, a move, then cancel") << false << false << true << true;
    }
    void testStateThatBeginsAgainInAResizeKeepsItsArea()
    {
        QFETCH(bool, fullscreen);
        QFETCH(bool, commits);
        QFETCH(bool, cancels);
        QFETCH(bool, moves);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-stateagain")));
        f.placement->stop();
        TestToplevel& w = f.windows[0];
        QVERIFY(w.createUnmapped(f.client, f.comp, "app.again", "again", [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_maximized(toplevel);
        }));
        QVERIFY(w.commitSize(f.client, f.comp, 1200, 800, w.lastConfigureSerial));
        QVERIFY(f.settle());
        const ViewId a = f.comp.stackingOrder().back();
        f.comp.injectPointerMotionAbsolute(100, 1100.0, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        QVERIFY(f.comp.setViewMaximized(a, false));
        if (commits) {
            f.client.pump(f.comp);
            QVERIFY(w.commitSize(f.client, f.comp, 640, 480, w.lastConfigureSerial));
            f.comp.applyCommits();
        }
        const auto setState = [&](bool on) {
            return fullscreen ? f.comp.setViewFullscreen(a, on) : f.comp.setViewMaximized(a, on);
        };
        QVERIFY(setState(true));
        if (moves) {
            // A maximized window without a tile follows the pointer in a resize.
            QVERIFY(f.settle());
            f.comp.injectPointerMotionAbsolute(110, 1000.0, 300.0);
            QVERIFY(f.settle());
            QVERIFY(f.comp.views().hot(a)->geometry.width < 1200);
        }
        if (cancels) {
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        } else {
            f.comp.injectPointerButton(120, BTN_LEFT, false);
        }
        f.client.pump(f.comp);
        QCOMPARE(w.lastConfigureWidth, 1200);
        QCOMPARE(w.lastConfigureHeight, 800);
        QVERIFY(f.comp.views().hot(a)->geometryIsState);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{0, 0, 1200, 800}));
        // The user chose no size, so the client still has the choice, or keeps the size that it chose.
        QVERIFY(setState(false));
        f.client.pump(f.comp);
        QCOMPARE(w.lastConfigureWidth, commits ? 640 : 0);
        QCOMPARE(w.lastConfigureHeight, commits ? 480 : 0);
    }

    /// A maximized tile leaves the state during a resize that no engine drives. It has its tile after the resize.
    void testMaximizedTileInAFreeResizeTakesItsTile_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::newRow("tiles") << false;
        QTest::newRow("strip") << true;
    }
    void testMaximizedTileInAFreeResizeTakesItsTile()
    {
        QFETCH(bool, scrolling);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-freestate")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                                              scrolling ? "" : "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.freestate.a", 300, 200));
        QVERIFY(f.open(1, "app.freestate.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewMaximized(b, true));
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(100, 700.0, 5.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(b, XDG_TOPLEVEL_RESIZE_EDGE_TOP, BTN_LEFT));
        QVERIFY(!f.comp.interactiveGrab().handledByPlacement);
        QVERIFY(f.comp.setViewMaximized(b, false));
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(110, 700.0, 85.0);
        QVERIFY(f.settle());
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        QVERIFY(f.settle());
        QVERIFY(!f.windows[1].lastConfigureResizing);
        f.checkLayout(scrolling, b);
    }

    /// A size waits for the client when the state ends. The layout of the other windows must not send it.
    void testEndOfAStateDropsTheSizeThatWaits()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-waitingsize")));
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.waitingsize.a", 300, 200));
        QVERIFY(f.open(1, "app.waitingsize.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        f.comp.setViewFloating(b, true);
        QVERIFY(f.settle());
        const RectI place{200, 150, 500, 400};
        QVERIFY(f.comp.setViewGeometry(b, place));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(b, true));
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(100, 1100.0, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(b, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, 1080.0, 300.0);
        QVERIFY(f.comp.layoutTransactions().hasActiveTransaction());
        f.comp.injectPointerMotionAbsolute(115, 1060.0, 300.0);
        QVERIFY(f.comp.setViewMaximized(b, false));
        f.client.pump(f.comp);
        QCOMPARE(f.windows[1].lastConfigureWidth, place.width);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry, place);
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry, place);
    }

    /// The only tile of the screen is a tab group. A window opens while the user resizes the tab that shows.
    void testWindowThatOpensInTheResizeOfATabGroup_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::addColumn<bool>("second");
        QTest::addColumn<QString>("then");
        for (const bool scrolling : {false, true}) {
            for (const bool second : {false, true}) {
                for (const char* const then : {"release", "switch", "switch, no button",
                                               "switch, a bind has the button", "unmap", "another window unmaps"}) {
                    QTest::addRow("%s, the %s tab shows, %s", scrolling ? "strip" : "tiles",
                                  second ? "second" : "first", then)
                        << scrolling << second << QString::fromLatin1(then);
                }
            }
        }
    }
    void testWindowThatOpensInTheResizeOfATabGroup()
    {
        QFETCH(bool, scrolling);
        QFETCH(bool, second);
        QFETCH(QString, then);
        const bool switches = then.startsWith(QLatin1String("switch"));
        // An X11 window names no button when it asks for the resize.
        const bool bound = then == QLatin1String("switch, a bind has the button");
        const std::uint32_t button = bound || then == QLatin1String("switch, no button") ? 0 : BTN_LEFT;
        const bool unmaps = then == QLatin1String("unmap");
        const bool otherUnmaps = then == QLatin1String("another window unmaps");
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-groupresize")));
        const auto unmap = [&f](std::size_t index) {
            TestToplevel& closes = f.windows[index];
            wl_surface_attach(closes.surface, nullptr, 0, 0);
            wl_surface_commit(closes.surface);
            f.client.pump(f.comp);
            f.comp.applyCommits();
            closes.lastConfigureSerial = 0;
        };
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                                              scrolling ? "" : "p6-test-split"));
        QVERIFY(f.settle());
        // The oldest window is on another workspace.
        if (!otherUnmaps) {
            QVERIFY(f.open(3, "app.groupresize.d", 300, 200));
            const WorkspaceId hidden = f.comp.createWorkspace("Other");
            QVERIFY(f.comp.setWorkspaceLayoutMode(
                hidden, scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                scrolling ? "" : "p6-test-split"));
            QVERIFY(f.comp.moveViewToWorkspace(f.comp.stackingOrder().back(), hidden));
            QVERIFY(f.settle());
        }
        QVERIFY(!scrolling || f.open(4, "app.groupresize.e", 300, 200));
        const ViewId e = scrolling ? f.comp.stackingOrder().back() : ViewId{};
        QVERIFY(f.open(0, "app.groupresize.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.groupresize.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        const ViewId shown = second ? b : a;
        const ViewId other = second ? a : b;
        (void)f.comp.activateTabInGroup(gid, shown);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.shownTabFor(a), shown);
        if (scrolling) {
            // The group is the second column, so the strip scrolls and moves its tile when the next window opens.
            f.comp.focusView(e);
            QVERIFY(f.settle());
            f.comp.focusView(shown);
            QVERIFY(f.settle());
            QVERIFY(f.comp.views().hot(shown)->geometry.x > f.comp.views().hot(e)->geometry.x);
        }
        ViewId d;
        if (otherUnmaps) {
            const OutputId output = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
            QVERIFY(f.open(3, "app.groupresize.d", 300, 200));
            d = f.comp.stackingOrder().back();
            QVERIFY(f.comp.setViewFloating(d, true));
            QVERIFY(f.settle());
            QVERIFY(f.comp.moveViewToOutput(d, output));
            f.comp.focusView(shown);
            QVERIFY(f.settle());
            QCOMPARE(f.comp.views().hot(d)->output, output);
        }
        // No engine takes the resize of an edge at the end of the work area.
        const RectI tile = f.comp.views().hot(shown)->geometry;
        const double x = tile.x + 100.0;
        const double y = tile.y + 5.0;
        f.comp.injectPointerMotionAbsolute(100, x, y);
        if (bound) {
            Keybind bind;
            bind.id = "p6-left";
            bind.trigger = BindTriggerKind::MouseButton;
            bind.mouseButton = BTN_LEFT;
            bind.action = "zoom-out"; // Does nothing, because no zoom is active
            f.comp.input().addUserBind(std::move(bind));
        }
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QCOMPARE(f.comp.input().isButtonSuppressed(BTN_LEFT), bound);
        QVERIFY(f.comp.beginInteractiveResize(shown, XDG_TOPLEVEL_RESIZE_EDGE_TOP, button));
        QVERIFY(!f.comp.interactiveGrab().handledByPlacement);
        f.comp.injectPointerMotionAbsolute(110, x, y + 40.0);
        QVERIFY(f.settle());
        if (switches) {
            QVERIFY(f.comp.activateTabInGroup(gid, other));
            QVERIFY(f.settle());
        }
        QVERIFY(f.open(2, "app.groupresize.c", 300, 200));
        QCOMPARE(f.comp.views().hot(f.comp.stackingOrder().back())->output, f.comp.views().hot(shown)->output);
        f.comp.injectPointerMotionAbsolute(115, x, y + 50.0);
        if (unmaps) {
            unmap(second ? 1 : 0);
            QVERIFY(!f.comp.views().hot(shown)->mapped);
        } else if (otherUnmaps) {
            unmap(3);
            QVERIFY(!f.comp.views().hot(d)->mapped);
        }
        const int releases = f.client.buttonReleaseCount;
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        f.client.pump(f.comp);
        // The press began the resize, so no client gets a release for a resize that ended before it.
        QVERIFY(!switches || f.client.buttonReleaseCount == releases);
        if (bound) {
            // The bind took that release. The next click is a whole one for the client.
            f.comp.input().clearUserCommandBinds();
            f.comp.injectPointerButton(121, BTN_LEFT, true);
            f.comp.injectPointerButton(122, BTN_LEFT, false);
            f.client.pump(f.comp);
            QCOMPARE(f.client.buttonReleaseCount, releases + 1);
        }
        QVERIFY(f.settle());
        QVERIFY(unmaps || (!f.windows[0].lastConfigureResizing && !f.windows[1].lastConfigureResizing));
        f.checkLayout(scrolling, switches || unmaps ? other : shown);
    }

    /// A window that opened maximized leaves the state during its resize, and then the layout gives it a tile.
    void testMaximizedWindowTakesItsTileInAResize_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::addColumn<bool>("late");
        QTest::newRow("tiles") << false << false;
        QTest::newRow("strip") << true << false;
        QTest::newRow("tiles, a late client") << false << true;
        QTest::newRow("strip, a late client") << true << true;
    }
    void testMaximizedWindowTakesItsTileInAResize()
    {
        QFETCH(bool, scrolling);
        QFETCH(bool, late);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-latetile")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                                              scrolling ? "" : "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.latetile.a", 300, 200));
        TestToplevel& w = f.windows[1];
        QVERIFY(w.createUnmapped(f.client, f.comp, "app.latetile.b", "b", [](xdg_toplevel* toplevel) {
            xdg_toplevel_set_maximized(toplevel);
        }));
        QVERIFY(w.commitSize(f.client, f.comp, 1200, 800, w.lastConfigureSerial));
        QVERIFY(f.settle());
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.comp.isViewMaximized(b));
        f.comp.injectPointerMotionAbsolute(100, 1100.0, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(b, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        QVERIFY(f.comp.setViewMaximized(b, false));
        if (!late) {
            QVERIFY(f.settle());
        }
        f.comp.injectPointerMotionAbsolute(110, 1040.0, 300.0);
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        QVERIFY(f.settle());
        QVERIFY(!w.lastConfigureResizing);
        f.checkLayout(scrolling, b);
    }

    /// A window joins a tab group during the resize of another one. The group has the tile of its first tab.
    void testWindowThatJoinsAGroupInAResize_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::addColumn<bool>("cancels");
        QTest::newRow("tiles, finish") << false << false;
        QTest::newRow("tiles, cancel") << false << true;
        QTest::newRow("strip, finish") << true << false;
        QTest::newRow("strip, cancel") << true << true;
    }
    void testWindowThatJoinsAGroupInAResize()
    {
        QFETCH(bool, scrolling);
        QFETCH(bool, cancels);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-joins")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                                              scrolling ? "" : "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.joins.x", 300, 200));
        const ViewId x = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.joins.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(2, "app.joins.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        f.comp.focusView(x);
        QVERIFY(f.settle());
        const RectI tile = f.comp.views().hot(x)->geometry;
        const bool right = scrolling || f.comp.views().hot(a)->geometry.x > tile.x;
        const double edge = right ? tile.x + tile.width : tile.x;
        f.comp.injectPointerMotionAbsolute(100, edge, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(x, right ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : XDG_TOPLEVEL_RESIZE_EDGE_LEFT,
                                              BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, right ? edge - 80.0 : edge + 80.0, 300.0);
        QVERIFY(f.settle());
        // The layout runs, so the resize holds the tiles of all three windows back.
        f.layOutAgain(scrolling, x);
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        QVERIFY(f.settle());
        if (cancels) {
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        } else {
            f.comp.injectPointerButton(120, BTN_LEFT, false);
        }
        QVERIFY(f.settle());
        f.checkLayout(scrolling, f.comp.shownTabFor(a));
    }

    /// The user resizes a maximized column of a strip: the column keeps the new width after the state.
    void testResizeOfAMaximizedColumnKeepsItsWidth()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxcolumn")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Scroll));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.maxcolumn.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.settle());
        const RectI before = f.comp.views().hot(a)->geometry;
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        const RectI start = f.comp.views().hot(a)->geometry;
        const double x = start.x + start.width;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, x - 90.0, 300.0);
        QVERIFY(f.settle());
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        QVERIFY(f.settle());
        const RectI column = f.comp.views().hot(a)->geometry;
        QVERIFY(column.width != before.width);
        QVERIFY(f.comp.setViewMaximized(a, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry.width, column.width);
    }

    /// A window without an engine gets or leaves a state while the user resizes or moves it.
    void testStateInAGrabWithoutPlacement_data()
    {
        QTest::addColumn<bool>("moves");
        QTest::addColumn<bool>("fullscreen");
        QTest::addColumn<bool>("starts");
        QTest::addColumn<bool>("cancels");
        QTest::newRow("maximized, then cancel") << false << false << false << true;
        QTest::newRow("fullscreen, then cancel") << false << true << false << true;
        QTest::newRow("maximized, then finish") << false << false << false << false;
        QTest::newRow("fullscreen, then finish") << false << true << false << false;
        QTest::newRow("maximized in a move, then cancel") << true << false << false << true;
        QTest::newRow("maximized in a move, then finish") << true << false << false << false;
        QTest::newRow("fullscreen in a move, then finish") << true << true << false << false;
        QTest::newRow("leaves the state, then cancel") << false << false << true << true;
        QTest::newRow("leaves the state in a move, then cancel") << true << false << true << true;
        QTest::newRow("leaves the state, then finish") << false << false << true << false;
        QTest::newRow("leaves fullscreen, then finish") << false << true << true << false;
    }
    void testStateInAGrabWithoutPlacement()
    {
        QFETCH(bool, moves);
        QFETCH(bool, fullscreen);
        QFETCH(bool, starts);
        QFETCH(bool, cancels);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-grabstate")));
        QVERIFY(f.open(0, "app.grabstate.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        f.placement->stop();
        const RectI place{200, 150, 500, 400};
        QVERIFY(f.comp.setViewGeometry(a, place));
        QVERIFY(f.settle());
        const auto setState = [&](bool on) {
            return fullscreen ? f.comp.setViewFullscreen(a, on) : f.comp.setViewMaximized(a, on);
        };
        if (starts) {
            QVERIFY(setState(true));
            QVERIFY(f.settle());
        }
        const RectI start = f.comp.views().hot(a)->geometry;
        const double x = start.x + start.width;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(moves ? f.comp.beginInteractiveMove(a, BTN_LEFT)
                      : f.comp.beginInteractiveResize(a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, x - 80.0, 300.0);
        QVERIFY(f.settle());
        // A fullscreen window keeps the size of the output in a resize.
        QCOMPARE(f.comp.views().hot(a)->geometry == start, starts && fullscreen);
        QVERIFY(setState(!starts));
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(115, x - 100.0, 300.0);
        QVERIFY(f.settle());
        if (cancels) {
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        } else {
            f.comp.injectPointerButton(120, BTN_LEFT, false);
        }
        QVERIFY(f.settle());
        if (!starts) {
            QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{0, 0, 1200, 800}));
            QVERIFY(setState(false));
            QVERIFY(f.settle());
        }
        // A window that the user moves goes back to where it was when the state began.
        // A resize that goes on after the end of a state starts from the place of the window.
        const RectI expected = cancels ? place
            : moves                    ? RectI{120, 150, 500, 400}
            : starts                   ? RectI{200, 150, 480, 400}
                                       : RectI{200, 150, 400, 400};
        QCOMPARE(f.comp.views().hot(a)->geometry, expected);
    }

    /// The user takes a maximized window to another output.
    void testMoveOfAMaximizedWindowEndsWithAnArea_data()
    {
        QTest::addColumn<bool>("starts");
        QTest::addColumn<bool>("cancels");
        QTest::newRow("cancel") << true << true;
        QTest::newRow("finish") << true << false;
        QTest::newRow("maximized on the other output, then cancel") << false << true;
    }
    void testMoveOfAMaximizedWindowEndsWithAnArea()
    {
        QFETCH(bool, starts);
        QFETCH(bool, cancels);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxdrag")));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        QVERIFY(f.open(0, "app.maxdrag.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        f.placement->stop();
        const OutputId first = f.comp.views().hot(a)->output;
        const RectI place{200, 150, 500, 400};
        QVERIFY(f.comp.setViewGeometry(a, place));
        QVERIFY(f.settle());
        QVERIFY(!starts || f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(100, 300.0, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveMove(a, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, 1500.0, 300.0);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->output, second);
        QVERIFY(starts || f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        if (cancels) {
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        } else {
            f.comp.injectPointerButton(120, BTN_LEFT, false);
        }
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->output, cancels ? first : second);
        QCOMPARE(f.comp.views().hot(a)->geometry, (cancels ? RectI{0, 0, 1200, 800} : RectI{1200, 0, 1000, 700}));
        QVERIFY(f.comp.setViewMaximized(a, false));
        QVERIFY(f.settle());
        const RectI last = f.comp.views().hot(a)->geometry;
        QCOMPARE(f.comp.views().hot(a)->output, cancels ? first : second);
        QCOMPARE((RectI{0, 0, last.width, last.height}), (RectI{0, 0, place.width, place.height}));
        QCOMPARE(last.x >= 1200, !cancels);
        QVERIFY(!cancels || last == place);
    }

    /// A project session has the place of a window in a state, not the area of the output.
    void testProjectSessionKeepsThePlaceOfAWindowInAState_data()
    {
        QTest::addColumn<bool>("fullscreen");
        QTest::newRow("fullscreen") << true;
        QTest::newRow("maximized") << false;
    }
    void testProjectSessionKeepsThePlaceOfAWindowInAState()
    {
        QFETCH(bool, fullscreen);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-fssession")));
        QVERIFY(f.open(0, "app.fssession.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        const RectI place{200, 150, 500, 400};
        const auto setState = [&](bool on) {
            return fullscreen ? f.comp.setViewFullscreen(a, on) : f.comp.setViewMaximized(a, on);
        };
        QVERIFY(f.comp.setViewGeometry(a, place));
        QVERIFY(f.settle());
        QVERIFY(setState(true));
        QVERIFY(f.settle());
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        SessionIpcTarget session(&f.comp, nullptr, nullptr);
        session.setProjectSessionDirectory(directory.path());
        QVERIFY(session.saveProjectSession(QStringLiteral("place")).value(QStringLiteral("ok")).toBool());
        QVERIFY(setState(false));
        QVERIFY(f.comp.setViewGeometry(a, RectI{20, 30, 320, 240}));
        QVERIFY(f.settle());
        QVERIFY(setState(true));
        QVERIFY(f.settle());
        QVERIFY(session.restoreProjectSession(QStringLiteral("place")).value(QStringLiteral("ok")).toBool());
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{0, 0, 1200, 800}));
        QVERIFY(setState(false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, place);
    }

    /// The tab that shows unmaps while the user resizes its tile: the next tab has the tile from before the resize.
    void testTabThatUnmapsInAResizeLeavesTheTile_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::addColumn<bool>("firstTab");
        QTest::addColumn<bool>("maximizes");
        QTest::newRow("tiles, the second tab") << false << false << false;
        QTest::newRow("tiles, the first tab") << false << true << false;
        QTest::newRow("strip, the second tab") << true << false << false;
        QTest::newRow("strip, the first tab") << true << true << false;
        QTest::newRow("strip, the second tab after it is maximized") << true << false << true;
    }
    /// The shown tab of a group closes during a resize, after another window opened. The next tab has the new tile.
    void testTabThatShowsNextHasTheNewTile_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::newRow("tiles") << false;
        QTest::newRow("strip") << true;
    }
    void testTabThatShowsNextHasTheNewTile()
    {
        QFETCH(bool, scrolling);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabnext")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                                              scrolling ? "" : "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.tabnext.first", 300, 200));
        const ViewId first = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabnext.second", 300, 200));
        const ViewId second = f.comp.stackingOrder().back();
        QVERIFY(f.open(2, "app.tabnext.other", 300, 200));
        const ViewId other = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(first);
        QVERIFY(f.comp.addViewToTabGroup(gid, second));
        QVERIFY(f.comp.activateTabInGroup(gid, second));
        f.comp.focusView(second);
        QVERIFY(f.settle());
        const RectI tile = f.comp.views().hot(second)->geometry;
        const RectI beside = f.comp.views().hot(other)->geometry;
        const bool right = scrolling || beside.x > tile.x;
        const double x = right ? tile.x + tile.width : tile.x;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(
            second, right ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : XDG_TOPLEVEL_RESIZE_EDGE_LEFT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, right ? x - 80.0 : x + 80.0, 300.0);
        QVERIFY(f.settle());
        f.windows[2].destroy();
        QVERIFY(f.settle());
        f.windows[1].destroy();
        QVERIFY(f.settle());
        const RectI now = f.comp.views().hot(first)->geometry;
        if (scrolling) {
            f.placement->runtime()->scrollingService()->reapplyWindowGeometry(
                QString::fromStdString(f.comp.views().cold(first)->stableId));
        } else {
            f.placement->runtime()->tilingService()->retile(QStringLiteral("OUT-1"));
        }
        QVERIFY(f.settle());
        QCOMPARE(now, f.comp.views().hot(first)->geometry);
        QVERIFY(scrolling || now != tile);
    }
    void testTabThatUnmapsInAResizeLeavesTheTile()
    {
        QFETCH(bool, scrolling);
        QFETCH(bool, firstTab);
        QFETCH(bool, maximizes);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabresize")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                                              scrolling ? "" : "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.tabresize.first", 300, 200));
        const ViewId first = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabresize.second", 300, 200));
        const ViewId second = f.comp.stackingOrder().back();
        QVERIFY(f.open(2, "app.tabresize.other", 300, 200));
        const ViewId other = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(first);
        QVERIFY(f.comp.addViewToTabGroup(gid, second));
        const ViewId closes = firstTab ? first : second;
        const ViewId stays = firstTab ? second : first;
        QVERIFY(f.comp.activateTabInGroup(gid, closes));
        f.comp.focusView(closes);
        QVERIFY(f.settle());
        const RectI tile = f.comp.viewFrameGeometry(closes);
        const RectI beside = f.comp.views().hot(other)->geometry;
        const bool right = scrolling || beside.x > tile.x;
        const double x = right ? tile.x + tile.width : tile.x;
        f.comp.injectPointerMotionAbsolute(100, x, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(
            closes, right ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : XDG_TOPLEVEL_RESIZE_EDGE_LEFT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, x - 80.0, 300.0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.viewFrameGeometry(closes).width != tile.width);
        if (maximizes) {
            QVERIFY(f.comp.setViewMaximized(closes, true));
            QVERIFY(f.settle());
        }
        auto& window = f.windows[firstTab ? 0 : 1];
        wl_surface_attach(window.surface, nullptr, 0, 0);
        wl_surface_commit(window.surface);
        f.client.pump(f.comp);
        f.comp.applyCommits();
        QVERIFY(!f.comp.views().hot(closes)->mapped);
        // The view draws where its geometry is when it maps again.
        const NodeHot* const node = f.comp.scene().hot(f.comp.views().hot(closes)->viewRootNode);
        QVERIFY(node);
        QCOMPARE(node->localGeometry, f.comp.views().hot(closes)->geometry);
        window.lastConfigureSerial = 0;
        QVERIFY(f.settle());
        const RectI now = f.comp.viewFrameGeometry(stays);
        const RectI otherNow = f.comp.views().hot(other)->geometry;
        QCOMPARE(now.width, tile.width);
        QCOMPARE(now.height, tile.height);
        // A strip that lost the column puts the other one here.
        QVERIFY(now.intersected(otherNow).isEmpty());
        if (!scrolling) {
            QCOMPARE(now, tile);
            QCOMPARE(otherNow, beside);
        }
    }

    /// A window gets a tab, or loses its last one, while a layout waits for it. The gap follows in the new place.
    void testTabGapInAnOpenLayout()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabgapopen")));
        QVERIFY(f.open(0, "app.tabgapopen.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabgapopen.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.settle());
        const auto beginLayout = [&](const RectI& frame) {
            const LayoutTransactionTarget target{
                .view = a,
                .targetGeometry = f.comp.frameToContentGeometry(a, frame),
                .placeFrame = frame,
            };
            return f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1),
                                                 std::uint64_t{5'000'000'000})
                != 0;
        };
        const RectI joined{50, 60, 520, 440};
        QVERIFY(beginLayout(joined));
        const TabGroupId group = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(group, b));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{68, 60, 502, 440}));
        QCOMPARE(f.comp.viewFrameGeometry(a), joined);

        const RectI left{90, 80, 480, 400};
        QVERIFY(beginLayout(left));
        QVERIFY(f.comp.removeViewFromTabGroup(b));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, left);
    }

    /// A third window joins a group in an open layout. The place of the first one is the same, so its answer stays.
    void testUnchangedTargetKeepsItsConfigure()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabgapsame")));
        std::array<ViewId, 3> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.tabgapsame", 300, 200));
            views[i] = f.comp.stackingOrder().back();
        }
        QVERIFY(f.settle());
        const TabGroupId group = f.comp.createTabGroup(views[0]);
        QVERIFY(f.comp.addViewToTabGroup(group, views[1]));
        QVERIFY(f.settle());
        const RectI frame{50, 60, 520, 440};
        const LayoutTransactionTarget target{
            .view = views[0],
            .targetGeometry = f.comp.frameToContentGeometry(views[0], frame),
            .placeFrame = frame,
        };
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1),
                                              std::uint64_t{5'000'000'000})
                != 0);
        const std::uint32_t serial = f.comp.layoutTransactions().entryFor(views[0])->configureSerial;
        QVERIFY(serial != 0);
        QVERIFY(f.comp.addViewToTabGroup(group, views[2]));
        QCOMPARE(f.comp.layoutTransactions().entryFor(views[0])->configureSerial, serial);
    }

    /// A group starts and ends while a layout waits for one of its windows. The other windows of the layout get their
    /// new places, and a maximized tab fills its area beside the indicator.
    void testOpenLayoutKeepsItsOtherTargets_data()
    {
        QTest::addColumn<bool>("maximized");
        QTest::newRow("a place") << false;
        QTest::newRow("maximized") << true;
    }
    void testOpenLayoutKeepsItsOtherTargets()
    {
        QFETCH(bool, maximized);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabgaplayout")));
        std::array<ViewId, 3> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.tabgaplayout", 300, 200));
            views[i] = f.comp.stackingOrder().back();
        }
        QVERIFY(f.settle());
        const auto [a, b, neighbor] = views;
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(a, true));
            QVERIFY(f.settle());
        }
        const RectI area = f.comp.viewFrameGeometry(a);
        const auto beginLayout = [&](const RectI& frame, const RectI& other) {
            const std::array targets{
                LayoutTransactionTarget{.view = a,
                                        .targetGeometry = f.comp.frameToContentGeometry(a, maximized ? area : frame),
                                        .placeFrame = frame},
                LayoutTransactionTarget{.view = neighbor,
                                        .targetGeometry = f.comp.frameToContentGeometry(neighbor, other),
                                        .placeFrame = other},
            };
            return f.comp.beginLayoutTransaction(targets, std::uint64_t{5'000'000'000}) != 0;
        };
        const RectI joined{50, 60, 520, 440};
        const RectI right{600, 60, 420, 330};
        QVERIFY(beginLayout(joined, right));
        const TabGroupId group = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(group, b));
        QVERIFY(f.settle());
        const auto gapIn = [](const RectI& frame) {
            return RectI{frame.x + 18, frame.y, frame.width - 18, frame.height};
        };
        QCOMPARE(f.comp.views().hot(a)->geometry, gapIn(maximized ? area : joined));
        QCOMPARE(f.comp.viewFrameGeometry(neighbor), right);

        const RectI left{90, 80, 480, 400};
        const RectI below{620, 90, 400, 310};
        QVERIFY(beginLayout(left, below));
        QVERIFY(f.comp.removeViewFromTabGroup(b));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, maximized ? area : left);
        QCOMPARE(f.comp.viewFrameGeometry(neighbor), below);
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(a, false));
            QVERIFY(f.settle());
            QCOMPARE(f.comp.views().hot(a)->geometry, left);
        }
    }

    /// A tab that shows while the layout waits for the tab before it takes the new place of the group.
    void testTabThatShowsInAnOpenLayoutTakesTheNewPlace_data()
    {
        QTest::addColumn<bool>("unmaps");
        QTest::newRow("the user shows it") << false;
        QTest::newRow("the tab before it unmaps") << true;
    }
    void testTabThatShowsInAnOpenLayoutTakesTheNewPlace()
    {
        QFETCH(bool, unmaps);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabopen")));
        QVERIFY(f.open(0, "app.tabopen.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabopen.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        const LayoutTransactionTarget target{a, RectI{50, 60, 520, 440}, false};
        const RectI frame = f.comp.contentToFrameGeometry(a, target.targetGeometry);
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1),
                                              std::uint64_t{5'000'000'000})
                != 0);
        if (unmaps) {
            wl_surface_attach(f.windows[0].surface, nullptr, 0, 0);
            wl_surface_commit(f.windows[0].surface);
            f.client.pump(f.comp);
            f.comp.applyCommits();
            QVERIFY(!f.comp.views().hot(a)->mapped);
            f.windows[0].lastConfigureSerial = 0;
        } else {
            QVERIFY(f.comp.activateTabInGroup(gid, b));
        }
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(b), frame);
    }

    /// A maximized tab has its area each time it shows, and the other tab has the tile.
    void testMaximizedTabKeepsItsArea()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tabmax")));
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.tabmax.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.tabmax.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.open(2, "app.tabmax.c", 300, 200));
        const TabGroupId gid = f.comp.createTabGroup(a);
        QVERIFY(f.comp.addViewToTabGroup(gid, b));
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        const RectI tile = f.comp.views().hot(a)->geometry;
        QVERIFY(tile.width < 700);
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        const RectI area = f.comp.views().hot(a)->geometry;
        QVERIFY(area.width > 1000);
        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry, tile);
        QVERIFY(f.comp.activateTabInGroup(gid, a));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, area);
        // The window beside the group closes, so the tile of the group is the whole area. The next tab takes it.
        f.windows[2].destroy();
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, area);
        QVERIFY(f.comp.activateTabInGroup(gid, b));
        QVERIFY(f.settle());
        QVERIFY2(f.comp.views().hot(b)->geometry.width > 1000,
                 qPrintable(QString::number(f.comp.views().hot(b)->geometry.width)));
    }

    /// The engine moves a maximized window to another output: it is maximized there, and its tile is there too.
    void testMaximizedWindowFollowsTheEngine_data()
    {
        QTest::addColumn<bool>("throughFullscreen");
        QTest::newRow("leaves maximized") << false;
        QTest::newRow("leaves maximized while it is fullscreen") << true;
    }
    void testMaximizedWindowFollowsTheEngine()
    {
        QFETCH(bool, throughFullscreen);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxmove")));
        const OutputId second = f.comp.addOutput(OutputSpec{"OUT-2", 1600, 900, 60000, 1200, 0, 1.0});
        QVERIFY(second.isValid());
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.maxmove.a", 300, 200));
        QVERIFY(f.open(1, "app.maxmove.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        f.comp.focusView(b);
        QVERIFY(f.comp.setViewMaximized(b, true));
        QVERIFY(f.settle());
        const RectI before = f.comp.views().hot(b)->geometry;
        const QString windowId = QString::fromStdString(f.comp.views().cold(b)->stableId);
        f.placement->runtime()->autotileEngine()->swapFocusedInDirection(QStringLiteral("right"),
                                                                         {windowId, QString()});
        QVERIFY(f.settle());
        // The engine lays out each screen on its own, and the second layout ends the first one.
        for (const char* const screen : {"OUT-1", "OUT-2"}) {
            f.placement->runtime()->tilingService()->retile(QString::fromLatin1(screen));
            QVERIFY(f.settle());
        }
        QCOMPARE(f.comp.views().hot(b)->output, second);
        QCOMPARE(f.comp.views().hot(b)->geometry,
                 (RectI{before.x + 1200, before.y, before.width + 400, before.height + 100}));
        if (throughFullscreen) {
            QVERIFY(f.comp.setViewFullscreen(b, true));
            QVERIFY(f.settle());
        }
        QVERIFY(f.comp.setViewMaximized(b, false));
        if (throughFullscreen) {
            QVERIFY(f.settle());
            QVERIFY(f.comp.setViewFullscreen(b, false));
        }
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->output, second);
    }

    /// A resize of the window beside it does not take the area of a maximized window.
    void testMaximizedWindowKeepsItsAreaInAResize()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxresize")));
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.maxresize.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.open(1, "app.maxresize.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewMaximized(b, true));
        QVERIFY(f.settle());
        const RectI area = f.comp.views().hot(b)->geometry;
        QVERIFY(area.width > 1000);
        const RectI other = f.comp.views().hot(a)->geometry;
        const double x = other.x + other.width;
        f.comp.injectPointerMotionAbsolute(100, x, 100.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(a, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, x + 60.0, 100.0);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry, area);
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry, area);
        QVERIFY(f.comp.views().hot(a)->geometry.width > other.width);
    }

    /// A size limit of the client does not make a maximized window smaller when the layout runs.
    void testLayoutKeepsAMaximizedWindowWithASizeLimit()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxlimit")));
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.maxlimit.a", 300, 200));
        QVERIFY(f.open(1, "app.maxlimit.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        xdg_toplevel_set_max_size(f.windows[1].toplevel, 900, 700);
        wl_surface_commit(f.windows[1].surface);
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewMaximized(b, true));
        QVERIFY(f.settle());
        const RectI area = f.comp.views().hot(b)->geometry;
        QVERIFY(area.width > 1000);
        f.windows[0].destroy();
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry, area);
    }

    /// A window becomes fullscreen while a layout still waits for its client: the layout does not resize it.
    void testOpenLayoutDoesNotResizeAFullscreenWindow_data()
    {
        QTest::addColumn<RectI>("start");
        QTest::addColumn<bool>("maximizes");
        QTest::newRow("fullscreen from another size") << RectI{100, 100, 500, 400} << false;
        QTest::newRow("fullscreen from the size of the output") << RectI{0, 0, 1200, 800} << false;
        QTest::newRow("maximized from another size") << RectI{100, 100, 500, 400} << true;
    }
    void testOpenLayoutDoesNotResizeAFullscreenWindow()
    {
        QFETCH(RectI, start);
        QFETCH(bool, maximizes);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-openlayout")));
        QVERIFY(f.open(0, "app.openlayout.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewGeometry(a, start));
        QVERIFY(f.settle());
        const LayoutTransactionTarget target{a, RectI{50, 60, 320, 240}, false};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1),
                                              std::uint64_t{5'000'000'000})
                != 0);
        QVERIFY(maximizes ? f.comp.setViewMaximized(a, true) : f.comp.setViewFullscreen(a, true));
        const RectI area = f.comp.views().hot(a)->geometry;
        QVERIFY(area.width > 1100);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, area);
        // The layout gave the window its new place before the state.
        QVERIFY(maximizes ? f.comp.setViewMaximized(a, false) : f.comp.setViewFullscreen(a, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, target.targetGeometry);
    }

    /// A window becomes maximized after a late frame of its size from before fullscreen: it stays fullscreen.
    void testMaximizeKeepsTheSizeOfAFullscreenWindow()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-fslate")));
        QVERIFY(f.open(0, "app.fslate.a", 300, 200));
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewFullscreen(a, true));
        QVERIFY(f.windows[0].commitSize(f.client, f.comp, 300, 200, 0));
        f.comp.applyCommits();
        QCOMPARE(f.comp.views().hot(a)->geometry.width, 300);
        QVERIFY(f.comp.setViewMaximized(a, true));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(a)->geometry, (RectI{0, 0, 1200, 800}));
    }

    /// A window leaves a state that it opened in while a layout waits for its client: the client chooses the size.
    void testOpenLayoutDoesNotTakeTheSizeThatTheClientChooses_data()
    {
        QTest::addColumn<bool>("maximizes");
        QTest::newRow("fullscreen") << false;
        QTest::newRow("maximized") << true;
    }
    void testOpenLayoutDoesNotTakeTheSizeThatTheClientChooses()
    {
        QFETCH(bool, maximizes);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-openfit")));
        QVERIFY(f.windows[0].create(f.client, f.comp, "app.openfit.a", "a", 1200, 800, [&](xdg_toplevel* toplevel) {
            if (maximizes) {
                xdg_toplevel_set_maximized(toplevel);
            } else {
                xdg_toplevel_set_fullscreen(toplevel, nullptr);
            }
        }));
        QVERIFY(f.settle());
        const ViewId a = f.comp.stackingOrder().back();
        QVERIFY(maximizes ? f.comp.isViewMaximized(a) : f.comp.isViewFullscreen(a));
        const LayoutTransactionTarget target{a, RectI{50, 60, 1100, 700}, false};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1),
                                              std::uint64_t{5'000'000'000})
                    != 0
                // A fullscreen window takes no part in a layout.
                || !maximizes);
        QVERIFY(maximizes ? f.comp.setViewMaximized(a, false) : f.comp.setViewFullscreen(a, false));
        f.client.pump(f.comp);
        QVERIFY(f.windows[0].commitSize(f.client, f.comp, 320, 240, f.windows[0].lastConfigureSerial));
        QVERIFY(f.settle());
        const RectI chosen = f.comp.views().hot(a)->geometry;
        QCOMPARE(chosen.width, 320);
        QCOMPARE(chosen.height, 240);
        // The place of the layout does not count either.
        QVERIFY(chosen.x != target.targetGeometry.x || chosen.y != target.targetGeometry.y);
    }

    /// A maximized window keeps its area when the layout runs, and takes its tile when it leaves the state.
    void testMaximizedWindowKeepsItsAreaInALayout()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-maxtile")));
        QVERIFY(
            f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(), WorkspaceLayoutMode::Autotile, "p6-test-split"));
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.maxtile.a", 300, 200));
        QVERIFY(f.open(1, "app.maxtile.b", 300, 200));
        const ViewId b = f.comp.stackingOrder().back();
        const auto widthOf = [&]() {
            return f.comp.views().hot(b)->geometry.width;
        };
        const RectI tile = f.comp.views().hot(b)->geometry;
        QVERIFY(tile.width < 700);

        QVERIFY(f.comp.setViewMaximized(b, true));
        QVERIFY(f.settle());
        const RectI area = f.comp.views().hot(b)->geometry;
        QVERIFY(area.width > 1000);
        QVERIFY(f.comp.setViewFullscreen(b, true));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewFullscreen(b, false));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry, area);

        // The other window closes while the window is maximized, so its tile is the whole area now.
        f.windows[0].destroy();
        QVERIFY(f.settle());
        QCOMPARE(f.comp.views().hot(b)->geometry, area);
        QVERIFY(f.comp.setViewMaximized(b, false));
        QVERIFY(f.settle());
        QVERIFY2(widthOf() > 1000, qPrintable(QString::number(widthOf())));
    }

    /// Placement hears that a click on the title bar moved nothing. A drag counts, also when it ends where it began.
    void testEndOfAMoveTellsAClickFromADrag_data()
    {
        QTest::addColumn<QList<QPointF>>("motions");
        QTest::addColumn<bool>("isClick");
        QTest::addColumn<bool>("atTheEdge");
        QTest::newRow("no motion") << QList<QPointF>{} << true << false;
        QTest::newRow("the edge holds the window") << QList<QPointF>{{155.0, 19.0}} << true << true;
        QTest::newRow("the edge holds the window in a drag") << QList<QPointF>{{150.0, 0.0}} << false << true;
        QTest::newRow("a drag away from the edge") << QList<QPointF>{{155.0, 19.0}, {250.0, 115.0}} << false << true;
        QTest::newRow("less than a pixel") << QList<QPointF>{{150.3, 15.0}} << true << false;
        QTest::newRow("a drag") << QList<QPointF>{{250.0, 115.0}} << false << false;
        QTest::newRow("a drag that comes back") << QList<QPointF>{{250.0, 115.0}, {150.0, 15.0}} << false << false;
    }
    void testEndOfAMoveTellsAClickFromADrag()
    {
        QFETCH(QList<QPointF>, motions);
        QFETCH(bool, isClick);
        QFETCH(bool, atTheEdge);
        StateFixture f;
        QVERIFY(f.init());
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.clickdrag", "Click", 400, 300));
        const ViewId view = f.onlyViewId();
        // The edge of the screen is near enough to pull the window.
        const RectI place = atTheEdge ? RectI{f.usable.x, f.usable.y, 400, 300} : RectI{6, 6, 400, 300};
        f.comp.setViewServerDecorations(view, false);
        QVERIFY(f.comp.setViewGeometry(view, place));
        f.client.pump(f.comp);
        std::vector<bool> ends;
        PlacementObserver observer;
        observer.userData = &ends;
        observer.onViewMoveResizeFinished = [](void* userData, ViewId, bool, bool cancelled) {
            static_cast<std::vector<bool>*>(userData)->push_back(cancelled);
        };
        f.comp.setPlacementObserver(observer);
        const auto noObserver = qScopeGuard([&f] {
            f.comp.setPlacementObserver(PlacementObserver{});
        });
        f.comp.injectPointerMotionAbsolute(1, 150.0, 15.0);
        QVERIFY(f.comp.beginInteractiveMove(view));
        std::uint32_t time = 2;
        for (const QPointF& at : motions) {
            f.comp.injectPointerMotionAbsolute(time++, at.x(), at.y());
        }
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QCOMPARE(ends, std::vector<bool>{isClick});
        if (isClick) {
            QCOMPARE(f.comp.views().hot(view)->geometry, place);
        }
    }

    /// The user tears a tab off with one motion and lets it go. That is a drag and no click.
    void testTabTornOffWithOneMotionIsADrag()
    {
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        std::vector<bool> ends;
        PlacementObserver observer;
        observer.userData = &ends;
        observer.onViewMoveResizeFinished = [](void* userData, ViewId, bool, bool cancelled) {
            static_cast<std::vector<bool>*>(userData)->push_back(cancelled);
        };
        f.comp.setPlacementObserver(observer);
        const auto noObserver = qScopeGuard([&f] {
            f.comp.setPlacementObserver(PlacementObserver{});
        });
        const QPointF at = f.chip(1);
        f.press(at, BTN_LEFT);
        f.comp.injectPointerMotionAbsolute(3, at.x() + 100, at.y() + 200);
        f.comp.injectPointerButton(4, BTN_LEFT, false);
        QVERIFY(!f.comp.views().hot(f.b)->tabGroup.isValid());
        QCOMPARE(ends, std::vector<bool>{false});
    }

    /// A terminal rounds its size down, so it is smaller than its zone. A click on its title bar keeps the zone, also
    /// when the mouse moves by less than a pixel.
    void testClickOnATerminalKeepsItsZone_data()
    {
        QTest::addColumn<double>("motion");
        QTest::newRow("no motion") << 0.0;
        QTest::newRow("less than a pixel") << 0.3;
    }
    void testClickOnATerminalKeepsItsZone()
    {
        QFETCH(double, motion);
        ModeFixture f;
        f.step = 7;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-termclick")));
        const QString zone = f.assignColumns();
        QVERIFY(f.open(0, "app.termclick", 301, 203));
        const ViewId view = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(view, true);
        auto* const tracker = f.placement->runtime()->windowTracker();
        const QString id = f.placement->canonicalIdForView(view);
        tracker->snapEngine()->commitSnap(id, zone, QStringLiteral("OUT-1"));
        QVERIFY(f.settle());
        QVERIFY(f.comp.setViewGeometry(view, f.comp.frameToContentGeometry(view, RectI{8, 8, 388, 784})));
        QVERIFY(f.settle());
        const RectI before = f.comp.views().hot(view)->geometry;
        QVERIFY(before != f.comp.views().hot(view)->pendingGeometry);
        f.comp.injectPointerMotionAbsolute(1, 100, 20);
        QVERIFY(f.comp.beginInteractiveMove(view));
        if (motion > 0.0) {
            f.comp.injectPointerMotionAbsolute(2, 100 + motion, 20);
        }
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QVERIFY(f.settle());
        QCOMPARE(tracker->getZoneForWindow(id), zone);
        QVERIFY(!f.comp.views().hot(view)->floating);
        QCOMPARE(f.comp.views().hot(view)->geometry, before);
    }

    /// A drag takes a window out of its zone, also when it ends at the point where it began.
    void testDragThatComesBackLeavesTheZone_data()
    {
        QTest::addColumn<bool>("comesBack");
        QTest::newRow("a drag") << false;
        QTest::newRow("a drag that comes back") << true;
    }
    void testDragThatComesBackLeavesTheZone()
    {
        QFETCH(bool, comesBack);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-dragback")));
        // The edge of the screen is too far away to pull the window.
        const RectI frame{100, 100, 388, 600};
        const ViewId view = f.openSnapped(frame);
        QVERIFY(view.isValid());
        auto* const tracker = f.placement->runtime()->windowTracker();
        const QString id = f.placement->canonicalIdForView(view);
        QVERIFY(!tracker->getZoneForWindow(id).isEmpty());
        f.comp.injectPointerMotionAbsolute(1, 200, 112);
        QVERIFY(f.comp.beginInteractiveMove(view));
        f.comp.injectPointerMotionAbsolute(2, 500, 212);
        if (comesBack) {
            f.comp.injectPointerMotionAbsolute(3, 200, 112);
            QCOMPARE(f.comp.viewFrameGeometry(view), frame);
        }
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QVERIFY(f.settle());
        QVERIFY(tracker->getZoneForWindow(id).isEmpty());
    }

    /// A click on the title bar of a tile sends no window a size, also when a client rounds its size down.
    void testClickOnATileSendsNothing_data()
    {
        QTest::addColumn<bool>("scrolling");
        QTest::addColumn<bool>("drags");
        QTest::newRow("tiling") << false << false;
        QTest::newRow("scrolling") << true << false;
        QTest::newRow("tiling, a cancelled drag") << false << true;
        QTest::newRow("scrolling, a cancelled drag") << true << true;
    }
    void testClickOnATileSendsNothing()
    {
        QFETCH(bool, scrolling);
        QFETCH(bool, drags);
        ModeFixture f;
        f.step = 7;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-tileclick")));
        QVERIFY(f.comp.setWorkspaceLayoutMode(f.comp.activeWorkspace(),
                                              scrolling ? WorkspaceLayoutMode::Scroll : WorkspaceLayoutMode::Autotile,
                                              scrolling ? "" : "p6-test-split"));
        QVERIFY(f.settle());
        std::array<ViewId, 2> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.tileclick", 300, 200));
            views[i] = f.comp.stackingOrder().back();
        }
        QVERIFY(f.settle());
        const RectI before = f.comp.views().hot(views[1])->geometry;
        const std::uint64_t layouts = f.comp.layoutTransactions().startedCount();
        const RectI frame = f.comp.viewFrameGeometry(views[1]);
        f.comp.injectPointerMotionAbsolute(1, frame.x + 40, frame.y + 5);
        QVERIFY(f.comp.beginInteractiveMove(views[1]));
        if (drags) {
            f.comp.injectPointerMotionAbsolute(2, frame.x + 90, frame.y + 85);
            QVERIFY(f.comp.viewFrameGeometry(views[1]) != frame);
        }
        f.comp.endInteractiveGrab(/*cancelled=*/drags);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.layoutTransactions().startedCount(), layouts);
        QVERIFY(f.comp.isViewTiled(views[1]));
        QCOMPARE(f.comp.views().hot(views[1])->geometry, before);
    }

    /// Each part of a split screen is a screen for the engines. A window that opens in a part gets a tile there, and a
    /// resize changes the tiles of that part only.
    void testTilesInAPartOfAScreen()
    {
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-parttiles"), 0.75));
        const ViewId free = f.openAt(0, RectI{950, 100, 200, 200});
        QVERIFY(free.isValid());
        QVERIFY(f.tilePart(f.left));
        // A new window opens near the top left corner of the screen, which is in the left part.
        std::array<ViewId, 2> tiles;
        for (std::size_t i = 0; i < tiles.size(); ++i) {
            QVERIFY(f.open(i + 1, "app.parttiles", 200, 200));
            tiles[i] = f.comp.stackingOrder().back();
            QVERIFY(f.settle());
            QCOMPARE(f.heldPart(tiles[i]), f.left);
            QVERIFY(f.comp.viewFrameGeometry(tiles[i]).right() <= 900);
        }
        QCOMPARE(f.heldPart(free), QString());

        const auto [other, resized] = tiles;
        const RectI freeFrame = f.comp.viewFrameGeometry(free);
        const RectI tile = f.comp.viewFrameGeometry(resized);
        const RectI otherTile = f.comp.viewFrameGeometry(other);
        const bool atRight = otherTile.x > tile.x;
        const double edge = atRight ? tile.x + tile.width : tile.x;
        f.comp.injectPointerMotionAbsolute(100, edge, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(
            resized, atRight ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : XDG_TOPLEVEL_RESIZE_EDGE_LEFT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, atRight ? edge - 40.0 : edge + 40.0, 300.0);
        QVERIFY(f.settle());
        f.comp.injectPointerButton(120, BTN_LEFT, false);
        QVERIFY(f.settle());
        QVERIFY(f.comp.viewFrameGeometry(resized).width < tile.width);
        QVERIFY(f.comp.viewFrameGeometry(other).width > otherTile.width);
        QCOMPARE(f.comp.viewFrameGeometry(free), freeFrame);
    }

    /// The user drags a tile from one part to the other. It leaves the first part, and the other tile there takes the
    /// room.
    void testTileThatTheUserDropsInTheOtherPart_data()
    {
        QTest::addColumn<bool>("tilesRight");
        QTest::addColumn<bool>("snaps");
        QTest::newRow("a part that tiles") << true << true;
        QTest::newRow("a part that snaps") << false << true;
        QTest::newRow("a part with no layout") << false << false;
    }
    void testTileThatTheUserDropsInTheOtherPart()
    {
        QFETCH(bool, tilesRight);
        QFETCH(bool, snaps);
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-partdrop"), 0.5));
        if (!snaps) {
            // Without snapping, the engines tile each screen that has no other choice.
            f.placement->runtime()->settings()->setSnappingEnabled(false);
            auto* const layouts = f.placement->runtime()->layoutService();
            layouts->setAssignmentEntry(f.right, 1, QString(), 0, QString(), QString());
            layouts->applyAssignmentChanges();
        }
        QVERIFY(f.settle());
        const ViewId stays = f.openAt(0, RectI{100, 100, 200, 200});
        const ViewId moves = f.openAt(1, RectI{200, 300, 200, 200});
        QVERIFY(stays.isValid() && moves.isValid());
        QVERIFY(f.tilePart(f.left));
        if (tilesRight) {
            QVERIFY(f.tilePart(f.right));
        }
        QCOMPARE(f.heldPart(stays), f.left);
        QCOMPARE(f.heldPart(moves), f.left);
        const RectI before = f.comp.viewFrameGeometry(stays);
        const RectI frame = f.comp.viewFrameGeometry(moves);
        const double x = frame.x + 40.0;
        const double y = frame.y + 5.0;
        f.comp.injectPointerMotionAbsolute(1, x, y);
        QVERIFY(f.comp.beginInteractiveMove(moves));
        f.comp.injectPointerMotionAbsolute(2, x + 300.0, y + 60.0);
        QVERIFY(f.settle());
        f.comp.injectPointerMotionAbsolute(3, x + 560.0, y + 60.0);
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QVERIFY(f.settle());
        QCOMPARE(f.heldPart(moves), tilesRight ? f.right : QString());
        QVERIFY(f.comp.viewFrameGeometry(moves).x >= 500);
        QCOMPARE(f.heldPart(stays), f.left);
        const RectI after = f.comp.viewFrameGeometry(stays);
        QVERIFY(after.width * after.height > before.width * before.height);
        // The part does not take the window back when it gets the focus.
        f.comp.focusView(stays);
        f.comp.focusView(moves);
        QVERIFY(f.settle());
        QCOMPARE(f.heldPart(moves), tilesRight ? f.right : QString());
        QCOMPARE(f.comp.viewFrameGeometry(stays), after);
    }

    /// The user inserts a tile in the layout of another output, and most of its frame is still on the first one. The
    /// tile stays where the user put it, also before its client has the new size.
    void testTileThatTheUserInsertsOnAnotherOutput_data()
    {
        QTest::addColumn<bool>("isSplit");
        QTest::newRow("from a part of a screen") << true;
        QTest::newRow("from a whole screen") << false;
    }
    void testTileThatTheUserInsertsOnAnotherOutput()
    {
        QFETCH(bool, isSplit);
        SplitFixture f;
        const QString name = QStringLiteral("phosphor-test-p6-partinsert");
        QVERIFY(isSplit ? f.init(name, 0.5) : f.ModeFixture::init(name));
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        // Each drag inserts the window in the layout under the pointer.
        f.placement->runtime()->settings()->setAutotileDragInsertTriggers({QVariantMap{
            {QStringLiteral("modifier"), static_cast<int>(PhosphorEngineRuntime::DragModifier::AlwaysActive)},
            {QStringLiteral("mouseButton"), 0}}});
        const QString first = isSplit ? f.right : QStringLiteral("OUT-1");
        const QString second = QStringLiteral("OUT-2");
        const ViewId there = f.openAt(0, RectI{1600, 200, 200, 200});
        const ViewId moves = f.openAt(1, RectI{800, 200, 200, 200});
        QVERIFY(there.isValid() && moves.isValid());
        QVERIFY(f.tilePart(first));
        QVERIFY(f.tilePart(second));
        QCOMPARE(f.heldPart(there), second);
        QCOMPARE(f.heldPart(moves), first);
        const RectI frame = f.comp.viewFrameGeometry(moves);
        // The drag reports a motion only some time after the last one, so the test gives the time of each.
        std::uint64_t nowNs = f.comp.currentMonotonicNs();
        f.comp.setClockOverrideNs(nowNs);
        f.comp.injectPointerMotionAbsolute(1, frame.right() - 20.0, frame.y + 5.0);
        QVERIFY(f.comp.beginInteractiveMove(moves));
        f.comp.setClockOverrideNs(nowNs += 1'000'000'000ULL);
        f.comp.injectPointerMotionAbsolute(2, 1230.0, frame.y + 60.0);
        QVERIFY(f.settle());
        f.comp.setClockOverrideNs(nowNs += 1'000'000'000ULL);
        f.comp.injectPointerMotionAbsolute(3, 1260.0, frame.y + 80.0);
        QVERIFY(f.comp.viewFrameGeometry(moves).x + frame.width / 2 < 1200);
        f.comp.endInteractiveGrab(/*cancelled=*/false);
        QVERIFY(f.settle());
        QCOMPARE(f.heldPart(moves), second);
        QCOMPARE(f.comp.views().hot(moves)->output, out2);
        QVERIFY(f.comp.isViewTiled(moves));
    }

    /// The center of the window is below the output. It is still in one part, and that part takes it.
    void testWindowBelowTheOutputIsInAPart()
    {
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-partbelow"), 0.5));
        const ViewId view = f.openAt(0, RectI{100, 720, 200, 200});
        QVERIFY(view.isValid());
        const RectI frame = f.comp.viewFrameGeometry(view);
        QVERIFY(frame.y + frame.height / 2 > 800);
        QVERIFY(f.tilePart(f.left));
        QCOMPARE(f.heldPart(view), f.left);
    }

    /// The center of the window is at the border of two parts. The window moves there from another output, and one
    /// part gets it and keeps it.
    void testWindowThatMovesToTheBorderOfTwoParts()
    {
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-partborder"), 0.5));
        const OutputId out1 = f.comp.outputForFrame(RectI{0, 0, 100, 100});
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        const ViewId view = f.openAt(0, RectI{1600, 200, 200, 200});
        QVERIFY(view.isValid());
        QCOMPARE(f.comp.views().hot(view)->output, out2);
        QVERIFY(f.tilePart(f.left));
        QVERIFY(f.tilePart(f.right));
        QCOMPARE(f.heldPart(view), QString());
        QVERIFY(f.comp.moveViewToOutput(view, out1));
        QVERIFY(f.settle());
        QVERIFY(!f.heldPart(view).isEmpty());
        QCOMPARE(f.comp.viewFrameGeometry(view).x < 600, f.heldPart(view) == f.left);
        QVERIFY(f.comp.moveViewToOutput(view, out2));
        QVERIFY(f.settle());
        QCOMPARE(f.heldPart(view), QString());
    }

    /// A part begins to tile. It takes the windows whose own place is in it, also when the area of a state or the old
    /// place of a hidden tab is in another part.
    void testPartThatBeginsToTileTakesItsWindows_data()
    {
        QTest::addColumn<bool>("group");
        QTest::addColumn<bool>("tilesLeft");
        QTest::newRow("a maximized window, its part") << false << false;
        QTest::newRow("a maximized window, the other part") << false << true;
        QTest::newRow("a group that moved, its part") << true << false;
        QTest::newRow("a group that moved, the other part") << true << true;
    }
    void testPartThatBeginsToTileTakesItsWindows()
    {
        QFETCH(bool, group);
        QFETCH(bool, tilesLeft);
        SplitFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-parttakes"), 0.5));
        // The center of the maximized area is in the left part, and the own place of that window is in the right part.
        const ViewId first = f.openAt(0, RectI{group ? 100 : 800, 100, 200, 200});
        QVERIFY(first.isValid());
        const QString own = f.right;
        if (group) {
            const TabGroupId tabs = f.comp.createTabGroup(first);
            const ViewId shown = f.openAt(1, RectI{100, 100, 200, 200});
            QVERIFY(shown.isValid());
            QVERIFY(f.comp.addViewToTabGroup(tabs, shown));
            QVERIFY(f.comp.activateTabInGroup(tabs, shown));
            QVERIFY(f.settle());
            QVERIFY(f.comp.setViewGeometry(shown, RectI{800, 100, 200, 200}));
            QVERIFY(f.settle());
        } else {
            QVERIFY(f.comp.setViewMaximized(first, true));
            QVERIFY(f.settle());
        }
        const QString tiled = tilesLeft ? f.left : f.right;
        QVERIFY(f.tilePart(tiled));
        QCOMPARE(f.heldPart(first), tiled == own ? own : QString());
    }

    /// The assignment of a workspace says tiling, but nothing tiles there. Its windows float.
    void testWorkspaceWithoutAnAlgorithmHasNoTiles_data()
    {
        QTest::addColumn<QString>("algorithm");
        QTest::addColumn<bool>("hidden");
        QTest::newRow("none") << QStringLiteral("none") << false;
        QTest::newRow("none, hidden") << QStringLiteral("none") << true;
        QTest::newRow("the default is none") << QString() << false;
        QTest::newRow("the default is none, hidden") << QString() << true;
    }
    void testWorkspaceWithoutAnAlgorithmHasNoTiles()
    {
        QFETCH(QString, algorithm);
        QFETCH(bool, hidden);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-optout")));
        if (algorithm.isEmpty()) {
            f.placement->runtime()->settings()->setDefaultAutotileAlgorithm(QStringLiteral("none"));
        }
        f.placement->runtime()->layoutService()->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 1, QString(),
                                                                    algorithm);
        f.placement->runtime()->layoutService()->applyAssignmentChanges();
        QVERIFY(f.settle());
        QVERIFY(f.open(0, "app.optout", 300, 200));
        const ViewId vid = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(vid, true);
        QVERIFY(f.settle());
        if (hidden) {
            QVERIFY(f.comp.activateWorkspace(f.comp.createWorkspace("second")));
            QVERIFY(f.settle());
        }
        QVERIFY(!f.comp.isViewTiled(vid));
        QVERIFY(!f.placement->isViewManagedByPlacement(vid));
    }

    /// A window is in a zone, and the user chooses tiling without an algorithm. The engine keeps the zone for later and
    /// lets the window go.
    void testSnappedWindowIsFreeWithoutAnAlgorithm_data()
    {
        QTest::addColumn<bool>("hidden");
        QTest::newRow("in view") << false;
        QTest::newRow("hidden") << true;
    }
    void testSnappedWindowIsFreeWithoutAnAlgorithm()
    {
        QFETCH(bool, hidden);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-snapnone")));
        const ViewId vid = f.openSnapped(RectI{8, 8, 388, 784});
        QVERIFY(vid.isValid());
        const WorkspaceId first = f.comp.activeWorkspace();
        if (hidden) {
            QVERIFY(f.comp.activateWorkspace(f.comp.createWorkspace("second")));
            QVERIFY(f.settle());
            QVERIFY(f.comp.isViewTiled(vid));
        }
        auto* const layouts = f.placement->runtime()->layoutService();
        layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 1, QString(), QStringLiteral("none"));
        layouts->applyAssignmentChanges();
        QVERIFY(f.settle());
        QVERIFY(
            !f.placement->runtime()->windowTracker()->getZoneForWindow(f.placement->canonicalIdForView(vid)).isEmpty());
        QCOMPARE(f.placement->runningLayoutMode(first), WorkspaceLayoutMode::Default);
        QVERIFY(!f.comp.isViewTiled(vid));
    }

    /// A hidden workspace tiles with the default algorithm, and the user takes the default away.
    void testHiddenWindowFollowsTheDefaultAlgorithm_data()
    {
        QTest::addColumn<bool>("suppressed");
        QTest::newRow("the default is none") << false;
        QTest::newRow("no workspace gets the default") << true;
    }
    void testHiddenWindowFollowsTheDefaultAlgorithm()
    {
        QFETCH(bool, suppressed);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hiddendefault")));
        auto* const settings = f.placement->runtime()->settings();
        settings->setDefaultAutotileAlgorithm(QStringLiteral("p6-test-split"));
        settings->setSuppressDefaultLayoutAssignment(false);
        QVERIFY(f.open(0, "app.hiddendefault", 800, 600));
        const ViewId vid = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(vid, true);
        const WorkspaceId second = f.comp.createWorkspace("second");
        auto* const layouts = f.placement->runtime()->layoutService();
        layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 2, QString(), 1, QString(), QString());
        layouts->applyAssignmentChanges();
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToWorkspace(vid, second));
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(vid));
        const auto setDefault = [&](bool on) {
            suppressed
                ? settings->setSuppressDefaultLayoutAssignment(!on)
                : settings->setDefaultAutotileAlgorithm(on ? QStringLiteral("p6-test-split") : QStringLiteral("none"));
        };
        setDefault(false);
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));
        setDefault(true);
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(vid));
    }

    /// A rule tiles a hidden workspace, and the user turns its mode off or on. The screens in view do not change.
    void testHiddenWindowFollowsTheTilingSwitch_data()
    {
        QTest::addColumn<int>("mode");
        QTest::addColumn<bool>("on");
        QTest::newRow("tiling goes off") << 1 << false;
        QTest::newRow("tiling goes on") << 1 << true;
        QTest::newRow("scrolling goes off") << 2 << false;
        QTest::newRow("scrolling goes on") << 2 << true;
    }
    void testHiddenWindowFollowsTheTilingSwitch()
    {
        QFETCH(int, mode);
        QFETCH(bool, on);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hiddenoff")));
        QVERIFY(f.open(0, "app.hiddenoff", 800, 600));
        const ViewId vid = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(vid, true);
        QVERIFY(f.settle());
        const RectI frame = f.comp.viewFrameGeometry(vid);
        const auto setMode = [&](bool enabled) {
            auto* const settings = f.placement->runtime()->settings();
            mode == 1 ? settings->setAutotileEnabled(enabled) : settings->setScrollingEnabled(enabled);
        };
        if (on) {
            setMode(false);
            QVERIFY(f.settle());
        }
        const WorkspaceId second = f.comp.createWorkspace("second");
        f.placement->runtime()->layoutService()->setAssignmentEntry(
            QStringLiteral("OUT-1"), 2, QString(), mode, QString(),
            mode == 1 ? QStringLiteral("p6-test-split") : QString());
        f.placement->runtime()->layoutService()->applyAssignmentChanges();
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToWorkspace(vid, second));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.workspaces().hot(second)->layoutMode, WorkspaceLayoutMode::Default);
        QCOMPARE(f.comp.isViewTiled(vid), !on);
        setMode(on);
        QVERIFY(f.settle());
        QCOMPARE(f.comp.isViewTiled(vid), on);
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
    }

    /// Each part of a split screen has its own mode. The mode of the whole screen does not count.
    void testWindowFollowsItsPartOfASplitScreen()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-split")));
        const QString left = PhosphorIdentity::VirtualScreenId::make(QStringLiteral("OUT-1"), 0);
        const QString right = PhosphorIdentity::VirtualScreenId::make(QStringLiteral("OUT-1"), 1);
        auto* const layouts = f.placement->runtime()->layoutService();
        layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 1, QString(),
                                    QStringLiteral("p6-test-split"));
        layouts->applyAssignmentChanges();
        PhosphorScreens::VirtualScreenConfig config{QStringLiteral("OUT-1"), {}};
        config.screens.append({left, QStringLiteral("OUT-1"), QStringLiteral("Left"), QRectF(0, 0, 0.5, 1), 0});
        config.screens.append({right, QStringLiteral("OUT-1"), QStringLiteral("Right"), QRectF(0.5, 0, 0.5, 1), 1});
        QVERIFY(f.placement->runtime()->screenManager()->setVirtualScreenConfig(QStringLiteral("OUT-1"), config));
        const QString zone = f.assignColumns(left);
        QVERIFY(!zone.isEmpty());
        QVERIFY(!f.assignColumns(right).isEmpty());
        QVERIFY(f.settle());

        std::array<ViewId, 2> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.split", 200, 200));
            views[i] = f.comp.stackingOrder().back();
            f.comp.setViewServerDecorations(views[i], true);
            QVERIFY(f.comp.setViewGeometry(views[i], RectI{i == 0 ? 100 : 700, 100, 200, 200}));
            QVERIFY(f.settle());
        }
        const auto [snapped, free] = views;
        QVERIFY(!f.comp.isViewTiled(snapped));
        QVERIFY(!f.comp.isViewTiled(free));
        f.placement->runtime()->windowTracker()->snapEngine()->commitSnap(f.placement->canonicalIdForView(snapped),
                                                                          zone, left);
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(snapped));

        // The right part begins to tile. A window without a zone in the left part stays free.
        QVERIFY(f.open(2, "app.split", 200, 200));
        const ViewId other = f.comp.stackingOrder().back();
        QVERIFY(f.comp.setViewGeometry(other, RectI{100, 400, 200, 200}));
        QVERIFY(f.settle());
        layouts->setAssignmentEntry(right, 1, QString(), 1, QString(), QStringLiteral("p6-test-split"));
        layouts->applyAssignmentChanges();
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(snapped));
        QVERIFY(!f.comp.isViewTiled(other));
        QVERIFY(f.comp.isViewTiled(free));
    }

    /// A hidden tab goes to another output alone. The group stays in its zone, also when the first tab is the hidden
    /// one.
    void testHiddenTabThatMovesKeepsTheZone_data()
    {
        QTest::addColumn<int>("shownTab");
        QTest::addColumn<bool>("perOutput");
        QTest::newRow("the first tab shows") << 0 << false;
        QTest::newRow("the first tab moves") << 1 << false;
        QTest::newRow("the first tab shows, workspaces for each output") << 0 << true;
        QTest::newRow("the first tab moves, workspaces for each output") << 1 << true;
    }
    void testHiddenTabThatMovesKeepsTheZone()
    {
        QFETCH(int, shownTab);
        QFETCH(bool, perOutput);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hiddenmove")));
        if (perOutput) {
            f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        }
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        // The controller collects the crossings for a short time after a new output.
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        const RectI frame{8, 8, 388, 784};
        std::array<ViewId, 2> tabs;
        tabs[0] = f.openSnapped(frame);
        QVERIFY(tabs[0].isValid());
        const TabGroupId group = f.comp.createTabGroup(tabs[0]);
        QVERIFY(f.open(1, "app.hiddenmove", 300, 200));
        tabs[1] = f.comp.stackingOrder().back();
        f.comp.setViewServerDecorations(tabs[1], true);
        QVERIFY(f.comp.addViewToTabGroup(group, tabs[1]));
        QVERIFY(f.settle());
        const ViewId shown = tabs[shownTab];
        QVERIFY(f.comp.activateTabInGroup(group, shown));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(shown), frame);

        QVERIFY(f.comp.moveViewToOutput(tabs[1 - shownTab], out2));
        QVERIFY(f.settle());
        QVERIFY(!f.placement->runtime()
                     ->windowTracker()
                     ->getZoneForWindow(f.placement->canonicalIdForView(tabs[0]))
                     .isEmpty());
        QVERIFY(f.comp.isViewTiled(shown));
        QCOMPARE(f.comp.viewFrameGeometry(shown), frame);
    }

    /// A hidden first tab goes to another tiled output alone and shows again. The group keeps its tile, also when the
    /// mode of its output changes in between.
    void testHiddenFirstTabThatMovesKeepsTheTile_data()
    {
        QTest::addColumn<bool>("modeChanges");
        QTest::newRow("the mode stays") << false;
        QTest::newRow("the output begins to scroll") << true;
    }
    void testHiddenFirstTabThatMovesKeepsTheTile()
    {
        QFETCH(bool, modeChanges);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hiddentile")));
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        auto* const layouts = f.placement->runtime()->layoutService();
        for (const QString& screen : {QStringLiteral("OUT-1"), QStringLiteral("OUT-2")}) {
            layouts->setAssignmentEntry(screen, 1, QString(), 1, QString(), QStringLiteral("p6-test-split"));
        }
        layouts->applyAssignmentChanges();
        QVERIFY(f.settle());
        std::array<ViewId, 3> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.hiddentile", 300, 200));
            views[i] = f.comp.stackingOrder().back();
        }
        const auto [first, shown, other] = views;
        const TabGroupId group = f.comp.createTabGroup(first);
        QVERIFY(f.comp.addViewToTabGroup(group, shown));
        QVERIFY(f.comp.activateTabInGroup(group, shown));
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(shown));
        QVERIFY(f.comp.views().hot(shown)->output != out2);
        const RectI place = f.comp.viewFrameGeometry(shown);

        QVERIFY(f.comp.moveViewToOutput(first, out2));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(shown), place);
        if (modeChanges) {
            layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 2, QString(), QString());
            layouts->applyAssignmentChanges();
            QVERIFY(f.settle());
            QVERIFY(f.placement->runtime()->scrollEngine()->isWindowTracked(f.placement->canonicalIdForView(first)));
            QVERIFY(f.comp.views().hot(shown)->output != out2);
            return;
        }
        f.windows[2].configureLog.clear();
        QVERIFY(f.comp.activateTabInGroup(group, first));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(first), place);
        for (const auto& configure : f.windows[2].configureLog) {
            QCOMPARE(configure.width, f.comp.views().hot(other)->geometry.width);
            QCOMPARE(configure.height, f.comp.views().hot(other)->geometry.height);
        }
    }

    /// A group leaves its zone while the outputs change, and another tab that is there already shows before the report.
    void testLateReportOfAHiddenTabMovesItsGroup()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-latereport")));
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        std::array<ViewId, 3> tabs;
        tabs[0] = f.openSnapped(RectI{8, 8, 388, 784});
        QVERIFY(tabs[0].isValid());
        const TabGroupId group = f.comp.createTabGroup(tabs[0]);
        for (std::size_t i = 1; i < tabs.size(); ++i) {
            QVERIFY(f.open(i, "app.latereport", 300, 200));
            tabs[i] = f.comp.stackingOrder().back();
            QVERIFY(f.comp.addViewToTabGroup(group, tabs[i]));
        }
        QVERIFY(f.comp.activateTabInGroup(group, tabs[1]));
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToOutput(tabs[2], out2));
        QVERIFY(f.settle());
        const auto zone = [&] {
            return f.placement->runtime()->windowTracker()->getZoneForWindow(f.placement->canonicalIdForView(tabs[0]));
        };
        QVERIFY(!zone().isEmpty());
        QVERIFY(f.comp.addOutput(OutputSpec{"OUT-3", 800, 600, 60000, 2200, 0, 1.0}).isValid());
        QVERIFY(f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QVERIFY(f.comp.moveViewToOutput(tabs[1], out2));
        QVERIFY(f.comp.activateTabInGroup(group, tabs[2]));
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QVERIFY(f.settle());
        QTRY_COMPARE(zone(), QString());
    }

    /// A hidden tab is on another output when it becomes the first tab. The group keeps its tile.
    void testHiddenTabThatBecomesTheFirstKeepsTheTile()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-newfirst")));
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        auto* const layouts = f.placement->runtime()->layoutService();
        layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), 1, QString(),
                                    QStringLiteral("p6-test-split"));
        layouts->applyAssignmentChanges();
        QVERIFY(f.settle());
        std::array<ViewId, 4> views;
        for (std::size_t i = 0; i < views.size(); ++i) {
            QVERIFY(f.open(i, "app.newfirst", 300, 200));
            views[i] = f.comp.stackingOrder().back();
        }
        const auto [first, hidden, shown, other] = views;
        const TabGroupId group = f.comp.createTabGroup(first);
        QVERIFY(f.comp.addViewToTabGroup(group, hidden));
        QVERIFY(f.comp.addViewToTabGroup(group, shown));
        QVERIFY(f.comp.activateTabInGroup(group, shown));
        QVERIFY(f.settle());
        const RectI place = f.comp.viewFrameGeometry(shown);
        const RectI otherPlace = f.comp.viewFrameGeometry(other);
        QVERIFY(place != otherPlace);
        QVERIFY(f.comp.moveViewToOutput(hidden, out2));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(shown), place);

        f.windows[0].destroy();
        QVERIFY(f.settle());
        QCOMPARE(f.comp.tabGroups().cold(group)->views.front(), hidden);
        QCOMPARE(f.comp.viewFrameGeometry(shown), place);
        QCOMPARE(f.comp.viewFrameGeometry(other), otherPlace);
    }

    /// A tiled group goes away while its output snaps, and comes back when the output tiles again. It gets a tile.
    void testGroupThatComesBackGetsATile()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-comesback")));
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        auto* const layouts = f.placement->runtime()->layoutService();
        const auto setMode = [&](int mode) {
            layouts->setAssignmentEntry(QStringLiteral("OUT-1"), 1, QString(), mode, QString(),
                                        mode == 1 ? QStringLiteral("p6-test-split") : QString());
            layouts->applyAssignmentChanges();
        };
        setMode(1);
        QVERIFY(f.settle());
        std::array<ViewId, 2> tabs;
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            QVERIFY(f.open(i, "app.comesback", 300, 200));
            tabs[i] = f.comp.stackingOrder().back();
        }
        const TabGroupId group = f.comp.createTabGroup(tabs[0]);
        QVERIFY(f.comp.addViewToTabGroup(group, tabs[1]));
        QVERIFY(f.comp.activateTabInGroup(group, tabs[0]));
        QVERIFY(f.settle());
        const OutputId out1 = f.comp.views().hot(tabs[0])->output;
        QVERIFY(out1 != out2);
        const auto screenInEngine = [&f, holder = f.placement->canonicalIdForView(tabs[0])] {
            const auto key = f.placement->runtime()->autotileEngine()->heldKeyForWindow(holder);
            return key ? key->screenId : QString();
        };
        QCOMPARE(screenInEngine(), QStringLiteral("OUT-1"));

        setMode(0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToOutput(tabs[0], out2));
        QVERIFY(f.settle());
        setMode(1);
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToOutput(tabs[0], out1));
        QVERIFY(f.settle());
        QCOMPARE(screenInEngine(), QStringLiteral("OUT-1"));
        QCOMPARE(f.comp.viewFrameGeometry(tabs[0]), (RectI{0, 0, 1200, 800}));
    }

    /// The engine has the state of the tab that shows for the first tab. The first tab has its own again when it leaves
    /// the group.
    void testFirstTabThatLeavesHasItsOwnStateInTheEngine()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-ownstate")));
        std::array<ViewId, 2> tabs;
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            QVERIFY(f.open(i, "app.ownstate", 300, 200));
            tabs[i] = f.comp.stackingOrder().back();
        }
        QVERIFY(f.comp.setViewSticky(tabs[1], true));
        const TabGroupId group = f.comp.createTabGroup(tabs[0]);
        QVERIFY(f.comp.addViewToTabGroup(group, tabs[1]));
        QVERIFY(f.comp.activateTabInGroup(group, tabs[1]));
        // The group can give its state to the tabs. This tab has its own here.
        if (f.comp.views().hot(tabs[0])->sticky) {
            QVERIFY(f.comp.setViewSticky(tabs[0], false));
        }
        QVERIFY(f.settle());
        const auto stickyInEngine = [&](ViewId id) {
            const auto meta = f.placement->runtime()->windowRegistry()->metadata(
                QString::fromStdString(f.comp.views().cold(id)->stableId));
            return meta && meta->isSticky.value_or(false);
        };
        QVERIFY(f.comp.views().hot(tabs[1])->sticky);
        QVERIFY(!f.comp.views().hot(tabs[0])->sticky);
        QVERIFY(stickyInEngine(tabs[0]));
        QVERIFY(f.comp.removeViewFromTabGroup(tabs[0]));
        QVERIFY(f.settle());
        QVERIFY(!f.comp.views().hot(tabs[0])->sticky);
        QVERIFY(!stickyInEngine(tabs[0]));
        QVERIFY(stickyInEngine(tabs[1]));
    }

    /// Snapping goes off while a tiled workspace shows. The hidden window has no zone frame then, and it keeps its
    /// outer size.
    void testHiddenWindowFollowsTheSnappingSwitch()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-hiddensnapoff")));
        const RectI frame{8, 8, 388, 784};
        const ViewId vid = f.openSnapped(frame);
        QVERIFY(vid.isValid());
        const WorkspaceId first = f.comp.activeWorkspace();
        const WorkspaceId second = f.comp.createWorkspace("second");
        QVERIFY(f.comp.setWorkspaceLayoutMode(second, WorkspaceLayoutMode::Autotile));
        QVERIFY(f.comp.activateWorkspace(second));
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(vid));
        f.placement->runtime()->settings()->setSnappingEnabled(false);
        QVERIFY(f.settle());
        QVERIFY(!f.comp.isViewTiled(vid));
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
        QVERIFY(f.comp.activateWorkspace(first));
        QVERIFY(f.settle());
        QCOMPARE(f.comp.viewFrameGeometry(vid), frame);
    }

    /// A window goes to another output before it answers the layout of its first one. The layout does not take it back.
    void testMoveToAnOutputEndsTheOpenLayout_data()
    {
        QTest::addColumn<bool>("withWorkspace");
        QTest::addColumn<bool>("maximized");
        QTest::newRow("to an output") << false << false;
        QTest::newRow("to a workspace of an output") << true << false;
        QTest::newRow("to an output, maximized") << false << true;
    }
    void testMoveToAnOutputEndsTheOpenLayout()
    {
        QFETCH(bool, withWorkspace);
        QFETCH(bool, maximized);
        StateFixture f;
        QVERIFY(f.init());
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        TestToplevel window;
        QVERIFY(window.create(f.client, f.comp, "app.moveopen", "Move", 400, 300));
        const ViewId view = f.onlyViewId();
        f.comp.setViewServerDecorations(view, false);
        QVERIFY(f.comp.setViewGeometry(view, RectI{100, 100, 400, 300}));
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(view, true));
        }
        f.client.pump(f.comp);
        const OutputId other = f.comp.outputForFrame(RectI{1400, 100, 400, 300});
        QVERIFY(other.isValid() && other != f.firstOutput);
        const RectI place{600, 100, 500, 400};
        const LayoutTransactionTarget target{.view = view, .targetGeometry = place, .placeFrame = place};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1)) != 0);
        QVERIFY(f.comp.layoutTransactions().entryFor(view) != nullptr);
        QVERIFY(withWorkspace ? f.comp.moveViewToWorkspace(view, f.comp.activeWorkspaceForOutput(other))
                              : f.comp.moveViewToOutput(view, other));
        QVERIFY(f.comp.layoutTransactions().entryFor(view) == nullptr);
        f.client.pump(f.comp);
        const RectI now = f.comp.views().hot(view)->geometry;
        QCOMPARE(window.lastConfigureWidth, now.width);
        QCOMPARE(window.lastConfigureHeight, now.height);
        QVERIFY(window.commitSize(f.client, f.comp, now.width, now.height, window.lastConfigureSerial));
        QCOMPARE(f.comp.views().hot(view)->output, other);
        QCOMPARE(f.comp.views().hot(view)->geometry, now);
        if (maximized) {
            QCOMPARE(now, f.comp.outputs().hot(other)->workArea());
        }
    }

    /// Each output has its own workspaces. A window goes to another output, and the engine does not know it yet. Its
    /// tile has the mode of the workspace that the engine names, not the mode of the new workspace on the old output.
    void testWindowOnItsWayToAnotherOutputHasTheModeOfItsTile()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-onitsway")));
        f.comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        const OutputId out2 = f.comp.addOutput(OutputSpec{"OUT-2", 1000, 700, 60000, 1200, 0, 1.0});
        QVERIFY(out2.isValid());
        QVERIFY(f.settle());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QVERIFY(f.open(0, "app.onitsway", 300, 200));
        const ViewId view = f.comp.stackingOrder().back();
        const OutputId out1 = f.comp.views().hot(view)->output;
        QVERIFY(out1 != out2);
        const auto desktopOf = [&f](OutputId output) {
            return static_cast<int>(f.comp.workspacePosition(f.comp.activeWorkspaceForOutput(output)));
        };
        QVERIFY(desktopOf(out1) > 0 && desktopOf(out2) > 0);
        QVERIFY(desktopOf(out1) != desktopOf(out2));
        const QString screen = QStringLiteral("OUT-1");
        auto* const layouts = f.placement->runtime()->layoutService();
        layouts->setAssignmentEntry(screen, desktopOf(out1), QString(), 1, QString(), QStringLiteral("p6-test-split"));
        layouts->setAssignmentEntry(screen, desktopOf(out2), QString(), 0, QString(), QString());
        layouts->applyAssignmentChanges();
        QVERIFY(f.settle());
        QCOMPARE(f.placement->enginePlaceFor(view).screenId, screen);
        QVERIFY(f.placement->enginePlaceFor(view).isHeld);

        // The geometry changes before the engine hears of the new workspace, and the change of the screen waits until
        // the outputs are stable again.
        QVERIFY(f.comp.addOutput(OutputSpec{"OUT-3", 800, 600, 60000, 2200, 0, 1.0}).isValid());
        QVERIFY(f.placement->screenChangeHandler()->isScreenChangeInProgress());
        struct Seen
        {
            OutputId output;
            WorkspaceId workspace;
            std::optional<PhosphorEngine::PlacementStateKey> key;
            PlacementController::EnginePlace place;
        };
        std::optional<Seen> seen;
        QObject::connect(f.placement.get(), &PlacementController::viewGeometryChanged, f.placement.get(),
                         [&](ViewId id) {
                             if (id == view && !seen) {
                                 const ViewHot* const vh = f.comp.views().hot(view);
                                 seen = Seen{vh->output, vh->workspace,
                                             f.placement->runtime()->autotileEngine()->heldKeyForWindow(
                                                 f.placement->canonicalIdForView(view)),
                                             f.placement->enginePlaceFor(view)};
                             }
                         });
        QVERIFY(f.comp.moveViewToOutput(view, out2));
        QVERIFY(seen.has_value());
        QCOMPARE(seen->output, out2);
        QCOMPARE(seen->workspace, f.comp.activeWorkspaceForOutput(out2));
        QVERIFY(seen->key.has_value());
        QCOMPARE(seen->key->screenId, screen);
        QCOMPARE(seen->place.screenId, screen);
        QCOMPARE(seen->place.mode, WorkspaceLayoutMode::Autotile);
        QVERIFY(seen->place.isHeld);
    }

    /// A workspace goes away. The next one takes its number, and the assignment of the user moves with it.
    void testHiddenWindowKeepsItsModeWhenAWorkspaceGoes_data()
    {
        QTest::addColumn<bool>("forTheSession");
        QTest::newRow("a saved choice") << false;
        QTest::newRow("a choice for the session") << true;
    }
    void testHiddenWindowKeepsItsModeWhenAWorkspaceGoes()
    {
        QFETCH(bool, forTheSession);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-rowmode")));
        QVERIFY(f.open(0, "app.rowmode", 300, 200));
        const ViewId view = f.comp.stackingOrder().back();
        const WorkspaceId second = f.comp.createWorkspace("second");
        const WorkspaceId third = f.comp.createWorkspace("third");
        QVERIFY(f.settle());
        f.chooseTiling(3, forTheSession);
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToWorkspace(view, third));
        QVERIFY(f.settle());
        QCOMPARE(f.placement->enginePlaceFor(view).mode, WorkspaceLayoutMode::Autotile);

        // The row has its new numbers now, and the choices move with it only after this signal. An answer from this
        // moment must not stay.
        std::optional<WorkspaceLayoutMode> between;
        QObject::connect(f.placement->runtime()->virtualDesktopManager(),
                         &PhosphorWorkspaces::VirtualDesktopManager::desktopsChanged, f.placement.get(), [&] {
                             if (!between) {
                                 between = f.placement->enginePlaceFor(view).mode;
                             }
                         });
        QVERIFY(f.comp.removeWorkspace(second));
        QVERIFY(between.has_value());
        QCOMPARE(*between, WorkspaceLayoutMode::Snap);
        QCOMPARE(f.comp.workspacePosition(third), 2u);
        QCOMPARE(f.placement->runningLayoutMode(third, QStringLiteral("OUT-1")), WorkspaceLayoutMode::Autotile);
        QCOMPARE(f.placement->enginePlaceFor(view).mode, WorkspaceLayoutMode::Autotile);
        QVERIFY(f.settle());
        QCOMPARE(f.placement->enginePlaceFor(view).mode, WorkspaceLayoutMode::Autotile);
    }

    /// The user chooses tiling for a hidden workspace, for this session only. That changes no rule.
    void testHiddenWindowFollowsAChoiceForTheSession()
    {
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-sessionmode")));
        QVERIFY(f.open(0, "app.sessionmode", 300, 200));
        const ViewId view = f.comp.stackingOrder().back();
        const WorkspaceId second = f.comp.createWorkspace("second");
        QVERIFY(f.settle());
        QVERIFY(f.comp.moveViewToWorkspace(view, second));
        QVERIFY(f.settle());
        QCOMPARE(f.placement->enginePlaceFor(view).mode, WorkspaceLayoutMode::Snap);
        const QString rules = f.placement->runtime()->ruleService()->getAllRules();
        f.chooseTiling(2, /*forTheSession=*/true);
        QCOMPARE(f.placement->runtime()->ruleService()->getAllRules(), rules);
        QCOMPARE(f.placement->runningLayoutMode(second, QStringLiteral("OUT-1")), WorkspaceLayoutMode::Autotile);
        QCOMPARE(f.placement->enginePlaceFor(view).mode, WorkspaceLayoutMode::Autotile);
    }

    /// The next layout of an output is for another window. The first window takes the place that it was told.
    void testNextLayoutKeepsThePlaceOfAnotherWindow_data()
    {
        QTest::addColumn<bool>("answered");
        QTest::addColumn<bool>("isFree");
        QTest::newRow("the client is late") << false << false;
        QTest::newRow("the client drew the size") << true << false;
        QTest::newRow("a free window, the client is late") << false << true;
        QTest::newRow("a free window, the client drew the size") << true << true;
    }
    void testNextLayoutKeepsThePlaceOfAnotherWindow()
    {
        QFETCH(bool, answered);
        QFETCH(bool, isFree);
        StateFixture f;
        QVERIFY(f.init());
        std::array<TestToplevel, 3> windows;
        std::array<ViewId, 3> views;
        for (std::size_t i = 0; i < windows.size(); ++i) {
            QVERIFY(windows[i].create(f.client, f.comp, "app.nextlayout", "Next", 400, 300));
            views[i] = f.comp.stackingOrder().back();
            f.comp.setViewServerDecorations(views[i], false);
        }
        f.client.pump(f.comp);
        const RectI place{20, 60, 500, 400};
        // The third window does not answer, so the first layout stays open.
        const std::array<LayoutTransactionTarget, 2> first{
            LayoutTransactionTarget{.view = views[0], .targetGeometry = place, .placeFrame = isFree ? RectI{} : place},
            LayoutTransactionTarget{.view = views[2], .targetGeometry = {20, 500, 300, 120}},
        };
        QVERIFY(f.comp.beginLayoutTransaction(first) != 0);
        f.client.pump(f.comp);
        const auto answer = [&] {
            return windows[0].commitSize(f.client, f.comp, place.width, place.height, windows[0].lastConfigureSerial);
        };
        if (answered) {
            QVERIFY(answer());
        }
        QVERIFY(f.comp.layoutTransactions().entryFor(views[0]) != nullptr);
        const LayoutTransactionTarget second{.view = views[1], .targetGeometry = {600, 60, 500, 400}};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&second, 1)) != 0);
        QCOMPARE(f.comp.views().hot(views[0])->geometry, place);
        if (!answered) {
            QVERIFY(f.comp.views().hot(views[0])->croppedLateClient);
            QVERIFY(answer());
        }
        QVERIFY(!f.comp.views().hot(views[0])->croppedLateClient);
        QCOMPARE(f.comp.views().hot(views[0])->geometry, place);
    }

    /// A layout for another window replaces a step of a resize. The end of the resize gives the place, not that step.
    void testNextLayoutDropsAStepOfAResize()
    {
        StateFixture f;
        QVERIFY(f.init());
        std::array<TestToplevel, 2> windows;
        std::array<ViewId, 2> views;
        for (std::size_t i = 0; i < windows.size(); ++i) {
            QVERIFY(windows[i].create(f.client, f.comp, "app.resizestep", "Step", 400, 300));
            views[i] = f.comp.stackingOrder().back();
            f.comp.setViewServerDecorations(views[i], false);
        }
        f.client.pump(f.comp);
        const RectI before = f.comp.views().hot(views[0])->geometry;
        const LayoutTransactionTarget step{.view = views[0], .targetGeometry = {20, 60, 500, 400}, .resizing = true};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&step, 1)) != 0);
        QVERIFY(f.comp.layoutTransactions().entryFor(views[0]) != nullptr);
        const LayoutTransactionTarget next{.view = views[1], .targetGeometry = {600, 60, 500, 400}};
        QVERIFY(f.comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&next, 1)) != 0);
        QVERIFY(f.comp.layoutTransactions().entryFor(views[0]) == nullptr);
        QCOMPARE(f.comp.views().hot(views[0])->geometry, before);
    }

    /// An X11 window gets the frame of a zone and leaves it. Its outer frame stays, its client gets each size once, and
    /// it keeps its minimum.
    void testX11WindowFitsTheFrameOfItsZone_data()
    {
        QTest::addColumn<int>("minimum");
        QTest::newRow("no limit") << 0;
        QTest::newRow("the size is the minimum") << 300;
    }
    void testX11WindowFitsTheFrameOfItsZone()
    {
        QFETCH(int, minimum);
        X11TabFixture f;
        ViewSizeHints hints;
        hints.minHeight = minimum;
        QVERIFY(f.open(300, hints));
        f.comp.setViewServerDecorations(f.a, true);
        QVERIFY(f.comp.setViewGeometry(f.a, RectI{200, 100, 400, 300}));
        const RectI frame = f.comp.viewFrameGeometry(f.a);
        const RectI content = f.comp.views().hot(f.a)->geometry;
        static std::vector<RectI> sent;
        sent.clear();
        XwaylandHooks hooks;
        hooks.onViewConfigure = [](void*, ViewId, const RectI& geometry, bool) {
            sent.push_back(geometry);
        };
        f.comp.setXwaylandHooks(hooks);
        const auto noHooks = qScopeGuard([&f] {
            f.comp.setXwaylandHooks(XwaylandHooks{});
        });
        f.comp.setViewZoneFrame(f.a, true);
        const RectI tiled = f.comp.views().hot(f.a)->geometry;
        QVERIFY(tiled.width < content.width);
        QVERIFY(tiled.height >= minimum);
        QVERIFY(!sent.empty());
        QCOMPARE(sent.back(), tiled);
        if (minimum == 0) {
            QCOMPARE(f.comp.viewFrameGeometry(f.a), frame);
        }
        f.comp.updateXwaylandViewGeometryFromClient(f.a, tiled);
        QCOMPARE(f.comp.views().hot(f.a)->geometry, tiled);
        f.comp.setViewZoneFrame(f.a, false);
        const RectI after = f.comp.views().hot(f.a)->geometry;
        QCOMPARE(sent.back(), after);
        if (minimum == 0) {
            QCOMPARE(after, content);
            QCOMPARE(f.comp.viewFrameGeometry(f.a), frame);
        }
        // The window does not grow with each zone.
        for (int round = 0; round < 3; ++round) {
            f.comp.setViewZoneFrame(f.a, true);
            QCOMPARE(f.comp.views().hot(f.a)->geometry, tiled);
            f.comp.setViewZoneFrame(f.a, false);
            QCOMPARE(f.comp.views().hot(f.a)->geometry, after);
        }
    }

    /// A resize holds the tile of a window back, and the window is over the part of the screen with zones. It gets the
    /// tile with the frame of a tile.
    void testHeldTileOfAWindowOverAZone_data()
    {
        QTest::addColumn<bool>("cancels");
        QTest::newRow("finish") << false;
        QTest::newRow("cancel") << true;
    }
    void testHeldTileOfAWindowOverAZone()
    {
        QFETCH(bool, cancels);
        ModeFixture f;
        QVERIFY(f.init(QStringLiteral("phosphor-test-p6-heldzone")));
        const QString left = PhosphorIdentity::VirtualScreenId::make(QStringLiteral("OUT-1"), 0);
        const QString right = PhosphorIdentity::VirtualScreenId::make(QStringLiteral("OUT-1"), 1);
        PhosphorScreens::VirtualScreenConfig config{QStringLiteral("OUT-1"), {}};
        config.screens.append({left, QStringLiteral("OUT-1"), QStringLiteral("Left"), QRectF(0, 0, 0.5, 1), 0});
        config.screens.append({right, QStringLiteral("OUT-1"), QStringLiteral("Right"), QRectF(0.5, 0, 0.5, 1), 1});
        QVERIFY(f.placement->runtime()->screenManager()->setVirtualScreenConfig(QStringLiteral("OUT-1"), config));
        QVERIFY(!f.assignColumns(left).isEmpty());
        QVERIFY(f.settle());
        std::array<ViewId, 3> views;
        const auto open = [&](std::size_t i) {
            if (!f.open(i, "app.heldzone", 200, 200)) {
                return false;
            }
            views[i] = f.comp.stackingOrder().back();
            f.comp.setViewServerDecorations(views[i], true);
            return f.settle();
        };
        for (const std::size_t i : {0u, 1u, 2u}) {
            QVERIFY(open(i));
            QVERIFY(f.comp.setViewGeometry(views[i], RectI{i == 0 ? 100 : 800, 100, 200, 200}));
            QVERIFY(f.settle());
        }
        auto* const layouts = f.placement->runtime()->layoutService();
        layouts->setAssignmentEntry(right, 1, QString(), 1, QString(), QStringLiteral("p6-test-split"));
        layouts->applyAssignmentChanges();
        QVERIFY(f.settle());
        const auto retile = [&] {
            f.placement->runtime()->tilingService()->retile(right);
            return f.settle();
        };
        const auto [held, resized, other] = views;
        const auto* const engine = f.placement->runtime()->autotileEngine();
        QVERIFY(engine->isWindowTiled(f.placement->canonicalIdForView(resized)));
        QVERIFY(engine->isWindowTiled(f.placement->canonicalIdForView(other)));
        QVERIFY(!f.comp.isViewTiled(held));
        f.comp.focusView(resized);
        const RectI tile = f.comp.viewFrameGeometry(resized);
        const RectI otherTile = f.comp.viewFrameGeometry(other);
        QVERIFY(tile.x >= 600 && otherTile.x >= 600);
        const bool atRight = otherTile.x > tile.x;
        const double edge = atRight ? tile.x + tile.width : tile.x;
        f.comp.injectPointerMotionAbsolute(100, edge, 300.0);
        f.comp.injectPointerButton(101, BTN_LEFT, true);
        QVERIFY(f.comp.beginInteractiveResize(
            resized, atRight ? XDG_TOPLEVEL_RESIZE_EDGE_RIGHT : XDG_TOPLEVEL_RESIZE_EDGE_LEFT, BTN_LEFT));
        f.comp.injectPointerMotionAbsolute(110, atRight ? edge - 40.0 : edge + 40.0, 300.0);
        QVERIFY(f.settle());
        // The other tile of that part follows the resize.
        QVERIFY(f.comp.viewFrameGeometry(other) != otherTile);
        // The engine takes the window into the right part. Its tile waits for the end of the resize.
        f.placement->runtime()->tilingService()->windowOpened(f.placement->canonicalIdForView(held), right, 0, 0);
        QVERIFY(f.settle());
        QVERIFY(f.comp.viewFrameGeometry(held).x < 600);
        if (cancels) {
            f.comp.endInteractiveGrab(/*cancelled=*/true);
        } else {
            f.comp.injectPointerButton(120, BTN_LEFT, false);
        }
        QVERIFY(f.settle());
        QVERIFY(f.comp.isViewTiled(held));
        const RectI place = f.comp.viewFrameGeometry(held);
        QVERIFY(place.x >= 600);
        const RectI content = f.comp.views().hot(held)->geometry;
        QVERIFY(retile());
        QCOMPARE(f.comp.viewFrameGeometry(held), place);
        QCOMPARE(f.comp.views().hot(held)->geometry, content);
    }

    /// A group moves to another output, and a hidden tab closes there. The tab has the output of its group.
    void testHiddenTabClosesWhereItsGroupIs_data()
    {
        QTest::addColumn<bool>("maximized");
        QTest::newRow("a free tab") << false;
        QTest::newRow("a maximized tab") << true;
    }
    void testHiddenTabClosesWhereItsGroupIs()
    {
        QFETCH(bool, maximized);
        ChipFixture f;
        QVERIFY(f.open(RectI{200, 100, 400, 300}));
        const ViewId shown = f.comp.shownTabFor(f.a);
        const ViewId hidden = shown == f.a ? f.b : f.a;
        if (maximized) {
            QVERIFY(f.comp.setViewMaximized(hidden, true));
        }
        const OutputId other = f.comp.outputForFrame(RectI{1500, 200, 500, 400});
        QVERIFY(other.isValid() && other != f.firstOutput);
        QVERIFY(f.comp.setViewGeometry(shown, RectI{1500, 200, 500, 400}));
        f.client.pump(f.comp);
        QCOMPARE(f.comp.views().hot(shown)->output, other);
        const RectI frame = f.comp.viewFrameGeometry(shown);
        TestToplevel& window = hidden == f.a ? f.first : f.second;
        wl_surface_attach(window.surface, nullptr, 0, 0);
        wl_surface_commit(window.surface);
        f.client.pump(f.comp);
        const ViewHot* const vh = f.comp.views().hot(hidden);
        QVERIFY(vh && !vh->mapped);
        QCOMPARE(vh->output, other);
        QCOMPARE(vh->workspace, f.comp.views().hot(shown)->workspace);
        if (!maximized) {
            QCOMPARE(vh->geometry.x, frame.x);
            QCOMPARE(vh->geometry.width, frame.width);
        }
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
