// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <backend/drm/DrmBackend.h>
#include <backend/drm/KmsDevice.h>
#include <backend/drm/KmsHelpers.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <core/FramePlan.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <ipc/OutputsIpcTarget.h>
#include <ipc/SessionIpcTarget.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <wayland-client.h>

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#endif
#include "ext-session-lock-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "security-context-v1-client-protocol.h"
#ifdef PHOSPHOR_HAVE_TEARING_CONTROL
#include "tearing-control-v1-client-protocol.h"
#endif
#include "xdg-shell-client-protocol.h"

#include <drm_fourcc.h>
#include <drm_mode.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <memory_resource>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

OutputSpec makeOutputSpec(std::int32_t w, std::int32_t h)
{
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = w;
    spec.height = h;
    spec.refreshMilliHz = 60000;
    spec.scale = 1.0;
    spec.x = 0;
    spec.y = 0;
    return spec;
}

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
        if (QDir(QStringLiteral("/usr/share/vulkan")).exists()) {
            (void)QFile::link(QStringLiteral("/usr/share/vulkan"), data + QStringLiteral("/vulkan"));
        }

        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_RUNTIME_DIR", runtime.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("HOME", home.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_CONFIG_HOME", config.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_CONFIG_DIRS", config.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_DATA_HOME", data.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_DATA_DIRS", data.toUtf8()));
        vars.push_back(std::make_unique<ScopedEnvVar>("DBUS_SESSION_BUS_ADDRESS", QByteArray{}, true));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_SESSION_ID", QByteArray{}, true));
        vars.push_back(std::make_unique<ScopedEnvVar>("XDG_VTNR", QByteArray{}, true));
        vars.push_back(std::make_unique<ScopedEnvVar>("SEATD_SOCK", QByteArray{}, true));
        vars.push_back(std::make_unique<ScopedEnvVar>("LIBSEAT_BACKEND", QByteArray{}, true));
    }
};

struct ShmBuffer
{
    int fd = -1;
    std::uint8_t* data = nullptr;
    std::size_t size = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t stride = 0;
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;

    ~ShmBuffer()
    {
        destroy();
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
        size = 0;
    }

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h, std::uint32_t argbFill,
                std::uint32_t format = WL_SHM_FORMAT_ARGB8888)
    {
        destroy();
        width = w;
        height = h;
        stride = w * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        fd = ::memfd_create("phosphor-p13a-shm", MFD_CLOEXEC);
        if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            destroy();
            return false;
        }
        void* const map = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            destroy();
            return false;
        }
        data = static_cast<std::uint8_t*>(map);
        auto* px = reinterpret_cast<std::uint32_t*>(data);
        std::fill_n(px, static_cast<std::size_t>(w) * static_cast<std::size_t>(h), argbFill);
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, format);
        return buffer != nullptr;
    }

    [[nodiscard]] std::uint32_t pixelAt(std::int32_t x, std::int32_t y) const noexcept
    {
        if (!data || x < 0 || y < 0 || x >= width || y >= height) {
            return 0u;
        }
        std::uint32_t px = 0;
        std::memcpy(&px,
                    data + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride)
                        + static_cast<std::size_t>(x) * 4u,
                    sizeof(px));
        return px;
    }
};

struct ForeignHandleRec
{
    ext_foreign_toplevel_handle_v1* handle = nullptr;
    std::string title;
    std::string appId;
    std::string identifier;
    bool done = false;
    bool closed = false;
};

struct TestClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
    wl_output* output = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    xdg_wm_base* wmBase = nullptr;
    wp_presentation* presentation = nullptr;
    wp_security_context_manager_v1* securityCtxMgr = nullptr;
    ext_session_lock_manager_v1* sessionLockMgr = nullptr;
    ext_foreign_toplevel_list_v1* foreignList = nullptr;
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    ext_output_image_capture_source_manager_v1* outputCaptureMgr = nullptr;
    ext_foreign_toplevel_image_capture_source_manager_v1* toplevelCaptureMgr = nullptr;
    ext_image_copy_capture_manager_v1* copyCaptureMgr = nullptr;
#endif
#ifdef PHOSPHOR_HAVE_TEARING_CONTROL
    wp_tearing_control_manager_v1* tearingMgr = nullptr;
#endif
    std::vector<std::unique_ptr<ForeignHandleRec>> foreignHandles;
    std::unordered_set<std::string> advertisedGlobals;

    ~TestClient()
    {
        disconnect();
    }

    void disconnect()
    {
        for (auto& fh : foreignHandles) {
            if (fh && fh->handle) {
                ext_foreign_toplevel_handle_v1_destroy(fh->handle);
                fh->handle = nullptr;
            }
        }
        foreignHandles.clear();
#ifdef PHOSPHOR_HAVE_TEARING_CONTROL
        if (tearingMgr) {
            wp_tearing_control_manager_v1_destroy(tearingMgr);
            tearingMgr = nullptr;
        }
#endif
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
        if (copyCaptureMgr) {
            ext_image_copy_capture_manager_v1_destroy(copyCaptureMgr);
            copyCaptureMgr = nullptr;
        }
        if (toplevelCaptureMgr) {
            ext_foreign_toplevel_image_capture_source_manager_v1_destroy(toplevelCaptureMgr);
            toplevelCaptureMgr = nullptr;
        }
        if (outputCaptureMgr) {
            ext_output_image_capture_source_manager_v1_destroy(outputCaptureMgr);
            outputCaptureMgr = nullptr;
        }
#endif
        if (foreignList) {
            ext_foreign_toplevel_list_v1_destroy(foreignList);
            foreignList = nullptr;
        }
        if (sessionLockMgr) {
            ext_session_lock_manager_v1_destroy(sessionLockMgr);
            sessionLockMgr = nullptr;
        }
        if (securityCtxMgr) {
            wp_security_context_manager_v1_destroy(securityCtxMgr);
            securityCtxMgr = nullptr;
        }
        if (presentation) {
            wp_presentation_destroy(presentation);
            presentation = nullptr;
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
            wmBase = nullptr;
        }
        if (pointer) {
            wl_pointer_destroy(pointer);
            pointer = nullptr;
        }
        if (seat) {
            wl_seat_destroy(seat);
            seat = nullptr;
        }
        if (output) {
            wl_output_destroy(output);
            output = nullptr;
        }
        if (shm) {
            wl_shm_destroy(shm);
            shm = nullptr;
        }
        if (dmabuf) {
            zwp_linux_dmabuf_v1_destroy(dmabuf);
            dmabuf = nullptr;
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

    bool attachDisplay(wl_display* d, bool bindGlobals = true)
    {
        display = d;
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        if (!registry) {
            return false;
        }

        static const wl_seat_listener kSeatListener = {
            .capabilities =
                [](void* data, wl_seat* seatObj, std::uint32_t caps) {
                    auto* self = static_cast<TestClient*>(data);
                    if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0u && !self->pointer) {
                        self->pointer = wl_seat_get_pointer(seatObj);
                    }
                },
            .name = [](void*, wl_seat*, const char*) { },
        };

        static const xdg_wm_base_listener kWmListener = {
            .ping =
                [](void*, xdg_wm_base* wm, std::uint32_t serial) {
                    xdg_wm_base_pong(wm, serial);
                },
        };

        static const ext_foreign_toplevel_handle_v1_listener kHandleListener = {
            .closed =
                [](void* data, ext_foreign_toplevel_handle_v1*) {
                    static_cast<ForeignHandleRec*>(data)->closed = true;
                },
            .done =
                [](void* data, ext_foreign_toplevel_handle_v1*) {
                    static_cast<ForeignHandleRec*>(data)->done = true;
                },
            .title =
                [](void* data, ext_foreign_toplevel_handle_v1*, const char* title) {
                    static_cast<ForeignHandleRec*>(data)->title = title ? title : "";
                },
            .app_id =
                [](void* data, ext_foreign_toplevel_handle_v1*, const char* appId) {
                    static_cast<ForeignHandleRec*>(data)->appId = appId ? appId : "";
                },
            .identifier =
                [](void* data, ext_foreign_toplevel_handle_v1*, const char* ident) {
                    static_cast<ForeignHandleRec*>(data)->identifier = ident ? ident : "";
                },
        };

        static const ext_foreign_toplevel_list_v1_listener kListListener = {
            .toplevel =
                [](void* data, ext_foreign_toplevel_list_v1*, ext_foreign_toplevel_handle_v1* h) {
                    auto* self = static_cast<TestClient*>(data);
                    auto rec = std::make_unique<ForeignHandleRec>();
                    rec->handle = h;
                    ext_foreign_toplevel_handle_v1_add_listener(h, &kHandleListener, rec.get());
                    self->foreignHandles.push_back(std::move(rec));
                },
            .finished = [](void*, ext_foreign_toplevel_list_v1*) { },
        };

        static const wl_registry_listener kRegListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver) {
                    auto* self = static_cast<TestClient*>(data);
                    self->advertisedGlobals.insert(iface);
                    if (!self->m_bindGlobals) {
                        return;
                    }
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        self->compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 6u)));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        self->shm =
                            static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, std::min(ver, 2u)));
                    } else if (std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0 && !self->dmabuf) {
                        self->dmabuf = static_cast<zwp_linux_dmabuf_v1*>(
                            wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, std::min(ver, 5u)));
                    } else if (std::strcmp(iface, wl_output_interface.name) == 0 && !self->output) {
                        self->output = static_cast<wl_output*>(
                            wl_registry_bind(reg, name, &wl_output_interface, std::min(ver, 4u)));
                    } else if (std::strcmp(iface, wl_seat_interface.name) == 0 && !self->seat) {
                        self->seat =
                            static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(ver, 9u)));
                        wl_seat_add_listener(self->seat, &kSeatListener, self);
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        self->wmBase = static_cast<xdg_wm_base*>(
                            wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 6u)));
                        xdg_wm_base_add_listener(self->wmBase, &kWmListener, self);
                    } else if (std::strcmp(iface, wp_presentation_interface.name) == 0) {
                        self->presentation = static_cast<wp_presentation*>(
                            wl_registry_bind(reg, name, &wp_presentation_interface, std::min(ver, 2u)));
                    } else if (std::strcmp(iface, wp_security_context_manager_v1_interface.name) == 0) {
                        self->securityCtxMgr = static_cast<wp_security_context_manager_v1*>(
                            wl_registry_bind(reg, name, &wp_security_context_manager_v1_interface, 1u));
                    } else if (std::strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
                        self->sessionLockMgr = static_cast<ext_session_lock_manager_v1*>(
                            wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1u));
                    } else if (std::strcmp(iface, ext_foreign_toplevel_list_v1_interface.name) == 0) {
                        self->foreignList = static_cast<ext_foreign_toplevel_list_v1*>(
                            wl_registry_bind(reg, name, &ext_foreign_toplevel_list_v1_interface, 1u));
                        ext_foreign_toplevel_list_v1_add_listener(self->foreignList, &kListListener, self);
                    }
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
                    else if (std::strcmp(iface, ext_output_image_capture_source_manager_v1_interface.name) == 0) {
                        self->outputCaptureMgr = static_cast<ext_output_image_capture_source_manager_v1*>(
                            wl_registry_bind(reg, name, &ext_output_image_capture_source_manager_v1_interface, 1u));
                    } else if (std::strcmp(iface, ext_foreign_toplevel_image_capture_source_manager_v1_interface.name)
                               == 0) {
                        self->toplevelCaptureMgr =
                            static_cast<ext_foreign_toplevel_image_capture_source_manager_v1*>(wl_registry_bind(
                                reg, name, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1u));
                    } else if (std::strcmp(iface, ext_image_copy_capture_manager_v1_interface.name) == 0) {
                        self->copyCaptureMgr = static_cast<ext_image_copy_capture_manager_v1*>(
                            wl_registry_bind(reg, name, &ext_image_copy_capture_manager_v1_interface, 1u));
                    }
#endif
#ifdef PHOSPHOR_HAVE_TEARING_CONTROL
                    else if (std::strcmp(iface, wp_tearing_control_manager_v1_interface.name) == 0) {
                        self->tearingMgr = static_cast<wp_tearing_control_manager_v1*>(
                            wl_registry_bind(reg, name, &wp_tearing_control_manager_v1_interface, 1u));
                    }
#endif
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };

        m_bindGlobals = bindGlobals;
        wl_registry_add_listener(registry, &kRegListener, this);
        return true;
    }

    bool connect(const std::string& socketName, bool bindGlobals = true)
    {
        return attachDisplay(wl_display_connect(socketName.c_str()), bindGlobals);
    }

    bool m_bindGlobals = true;
};

void pump(Compositor& comp, std::initializer_list<TestClient*> clients, int rounds = 10)
{
    for (int i = 0; i < rounds; ++i) {
        for (TestClient* c : clients) {
            if (c && c->display && wl_display_get_error(c->display) == 0) {
                (void)wl_display_flush(c->display);
            }
        }
        comp.display().dispatchPending(0);
        comp.display().flushClients();
        for (TestClient* c : clients) {
            if (!c || !c->display || wl_display_get_error(c->display) != 0) {
                continue;
            }
            (void)wl_display_dispatch_pending(c->display);
            if (wl_display_prepare_read(c->display) == 0) {
                pollfd pfd{};
                pfd.fd = wl_display_get_fd(c->display);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 5) > 0 && (pfd.revents & POLLIN) != 0) {
                    (void)wl_display_read_events(c->display);
                } else {
                    wl_display_cancel_read(c->display);
                }
                (void)wl_display_dispatch_pending(c->display);
            }
        }
    }
}

struct ToplevelWindow
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    ShmBuffer shmBuf;
    std::uint32_t configuredSerial = 0;
    int configureCount = 0;

    ~ToplevelWindow()
    {
        destroy();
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

    bool mapSolid(TestClient& client, Compositor& comp, std::int32_t w, std::int32_t h, std::uint32_t argbColor,
                  const char* title, const char* appId)
    {
        if (!createConfigured(client, comp, title, appId) || !shmBuf.create(client.shm, w, h, argbColor)) {
            return false;
        }
        wl_surface_attach(surface, shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        pump(comp, {&client});
        return true;
    }

    /// Creates the toplevel and makes the initial commit, which the initial configure answers.
    bool createConfigured(TestClient& client, Compositor& comp, const char* title, const char* appId)
    {
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurf = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        toplevel = xdg_surface_get_toplevel(xdgSurf);
        if (!surface || !xdgSurf || !toplevel) {
            return false;
        }
        xdg_toplevel_set_title(toplevel, title);
        xdg_toplevel_set_app_id(toplevel, appId);

        static const xdg_surface_listener kXdgSurfL = {
            .configure =
                [](void* data, xdg_surface* xs, std::uint32_t serial) {
                    auto* self = static_cast<ToplevelWindow*>(data);
                    self->configuredSerial = serial;
                    ++self->configureCount;
                    xdg_surface_ack_configure(xs, serial);
                },
        };
        static const xdg_toplevel_listener kTopL = {
            .configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
            .close = [](void*, xdg_toplevel*) { },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_surface_add_listener(xdgSurf, &kXdgSurfL, this);
        xdg_toplevel_add_listener(toplevel, &kTopL, this);

        wl_surface_commit(surface);
        pump(comp, {&client});
        return configureCount > 0;
    }

    /// Maps a window that draws its own shadows, as a GTK 4 window does: the frame (frameArgb) is inset in the
    /// buffer by the shadow sizes (shadowArgb), and set_window_geometry gives the frame.
    bool mapWithShadow(TestClient& client, Compositor& comp, const RectI& frame, std::int32_t left, std::int32_t top,
                       std::int32_t right, std::int32_t bottom, std::uint32_t frameArgb, std::uint32_t shadowArgb)
    {
        const std::int32_t w = left + frame.width + right;
        const std::int32_t h = top + frame.height + bottom;
        if (!createConfigured(client, comp, "Shadowed", "org.example.Shadowed")
            || !shmBuf.create(client.shm, w, h, shadowArgb)) {
            return false;
        }
        for (std::int32_t y = top; y < top + frame.height; ++y) {
            auto* const row =
                reinterpret_cast<std::uint32_t*>(shmBuf.data + static_cast<std::size_t>(y) * shmBuf.stride);
            std::fill_n(row + left, frame.width, frameArgb);
        }
        xdg_surface_set_window_geometry(xdgSurf, left, top, frame.width, frame.height);
        wl_surface_attach(surface, shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        pump(comp, {&client});
        return true;
    }
};

#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
struct CaptureSessionState
{
    ext_image_copy_capture_session_v1* session = nullptr;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint32_t> shmFormats;
    bool hasDmabufDevice = false;
    dev_t dmabufDevice = 0;
    std::unordered_map<std::uint32_t, std::vector<std::uint64_t>> dmabufFormats;
    int doneCount = 0;
    bool stopped = false;

    void clearPendingConstraints()
    {
        shmFormats.clear();
        hasDmabufDevice = false;
        dmabufDevice = 0;
        dmabufFormats.clear();
    }

    void attach(ext_image_copy_capture_session_v1* s)
    {
        session = s;
        static const ext_image_copy_capture_session_v1_listener kListener = {
            .buffer_size =
                [](void* d, ext_image_copy_capture_session_v1*, std::uint32_t w, std::uint32_t h) {
                    auto* st = static_cast<CaptureSessionState*>(d);
                    st->width = w;
                    st->height = h;
                },
            .shm_format =
                [](void* d, ext_image_copy_capture_session_v1*, std::uint32_t fmt) {
                    static_cast<CaptureSessionState*>(d)->shmFormats.push_back(fmt);
                },
            .dmabuf_device =
                [](void* d, ext_image_copy_capture_session_v1*, wl_array* device) {
                    auto* st = static_cast<CaptureSessionState*>(d);
                    if (device && device->size == sizeof(dev_t)) {
                        std::memcpy(&st->dmabufDevice, device->data, sizeof(dev_t));
                        st->hasDmabufDevice = true;
                    }
                },
            .dmabuf_format =
                [](void* d, ext_image_copy_capture_session_v1*, std::uint32_t format, wl_array* modifiers) {
                    auto* st = static_cast<CaptureSessionState*>(d);
                    auto& vec = st->dmabufFormats[format];
                    if (modifiers && modifiers->size >= sizeof(std::uint64_t)) {
                        const std::size_t count = modifiers->size / sizeof(std::uint64_t);
                        const auto* mods = static_cast<const std::uint64_t*>(modifiers->data);
                        vec.insert(vec.end(), mods, mods + count);
                    }
                },
            .done =
                [](void* d, ext_image_copy_capture_session_v1*) {
                    ++static_cast<CaptureSessionState*>(d)->doneCount;
                },
            .stopped =
                [](void* d, ext_image_copy_capture_session_v1*) {
                    static_cast<CaptureSessionState*>(d)->stopped = true;
                },
        };
        ext_image_copy_capture_session_v1_add_listener(session, &kListener, this);
    }

    ~CaptureSessionState()
    {
        if (session) {
            ext_image_copy_capture_session_v1_destroy(session);
        }
    }
};

struct VulkanCaptureDmabuf
{
    int fd = -1;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::uint32_t stride = 0;
    std::uint32_t offset = 0;
    std::uint32_t drmFormat = DRM_FORMAT_ARGB8888;
    std::uint64_t modifier = DRM_FORMAT_MOD_LINEAR;
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkImage vkImage = VK_NULL_HANDLE;
    VkDeviceMemory vkMem = VK_NULL_HANDLE;
    VkDeviceSize memSize = 0;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkMapMemory mapMemory = nullptr;
    PFN_vkUnmapMemory unmapMemory = nullptr;
    wl_buffer* wlBuffer = nullptr;

    ~VulkanCaptureDmabuf()
    {
        reset();
    }

    void reset() noexcept
    {
        if (wlBuffer) {
            wl_buffer_destroy(wlBuffer);
            wlBuffer = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        if (vkDevice != VK_NULL_HANDLE) {
            if (vkImage != VK_NULL_HANDLE && destroyImage) {
                destroyImage(vkDevice, vkImage, nullptr);
            }
            if (vkMem != VK_NULL_HANDLE && freeMemory) {
                freeMemory(vkDevice, vkMem, nullptr);
            }
        }
        vkDevice = VK_NULL_HANDLE;
        vkImage = VK_NULL_HANDLE;
        vkMem = VK_NULL_HANDLE;
        memSize = 0;
    }

    bool create(GpuDevice& device, std::int32_t w, std::int32_t h, std::uint32_t fmt, std::uint32_t fillPixel)
    {
        reset();
        if (!device.canExportDmabuf() || w <= 0 || h <= 0) {
            return false;
        }
        const VkFormat vkFmt = (fmt == DRM_FORMAT_ABGR8888 || fmt == DRM_FORMAT_XBGR8888) ? VK_FORMAT_R8G8B8A8_UNORM
                                                                                          : VK_FORMAT_B8G8R8A8_UNORM;
        auto devProc = [&](const char* name) {
            return device.getDeviceProcAddr(name);
        };
        auto instProc = [&](const char* name) {
            return device.getInstanceProcAddr(name);
        };
        auto vkCreateImg = reinterpret_cast<PFN_vkCreateImage>(devProc("vkCreateImage"));
        auto vkDestroyImg = reinterpret_cast<PFN_vkDestroyImage>(devProc("vkDestroyImage"));
        auto vkGetMemReqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(devProc("vkGetImageMemoryRequirements"));
        auto vkGetPhysMem =
            reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(instProc("vkGetPhysicalDeviceMemoryProperties"));
        auto vkAllocMem = reinterpret_cast<PFN_vkAllocateMemory>(devProc("vkAllocateMemory"));
        auto vkFreeMem = reinterpret_cast<PFN_vkFreeMemory>(devProc("vkFreeMemory"));
        auto vkBindImg = reinterpret_cast<PFN_vkBindImageMemory>(devProc("vkBindImageMemory"));
        auto vkMapMem = reinterpret_cast<PFN_vkMapMemory>(devProc("vkMapMemory"));
        auto vkUnmapMem = reinterpret_cast<PFN_vkUnmapMemory>(devProc("vkUnmapMemory"));
        auto vkGetSubres = reinterpret_cast<PFN_vkGetImageSubresourceLayout>(devProc("vkGetImageSubresourceLayout"));
        auto vkGetMemFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(devProc("vkGetMemoryFdKHR"));
        if (!vkCreateImg || !vkDestroyImg || !vkGetMemReqs || !vkGetPhysMem || !vkAllocMem || !vkFreeMem || !vkBindImg
            || !vkMapMem || !vkUnmapMem || !vkGetSubres || !vkGetMemFd) {
            return false;
        }

        const std::uint64_t linearMod = DRM_FORMAT_MOD_LINEAR;
        VkImageDrmFormatModifierListCreateInfoEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
        modList.drmFormatModifierCount = 1;
        modList.pDrmFormatModifiers = &linearMod;

        VkExternalMemoryImageCreateInfo extImg{};
        extImg.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        extImg.pNext = &modList;
        extImg.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

        VkImageCreateInfo imgCi{};
        imgCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imgCi.pNext = &extImg;
        imgCi.imageType = VK_IMAGE_TYPE_2D;
        imgCi.format = vkFmt;
        imgCi.extent = {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), 1};
        imgCi.mipLevels = 1;
        imgCi.arrayLayers = 1;
        imgCi.samples = VK_SAMPLE_COUNT_1_BIT;
        imgCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        imgCi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        imgCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage img = VK_NULL_HANDLE;
        if (vkCreateImg(device.vkDevice(), &imgCi, nullptr, &img) != VK_SUCCESS) {
            return false;
        }

        VkMemoryRequirements memReqs{};
        vkGetMemReqs(device.vkDevice(), img, &memReqs);
        VkPhysicalDeviceMemoryProperties memProps{};
        vkGetPhysMem(device.physicalDevice(), &memProps);

        std::uint32_t memType = UINT32_MAX;
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (std::uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((memReqs.memoryTypeBits & (1u << i)) != 0 && (memProps.memoryTypes[i].propertyFlags & want) == want) {
                memType = i;
                break;
            }
        }
        if (memType == UINT32_MAX) {
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }

        VkMemoryDedicatedAllocateInfo dedAlloc{};
        dedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedAlloc.image = img;
        VkExportMemoryAllocateInfo exportAlloc{};
        exportAlloc.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        exportAlloc.pNext = &dedAlloc;
        exportAlloc.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkMemoryAllocateInfo allocCi{};
        allocCi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocCi.pNext = &exportAlloc;
        allocCi.allocationSize = memReqs.size;
        allocCi.memoryTypeIndex = memType;

        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (vkAllocMem(device.vkDevice(), &allocCi, nullptr, &mem) != VK_SUCCESS) {
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }
        if (vkBindImg(device.vkDevice(), img, mem, 0) != VK_SUCCESS) {
            vkFreeMem(device.vkDevice(), mem, nullptr);
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }

        VkImageSubresource sub{};
        sub.aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT;
        VkSubresourceLayout layout{};
        vkGetSubres(device.vkDevice(), img, &sub, &layout);

        void* ptr = nullptr;
        if (vkMapMem(device.vkDevice(), mem, 0, memReqs.size, 0, &ptr) != VK_SUCCESS || !ptr) {
            vkFreeMem(device.vkDevice(), mem, nullptr);
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }
        auto* base = static_cast<std::uint8_t*>(ptr) + layout.offset;
        for (std::int32_t y = 0; y < h; ++y) {
            auto* row = reinterpret_cast<std::uint32_t*>(base + static_cast<std::size_t>(y) * layout.rowPitch);
            std::fill(row, row + w, fillPixel);
        }
        vkUnmapMem(device.vkDevice(), mem);

        VkMemoryGetFdInfoKHR fdInfo{};
        fdInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
        fdInfo.memory = mem;
        fdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        int dmabufFd = -1;
        if (vkGetMemFd(device.vkDevice(), &fdInfo, &dmabufFd) != VK_SUCCESS || dmabufFd < 0) {
            vkFreeMem(device.vkDevice(), mem, nullptr);
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }

        fd = dmabufFd;
        width = w;
        height = h;
        stride = static_cast<std::uint32_t>(layout.rowPitch);
        offset = static_cast<std::uint32_t>(layout.offset);
        drmFormat = fmt;
        modifier = DRM_FORMAT_MOD_LINEAR;
        vkDevice = device.vkDevice();
        vkImage = img;
        vkMem = mem;
        memSize = memReqs.size;
        destroyImage = vkDestroyImg;
        freeMemory = vkFreeMem;
        mapMemory = vkMapMem;
        unmapMemory = vkUnmapMem;
        return true;
    }

    bool importToWayland(zwp_linux_dmabuf_v1* dmabufGlobal, std::uint32_t flags = 0)
    {
        if (!dmabufGlobal || fd < 0) {
            return false;
        }
        if (wlBuffer) {
            wl_buffer_destroy(wlBuffer);
            wlBuffer = nullptr;
        }
        zwp_linux_buffer_params_v1* const params = zwp_linux_dmabuf_v1_create_params(dmabufGlobal);
        if (!params) {
            return false;
        }
        zwp_linux_buffer_params_v1_add(params, fd, 0, offset, stride, static_cast<std::uint32_t>(modifier >> 32),
                                       static_cast<std::uint32_t>(modifier & 0xFFFFFFFFu));
        wlBuffer = zwp_linux_buffer_params_v1_create_immed(params, width, height, drmFormat, flags);
        zwp_linux_buffer_params_v1_destroy(params);
        return wlBuffer != nullptr;
    }

    [[nodiscard]] std::uint32_t readPixel(std::int32_t x, std::int32_t y) const noexcept
    {
        if (vkDevice == VK_NULL_HANDLE || vkMem == VK_NULL_HANDLE || !mapMemory || !unmapMemory || x < 0 || y < 0
            || x >= width || y >= height) {
            return 0u;
        }
        void* ptr = nullptr;
        if (mapMemory(vkDevice, vkMem, 0, memSize, 0, &ptr) != VK_SUCCESS || !ptr) {
            return 0u;
        }
        std::uint32_t px = 0;
        const auto* const addr = static_cast<const std::uint8_t*>(ptr) + offset
            + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride) + static_cast<std::size_t>(x) * 4u;
        std::memcpy(&px, addr, sizeof(px));
        unmapMemory(vkDevice, vkMem);
        return px;
    }
};

struct CaptureFrameState
{
    ext_image_copy_capture_frame_v1* frame = nullptr;
    std::uint32_t transform = 0;
    bool hasTransform = false;
    std::vector<RectI> damages;
    bool hasPresentationTime = false;
    std::uint64_t presentSec = 0;
    std::uint32_t presentNsec = 0;
    bool ready = false;
    bool failed = false;
    std::uint32_t failReason = 0;

    void attach(ext_image_copy_capture_frame_v1* f)
    {
        frame = f;
        static const ext_image_copy_capture_frame_v1_listener kListener = {
            .transform =
                [](void* d, ext_image_copy_capture_frame_v1*, std::uint32_t tr) {
                    auto* st = static_cast<CaptureFrameState*>(d);
                    st->transform = tr;
                    st->hasTransform = true;
                },
            .damage =
                [](void* d, ext_image_copy_capture_frame_v1*, std::int32_t x, std::int32_t y, std::int32_t w,
                   std::int32_t h) {
                    static_cast<CaptureFrameState*>(d)->damages.push_back(RectI{x, y, w, h});
                },
            .presentation_time =
                [](void* d, ext_image_copy_capture_frame_v1*, std::uint32_t secHi, std::uint32_t secLo,
                   std::uint32_t nsec) {
                    auto* st = static_cast<CaptureFrameState*>(d);
                    st->hasPresentationTime = true;
                    st->presentSec = (static_cast<std::uint64_t>(secHi) << 32) | secLo;
                    st->presentNsec = nsec;
                },
            .ready =
                [](void* d, ext_image_copy_capture_frame_v1*) {
                    static_cast<CaptureFrameState*>(d)->ready = true;
                },
            .failed =
                [](void* d, ext_image_copy_capture_frame_v1*, std::uint32_t reason) {
                    auto* st = static_cast<CaptureFrameState*>(d);
                    st->failed = true;
                    st->failReason = reason;
                },
        };
        ext_image_copy_capture_frame_v1_add_listener(frame, &kListener, this);
    }

    void destroy()
    {
        if (frame) {
            ext_image_copy_capture_frame_v1_destroy(frame);
            frame = nullptr;
        }
    }

    ~CaptureFrameState()
    {
        destroy();
    }
};

struct CursorSessionState
{
    ext_image_copy_capture_cursor_session_v1* cursorSession = nullptr;
    int enterCount = 0;
    int leaveCount = 0;
    int positionCount = 0;
    int hotspotCount = 0;
    std::int32_t posX = 0;
    std::int32_t posY = 0;
    std::int32_t hotX = 0;
    std::int32_t hotY = 0;

    void attach(ext_image_copy_capture_cursor_session_v1* cs)
    {
        cursorSession = cs;
        static const ext_image_copy_capture_cursor_session_v1_listener kListener = {
            .enter =
                [](void* d, ext_image_copy_capture_cursor_session_v1*) {
                    ++static_cast<CursorSessionState*>(d)->enterCount;
                },
            .leave =
                [](void* d, ext_image_copy_capture_cursor_session_v1*) {
                    ++static_cast<CursorSessionState*>(d)->leaveCount;
                },
            .position =
                [](void* d, ext_image_copy_capture_cursor_session_v1*, std::int32_t x, std::int32_t y) {
                    auto* st = static_cast<CursorSessionState*>(d);
                    st->posX = x;
                    st->posY = y;
                    ++st->positionCount;
                },
            .hotspot =
                [](void* d, ext_image_copy_capture_cursor_session_v1*, std::int32_t x, std::int32_t y) {
                    auto* st = static_cast<CursorSessionState*>(d);
                    st->hotX = x;
                    st->hotY = y;
                    ++st->hotspotCount;
                },
        };
        ext_image_copy_capture_cursor_session_v1_add_listener(cursorSession, &kListener, this);
    }

    ~CursorSessionState()
    {
        if (cursorSession) {
            ext_image_copy_capture_cursor_session_v1_destroy(cursorSession);
        }
    }
};
#endif

#ifdef PHOSPHOR_HAVE_TEARING_CONTROL
// ── Mock KMS / Seat helpers for DRM VRR & async flip testing ────────────────

drmModeModeInfo makeRawMode(std::uint16_t w, std::uint16_t h, std::uint32_t clockKhz, std::uint16_t htotal,
                            std::uint16_t vtotal, bool preferred = false)
{
    drmModeModeInfo m{};
    m.clock = clockKhz;
    m.hdisplay = w;
    m.hsync_start = static_cast<std::uint16_t>(w + 48);
    m.hsync_end = static_cast<std::uint16_t>(w + 80);
    m.htotal = htotal;
    m.vdisplay = h;
    m.vsync_start = static_cast<std::uint16_t>(h + 3);
    m.vsync_end = static_cast<std::uint16_t>(h + 8);
    m.vtotal = vtotal;
    m.vrefresh = 240;
    m.type = preferred ? DRM_MODE_TYPE_PREFERRED : 0;
    std::snprintf(m.name, sizeof(m.name), "%ux%u", static_cast<unsigned>(w), static_cast<unsigned>(h));
    return m;
}

KmsConnectorInfo makeVrrConnector(std::uint32_t id, std::uint32_t possibleCrtcsMask)
{
    KmsConnectorInfo c;
    c.connectorId = id;
    c.connectorType = DRM_MODE_CONNECTOR_DisplayPort;
    c.connectorTypeId = 1;
    c.name = formatConnectorName(c.connectorType, c.connectorTypeId);
    c.connected = true;
    c.possibleCrtcsMask = possibleCrtcsMask;
    c.physicalWidthMm = 597;
    c.physicalHeightMm = 336;
    c.make = "PHW";
    c.model = "VRR240";
    c.serial = "SN-VRR-1";
    c.modes.push_back(kmsModeFromRaw(makeRawMode(1920, 1080, 594000, 2200, 1125, true)));
    c.props.crtcId = 1001;
    c.props.vrrCapable = 1004;
    c.vrrCapable = true;
    return c;
}

KmsCrtcInfo makeVrrCrtc(std::uint32_t id, std::uint32_t pipeIndex)
{
    KmsCrtcInfo c;
    c.crtcId = id;
    c.pipeIndex = pipeIndex;
    c.props.active = 2001;
    c.props.modeId = 2002;
    c.props.vrrEnabled = 2005;
    return c;
}

KmsPlaneInfo makePrimaryPlane(std::uint32_t id, std::uint32_t possibleCrtcsMask)
{
    KmsPlaneInfo p;
    p.planeId = id;
    p.possibleCrtcsMask = possibleCrtcsMask;
    p.type = KmsPlaneType::Primary;
    p.formats = {
        DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
        DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
    };
    p.props.type = 3001;
    p.props.fbId = 3002;
    p.props.crtcId = 3003;
    p.props.crtcX = 3004;
    p.props.crtcY = 3005;
    p.props.crtcW = 3006;
    p.props.crtcH = 3007;
    p.props.srcX = 3008;
    p.props.srcY = 3009;
    p.props.srcW = 3010;
    p.props.srcH = 3011;
    p.props.inFenceFd = 3012;
    p.props.fbDamageClips = 3013;
    return p;
}

struct RecordedAtomicCall
{
    std::vector<AtomicPropUpdate> updates;
    std::uint32_t flags = 0;
};

struct MockKmsState
{
    std::vector<KmsConnectorInfo> connectors;
    std::vector<KmsCrtcInfo> crtcs;
    std::vector<KmsPlaneInfo> planes;
    std::uint32_t nextBlobId = 100;
    std::uint32_t nextFbId = 500;
    std::uint32_t nextHandle = 700;
    std::vector<RecordedAtomicCall> atomicCalls;
    std::vector<KmsPageFlipEvent> pendingFlips;
    bool supportsAsyncFlip = true;
    bool rejectAsyncTestOnly = false;
    bool rejectAsyncWithDamageClips = false;
};

class MockKmsOps final : public IKmsOps
{
public:
    explicit MockKmsOps(std::shared_ptr<MockKmsState> state)
        : m_state(std::move(state))
    {
    }

    bool initCaps(int /*drmFd*/, std::uint32_t& outCursorW, std::uint32_t& outCursorH, bool& outAddFb2Modifiers,
                  bool& outTimestampMonotonic) override
    {
        outCursorW = 64;
        outCursorH = 64;
        outAddFb2Modifiers = true;
        outTimestampMonotonic = true;
        return true;
    }

    bool supportsAtomicAsyncPageFlip(int /*drmFd*/) override
    {
        return m_state->supportsAsyncFlip;
    }

    bool probeResources(int /*drmFd*/, std::vector<KmsConnectorInfo>& outConnectors, std::vector<KmsCrtcInfo>& outCrtcs,
                        std::vector<KmsPlaneInfo>& outPlanes) override
    {
        outConnectors = m_state->connectors;
        outCrtcs = m_state->crtcs;
        outPlanes = m_state->planes;
        return true;
    }

    // This mock does not keep the routing.
    std::uint32_t connectorCrtc(int /*drmFd*/, const KmsConnectorInfo& /*connector*/) override
    {
        return 0;
    }

    std::uint32_t planeCrtc(int /*drmFd*/, std::uint32_t /*planeId*/) override
    {
        return 0;
    }

    bool createPropertyBlob(int /*drmFd*/, const void* /*data*/, std::size_t /*length*/,
                            std::uint32_t& outBlobId) override
    {
        outBlobId = m_state->nextBlobId++;
        return true;
    }

    bool destroyPropertyBlob(int /*drmFd*/, std::uint32_t /*blobId*/) override
    {
        return true;
    }

    int atomicCommit(int /*drmFd*/, std::span<const AtomicPropUpdate> updates, std::uint32_t flags,
                     void* /*userData*/) override
    {
        RecordedAtomicCall rec;
        rec.updates.assign(updates.begin(), updates.end());
        rec.flags = flags;
        m_state->atomicCalls.push_back(rec);

        if ((flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0u && (flags & DRM_MODE_PAGE_FLIP_ASYNC) != 0u) {
            if (m_state->rejectAsyncTestOnly) {
                return -EINVAL;
            }
            if (m_state->rejectAsyncWithDamageClips) {
                for (const auto& u : updates) {
                    if (u.propId == 3013u) {
                        return -EINVAL;
                    }
                }
            }
        }
        return 0;
    }

    bool primeFdToHandle(int /*drmFd*/, int /*primeFd*/, std::uint32_t& outHandle) override
    {
        outHandle = m_state->nextHandle++;
        return true;
    }

    bool closeBufferHandle(int /*drmFd*/, std::uint32_t /*handle*/) override
    {
        return true;
    }

    bool addFb2(int /*drmFd*/, std::uint32_t /*width*/, std::uint32_t /*height*/, std::uint32_t /*drmFormat*/,
                const std::array<std::uint32_t, 4>& /*handles*/, const std::array<std::uint32_t, 4>& /*pitches*/,
                const std::array<std::uint32_t, 4>& /*offsets*/, const std::array<std::uint64_t, 4>& /*modifiers*/,
                bool /*useModifiers*/, std::uint32_t& outFbId) override
    {
        outFbId = m_state->nextFbId++;
        return true;
    }

    bool removeFb(int /*drmFd*/, std::uint32_t /*fbId*/) override
    {
        return true;
    }

    bool createDumbBuffer(int /*drmFd*/, std::uint32_t width, std::uint32_t height, std::uint32_t /*drmFormat*/,
                          KmsDumbBuffer& outBuffer) override
    {
        outBuffer.handle = m_state->nextHandle++;
        outBuffer.fbId = m_state->nextFbId++;
        outBuffer.width = width;
        outBuffer.height = height;
        outBuffer.pitch = width * 4;
        outBuffer.size = static_cast<std::uint64_t>(outBuffer.pitch) * height;
        outBuffer.mapped = new std::uint8_t[outBuffer.size]();
        return true;
    }

    void destroyDumbBuffer(int /*drmFd*/, KmsDumbBuffer& buffer) override
    {
        delete[] buffer.mapped;
        buffer = KmsDumbBuffer{};
    }

    bool handleDrmEvents(int drmFd, std::vector<KmsPageFlipEvent>& outFlips) override
    {
        if (drmFd >= 0) {
            std::uint64_t val = 0;
            (void)::read(drmFd, &val, sizeof(val));
        }
        outFlips = m_state->pendingFlips;
        m_state->pendingFlips.clear();
        return true;
    }

private:
    std::shared_ptr<MockKmsState> m_state;
};

struct MockSeatState
{
    SeatSessionCallbacks callbacks{};
    int seatEventFd = -1;
    int drmEventFd = -1;
    int nextDevId = 1;

    void signalDrmEvent() const
    {
        if (drmEventFd >= 0) {
            const std::uint64_t one = 1;
            (void)::write(drmEventFd, &one, sizeof(one));
        }
    }
};

class MockSeatOps final : public ISeatOps
{
public:
    explicit MockSeatOps(std::shared_ptr<MockSeatState> state)
        : m_state(std::move(state))
    {
    }

    ~MockSeatOps() override
    {
        close();
    }

    bool open(const SeatSessionCallbacks& callbacks) override
    {
        m_state->callbacks = callbacks;
        m_state->seatEventFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (callbacks.onEnableSeat) {
            callbacks.onEnableSeat(callbacks.userData);
        }
        return m_state->seatEventFd >= 0;
    }

    void close() override
    {
        if (m_state->seatEventFd >= 0) {
            ::close(m_state->seatEventFd);
            m_state->seatEventFd = -1;
        }
        m_state->callbacks = SeatSessionCallbacks{};
    }

    int fd() const noexcept override
    {
        return m_state->seatEventFd;
    }

    std::string seatName() const override
    {
        return "seat0";
    }

    bool dispatch(int /*timeoutMs*/) override
    {
        return true;
    }

    int openDevice(const char* /*path*/, int& outFd) override
    {
        outFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        m_state->drmEventFd = outFd;
        return outFd >= 0 ? m_state->nextDevId++ : -1;
    }

    bool closeDevice(int /*deviceId*/) override
    {
        return true;
    }

    bool acknowledgeDisable() override
    {
        return true;
    }

    bool switchSession(int /*vtNumber*/) override
    {
        return true;
    }

private:
    std::shared_ptr<MockSeatState> m_state;
};
#endif // PHOSPHOR_HAVE_TEARING_CONTROL

} // namespace

class Phase13aCaptureVrrTearingTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void extImageCopyCaptureOutputWithAndWithoutCursor();
    void extImageCopyCaptureToplevelAndStopOnClose();
    void capturesAreListed();
    void windowGeometryPlacesAndCropsShadows_data();
    void windowGeometryPlacesAndCropsShadows();
    void extImageCopyCaptureProtocolErrorsAndSandboxDenied();
    void extImageCopyCaptureSessionLockPrivacy();
    void extImageCopyCapturePerWindowAndPerTagRedaction();
    void redactionCoversTheShownPartOfACroppedWindow_data();
    void redactionCoversTheShownPartOfACroppedWindow();
    void extImageCopyCaptureDmabufConstraintsAndMockDispatch();
    void extImageCopyCaptureDmabufVulkanEndToEnd();
    void wpTearingControlAndDrmAsyncVrr();
    void displayConfigAndOutputsIpcVrrTearing();
};

void Phase13aCaptureVrrTearingTest::extImageCopyCaptureOutputWithAndWithoutCursor()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    comp.setBackgroundColor({0.05f, 0.05f, 0.08f, 1.0f});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)})));
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        comp.shutdown();
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto renGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 320, 240);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    QVERIFY(client.outputCaptureMgr != nullptr);
    QVERIFY(client.copyCaptureMgr != nullptr);
    QVERIFY(client.output != nullptr);

    // Map a solid blue toplevel filling the whole output.
    ToplevelWindow win;
    QVERIFY(win.mapSolid(client, comp, 320, 240, 0xFF2060D0u, "BlueWindow", "org.example.Blue"));
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{0, 0, 320, 240}));

    // Configure a bright red 16x16 software cursor at (80, 80).
    SoftwareCursorState cur;
    cur.visible = true;
    cur.logicalX = 80;
    cur.logicalY = 80;
    cur.width = 16;
    cur.height = 16;
    cur.hotspotX = 0;
    cur.hotspotY = 0;
    cur.fallbackColor = {0.95f, 0.10f, 0.10f, 1.0f};
    comp.setSoftwareCursor(cur);

    QVERIFY(renderer.renderFrame(comp, 100, true) >= 1u);

    // 1) Capture output WITH paint_cursors enabled.
    ext_image_capture_source_v1* src =
        ext_output_image_capture_source_manager_v1_create_source(client.outputCaptureMgr, client.output);
    auto srcGuard = qScopeGuard([&]() {
        if (src) {
            ext_image_capture_source_v1_destroy(src);
        }
    });
    QVERIFY(src != nullptr);

    CaptureSessionState sessWithCursor;
    sessWithCursor.attach(ext_image_copy_capture_manager_v1_create_session(
        client.copyCaptureMgr, src, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS));
    pump(comp, {&client});
    QCOMPARE(sessWithCursor.doneCount, 1);
    QCOMPARE(sessWithCursor.width, 320u);
    QCOMPARE(sessWithCursor.height, 240u);
    QVERIFY(std::find(sessWithCursor.shmFormats.begin(), sessWithCursor.shmFormats.end(), WL_SHM_FORMAT_ARGB8888)
            != sessWithCursor.shmFormats.end());

    ShmBuffer capBuf1;
    QVERIFY(capBuf1.create(client.shm, 320, 240, 0x00000000u, WL_SHM_FORMAT_ARGB8888));

    CaptureFrameState frame1;
    frame1.attach(ext_image_copy_capture_session_v1_create_frame(sessWithCursor.session));
    ext_image_copy_capture_frame_v1_attach_buffer(frame1.frame, capBuf1.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame1.frame, 0, 0, 320, 240);
    ext_image_copy_capture_frame_v1_capture(frame1.frame);
    pump(comp, {&client});
    QVERIFY(renderer.renderFrame(comp, 116, true) >= 1u);
    pump(comp, {&client});

    QVERIFY(!frame1.failed);
    QVERIFY(frame1.ready);
    QVERIFY(frame1.hasTransform);
    QVERIFY(frame1.hasPresentationTime);
    QVERIFY(!frame1.damages.empty());

    // Pixel at cursor (84, 84) should be bright red. Pixel away from cursor (16, 16) should be blue.
    const std::uint32_t cursorPx = capBuf1.pixelAt(84, 84);
    const std::uint8_t cr = static_cast<std::uint8_t>((cursorPx >> 16) & 0xFFu);
    const std::uint8_t cg = static_cast<std::uint8_t>((cursorPx >> 8) & 0xFFu);
    const std::uint8_t cb = static_cast<std::uint8_t>(cursorPx & 0xFFu);
    QVERIFY2(cr > 210 && cg < 45 && cb < 45,
             qPrintable(QStringLiteral("Expected red cursor pixel, got RGB(%1,%2,%3)").arg(cr).arg(cg).arg(cb)));

    const std::uint32_t bgPx = capBuf1.pixelAt(16, 16);
    const std::uint8_t br = static_cast<std::uint8_t>((bgPx >> 16) & 0xFFu);
    const std::uint8_t bg = static_cast<std::uint8_t>((bgPx >> 8) & 0xFFu);
    const std::uint8_t bb = static_cast<std::uint8_t>(bgPx & 0xFFu);
    QVERIFY2(br < 50 && bg > 70 && bg < 120 && bb > 180,
             qPrintable(QStringLiteral("Expected blue window pixel, got RGB(%1,%2,%3)").arg(br).arg(bg).arg(bb)));
    frame1.destroy();

    // 2) Second frame on the same session must WAIT until new output damage arrives.
    ShmBuffer capBuf2;
    QVERIFY(capBuf2.create(client.shm, 320, 240, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
    CaptureFrameState frame2;
    frame2.attach(ext_image_copy_capture_session_v1_create_frame(sessWithCursor.session));
    ext_image_copy_capture_frame_v1_attach_buffer(frame2.frame, capBuf2.buffer);
    ext_image_copy_capture_frame_v1_capture(frame2.frame);
    pump(comp, {&client});
    (void)renderer.renderFrame(comp, 132, false);
    pump(comp, {&client});
    QVERIFY(!frame2.ready);
    QVERIFY(!frame2.failed);

    // Damage the output -> second frame now completes!
    comp.damageGlobalRect(RectI{10, 10, 40, 40});
    QVERIFY(renderer.renderFrame(comp, 148, false) >= 1u);
    pump(comp, {&client});
    QVERIFY(frame2.ready);
    QVERIFY(!frame2.failed);

    // 3) Capture output WITHOUT paint_cursors -> cursor must NOT appear at (84, 84).
    CaptureSessionState sessNoCursor;
    sessNoCursor.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, src, 0u));
    pump(comp, {&client});
    QCOMPARE(sessNoCursor.doneCount, 1);

    ShmBuffer capBufNoCur;
    QVERIFY(capBufNoCur.create(client.shm, 320, 240, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
    CaptureFrameState frameNoCur;
    frameNoCur.attach(ext_image_copy_capture_session_v1_create_frame(sessNoCursor.session));
    ext_image_copy_capture_frame_v1_attach_buffer(frameNoCur.frame, capBufNoCur.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frameNoCur.frame, 0, 0, 320, 240);
    ext_image_copy_capture_frame_v1_capture(frameNoCur.frame);
    pump(comp, {&client});
    QVERIFY(renderer.renderFrame(comp, 164, true) >= 1u);
    pump(comp, {&client});
    QVERIFY(frameNoCur.ready);

    const std::uint32_t noCurPx = capBufNoCur.pixelAt(84, 84);
    const std::uint8_t nr = static_cast<std::uint8_t>((noCurPx >> 16) & 0xFFu);
    const std::uint8_t nb = static_cast<std::uint8_t>(noCurPx & 0xFFu);
    QVERIFY2(nr < 50 && nb > 180,
             qPrintable(QStringLiteral("Expected blue pixel without cursor, got R=%1 B=%2").arg(nr).arg(nb)));

    // 4) One-shot capture: destroy session right after create_frame, then attach + capture -> must succeed!
    {
        ext_image_copy_capture_session_v1* oneShotSess =
            ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, src, 0u);
        pump(comp, {&client});
        CaptureFrameState oneShotFrame;
        oneShotFrame.attach(ext_image_copy_capture_session_v1_create_frame(oneShotSess));
        ext_image_copy_capture_session_v1_destroy(oneShotSess);
        ShmBuffer oneShotBuf;
        QVERIFY(oneShotBuf.create(client.shm, 320, 240, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
        ext_image_copy_capture_frame_v1_attach_buffer(oneShotFrame.frame, oneShotBuf.buffer);
        ext_image_copy_capture_frame_v1_capture(oneShotFrame.frame);
        pump(comp, {&client});
        QVERIFY(renderer.renderFrame(comp, 180, true) >= 1u);
        pump(comp, {&client});
        QVERIFY(!oneShotFrame.failed);
        QVERIFY(oneShotFrame.ready);
        const std::uint32_t osPx = oneShotBuf.pixelAt(16, 16);
        QVERIFY((osPx & 0xFFu) > 180u);
    }

    // 5) Rotated output (WL_OUTPUT_TRANSFORM_90) emits matching frame.transform and transformed cursor coordinates.
    QVERIFY(comp.setOutputTransform(outId, WL_OUTPUT_TRANSFORM_90));
    pump(comp, {&client});
    {
        CursorSessionState rotCursorSess;
        rotCursorSess.attach(ext_image_copy_capture_manager_v1_create_pointer_cursor_session(client.copyCaptureMgr, src,
                                                                                             client.pointer));
        CaptureSessionState rotSess;
        rotSess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, src, 0u));
        pump(comp, {&client});
        QCOMPARE(rotCursorSess.enterCount, 1);
        // Logical cursor (80, 80) on 240x320 logical (320x240 physical, 90deg): physical (y, logicalW - x) = (80, 160).
        QCOMPARE(rotCursorSess.posX, 80);
        QCOMPARE(rotCursorSess.posY, 160);

        ShmBuffer rotBuf;
        QVERIFY(rotBuf.create(client.shm, 320, 240, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
        CaptureFrameState rotFrame;
        rotFrame.attach(ext_image_copy_capture_session_v1_create_frame(rotSess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(rotFrame.frame, rotBuf.buffer);
        ext_image_copy_capture_frame_v1_capture(rotFrame.frame);
        pump(comp, {&client});
        QVERIFY(renderer.renderFrame(comp, 196, true) >= 1u);
        pump(comp, {&client});
        QVERIFY(rotFrame.ready);
        QCOMPARE(rotFrame.transform, static_cast<std::uint32_t>(WL_OUTPUT_TRANSFORM_90));
    }

    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
#endif
}

void Phase13aCaptureVrrTearingTest::extImageCopyCaptureToplevelAndStopOnClose()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)})));
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        comp.shutdown();
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto renGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 320, 240);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    QVERIFY(client.foreignList != nullptr);
    QVERIFY(client.toplevelCaptureMgr != nullptr);
    QVERIFY(client.copyCaptureMgr != nullptr);

    // Map Window A (green) and Window B (yellow) completely occluding Window A on top.
    ToplevelWindow winA;
    QVERIFY(winA.mapSolid(client, comp, 120, 80, 0xFF20D040u, "OccludedGreen", "org.example.Green"));
    const ViewId vidA = comp.views().ids().back();
    QVERIFY(comp.setViewGeometry(vidA, RectI{20, 20, 120, 80}));

    ToplevelWindow winB;
    QVERIFY(winB.mapSolid(client, comp, 240, 180, 0xFFE8D020u, "OccluderYellow", "org.example.Yellow"));
    const ViewId vidB = comp.views().ids().back();
    QVERIFY(comp.setViewGeometry(vidB, RectI{0, 0, 240, 180}));
    comp.raiseView(vidB);
    pump(comp, {&client});

    ForeignHandleRec* handleA = nullptr;
    for (auto& fh : client.foreignHandles) {
        if (fh && fh->title == "OccludedGreen") {
            handleA = fh.get();
            break;
        }
    }
    QVERIFY(handleA != nullptr);

    ext_image_capture_source_v1* topSrc =
        ext_foreign_toplevel_image_capture_source_manager_v1_create_source(client.toplevelCaptureMgr, handleA->handle);
    auto srcGuard = qScopeGuard([&]() {
        if (topSrc) {
            ext_image_capture_source_v1_destroy(topSrc);
        }
    });
    QVERIFY(topSrc != nullptr);

    CaptureSessionState sess;
    sess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, topSrc, 0u));
    pump(comp, {&client});
    QCOMPARE(sess.doneCount, 1);
    QCOMPARE(sess.width, 120u);
    QCOMPARE(sess.height, 80u);

    ShmBuffer capBuf;
    QVERIFY(capBuf.create(client.shm, 120, 80, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
    CaptureFrameState frame;
    frame.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
    ext_image_copy_capture_frame_v1_attach_buffer(frame.frame, capBuf.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame.frame, 0, 0, 120, 80);
    ext_image_copy_capture_frame_v1_capture(frame.frame);
    pump(comp, {&client});
    QVERIFY(renderer.renderFrame(comp, 200, true) >= 1u);
    pump(comp, {&client});

    QVERIFY(frame.ready);
    QVERIFY(!frame.failed);
    const std::uint32_t px = capBuf.pixelAt(60, 40);
    const std::uint8_t r = static_cast<std::uint8_t>((px >> 16) & 0xFFu);
    const std::uint8_t g = static_cast<std::uint8_t>((px >> 8) & 0xFFu);
    const std::uint8_t b = static_cast<std::uint8_t>(px & 0xFFu);
    QVERIFY2(
        r < 50 && g > 180 && b < 90,
        qPrintable(QStringLiteral("Expected occluded green window pixel, got RGB(%1,%2,%3)").arg(r).arg(g).arg(b)));
    frame.destroy();

    // Queue a pending frame and close Window A -> session must stop and frame must fail with STOPPED.
    ShmBuffer capBuf2;
    QVERIFY(capBuf2.create(client.shm, 120, 80, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
    CaptureFrameState pendingFrame;
    pendingFrame.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
    ext_image_copy_capture_frame_v1_attach_buffer(pendingFrame.frame, capBuf2.buffer);
    ext_image_copy_capture_frame_v1_capture(pendingFrame.frame);
    pump(comp, {&client});
    QVERIFY(!pendingFrame.ready);

    winA.destroy();
    pump(comp, {&client});
    QVERIFY(sess.stopped);
    QVERIFY(pendingFrame.failed);
    QCOMPARE(pendingFrame.failReason,
             static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED));
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
#endif
}

void Phase13aCaptureVrrTearingTest::capturesAreListed()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    OutputSpec right = makeOutputSpec(200, 150);
    right.name = "HEADLESS-2";
    right.x = 320;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240), right})));
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    SessionIpcTarget target(&comp, nullptr, nullptr);
    QSignalSpy changed(&target, &SessionIpcTarget::capturesChanged);
    const auto takeCounts = [&changed] {
        QList<int> counts;
        for (const QVariantList& event : std::exchange(static_cast<QList<QVariantList>&>(changed), {})) {
            counts.append(event.first().toMap().value(QStringLiteral("count")).toInt());
        }
        return counts;
    };

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    ToplevelWindow window;
    QVERIFY(window.mapSolid(client, comp, 100, 80, 0xFF20D040u, "Letter to my doctor", "org.example.Editor"));
    const ViewId view = comp.views().ids().back();
    QCOMPARE(comp.outputs().ids().size(), std::size_t{2});
    QVERIFY(comp.moveViewToOutput(view, comp.outputs().ids().back()));
    QVERIFY(!client.foreignHandles.empty());
    QCOMPARE(target.captures(), QVariantList());

    ext_image_capture_source_v1* const outputSource =
        ext_output_image_capture_source_manager_v1_create_source(client.outputCaptureMgr, client.output);
    ext_image_capture_source_v1* const windowSource =
        ext_foreign_toplevel_image_capture_source_manager_v1_create_source(client.toplevelCaptureMgr,
                                                                           client.foreignHandles.front()->handle);
    const auto sourceGuard = qScopeGuard([&]() {
        ext_image_capture_source_v1_destroy(outputSource);
        ext_image_capture_source_v1_destroy(windowSource);
    });
    auto ofOutput = std::make_unique<CaptureSessionState>();
    ofOutput->attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, outputSource, 0u));
    CaptureSessionState ofWindow;
    ofWindow.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, windowSource, 0u));
    pump(comp, {&client});
    QCOMPARE(takeCounts(), (QList<int>{1, 2}));

    // A session of the pointer copies no output and no window.
    CursorSessionState pointer;
    pointer.attach(ext_image_copy_capture_manager_v1_create_pointer_cursor_session(client.copyCaptureMgr, outputSource,
                                                                                   client.pointer));
    CaptureSessionState ofPointer;
    ofPointer.attach(ext_image_copy_capture_cursor_session_v1_get_capture_session(pointer.cursorSession));
    pump(comp, {&client});
    QCOMPARE(ofPointer.doneCount, 1);
    QCOMPARE(takeCounts(), QList<int>());

    const QVariantList captures = target.captures();
    QCOMPARE(captures.size(), 2);
    const QVariantMap second = captures.last().toMap();
    const QString program = QStringLiteral("test_phase13a_capture_vrr_tearing");
    QCOMPARE(captures.first().toMap(),
             (QVariantMap{{QStringLiteral("id"), QStringLiteral("capture-1")},
                          {QStringLiteral("app"), program},
                          {QStringLiteral("source"), QStringLiteral("output")},
                          {QStringLiteral("output"), QStringLiteral("HEADLESS-1")},
                          {QStringLiteral("windowId"), QString()}}));
    QCOMPARE(second,
             (QVariantMap{{QStringLiteral("id"), QStringLiteral("capture-2")},
                          {QStringLiteral("app"), program},
                          {QStringLiteral("source"), QStringLiteral("window")},
                          {QStringLiteral("output"), QStringLiteral("HEADLESS-2")},
                          {QStringLiteral("windowId"), QString::fromStdString(comp.views().cold(view)->stableId)}}));

    // The client ends one capture. The other one stops with its window, and then its end tells nothing more.
    ofOutput.reset();
    pump(comp, {&client});
    QCOMPARE(takeCounts(), QList<int>{1});
    QCOMPARE(target.captures(), QVariantList{second});
    window.destroy();
    pump(comp, {&client});
    QVERIFY(ofWindow.stopped);
    QCOMPARE(takeCounts(), QList<int>{0});
    ext_image_copy_capture_session_v1_destroy(std::exchange(ofWindow.session, nullptr));
    pump(comp, {&client});
    QCOMPARE(takeCounts(), QList<int>());
    QCOMPARE(target.captures(), QVariantList());

    // A client that goes away ends its captures. No flush sends its destroy requests before it disconnects.
    {
        TestClient other;
        QVERIFY(other.connect(comp.display().socketName()));
        pump(comp, {&other});
        ext_image_capture_source_v1* const source =
            ext_output_image_capture_source_manager_v1_create_source(other.outputCaptureMgr, other.output);
        CaptureSessionState session;
        session.attach(ext_image_copy_capture_manager_v1_create_session(other.copyCaptureMgr, source, 0u));
        pump(comp, {&other});
        QCOMPARE(takeCounts(), QList<int>{1});
        ext_image_copy_capture_session_v1_destroy(std::exchange(session.session, nullptr));
        ext_image_capture_source_v1_destroy(source);
    }
    pump(comp, {&client});
    QCOMPARE(takeCounts(), QList<int>{0});

    // The capture of an output ends with the output.
    CaptureSessionState removed;
    removed.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, outputSource, 0u));
    pump(comp, {&client});
    QCOMPARE(takeCounts(), QList<int>{1});
    QVERIFY(comp.removeOutput(comp.outputs().ids().front()));
    pump(comp, {&client});
    QVERIFY(removed.stopped);
    QCOMPARE(takeCounts(), QList<int>{0});
#endif
}

void Phase13aCaptureVrrTearingTest::windowGeometryPlacesAndCropsShadows_data()
{
    QTest::addColumn<double>("scale");
    QTest::newRow("scale 1") << 1.0;
    QTest::newRow("scale 1.5") << 1.5;
}

// A window with client-side shadows sets its window geometry inside its buffer. The frame of the view is that
// geometry: the output draws the shadows outside it, and a toplevel capture holds the frame without them.
void Phase13aCaptureVrrTearingTest::windowGeometryPlacesAndCropsShadows()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    QFETCH(double, scale);
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    constexpr std::int32_t kPixelW = 360;
    constexpr std::int32_t kPixelH = 240;
    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    comp.setBackgroundColor({0.05f, 0.05f, 0.08f, 1.0f});
    OutputSpec spec = makeOutputSpec(kPixelW, kPixelH);
    spec.scale = scale;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        comp.shutdown();
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto renGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, kPixelW, kPixelH);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    QVERIFY(client.outputCaptureMgr != nullptr);
    QVERIFY(client.toplevelCaptureMgr != nullptr);
    QVERIFY(client.copyCaptureMgr != nullptr);

    // Shadows of different sizes on each side, so that a swapped axis or side shows.
    constexpr std::int32_t kLeft = 8;
    constexpr std::int32_t kTop = 6;
    constexpr std::int32_t kRight = 12;
    constexpr std::int32_t kBottom = 16;
    constexpr std::uint32_t kGreen = 0xFF20D040u;
    constexpr std::uint32_t kRed = 0xFFD02020u;
    const RectI frame{40, 30, 100, 60};
    ToplevelWindow win;
    QVERIFY(win.mapWithShadow(client, comp, frame, kLeft, kTop, kRight, kBottom, kGreen, kRed));
    const ViewId vid = comp.views().ids().back();
    QVERIFY(comp.setViewGeometry(vid, frame));
    pump(comp, {&client});
    QCOMPARE(comp.views().hot(vid)->geometry, frame);
    QCOMPARE(comp.viewWindowGeometry(vid), (RectI{kLeft, kTop, frame.width, frame.height}));
    const SurfaceHot* const sh = comp.surfaces().hot(comp.views().hot(vid)->surface);
    QVERIFY(sh != nullptr);
    QCOMPARE(comp.scene().globalGeometry(sh->contentNode),
             (RectI{frame.x - kLeft, frame.y - kTop, kLeft + frame.width + kRight, kTop + frame.height + kBottom}));

    const auto isColor = [](std::uint32_t px, std::uint32_t argb) {
        const auto channel = [](std::uint32_t v, int shift) {
            return static_cast<int>((v >> shift) & 0xFFu);
        };
        return std::abs(channel(px, 16) - channel(argb, 16)) < 40 && std::abs(channel(px, 8) - channel(argb, 8)) < 40
            && std::abs(channel(px, 0) - channel(argb, 0)) < 40;
    };
    const auto describe = [](std::uint32_t px) {
        return QStringLiteral("RGB(%1,%2,%3)").arg((px >> 16) & 0xFFu).arg((px >> 8) & 0xFFu).arg(px & 0xFFu);
    };

    // The output: the frame where the view is, and the shadows outside it.
    ext_image_capture_source_v1* outSrc =
        ext_output_image_capture_source_manager_v1_create_source(client.outputCaptureMgr, client.output);
    auto outSrcGuard = qScopeGuard([&]() {
        ext_image_capture_source_v1_destroy(outSrc);
    });
    CaptureSessionState outSess;
    outSess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, outSrc, 0u));
    pump(comp, {&client});
    QCOMPARE(outSess.width, static_cast<std::uint32_t>(kPixelW));
    ShmBuffer outBuf;
    QVERIFY(outBuf.create(client.shm, kPixelW, kPixelH, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
    CaptureFrameState outFrame;
    outFrame.attach(ext_image_copy_capture_session_v1_create_frame(outSess.session));
    ext_image_copy_capture_frame_v1_attach_buffer(outFrame.frame, outBuf.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(outFrame.frame, 0, 0, kPixelW, kPixelH);
    ext_image_copy_capture_frame_v1_capture(outFrame.frame);
    pump(comp, {&client});
    QVERIFY(renderer.renderFrame(comp, 100, true) >= 1u);
    pump(comp, {&client});
    QVERIFY(outFrame.ready);
    const auto outputPixel = [&](std::int32_t logicalX, std::int32_t logicalY) {
        return outBuf.pixelAt(static_cast<std::int32_t>(std::lround(logicalX * scale)),
                              static_cast<std::int32_t>(std::lround(logicalY * scale)));
    };
    const std::int32_t midY = frame.y + frame.height / 2;
    const std::int32_t midX = frame.x + frame.width / 2;
    const struct
    {
        std::int32_t x;
        std::int32_t y;
        std::uint32_t argb;
    } probes[] = {
        {frame.x + 2, frame.y + 2, kGreen}, {frame.x + frame.width - 3, frame.y + frame.height - 3, kGreen},
        {frame.x - kLeft / 2, midY, kRed},  {frame.x + frame.width + kRight / 2, midY, kRed},
        {midX, frame.y - kTop / 2, kRed},   {midX, frame.y + frame.height + kBottom / 2, kRed},
    };
    for (const auto& probe : probes) {
        const std::uint32_t px = outputPixel(probe.x, probe.y);
        QVERIFY2(isColor(px, probe.argb),
                 qPrintable(QStringLiteral("output pixel at logical (%1, %2) is %3, expected %4")
                                .arg(probe.x)
                                .arg(probe.y)
                                .arg(describe(px), describe(probe.argb))));
    }
    outFrame.destroy();

    // The toplevel capture: the frame, without the shadows.
    ForeignHandleRec* handle = nullptr;
    for (auto& fh : client.foreignHandles) {
        if (fh && fh->title == "Shadowed") {
            handle = fh.get();
        }
    }
    QVERIFY(handle != nullptr);
    ext_image_capture_source_v1* topSrc =
        ext_foreign_toplevel_image_capture_source_manager_v1_create_source(client.toplevelCaptureMgr, handle->handle);
    auto topSrcGuard = qScopeGuard([&]() {
        ext_image_capture_source_v1_destroy(topSrc);
    });
    CaptureSessionState topSess;
    topSess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, topSrc, 0u));
    pump(comp, {&client});
    QCOMPARE(topSess.width, static_cast<std::uint32_t>(frame.width));
    QCOMPARE(topSess.height, static_cast<std::uint32_t>(frame.height));
    ShmBuffer topBuf;
    QVERIFY(topBuf.create(client.shm, frame.width, frame.height, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
    CaptureFrameState topFrame;
    topFrame.attach(ext_image_copy_capture_session_v1_create_frame(topSess.session));
    ext_image_copy_capture_frame_v1_attach_buffer(topFrame.frame, topBuf.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(topFrame.frame, 0, 0, frame.width, frame.height);
    ext_image_copy_capture_frame_v1_capture(topFrame.frame);
    pump(comp, {&client});
    QVERIFY(renderer.renderFrame(comp, 116, true) >= 1u);
    pump(comp, {&client});
    QVERIFY(topFrame.ready);
    for (const auto& [x, y] : {std::pair{0, 0}, std::pair{frame.width - 1, 0}, std::pair{0, frame.height - 1},
                               std::pair{frame.width - 1, frame.height - 1}}) {
        const std::uint32_t px = topBuf.pixelAt(x, y);
        QVERIFY2(isColor(px, kGreen),
                 qPrintable(QStringLiteral("capture pixel (%1, %2) is %3").arg(x).arg(y).arg(describe(px))));
    }
    topFrame.destroy();

    // A picture-in-picture mirror shows the frame without the shadows.
    const std::uint64_t portalId = comp.createPortalMirror(vid, RectI{200, 120, 100, 60});
    QVERIFY(portalId != 0);
    {
        const OutputHot* const oh = comp.outputs().hot(outId);
        QVERIFY(oh != nullptr);
        std::pmr::vector<QuadDrawItem> mirrorDraws(std::pmr::get_default_resource());
        comp.appendPortalMirrorDraws(outId, *oh, mirrorDraws);
        const auto mirror = std::find_if(mirrorDraws.cbegin(), mirrorDraws.cend(), [](const QuadDrawItem& item) {
            return item.op == DrawOpKind::TexturedSurface;
        });
        QVERIFY(mirror != mirrorDraws.cend());
        const float surfaceW = static_cast<float>(kLeft + frame.width + kRight);
        const float surfaceH = static_cast<float>(kTop + frame.height + kBottom);
        const std::array<float, 4> expectedUv{static_cast<float>(kLeft) / surfaceW, static_cast<float>(kTop) / surfaceH,
                                              static_cast<float>(kLeft + frame.width) / surfaceW,
                                              static_cast<float>(kTop + frame.height) / surfaceH};
        for (std::size_t i = 0; i < expectedUv.size(); ++i) {
            QVERIFY2(std::abs(mirror->srcUv[i] - expectedUv[i]) < 1e-5f,
                     qPrintable(QStringLiteral("mirror srcUv[%1] is %2, expected %3")
                                    .arg(i)
                                    .arg(mirror->srcUv[i])
                                    .arg(expectedUv[i])));
        }
    }
    QVERIFY(comp.removePortalMirror(portalId));

    // A private window is redacted in an output capture with its shadows: the client draws them too.
    QVERIFY(comp.setViewPrivate(vid, true));
    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blackout);
    ShmBuffer redactedBuf;
    QVERIFY(redactedBuf.create(client.shm, kPixelW, kPixelH, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    CaptureFrameState redactedFrame;
    redactedFrame.attach(ext_image_copy_capture_session_v1_create_frame(outSess.session));
    ext_image_copy_capture_frame_v1_attach_buffer(redactedFrame.frame, redactedBuf.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(redactedFrame.frame, 0, 0, kPixelW, kPixelH);
    ext_image_copy_capture_frame_v1_capture(redactedFrame.frame);
    pump(comp, {&client});
    comp.damageAllOutputs();
    QVERIFY(renderer.renderFrame(comp, 132, true) >= 1u);
    pump(comp, {&client});
    QVERIFY(redactedFrame.ready);
    for (const auto& probe : probes) {
        const std::uint32_t px = redactedBuf.pixelAt(static_cast<std::int32_t>(std::lround(probe.x * scale)),
                                                     static_cast<std::int32_t>(std::lround(probe.y * scale)));
        QVERIFY2(px == 0xFF000000u,
                 qPrintable(QStringLiteral("redacted pixel at logical (%1, %2) is %3")
                                .arg(probe.x)
                                .arg(probe.y)
                                .arg(describe(px))));
    }
    redactedFrame.destroy();
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
#endif
}

void Phase13aCaptureVrrTearingTest::extImageCopyCaptureProtocolErrorsAndSandboxDenied()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(160, 120)})));
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        comp.shutdown();
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto renGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 160, 120);

    // 1) Cursor session enter/position/hotspot + cursor buffer capture + BUFFER_CONSTRAINTS + DUPLICATE_SESSION.
    {
        SoftwareCursorState cur;
        cur.visible = true;
        cur.logicalX = 50;
        cur.logicalY = 40;
        cur.width = 16;
        cur.height = 16;
        cur.hotspotX = 3;
        cur.hotspotY = 5;
        cur.fallbackColor = {0.10f, 0.90f, 0.90f, 1.0f};
        comp.setSoftwareCursor(cur);

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});
        QVERIFY(c.pointer != nullptr);

        ext_image_capture_source_v1* src =
            ext_output_image_capture_source_manager_v1_create_source(c.outputCaptureMgr, c.output);
        auto srcGuard = qScopeGuard([&]() {
            ext_image_capture_source_v1_destroy(src);
        });

        CursorSessionState curSess;
        curSess.attach(
            ext_image_copy_capture_manager_v1_create_pointer_cursor_session(c.copyCaptureMgr, src, c.pointer));
        CaptureSessionState innerSess;
        innerSess.attach(ext_image_copy_capture_cursor_session_v1_get_capture_session(curSess.cursorSession));
        pump(comp, {&c});
        QCOMPARE(curSess.enterCount, 1);
        QCOMPARE(curSess.posX, 50);
        QCOMPARE(curSess.posY, 40);
        QCOMPARE(curSess.hotX, 3);
        QCOMPARE(curSess.hotY, 5);
        QCOMPARE(innerSess.width, 16u);
        QCOMPARE(innerSess.height, 16u);

        // Wrong buffer dimensions -> BUFFER_CONSTRAINTS (non-fatal failure).
        ShmBuffer badBuf;
        QVERIFY(badBuf.create(c.shm, 32, 32, 0u, WL_SHM_FORMAT_ARGB8888));
        CaptureFrameState badFrame;
        badFrame.attach(ext_image_copy_capture_session_v1_create_frame(innerSess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(badFrame.frame, badBuf.buffer);
        ext_image_copy_capture_frame_v1_capture(badFrame.frame);
        pump(comp, {&c});
        QVERIFY(renderer.renderFrame(comp, 300, true) >= 1u);
        pump(comp, {&c});
        QVERIFY(badFrame.failed);
        QCOMPARE(badFrame.failReason,
                 static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS));
        QCOMPARE(wl_display_get_error(c.display), 0);
        badFrame.destroy();

        // Correct 16x16 cursor capture succeeds with cyan pixel.
        ShmBuffer goodBuf;
        QVERIFY(goodBuf.create(c.shm, 16, 16, 0u, WL_SHM_FORMAT_ARGB8888));
        CaptureFrameState goodFrame;
        goodFrame.attach(ext_image_copy_capture_session_v1_create_frame(innerSess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(goodFrame.frame, goodBuf.buffer);
        ext_image_copy_capture_frame_v1_capture(goodFrame.frame);
        pump(comp, {&c});
        QVERIFY(renderer.renderFrame(comp, 316, true) >= 1u);
        pump(comp, {&c});
        QVERIFY(goodFrame.ready);
        const std::uint32_t cpx = goodBuf.pixelAt(8, 8);
        QVERIFY(((cpx >> 8) & 0xFFu) > 200u);
        QVERIFY((cpx & 0xFFu) > 200u);

        // Second get_capture_session on the same cursor session -> DUPLICATE_SESSION protocol error.
        ext_image_copy_capture_session_v1* dupSess =
            ext_image_copy_capture_cursor_session_v1_get_capture_session(curSess.cursorSession);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.display), EPROTO);
        const wl_interface* dupIface = nullptr;
        const std::uint32_t dupCode = wl_display_get_protocol_error(c.display, &dupIface, nullptr);
        QCOMPARE(dupIface, &ext_image_copy_capture_cursor_session_v1_interface);
        QCOMPARE(dupCode, static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_CURSOR_SESSION_V1_ERROR_DUPLICATE_SESSION));
        if (dupSess) {
            ext_image_copy_capture_session_v1_destroy(dupSess);
        }
    }

    // 2) Protocol error matrix: INVALID_OPTION, DUPLICATE_FRAME, NO_BUFFER, INVALID_BUFFER_DAMAGE, ALREADY_CAPTURED.
    auto runProtocolError = [&](auto&& trigger, const wl_interface*& outIface, std::uint32_t& outCode) -> int {
        outIface = nullptr;
        outCode = 0;
        TestClient errClient;
        if (!errClient.connect(comp.display().socketName())) {
            return -1;
        }
        pump(comp, {&errClient});
        return trigger(errClient, outIface, outCode);
    };

    const wl_interface* errIface = nullptr;
    std::uint32_t errCode = 0;

    // INVALID_OPTION
    QCOMPARE(runProtocolError(
                 [&](TestClient& c, const wl_interface*& iface, std::uint32_t& code) {
                     ext_image_capture_source_v1* src =
                         ext_output_image_capture_source_manager_v1_create_source(c.outputCaptureMgr, c.output);
                     ext_image_copy_capture_session_v1* sess =
                         ext_image_copy_capture_manager_v1_create_session(c.copyCaptureMgr, src, 0xFFu);
                     pump(comp, {&c});
                     const int err = wl_display_get_error(c.display);
                     if (err == EPROTO) {
                         code = wl_display_get_protocol_error(c.display, &iface, nullptr);
                     }
                     ext_image_copy_capture_session_v1_destroy(sess);
                     ext_image_capture_source_v1_destroy(src);
                     return err;
                 },
                 errIface, errCode),
             EPROTO);
    QCOMPARE(errIface, &ext_image_copy_capture_manager_v1_interface);
    QCOMPARE(errCode, static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_ERROR_INVALID_OPTION));

    // DUPLICATE_FRAME
    QCOMPARE(runProtocolError(
                 [&](TestClient& c, const wl_interface*& iface, std::uint32_t& code) {
                     ext_image_capture_source_v1* src =
                         ext_output_image_capture_source_manager_v1_create_source(c.outputCaptureMgr, c.output);
                     ext_image_copy_capture_session_v1* sess =
                         ext_image_copy_capture_manager_v1_create_session(c.copyCaptureMgr, src, 0u);
                     ext_image_copy_capture_frame_v1* f1 = ext_image_copy_capture_session_v1_create_frame(sess);
                     ext_image_copy_capture_frame_v1* f2 = ext_image_copy_capture_session_v1_create_frame(sess);
                     pump(comp, {&c});
                     const int err = wl_display_get_error(c.display);
                     if (err == EPROTO) {
                         code = wl_display_get_protocol_error(c.display, &iface, nullptr);
                     }
                     ext_image_copy_capture_frame_v1_destroy(f2);
                     ext_image_copy_capture_frame_v1_destroy(f1);
                     ext_image_copy_capture_session_v1_destroy(sess);
                     ext_image_capture_source_v1_destroy(src);
                     return err;
                 },
                 errIface, errCode),
             EPROTO);
    QCOMPARE(errIface, &ext_image_copy_capture_session_v1_interface);
    QCOMPARE(errCode, static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_SESSION_V1_ERROR_DUPLICATE_FRAME));

    // NO_BUFFER
    QCOMPARE(runProtocolError(
                 [&](TestClient& c, const wl_interface*& iface, std::uint32_t& code) {
                     ext_image_capture_source_v1* src =
                         ext_output_image_capture_source_manager_v1_create_source(c.outputCaptureMgr, c.output);
                     ext_image_copy_capture_session_v1* sess =
                         ext_image_copy_capture_manager_v1_create_session(c.copyCaptureMgr, src, 0u);
                     ext_image_copy_capture_frame_v1* f = ext_image_copy_capture_session_v1_create_frame(sess);
                     ext_image_copy_capture_frame_v1_capture(f);
                     pump(comp, {&c});
                     const int err = wl_display_get_error(c.display);
                     if (err == EPROTO) {
                         code = wl_display_get_protocol_error(c.display, &iface, nullptr);
                     }
                     ext_image_copy_capture_frame_v1_destroy(f);
                     ext_image_copy_capture_session_v1_destroy(sess);
                     ext_image_capture_source_v1_destroy(src);
                     return err;
                 },
                 errIface, errCode),
             EPROTO);
    QCOMPARE(errIface, &ext_image_copy_capture_frame_v1_interface);
    QCOMPARE(errCode, static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_NO_BUFFER));

    // INVALID_BUFFER_DAMAGE
    QCOMPARE(runProtocolError(
                 [&](TestClient& c, const wl_interface*& iface, std::uint32_t& code) {
                     ext_image_capture_source_v1* src =
                         ext_output_image_capture_source_manager_v1_create_source(c.outputCaptureMgr, c.output);
                     ext_image_copy_capture_session_v1* sess =
                         ext_image_copy_capture_manager_v1_create_session(c.copyCaptureMgr, src, 0u);
                     ext_image_copy_capture_frame_v1* f = ext_image_copy_capture_session_v1_create_frame(sess);
                     ext_image_copy_capture_frame_v1_damage_buffer(f, -5, 0, 10, 10);
                     pump(comp, {&c});
                     const int err = wl_display_get_error(c.display);
                     if (err == EPROTO) {
                         code = wl_display_get_protocol_error(c.display, &iface, nullptr);
                     }
                     ext_image_copy_capture_frame_v1_destroy(f);
                     ext_image_copy_capture_session_v1_destroy(sess);
                     ext_image_capture_source_v1_destroy(src);
                     return err;
                 },
                 errIface, errCode),
             EPROTO);
    QCOMPARE(errIface, &ext_image_copy_capture_frame_v1_interface);
    QCOMPARE(errCode, static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_INVALID_BUFFER_DAMAGE));

    // ALREADY_CAPTURED
    QCOMPARE(runProtocolError(
                 [&](TestClient& c, const wl_interface*& iface, std::uint32_t& code) {
                     ext_image_capture_source_v1* src =
                         ext_output_image_capture_source_manager_v1_create_source(c.outputCaptureMgr, c.output);
                     ext_image_copy_capture_session_v1* sess =
                         ext_image_copy_capture_manager_v1_create_session(c.copyCaptureMgr, src, 0u);
                     ShmBuffer buf;
                     if (!buf.create(c.shm, 160, 120, 0u, WL_SHM_FORMAT_ARGB8888)) {
                         ext_image_copy_capture_session_v1_destroy(sess);
                         ext_image_capture_source_v1_destroy(src);
                         return -2;
                     }
                     ext_image_copy_capture_frame_v1* f = ext_image_copy_capture_session_v1_create_frame(sess);
                     ext_image_copy_capture_frame_v1_attach_buffer(f, buf.buffer);
                     ext_image_copy_capture_frame_v1_capture(f);
                     ext_image_copy_capture_frame_v1_capture(f);
                     pump(comp, {&c});
                     const int err = wl_display_get_error(c.display);
                     if (err == EPROTO) {
                         code = wl_display_get_protocol_error(c.display, &iface, nullptr);
                     }
                     ext_image_copy_capture_frame_v1_destroy(f);
                     ext_image_copy_capture_session_v1_destroy(sess);
                     ext_image_capture_source_v1_destroy(src);
                     return err;
                 },
                 errIface, errCode),
             EPROTO);
    QCOMPARE(errIface, &ext_image_copy_capture_frame_v1_interface);
    QCOMPARE(errCode, static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED));

    // 3) Sandboxed wp_security_context_v1 client must NOT see any of the 3 privileged capture managers.
    TestClient launcher;
    QVERIFY(launcher.connect(comp.display().socketName()));
    pump(comp, {&launcher});
    QVERIFY(launcher.securityCtxMgr != nullptr);

    const QString sandboxSockPath = env.dir.path() + QStringLiteral("/p13a-sandbox.sock");
    int listenFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int closePipe[2] = {-1, -1};
    auto fdGuard = qScopeGuard([&]() {
        if (listenFd >= 0) {
            ::close(listenFd);
        }
        if (closePipe[0] >= 0) {
            ::close(closePipe[0]);
        }
        if (closePipe[1] >= 0) {
            ::close(closePipe[1]);
        }
    });
    QVERIFY(listenFd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const QByteArray sockUtf8 = sandboxSockPath.toUtf8();
    QVERIFY(static_cast<std::size_t>(sockUtf8.size()) < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, sockUtf8.constData(), static_cast<std::size_t>(sockUtf8.size()) + 1);
    QCOMPARE(::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    QCOMPARE(::listen(listenFd, 4), 0);
    QCOMPARE(::pipe2(closePipe, O_CLOEXEC), 0);

    wp_security_context_v1* ctx =
        wp_security_context_manager_v1_create_listener(launcher.securityCtxMgr, listenFd, closePipe[0]);
    ::close(listenFd);
    listenFd = -1;
    ::close(closePipe[0]);
    closePipe[0] = -1;
    wp_security_context_v1_set_sandbox_engine(ctx, "flatpak");
    wp_security_context_v1_set_app_id(ctx, "org.example.SandboxedCapture");
    wp_security_context_v1_set_instance_id(ctx, "inst-13a");
    wp_security_context_v1_commit(ctx);
    wp_security_context_v1_destroy(ctx);
    pump(comp, {&launcher});

    const int sandFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    QVERIFY(sandFd >= 0);
    QCOMPARE(::connect(sandFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

    TestClient sandboxed;
    QVERIFY(sandboxed.attachDisplay(wl_display_connect_to_fd(sandFd), false));
    pump(comp, {&launcher, &sandboxed});
    QVERIFY(sandboxed.advertisedGlobals.count("wl_compositor") == 1u);
    QVERIFY(sandboxed.advertisedGlobals.count(ext_output_image_capture_source_manager_v1_interface.name) == 0u);
    QVERIFY(sandboxed.advertisedGlobals.count(ext_foreign_toplevel_image_capture_source_manager_v1_interface.name)
            == 0u);
    QVERIFY(sandboxed.advertisedGlobals.count(ext_image_copy_capture_manager_v1_interface.name) == 0u);
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
#endif
}

void Phase13aCaptureVrrTearingTest::extImageCopyCaptureSessionLockPrivacy()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(200, 150)})));
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        comp.shutdown();
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto renGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 200, 150);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    QVERIFY(client.sessionLockMgr != nullptr);

    // Map bright magenta private window and open a toplevel cursor session before locking.
    ToplevelWindow secretWin;
    QVERIFY(secretWin.mapSolid(client, comp, 100, 80, 0xFFF020F0u, "PrivateWindow", "org.example.Secret"));
    const ViewId secretVid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(secretVid, RectI{0, 0, 100, 80}));
    SoftwareCursorState cur;
    cur.visible = true;
    cur.logicalX = 25;
    cur.logicalY = 25;
    cur.width = 16;
    cur.height = 16;
    comp.setSoftwareCursor(cur);
    pump(comp, {&client});
    QVERIFY(!client.foreignHandles.empty());

    ext_image_capture_source_v1* src = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
        client.toplevelCaptureMgr, client.foreignHandles.front()->handle);
    auto srcGuard = qScopeGuard([&]() {
        ext_image_capture_source_v1_destroy(src);
    });
    CursorSessionState curSess;
    curSess.attach(
        ext_image_copy_capture_manager_v1_create_pointer_cursor_session(client.copyCaptureMgr, src, client.pointer));
    pump(comp, {&client});
    QCOMPARE(curSess.enterCount, 1);
    QCOMPARE(curSess.leaveCount, 0);

    // Lock the session via ext_session_lock_v1 -> cursor session must leave and ignore motion while locked.
    bool lockedEv = false;
    ext_session_lock_v1* lock = ext_session_lock_manager_v1_lock(client.sessionLockMgr);
    static const ext_session_lock_v1_listener kLockL = {
        .locked =
            [](void* d, ext_session_lock_v1*) {
                *static_cast<bool*>(d) = true;
            },
        .finished = [](void*, ext_session_lock_v1*) { },
    };
    ext_session_lock_v1_add_listener(lock, &kLockL, &lockedEv);
    auto lockGuard = qScopeGuard([&]() {
        if (lock) {
            ext_session_lock_v1_unlock_and_destroy(lock);
        }
    });
    pump(comp, {&client});
    QVERIFY(comp.isSessionLocked());
    QCOMPARE(curSess.leaveCount, 1);
    const int posCountAtLock = curSess.positionCount;
    cur.logicalX = 40;
    cur.logicalY = 30;
    comp.setSoftwareCursor(cur);
    pump(comp, {&client});
    QCOMPARE(curSess.positionCount, posCountAtLock);

    // Capture the foreign toplevel while locked -> must return solid black (no private pixel leak).
    CaptureSessionState sess;
    sess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, src, 0u));
    pump(comp, {&client});
    QCOMPARE(sess.width, 100u);
    QCOMPARE(sess.height, 80u);

    ShmBuffer capBuf;
    QVERIFY(capBuf.create(client.shm, 100, 80, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    CaptureFrameState frame;
    frame.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
    ext_image_copy_capture_frame_v1_attach_buffer(frame.frame, capBuf.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame.frame, 0, 0, 100, 80);
    ext_image_copy_capture_frame_v1_capture(frame.frame);
    pump(comp, {&client});
    QVERIFY(renderer.renderFrame(comp, 400, true) >= 1u);
    pump(comp, {&client});
    QVERIFY(frame.ready);

    const std::uint32_t px = capBuf.pixelAt(50, 40);
    QCOMPARE(px & 0x00FFFFFFu, 0u);
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
#endif
}

void Phase13aCaptureVrrTearingTest::wpTearingControlAndDrmAsyncVrr()
{
#ifndef PHOSPHOR_HAVE_TEARING_CONTROL
    QSKIP("tearing-control-v1 XML not available in wayland-protocols");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    // 1) Headless backend must NOT publish wp_tearing_control_manager_v1.
    {
        Compositor headlessComp;
        QVERIFY(
            headlessComp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(640, 480)})));
        QVERIFY(!headlessComp.isTearingControlPublished());

        TestClient hc;
        QVERIFY(hc.connect(headlessComp.display().socketName(), false));
        pump(headlessComp, {&hc});
        QVERIFY(hc.advertisedGlobals.count("wl_compositor") == 1u);
        QVERIFY(hc.advertisedGlobals.count(wp_tearing_control_manager_v1_interface.name) == 0u);
        headlessComp.shutdown();
    }

    // 2) Mock DRM backend with VRR + DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP publishes wp_tearing_control_manager_v1.
    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->supportsAsyncFlip = true;
    kmsState->connectors = {makeVrrConnector(10, 1u << 0)};
    kmsState->crtcs = {makeVrrCrtc(20, 0)};
    kmsState->planes = {makePrimaryPlane(30, 1u << 0)};
    auto seatState = std::make_shared<MockSeatState>();

    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(seatState);
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });

    QVERIFY(comp.isTearingControlPublished());
    const OutputId outId = comp.outputByName("DP-1");
    QVERIFY(outId.isValid());
    QVERIFY(comp.backend()->supportsVrr(outId));
    QVERIFY(comp.backend()->supportsAsyncPageFlip());

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    QVERIFY(client.tearingMgr != nullptr);
    QVERIFY(client.presentation != nullptr);

    // Map a toplevel and test double-buffered tearing hint + destroy revert.
    ToplevelWindow win;
    QVERIFY(win.mapSolid(client, comp, 1920, 1080, 0xFF3050A0u, "Game", "org.example.Game"));
    const ViewId vid = comp.views().ids().front();
    const SurfaceId surfId = comp.views().hot(vid)->surface;
    QCOMPARE(comp.surfaces().hot(surfId)->committed.tearingHint, TearingHint::Vsync);

    wp_tearing_control_v1* tc = wp_tearing_control_manager_v1_get_tearing_control(client.tearingMgr, win.surface);
    wp_tearing_control_v1_set_presentation_hint(tc, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
    pump(comp, {&client});
    // Not committed yet!
    QCOMPARE(comp.surfaces().hot(surfId)->committed.tearingHint, TearingHint::Vsync);

    wl_surface_commit(win.surface);
    pump(comp, {&client});
    QCOMPARE(comp.surfaces().hot(surfId)->committed.tearingHint, TearingHint::Async);

    // Destroy tearing control -> pending reverts to Vsync on next commit.
    wp_tearing_control_v1_destroy(tc);
    wl_surface_commit(win.surface);
    pump(comp, {&client});
    QCOMPARE(comp.surfaces().hot(surfId)->committed.tearingHint, TearingHint::Vsync);

    // Duplicate get_tearing_control on same surface -> TEARING_CONTROL_EXISTS protocol error.
    {
        TestClient dupClient;
        QVERIFY(dupClient.connect(comp.display().socketName()));
        pump(comp, {&dupClient});
        wl_surface* s = wl_compositor_create_surface(dupClient.compositor);
        wp_tearing_control_v1* t1 = wp_tearing_control_manager_v1_get_tearing_control(dupClient.tearingMgr, s);
        wp_tearing_control_v1* t2 = wp_tearing_control_manager_v1_get_tearing_control(dupClient.tearingMgr, s);
        pump(comp, {&dupClient});
        QCOMPARE(wl_display_get_error(dupClient.display), EPROTO);
        const wl_interface* dupTcIface = nullptr;
        const std::uint32_t dupTcCode = wl_display_get_protocol_error(dupClient.display, &dupTcIface, nullptr);
        QCOMPARE(dupTcIface, &wp_tearing_control_manager_v1_interface);
        QCOMPARE(dupTcCode, static_cast<std::uint32_t>(WP_TEARING_CONTROL_MANAGER_V1_ERROR_TEARING_CONTROL_EXISTS));
        wp_tearing_control_v1_destroy(t2);
        wp_tearing_control_v1_destroy(t1);
        wl_surface_destroy(s);
    }

    // Test VRR policy: Off / Fullscreen / On.
    comp.setVrrMode(VrrMode::Off);
    QVERIFY(!comp.resolveOutputAdaptiveSync(outId));
    comp.setVrrMode(VrrMode::On);
    QVERIFY(comp.resolveOutputAdaptiveSync(outId));
    comp.setVrrMode(VrrMode::Fullscreen);
    QVERIFY(!comp.resolveOutputAdaptiveSync(outId));
    QVERIFY(comp.setViewFullscreen(vid, true));
    QVERIFY(comp.resolveOutputAdaptiveSync(outId));
    comp.syncOutputsAdaptiveSync();

    // Enable tearing + ASYNC hint on the fullscreen window.
    comp.setAllowTearing(true);
    tc = wp_tearing_control_manager_v1_get_tearing_control(client.tearingMgr, win.surface);
    auto tcGuard = qScopeGuard([&]() {
        if (tc) {
            wp_tearing_control_v1_destroy(tc);
        }
    });
    wp_tearing_control_v1_set_presentation_hint(tc, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
    wl_surface_commit(win.surface);
    pump(comp, {&client});
    QVERIFY(comp.shouldAllowAsyncFlip(outId));

    // A non-fullscreen floating window stacked above the fullscreen async view must disallow composed tearing.
    {
        ToplevelWindow dialog;
        QVERIFY(dialog.mapSolid(client, comp, 400, 300, 0xFF808080u, "OverlayDialog", "org.example.Dialog"));
        const ViewId dialogVid = comp.views().ids().back();
        QVERIFY(comp.setViewGeometry(dialogVid, RectI{100, 100, 400, 300}));
        comp.raiseView(dialogVid);
        QVERIFY(!comp.shouldAllowAsyncFlip(outId));
        // A crop that leaves no part of the window on this output.
        RectI crop{1920, 0, 1920, 1080};
        const auto endOfCrop = qScopeGuard([&] {
            comp.setPlacementObserver(PlacementObserver{});
        });
        comp.setPlacementObserver(PlacementObserver{
            .userData = &crop,
            .viewCrop =
                [](void* data, ViewId) {
                    return *static_cast<const RectI*>(data);
                },
        });
        comp.applyCommits();
        QVERIFY(comp.shouldAllowAsyncFlip(outId));
        comp.setPlacementObserver(PlacementObserver{});
        comp.applyCommits();
        QVERIFY(!comp.shouldAllowAsyncFlip(outId));
        dialog.destroy();
        pump(comp, {&client});
    }
    QVERIFY(comp.shouldAllowAsyncFlip(outId));

    // Create two mock dma-buf frame descriptors and present via DrmBackend.
    auto makeDummyDmabuf = [](std::uint64_t key) {
        DmabufExportInfo f;
        f.bufferKey = key;
        f.width = 1920;
        f.height = 1080;
        f.drmFormat = DRM_FORMAT_XRGB8888;
        f.modifier = DRM_FORMAT_MOD_LINEAR;
        f.planeCount = 1;
        f.planes[0].fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        f.planes[0].stride = 1920 * 4;
        f.planes[0].offset = 0;
        return f;
    };
    DmabufExportInfo frameA = makeDummyDmabuf(1001u);
    DmabufExportInfo frameB = makeDummyDmabuf(1002u);
    auto closeFrameFds = qScopeGuard([&]() {
        if (frameA.planes[0].fd >= 0) {
            ::close(frameA.planes[0].fd);
        }
        if (frameB.planes[0].fd >= 0) {
            ::close(frameB.planes[0].fd);
        }
    });

    auto* drmBackend = static_cast<DrmBackend*>(comp.backend());
    // Frame 1: initial modeset + VRR_ENABLED=1 commits synchronously.
    kmsState->atomicCalls.clear();
    QVERIFY(drmBackend->presentDmabufFrame(outId, frameA, -1, {}, /*allowAsyncFlip=*/true));
    QVERIFY(!kmsState->atomicCalls.empty());
    bool sawVrrEnabled1 = false;
    for (const auto& u : kmsState->atomicCalls.back().updates) {
        if (u.objectId == 20u && u.propId == 2005u && u.value == 1u) {
            sawVrrEnabled1 = true;
        }
    }
    QVERIFY(sawVrrEnabled1);
    QCOMPARE(kmsState->atomicCalls.back().flags & DRM_MODE_PAGE_FLIP_ASYNC, 0u);

    // Complete initial flip.
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20u, 1000000000ULL, 1u, false, false, false});
    seatState->signalDrmEvent();
    QVERIFY(drmBackend->dispatchEvents());

    // Queue wp_presentation feedback on the fullscreen surface for the async flip.
    struct PresState
    {
        bool presented = false;
        std::uint32_t flags = 0;
    } presAsync;
    struct wp_presentation_feedback* fbAsync = wp_presentation_feedback(client.presentation, win.surface);
    static const wp_presentation_feedback_listener kPresL = {
        .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) { },
        .presented =
            [](void* d, struct wp_presentation_feedback* f, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
               std::uint32_t, std::uint32_t, std::uint32_t flags) {
                auto* ps = static_cast<PresState*>(d);
                ps->presented = true;
                ps->flags = flags;
                wp_presentation_feedback_destroy(f);
            },
        .discarded =
            [](void*, struct wp_presentation_feedback* f) {
                wp_presentation_feedback_destroy(f);
            },
    };
    wp_presentation_feedback_add_listener(fbAsync, &kPresL, &presAsync);
    wl_surface_commit(win.surface);
    pump(comp, {&client});
    comp.commitOutputFrame(outId, 1002, 2000000000ULL, false);

    // Frame 2: steady-state async flip! Must emit TEST_ONLY|ASYNC then NONBLOCK|PAGE_FLIP_EVENT|ASYNC
    // with ONLY primary-plane FB_ID (plus optional IN_FENCE_FD / FB_DAMAGE_CLIPS) per workspace#32 section 8.
    kmsState->atomicCalls.clear();
    QVERIFY(drmBackend->presentDmabufFrame(outId, frameB, -1, {}, /*allowAsyncFlip=*/true));
    QCOMPARE(kmsState->atomicCalls.size(), std::size_t{2});
    QVERIFY((kmsState->atomicCalls[0].flags & (DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_PAGE_FLIP_ASYNC))
            == (DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_PAGE_FLIP_ASYNC));
    QVERIFY((kmsState->atomicCalls[1].flags & DRM_MODE_PAGE_FLIP_ASYNC) != 0u);

    for (const auto& call : kmsState->atomicCalls) {
        QVERIFY(!call.updates.empty());
        for (const auto& u : call.updates) {
            QCOMPARE(u.objectId, 30u); // Primary plane only
            const bool allowedProp = (u.propId == 3002u || u.propId == 3012u || u.propId == 3013u);
            QVERIFY2(allowedProp,
                     qPrintable(QStringLiteral("Disallowed prop %1 in async atomic commit").arg(u.propId)));
        }
    }

    // Complete async flip -> wp_presentation must OMIT VSYNC flag.
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20u, 2000500000ULL, 2u, false, false, false});
    seatState->signalDrmEvent();
    QVERIFY(drmBackend->dispatchEvents());
    pump(comp, {&client});
    QVERIFY(presAsync.presented);
    QCOMPARE(presAsync.flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC, 0u);

    // Frame 3: driver rejects FB_DAMAGE_CLIPS in TEST_ONLY|ASYNC -> must retry without FB_DAMAGE_CLIPS and flip async!
    kmsState->rejectAsyncWithDamageClips = true;
    kmsState->atomicCalls.clear();
    OutputDamageRing::DamageList partialDmg;
    partialDmg.add(RectI{10, 10, 100, 100});
    QVERIFY(drmBackend->presentDmabufFrame(outId, frameA, -1, partialDmg, /*allowAsyncFlip=*/true));
    QCOMPARE(kmsState->atomicCalls.size(),
             std::size_t{3}); // TEST_ONLY w/ damage (rejected), retry w/o damage (ok), commit
    QVERIFY((kmsState->atomicCalls[2].flags & DRM_MODE_PAGE_FLIP_ASYNC) != 0u);
    for (const auto& u : kmsState->atomicCalls[2].updates) {
        QVERIFY(u.propId != 3013u);
    }
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20u, 2500000000ULL, 3u, false, false, false});
    seatState->signalDrmEvent();
    QVERIFY(drmBackend->dispatchEvents());
    kmsState->rejectAsyncWithDamageClips = false;

    // Frame 4: driver rejects all TEST_ONLY|ASYNC -> must fall back seamlessly to synchronous flip with VSYNC.
    PresState presFallback;
    struct wp_presentation_feedback* fbSync = wp_presentation_feedback(client.presentation, win.surface);
    wp_presentation_feedback_add_listener(fbSync, &kPresL, &presFallback);
    wl_surface_commit(win.surface);
    pump(comp, {&client});
    comp.commitOutputFrame(outId, 1002, 3000000000ULL, false);

    kmsState->rejectAsyncTestOnly = true;
    kmsState->atomicCalls.clear();
    QVERIFY(drmBackend->presentDmabufFrame(outId, frameB, -1, {}, /*allowAsyncFlip=*/true));
    QVERIFY(kmsState->atomicCalls.size() >= 2u);
    QVERIFY((kmsState->atomicCalls.front().flags & (DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_PAGE_FLIP_ASYNC))
            == (DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_PAGE_FLIP_ASYNC));
    QCOMPARE(kmsState->atomicCalls.back().flags & DRM_MODE_PAGE_FLIP_ASYNC, 0u);

    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20u, 3000000000ULL, 4u, false, false, false});
    seatState->signalDrmEvent();
    QVERIFY(drmBackend->dispatchEvents());
    pump(comp, {&client});
    QVERIFY(presFallback.presented);
    QVERIFY((presFallback.flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC) != 0u);
#endif
}

void Phase13aCaptureVrrTearingTest::displayConfigAndOutputsIpcVrrTearing()
{
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    const QString cfgPath = env.dir.path() + QStringLiteral("/config/phosphor/config.json");
    QDir().mkpath(QFileInfo(cfgPath).absolutePath());
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"json({
  "display": {
    "vrr": "fullscreen",
    "allowTearing": true
  }
})json");
    }

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(800, 600)})));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });

    PhosphorConfigManager cfg(cfgPath);
    QVERIFY(cfg.reload());
    QCOMPARE(cfg.data().vrrMode, VrrMode::Fullscreen);
    QVERIFY(cfg.data().allowTearing);
    cfg.applyTo(comp);
    QCOMPARE(comp.vrrMode(), VrrMode::Fullscreen);
    QVERIFY(comp.allowTearing());

    const QVariantMap vm = cfg.toVariantMap();
    const QVariantMap dispMap = vm.value(QStringLiteral("display")).toMap();
    QCOMPARE(dispMap.value(QStringLiteral("vrr")).toString(), QStringLiteral("fullscreen"));
    QCOMPARE(dispMap.value(QStringLiteral("allowTearing")).toBool(), true);

    OutputsIpcTarget outputsTarget(&comp, nullptr, nullptr);
    QSignalSpy changedSpy(&outputsTarget, &OutputsIpcTarget::outputChanged);
    const QVariantList list1 = outputsTarget.list();
    QCOMPARE(list1.size(), 1);
    const QVariantMap out1 = list1.first().toMap();
    QCOMPARE(out1.value(QStringLiteral("vrrMode")).toString(), QStringLiteral("fullscreen"));
    QCOMPARE(out1.value(QStringLiteral("allowTearing")).toBool(), true);
    QCOMPARE(out1.value(QStringLiteral("vrrCapable")).toBool(), false);
    QCOMPARE(out1.value(QStringLiteral("asyncPageFlip")).toBool(), false);

    comp.setVrrMode(VrrMode::On);
    QCOMPARE(changedSpy.count(), 1);
    comp.setAllowTearing(false);
    QCOMPARE(changedSpy.count(), 2);
    // Setting the same value again must not emit spurious outputChanged events.
    comp.setAllowTearing(false);
    QCOMPARE(changedSpy.count(), 2);

    // Live config reload changing vrr/allowTearing must also emit outputChanged.
    cfg.applyTo(comp);
    QCOMPARE(comp.vrrMode(), VrrMode::Fullscreen);
    QVERIFY(comp.allowTearing());
    QVERIFY(changedSpy.count() >= 4);
}

void Phase13aCaptureVrrTearingTest::redactionCoversTheShownPartOfACroppedWindow_data()
{
    QTest::addColumn<double>("scale");
    QTest::newRow("scale 1") << 1.0;
    QTest::newRow("scale 1.5, edge between two pixels") << 1.5;
}

/// A capture has no pixel of a private window, and the part that the crop cuts off is not black.
void Phase13aCaptureVrrTearingTest::redactionCoversTheShownPartOfACroppedWindow()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    QFETCH(const double, scale);
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());
    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    comp.setBackgroundColor({0.0f, 0.0f, 1.0f, 1.0f});
    OutputSpec spec = makeOutputSpec(320, 240);
    spec.scale = scale;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    const OutputId outId = comp.outputs().ids().front();
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        comp.shutdown();
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    const std::int32_t edge = 101;
    RectI crop{edge, 0, 320 - edge, 240};
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    const auto cleanup = qScopeGuard([&]() {
        comp.setPlacementObserver(PlacementObserver{});
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 320, 240);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    ToplevelWindow win;
    QVERIFY(win.mapSolid(client, comp, 120, 90, 0xFFFF0000u, "Private", "org.example.Secret"));
    const ViewId view = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(view, RectI{40, 30, 120, 90}));
    QVERIFY(comp.setViewPrivate(view, true));
    comp.setPlacementObserver(PlacementObserver{
        .userData = &crop,
        .viewCrop =
            [](void* data, ViewId) {
                return *static_cast<const RectI*>(data);
            },
    });
    comp.applyCommits();
    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blackout);
    QVERIFY(renderer.renderFrame(comp, 100, true) >= 1u);

    ext_image_capture_source_v1* const src =
        ext_output_image_capture_source_manager_v1_create_source(client.outputCaptureMgr, client.output);
    const auto srcGuard = qScopeGuard([&]() {
        ext_image_capture_source_v1_destroy(src);
    });
    CaptureSessionState sess;
    sess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, src, 0));
    pump(comp, {&client});
    QCOMPARE(sess.doneCount, 1);
    ShmBuffer buf;
    QVERIFY(buf.create(client.shm, 320, 240, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    CaptureFrameState frame;
    frame.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
    ext_image_copy_capture_frame_v1_attach_buffer(frame.frame, buf.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame.frame, 0, 0, 320, 240);
    ext_image_copy_capture_frame_v1_capture(frame.frame);
    pump(comp, {&client});
    comp.damageAllOutputs();
    QVERIFY(renderer.renderFrame(comp, 116, true) >= 1u);
    pump(comp, {&client});
    QVERIFY(frame.ready && !frame.failed);
    frame.destroy();

    for (std::int32_t y = 0; y < 240; ++y) {
        for (std::int32_t x = 0; x < 320; ++x) {
            const std::uint32_t pixel = buf.pixelAt(x, y);
            QVERIFY2(((pixel >> 16) & 0xFFu) < 8u, qPrintable(QStringLiteral("private pixel at %1,%2").arg(x).arg(y)));
        }
    }
    const auto edgePx = static_cast<std::int32_t>(std::floor(edge * scale));
    const auto rowPx = static_cast<std::int32_t>(std::lround(75 * scale));
    QCOMPARE(buf.pixelAt(edgePx + 1, rowPx), 0xFF000000u);
    QVERIFY((buf.pixelAt(edgePx - 1, rowPx) & 0xFFu) > 240u);
#endif
}

void Phase13aCaptureVrrTearingTest::extImageCopyCapturePerWindowAndPerTagRedaction()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    comp.setBackgroundColor({0.05f, 0.05f, 0.08f, 1.0f});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)})));
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
        comp.shutdown();
        QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto renGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, 320, 240);

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    QVERIFY(client.outputCaptureMgr != nullptr);
    QVERIFY(client.copyCaptureMgr != nullptr);
    QVERIFY(client.output != nullptr);

    // Map blue full-output background window, then bright red private window covering center (80..240, 60..180).
    ToplevelWindow blueWin;
    QVERIFY(blueWin.mapSolid(client, comp, 320, 240, 0xFF2060D0u, "PublicBlue", "org.example.Public"));
    const ViewId blueVid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(blueVid, RectI{0, 0, 320, 240}));

    ToplevelWindow redWin;
    QVERIFY(redWin.mapSolid(client, comp, 160, 120, 0xFFE02020u, "PrivateRed", "org.example.Secret"));
    ViewId redVid;
    for (const ViewId vid : comp.views().ids()) {
        if (vid != blueVid) {
            redVid = vid;
            break;
        }
    }
    QVERIFY(redVid.isValid());
    QVERIFY(comp.setViewGeometry(redVid, RectI{80, 60, 160, 120}));
    comp.raiseView(redVid);
    QVERIFY(comp.setViewPrivate(redVid, true));

    QVERIFY(renderer.renderFrame(comp, 100, true) >= 1u);

    // Local display must still render the red private window normally.
    QImage localImg;
    QVERIFY(renderer.captureOutput(comp, outId, localImg));
    const QColor localCenter = localImg.pixelColor(160, 120);
    QVERIFY2(localCenter.red() > 190 && localCenter.blue() < 60,
             qPrintable(QStringLiteral("Expected local red center, got RGB(%1,%2,%3)")
                            .arg(localCenter.red())
                            .arg(localCenter.green())
                            .arg(localCenter.blue())));

    ext_image_capture_source_v1* src =
        ext_output_image_capture_source_manager_v1_create_source(client.outputCaptureMgr, client.output);
    auto srcGuard = qScopeGuard([&]() {
        if (src) {
            ext_image_capture_source_v1_destroy(src);
        }
    });
    QVERIFY(src != nullptr);

    CaptureSessionState sess;
    sess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, src, 0));
    pump(comp, {&client});
    QCOMPARE(sess.doneCount, 1);

    auto captureOneFrame = [&](ShmBuffer& buf, std::uint32_t tsMs) -> bool {
        CaptureFrameState f;
        f.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(f.frame, buf.buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 320, 240);
        ext_image_copy_capture_frame_v1_capture(f.frame);
        pump(comp, {&client});
        comp.damageAllOutputs();
        if (renderer.renderFrame(comp, tsMs, true) < 1u) {
            return false;
        }
        pump(comp, {&client});
        const bool ok = !f.failed && f.ready;
        f.destroy();
        return ok;
    };

    // 1. Blackout mode: pre-fill with opaque white so unwritten or transparent pixels fail.
    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blackout);
    ShmBuffer blackoutBuf;
    QVERIFY(blackoutBuf.create(client.shm, 320, 240, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureOneFrame(blackoutBuf, 116));
    const std::uint32_t boCenter = blackoutBuf.pixelAt(160, 120);
    QCOMPARE(boCenter, 0xFF000000u);
    const std::uint32_t boCorner = blackoutBuf.pixelAt(16, 16);
    QVERIFY(static_cast<std::uint8_t>(boCorner & 0xFFu) > 180);

    // 2. Omit mode: red private window is omitted so underlying blue window shows through at (160, 120).
    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Omit);
    ShmBuffer omitBuf;
    QVERIFY(omitBuf.create(client.shm, 320, 240, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureOneFrame(omitBuf, 132));
    const std::uint32_t omCenter = omitBuf.pixelAt(160, 120);
    const std::uint8_t omR = static_cast<std::uint8_t>((omCenter >> 16) & 0xFFu);
    const std::uint8_t omB = static_cast<std::uint8_t>(omCenter & 0xFFu);
    QVERIFY2(omR < 50 && omB > 180,
             qPrintable(QStringLiteral("Expected omitted private window to reveal blue underneath, got R=%1 B=%2")
                            .arg(omR)
                            .arg(omB)));

    // 3. Per-tag privacy under Omit mode: clear per-window flag, mark tag "secret" private instead.
    QVERIFY(comp.setViewPrivate(redVid, false));
    QVERIFY(comp.addViewTag(redVid, "secret"));
    QVERIFY(comp.setTagPrivate("secret", true));
    ShmBuffer tagOmitBuf;
    QVERIFY(tagOmitBuf.create(client.shm, 320, 240, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureOneFrame(tagOmitBuf, 148));
    const std::uint32_t tagCenter = tagOmitBuf.pixelAt(160, 120);
    QVERIFY(static_cast<std::uint8_t>((tagCenter >> 16) & 0xFFu) < 50);
    QVERIFY(static_cast<std::uint8_t>(tagCenter & 0xFFu) > 180);

    // 4. DesktopPeek + Omit mode must still omit the private window cleanly without leaking red.
    comp.setDesktopPeek(true);
    ShmBuffer peekOmitBuf;
    QVERIFY(peekOmitBuf.create(client.shm, 320, 240, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureOneFrame(peekOmitBuf, 156));
    const std::uint32_t peekCenter = peekOmitBuf.pixelAt(160, 120);
    QVERIFY(static_cast<std::uint8_t>((peekCenter >> 16) & 0xFFu) < 60);
    comp.setDesktopPeek(false);

    // 5. Blur mode: paint alternating 4px red/green stripes into redWin so blur mixes R and G to mid-range.
    {
        auto* px = reinterpret_cast<std::uint32_t*>(redWin.shmBuf.data);
        for (std::int32_t y = 0; y < redWin.shmBuf.height; ++y) {
            for (std::int32_t x = 0; x < redWin.shmBuf.width; ++x) {
                px[static_cast<std::size_t>(y) * static_cast<std::size_t>(redWin.shmBuf.width)
                   + static_cast<std::size_t>(x)] = ((x / 4) % 2 == 0) ? 0xFFE02020u : 0xFF20E020u;
            }
        }
        wl_surface_attach(redWin.surface, redWin.shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(redWin.surface, 0, 0, redWin.shmBuf.width, redWin.shmBuf.height);
        wl_surface_commit(redWin.surface);
        pump(comp, {&client});
        QVERIFY(renderer.renderFrame(comp, 160, true) >= 1u);
        QImage stripedLocal;
        QVERIFY(renderer.captureOutput(comp, outId, stripedLocal));
        // Verify sharp local stripe contrast before testing blur.
        QVERIFY(stripedLocal.pixelColor(81, 120).red() > 190 && stripedLocal.pixelColor(81, 120).green() < 60);
        QVERIFY(stripedLocal.pixelColor(85, 120).green() > 190 && stripedLocal.pixelColor(85, 120).red() < 60);
    }
    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blur);
    ShmBuffer blurBuf;
    QVERIFY(blurBuf.create(client.shm, 320, 240, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureOneFrame(blurBuf, 164));
    const std::uint32_t blCenter = blurBuf.pixelAt(160, 120);
    const std::uint8_t blA = static_cast<std::uint8_t>((blCenter >> 24) & 0xFFu);
    const std::uint8_t blR = static_cast<std::uint8_t>((blCenter >> 16) & 0xFFu);
    const std::uint8_t blG = static_cast<std::uint8_t>((blCenter >> 8) & 0xFFu);
    const std::uint8_t blB = static_cast<std::uint8_t>(blCenter & 0xFFu);
    QCOMPARE(blA, std::uint8_t{0xFFu});
    QVERIFY2(blR > 70 && blR < 180 && blG > 70 && blG < 180 && blB < 80,
             qPrintable(QStringLiteral("Expected blurred red/green mix, got RGBA(%1,%2,%3,%4)")
                            .arg(blR)
                            .arg(blG)
                            .arg(blB)
                            .arg(blA)));
    const std::uint32_t blCorner = blurBuf.pixelAt(16, 16);
    QVERIFY(static_cast<std::uint8_t>(blCorner & 0xFFu) > 180);

    // 6. Private PiP portal mirroring a private window on another workspace is redacted in Output capture.
    const WorkspaceId ws2 = comp.createWorkspace("HiddenWS");
    QVERIFY(comp.moveViewToWorkspace(redVid, ws2));
    const std::uint64_t portalId = comp.createPortalMirror(redVid, RectI{80, 60, 160, 120});
    QVERIFY(portalId != 0);
    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blackout);
    ShmBuffer portalBoBuf;
    QVERIFY(portalBoBuf.create(client.shm, 320, 240, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureOneFrame(portalBoBuf, 176));
    QCOMPARE(portalBoBuf.pixelAt(160, 120), 0xFF000000u);
    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Omit);
    ShmBuffer portalOmBuf;
    QVERIFY(portalOmBuf.create(client.shm, 320, 240, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureOneFrame(portalOmBuf, 184));
    QVERIFY(static_cast<std::uint8_t>(portalOmBuf.pixelAt(160, 120) & 0xFFu) > 180);
    QVERIFY(comp.removePortalMirror(portalId));
    QVERIFY(comp.moveViewToWorkspace(redVid, comp.activeWorkspace()));

    // 7. SourceKind::Toplevel capture redaction for Blackout, Omit, Blur, and session-lock override.
    QVERIFY(client.toplevelCaptureMgr != nullptr);
    ext_foreign_toplevel_handle_v1* redForeign = nullptr;
    for (const auto& rec : client.foreignHandles) {
        if (rec->appId == "org.example.Secret") {
            redForeign = rec->handle;
            break;
        }
    }
    QVERIFY(redForeign != nullptr);
    ext_image_capture_source_v1* tlSrc =
        ext_foreign_toplevel_image_capture_source_manager_v1_create_source(client.toplevelCaptureMgr, redForeign);
    auto tlSrcGuard = qScopeGuard([&]() {
        if (tlSrc) {
            ext_image_capture_source_v1_destroy(tlSrc);
        }
    });
    QVERIFY(tlSrc != nullptr);
    CaptureSessionState tlSess;
    tlSess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, tlSrc, 0));
    pump(comp, {&client});
    QCOMPARE(tlSess.doneCount, 1);

    auto captureToplevelFrame = [&](ShmBuffer& buf, std::uint32_t tsMs) -> bool {
        CaptureFrameState f;
        f.attach(ext_image_copy_capture_session_v1_create_frame(tlSess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(f.frame, buf.buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 160, 120);
        ext_image_copy_capture_frame_v1_capture(f.frame);
        pump(comp, {&client});
        comp.damageAllOutputs();
        if (renderer.renderFrame(comp, tsMs, true) < 1u) {
            return false;
        }
        pump(comp, {&client});
        const bool ok = !f.failed && f.ready;
        f.destroy();
        return ok;
    };

    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blackout);
    ShmBuffer tlBoBuf;
    QVERIFY(tlBoBuf.create(client.shm, 160, 120, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureToplevelFrame(tlBoBuf, 196));
    QCOMPARE(tlBoBuf.pixelAt(80, 60), 0xFF000000u);

    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Omit);
    ShmBuffer tlOmBuf;
    QVERIFY(tlOmBuf.create(client.shm, 160, 120, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureToplevelFrame(tlOmBuf, 204));
    QCOMPARE(tlOmBuf.pixelAt(80, 60), 0xFF000000u);

    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blur);
    ShmBuffer tlBlBuf;
    QVERIFY(tlBlBuf.create(client.shm, 160, 120, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureToplevelFrame(tlBlBuf, 212));
    const std::uint32_t tlBlPx = tlBlBuf.pixelAt(80, 60);
    const std::uint8_t tlR = static_cast<std::uint8_t>((tlBlPx >> 16) & 0xFFu);
    const std::uint8_t tlG = static_cast<std::uint8_t>((tlBlPx >> 8) & 0xFFu);
    QCOMPARE(static_cast<std::uint8_t>((tlBlPx >> 24) & 0xFFu), std::uint8_t{0xFFu});
    QVERIFY2(tlR > 70 && tlR < 180 && tlG > 70 && tlG < 180,
             qPrintable(QStringLiteral("Expected blurred toplevel stripes, got R=%1 G=%2").arg(tlR).arg(tlG)));

    // Session lock overrides Blur to solid blackout.
    comp.setSessionLocked(true);
    ShmBuffer tlLockBuf;
    QVERIFY(tlLockBuf.create(client.shm, 160, 120, 0xFFFFFFFFu, WL_SHM_FORMAT_ARGB8888));
    QVERIFY(captureToplevelFrame(tlLockBuf, 220));
    QCOMPARE(tlLockBuf.pixelAt(80, 60), 0xFF000000u);
    comp.setSessionLocked(false);

    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
#endif
}

void Phase13aCaptureVrrTearingTest::extImageCopyCaptureDmabufConstraintsAndMockDispatch()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    struct MockCaptureState
    {
        int outputRgbaCalls = 0;
        int outputDmabufCalls = 0;
        int viewDmabufCalls = 0;
        int cursorDmabufCalls = 0;
        bool lastPaintCursors = false;
        std::uint32_t lastDrmFormat = 0;
        std::uint64_t lastModifier = 0;
        std::int32_t lastWidth = 0;
        std::int32_t lastHeight = 0;
        bool lastFullBlackout = false;
        bool lastBlur = false;
        std::size_t lastRedactionRectCount = 0;
        CaptureDmabufResult nextResult = CaptureDmabufResult::Ok;
    } mock;

    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)})));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    const dev_t fakeDev = makedev(226, 128);
    constexpr std::uint64_t kExtraMod = 0x0100000000000001ULL;
    constexpr std::uint64_t kUnsupportedMod = 0x0100000000009999ULL;

    // Publish a superset of formats on zwp_linux_dmabuf_v1 so the client creates both
    // supported and unsupported capture buffers without a protocol error.
    const std::vector<DrmFormatModifier> wlDmabufFormats = {
        DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
        DrmFormatModifier{DRM_FORMAT_ARGB8888, kExtraMod},
        DrmFormatModifier{DRM_FORMAT_ARGB8888, kUnsupportedMod},
        DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
        DrmFormatModifier{DRM_FORMAT_ABGR8888, DRM_FORMAT_MOD_LINEAR},
    };
    comp.setDmabufConfig(fakeDev, {}, wlDmabufFormats, DmabufBackendHooks{});

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    QVERIFY(client.outputCaptureMgr != nullptr);
    QVERIFY(client.toplevelCaptureMgr != nullptr);
    QVERIFY(client.copyCaptureMgr != nullptr);
    QVERIFY(client.dmabuf != nullptr);
    QVERIFY(client.output != nullptr);
    QVERIFY(client.pointer != nullptr);

    ext_image_capture_source_v1* outSrc =
        ext_output_image_capture_source_manager_v1_create_source(client.outputCaptureMgr, client.output);
    auto outSrcGuard = qScopeGuard([&]() {
        if (outSrc) {
            ext_image_capture_source_v1_destroy(outSrc);
        }
    });
    QVERIFY(outSrc != nullptr);

    // 1. Without capture DMA-BUF config or hooks, session omits dmabuf_device and dmabuf_format.
    CaptureSessionState sess;
    sess.attach(ext_image_copy_capture_manager_v1_create_session(
        client.copyCaptureMgr, outSrc, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS));
    pump(comp, {&client});
    QCOMPARE(sess.doneCount, 1);
    QCOMPARE(sess.width, 320u);
    QCOMPARE(sess.height, 240u);
    QVERIFY(!sess.hasDmabufDevice);
    QVERIFY(sess.dmabufFormats.empty());
    QVERIFY(std::find(sess.shmFormats.begin(), sess.shmFormats.end(), WL_SHM_FORMAT_ARGB8888) != sess.shmFormats.end());
    QVERIFY(std::find(sess.shmFormats.begin(), sess.shmFormats.end(), WL_SHM_FORMAT_XRGB8888) != sess.shmFormats.end());

    // 2. Configuring capture DMA-BUF formats without DMA-BUF hooks must still omit dmabuf events.
    const std::vector<DrmFormatModifier> captureDmabufFormats = {
        DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
        DrmFormatModifier{DRM_FORMAT_ARGB8888, kExtraMod},
        DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
    };
    sess.clearPendingConstraints();
    comp.setImageCaptureDmabufConfig(fakeDev, captureDmabufFormats);
    pump(comp, {&client});
    QVERIFY(!sess.hasDmabufDevice);
    QVERIFY(sess.dmabufFormats.empty());

    // 3. Attaching DMA-BUF hooks re-emits constraints with dmabuf_device, dmabuf_format, and shm_format.
    ImageCaptureHooks hooks;
    hooks.userData = &mock;
    hooks.captureOutputRgba = [](void* ud, OutputId, bool, std::uint8_t* dst, std::int32_t w, std::int32_t h,
                                 std::int32_t stride) -> bool {
        auto* st = static_cast<MockCaptureState*>(ud);
        ++st->outputRgbaCalls;
        for (std::int32_t y = 0; y < h; ++y) {
            std::memset(dst + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride), 0x80,
                        static_cast<std::size_t>(w) * 4u);
        }
        return true;
    };
    hooks.captureOutputDmabuf = [](void* ud, OutputId, bool paintCursors, BufferId, const ClientDmabufDesc& desc,
                                   const ImageCaptureDmabufRedaction& redaction) -> CaptureDmabufResult {
        auto* st = static_cast<MockCaptureState*>(ud);
        ++st->outputDmabufCalls;
        st->lastPaintCursors = paintCursors;
        st->lastDrmFormat = desc.drmFormat;
        st->lastModifier = desc.modifier;
        st->lastWidth = desc.width;
        st->lastHeight = desc.height;
        st->lastFullBlackout = redaction.fullBlackout;
        st->lastBlur = redaction.blur;
        st->lastRedactionRectCount = redaction.rectCount;
        return st->nextResult;
    };
    hooks.captureViewDmabuf = [](void* ud, ViewId, BufferId, const ClientDmabufDesc& desc,
                                 const ImageCaptureDmabufRedaction& redaction) -> CaptureDmabufResult {
        auto* st = static_cast<MockCaptureState*>(ud);
        ++st->viewDmabufCalls;
        st->lastDrmFormat = desc.drmFormat;
        st->lastModifier = desc.modifier;
        st->lastWidth = desc.width;
        st->lastHeight = desc.height;
        st->lastFullBlackout = redaction.fullBlackout;
        st->lastBlur = redaction.blur;
        st->lastRedactionRectCount = redaction.rectCount;
        return st->nextResult;
    };
    hooks.captureCursorDmabuf = [](void* ud, BufferId, const ClientDmabufDesc& desc) -> CaptureDmabufResult {
        auto* st = static_cast<MockCaptureState*>(ud);
        ++st->cursorDmabufCalls;
        st->lastDrmFormat = desc.drmFormat;
        st->lastWidth = desc.width;
        st->lastHeight = desc.height;
        return st->nextResult;
    };

    const int doneBeforeHooks = sess.doneCount;
    sess.clearPendingConstraints();
    comp.setImageCaptureHooks(hooks);
    auto hooksGuard = qScopeGuard([&]() {
        comp.setImageCaptureHooks(ImageCaptureHooks{});
    });
    pump(comp, {&client});
    QVERIFY(sess.doneCount > doneBeforeHooks);
    QVERIFY(sess.hasDmabufDevice);
    QCOMPARE(sess.dmabufDevice, fakeDev);
    QCOMPARE(sess.dmabufFormats.size(), std::size_t{2});
    QVERIFY(sess.dmabufFormats.contains(DRM_FORMAT_ARGB8888));
    QCOMPARE(sess.dmabufFormats[DRM_FORMAT_ARGB8888].size(), std::size_t{2});
    QCOMPARE(sess.dmabufFormats[DRM_FORMAT_ARGB8888][0], static_cast<std::uint64_t>(DRM_FORMAT_MOD_LINEAR));
    QCOMPARE(sess.dmabufFormats[DRM_FORMAT_ARGB8888][1], kExtraMod);
    QVERIFY(sess.dmabufFormats.contains(DRM_FORMAT_XRGB8888));
    QCOMPARE(sess.dmabufFormats[DRM_FORMAT_XRGB8888].size(), std::size_t{1});
    QCOMPARE(sess.dmabufFormats[DRM_FORMAT_XRGB8888][0], static_cast<std::uint64_t>(DRM_FORMAT_MOD_LINEAR));
    QVERIFY(std::find(sess.shmFormats.begin(), sess.shmFormats.end(), WL_SHM_FORMAT_ARGB8888) != sess.shmFormats.end());

    // Helper to create a mock zwp_linux_dmabuf_v1 wl_buffer backed by a memfd.
    auto makeMockDmabuf = [&](std::int32_t w, std::int32_t h, std::uint32_t stride, std::uint32_t drmFmt,
                              std::uint64_t mod, std::uint32_t flags = 0) -> wl_buffer* {
        const std::size_t byteSize = std::max<std::size_t>(4096, static_cast<std::size_t>(stride) * h);
        const int fd = ::memfd_create("phosphor-mock-cap-dmabuf", MFD_CLOEXEC);
        if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(byteSize)) != 0) {
            if (fd >= 0) {
                ::close(fd);
            }
            return nullptr;
        }
        zwp_linux_buffer_params_v1* params = zwp_linux_dmabuf_v1_create_params(client.dmabuf);
        zwp_linux_buffer_params_v1_add(params, fd, 0, 0, stride, static_cast<std::uint32_t>(mod >> 32),
                                       static_cast<std::uint32_t>(mod & 0xFFFFFFFFu));
        wl_buffer* buf = zwp_linux_buffer_params_v1_create_immed(params, w, h, drmFmt, flags);
        zwp_linux_buffer_params_v1_destroy(params);
        ::close(fd);
        return buf;
    };

    struct DmabufFailOutcome
    {
        bool hadBuffer = false;
        bool failed = false;
        bool ready = false;
        std::uint32_t reason = 0;
    };
    auto runDmabufFailCapture = [&](wl_buffer* buf) -> DmabufFailOutcome {
        DmabufFailOutcome out;
        if (!buf) {
            return out;
        }
        out.hadBuffer = true;
        CaptureFrameState f;
        f.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(f.frame, buf);
        ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 320, 240);
        ext_image_copy_capture_frame_v1_capture(f.frame);
        pump(comp, {&client});
        comp.fulfillPendingImageCaptures(1'000'000'000ULL);
        pump(comp, {&client});
        out.failed = f.failed;
        out.ready = f.ready;
        out.reason = f.failReason;
        f.destroy();
        wl_buffer_destroy(buf);
        pump(comp, {&client});
        return out;
    };

    // 4. Constraint validation errors return BUFFER_CONSTRAINTS without disconnecting client.
    // 4a. Wrong dimensions.
    {
        const DmabufFailOutcome out =
            runDmabufFailCapture(makeMockDmabuf(160, 120, 160 * 4, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
        QVERIFY(out.hadBuffer);
        QVERIFY(out.failed);
        QVERIFY(!out.ready);
        QCOMPARE(out.reason, std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});
    }
    // 4b. Format not advertised for capture (ABGR8888 is in wl_dmabuf but not in capture formats).
    {
        const DmabufFailOutcome out =
            runDmabufFailCapture(makeMockDmabuf(320, 240, 320 * 4, DRM_FORMAT_ABGR8888, DRM_FORMAT_MOD_LINEAR));
        QVERIFY(out.hadBuffer);
        QVERIFY(out.failed);
        QVERIFY(!out.ready);
        QCOMPARE(out.reason, std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});
    }
    // 4c. Modifier not advertised for capture.
    {
        const DmabufFailOutcome out =
            runDmabufFailCapture(makeMockDmabuf(320, 240, 320 * 4, DRM_FORMAT_ARGB8888, kUnsupportedMod));
        QVERIFY(out.hadBuffer);
        QVERIFY(out.failed);
        QVERIFY(!out.ready);
        QCOMPARE(out.reason, std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});
    }
    // 4d. Unsupported Y_INVERT flag.
    {
        const DmabufFailOutcome out = runDmabufFailCapture(makeMockDmabuf(
            320, 240, 320 * 4, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR, ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT));
        QVERIFY(out.hadBuffer);
        QVERIFY(out.failed);
        QVERIFY(!out.ready);
        QCOMPARE(out.reason, std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});
    }
    // 4e. Stride smaller than width * 4 for linear 32bpp format.
    {
        const DmabufFailOutcome out =
            runDmabufFailCapture(makeMockDmabuf(320, 240, 320 * 2, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
        QVERIFY(out.hadBuffer);
        QVERIFY(out.failed);
        QVERIFY(!out.ready);
        QCOMPARE(out.reason, std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});
    }
    // 4f. Closed/invalid plane fd on an already-created buffer returns BUFFER_CONSTRAINTS.
    {
        wl_buffer* closedFdBuf = makeMockDmabuf(320, 240, 320 * 4, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
        QVERIFY(closedFdBuf != nullptr);
        pump(comp, {&client});
        bool invalidatedFd = false;
        for (const BufferId bid : comp.buffers().ids()) {
            if (BufferCold* const bc = comp.buffers().cold(bid);
                bc && bc->dmabuf.planeCount == 1 && bc->dmabuf.planes[0].fd >= 0) {
                ::close(bc->dmabuf.planes[0].fd);
                bc->dmabuf.planes[0].fd = -1;
                invalidatedFd = true;
                break;
            }
        }
        QVERIFY(invalidatedFd);
        const DmabufFailOutcome out = runDmabufFailCapture(closedFdBuf);
        QVERIFY(out.hadBuffer);
        QVERIFY(out.failed);
        QVERIFY(!out.ready);
        QCOMPARE(out.reason, std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});
    }
    QCOMPARE(mock.outputDmabufCalls, 0);
    QCOMPARE(wl_display_get_error(client.display), 0);

    // 5. Hook-reported BufferConstraints and Failed error reasons propagate cleanly.
    mock.nextResult = CaptureDmabufResult::BufferConstraints;
    {
        const DmabufFailOutcome out =
            runDmabufFailCapture(makeMockDmabuf(320, 240, 320 * 4, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
        QVERIFY(out.hadBuffer);
        QVERIFY(out.failed);
        QVERIFY(!out.ready);
        QCOMPARE(out.reason, std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});
    }
    QCOMPARE(mock.outputDmabufCalls, 1);

    mock.nextResult = CaptureDmabufResult::Failed;
    {
        const DmabufFailOutcome out =
            runDmabufFailCapture(makeMockDmabuf(320, 240, 320 * 4, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
        QVERIFY(out.hadBuffer);
        QVERIFY(out.failed);
        QVERIFY(!out.ready);
        QCOMPARE(out.reason, std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN});
    }
    QCOMPARE(mock.outputDmabufCalls, 2);
    mock.nextResult = CaptureDmabufResult::Ok;

    // 6. Valid Output DMA-BUF capture succeeds without invoking SHM readback hook.
    {
        wl_buffer* okBuf = makeMockDmabuf(320, 240, 320 * 4, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR);
        QVERIFY(okBuf != nullptr);
        CaptureFrameState f;
        f.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(f.frame, okBuf);
        ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 320, 240);
        ext_image_copy_capture_frame_v1_capture(f.frame);
        pump(comp, {&client});
        comp.fulfillPendingImageCaptures(2'500'000'000ULL);
        pump(comp, {&client});
        QVERIFY(!f.failed);
        QVERIFY(f.ready);
        QVERIFY(f.hasTransform);
        QVERIFY(f.hasPresentationTime);
        QCOMPARE(f.presentSec, std::uint64_t{2});
        QCOMPARE(f.presentNsec, std::uint32_t{500'000'000});
        QCOMPARE(mock.outputDmabufCalls, 3);
        QCOMPARE(mock.outputRgbaCalls, 0);
        QVERIFY(mock.lastPaintCursors);
        QCOMPARE(mock.lastDrmFormat, static_cast<std::uint32_t>(DRM_FORMAT_XRGB8888));
        QCOMPARE(mock.lastModifier, static_cast<std::uint64_t>(DRM_FORMAT_MOD_LINEAR));
        QCOMPARE(mock.lastWidth, 320);
        QCOMPARE(mock.lastHeight, 240);
        f.destroy();
        wl_buffer_destroy(okBuf);
        pump(comp, {&client});
    }

    // 7. SHM capture still works on the same session alongside DMA-BUF.
    {
        ShmBuffer shmBuf;
        QVERIFY(shmBuf.create(client.shm, 320, 240, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
        CaptureFrameState f;
        f.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(f.frame, shmBuf.buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 320, 240);
        ext_image_copy_capture_frame_v1_capture(f.frame);
        pump(comp, {&client});
        QVERIFY(outId.isValid());
        comp.damageAllOutputs();
        comp.fulfillPendingImageCaptures(3'000'000'000ULL);
        pump(comp, {&client});
        QVERIFY(!f.failed);
        QVERIFY(f.ready);
        QCOMPARE(mock.outputRgbaCalls, 1);
        QCOMPARE(mock.outputDmabufCalls, 3);
        f.destroy();
    }

    // 8. Toplevel DMA-BUF capture dispatches normal, private blur, and locked redaction flags.
    ToplevelWindow win;
    QVERIFY(win.mapSolid(client, comp, 128, 96, 0xFF336699u, "MockDmaWin", "org.example.MockDma"));
    pump(comp, {&client});
    QVERIFY(!comp.views().ids().empty());
    const ViewId winVid = comp.views().ids().front();
    QVERIFY(!client.foreignHandles.empty());
    ext_image_capture_source_v1* tlSrc = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
        client.toplevelCaptureMgr, client.foreignHandles.front()->handle);
    auto tlSrcGuard = qScopeGuard([&]() {
        if (tlSrc) {
            ext_image_capture_source_v1_destroy(tlSrc);
        }
    });
    QVERIFY(tlSrc != nullptr);
    CaptureSessionState tlSess;
    tlSess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, tlSrc, 0));
    pump(comp, {&client});
    QCOMPARE(tlSess.doneCount, 1);
    QVERIFY(tlSess.hasDmabufDevice);
    QCOMPARE(tlSess.dmabufDevice, fakeDev);

    {
        wl_buffer* tlBuf = makeMockDmabuf(128, 96, 128 * 4, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
        QVERIFY(tlBuf != nullptr);
        auto tlBufGuard = qScopeGuard([&]() {
            wl_buffer_destroy(tlBuf);
            pump(comp, {&client});
        });

        // 8a. Normal toplevel capture passes no redaction flags.
        {
            CaptureFrameState f;
            f.attach(ext_image_copy_capture_session_v1_create_frame(tlSess.session));
            ext_image_copy_capture_frame_v1_attach_buffer(f.frame, tlBuf);
            ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 128, 96);
            ext_image_copy_capture_frame_v1_capture(f.frame);
            pump(comp, {&client});
            comp.fulfillPendingImageCaptures(4'000'000'000ULL);
            pump(comp, {&client});
            QVERIFY(!f.failed);
            QVERIFY(f.ready);
            QCOMPARE(mock.viewDmabufCalls, 1);
            QVERIFY(!mock.lastFullBlackout);
            QVERIFY(!mock.lastBlur);
            QCOMPARE(mock.lastRedactionRectCount, std::size_t{0});
            f.destroy();
        }

        // 8b. Private toplevel in Blur mode passes blur flag and one redaction rect.
        QVERIFY(comp.setViewPrivate(winVid, true));
        comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blur);
        wl_surface_damage_buffer(win.surface, 0, 0, 128, 96);
        wl_surface_commit(win.surface);
        pump(comp, {&client});
        {
            CaptureFrameState f;
            f.attach(ext_image_copy_capture_session_v1_create_frame(tlSess.session));
            ext_image_copy_capture_frame_v1_attach_buffer(f.frame, tlBuf);
            ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 128, 96);
            ext_image_copy_capture_frame_v1_capture(f.frame);
            pump(comp, {&client});
            comp.fulfillPendingImageCaptures(4'500'000'000ULL);
            pump(comp, {&client});
            QVERIFY(!f.failed);
            QVERIFY(f.ready);
            QCOMPARE(mock.viewDmabufCalls, 2);
            QVERIFY(!mock.lastFullBlackout);
            QVERIFY(mock.lastBlur);
            QCOMPARE(mock.lastRedactionRectCount, std::size_t{1});
            f.destroy();
        }

        // 8c. Session lock overrides Blur to fullBlackout.
        comp.setSessionLocked(true);
        wl_surface_damage_buffer(win.surface, 0, 0, 128, 96);
        wl_surface_commit(win.surface);
        pump(comp, {&client});
        {
            CaptureFrameState f;
            f.attach(ext_image_copy_capture_session_v1_create_frame(tlSess.session));
            ext_image_copy_capture_frame_v1_attach_buffer(f.frame, tlBuf);
            ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 128, 96);
            ext_image_copy_capture_frame_v1_capture(f.frame);
            pump(comp, {&client});
            comp.fulfillPendingImageCaptures(4'800'000'000ULL);
            pump(comp, {&client});
            QVERIFY(!f.failed);
            QVERIFY(f.ready);
            QCOMPARE(mock.viewDmabufCalls, 3);
            QVERIFY(mock.lastFullBlackout);
            QVERIFY(!mock.lastBlur);
            QCOMPARE(mock.lastRedactionRectCount, std::size_t{0});
            f.destroy();
        }
        comp.setSessionLocked(false);
        QVERIFY(comp.setViewPrivate(winVid, false));
    }

    // 9. Cursor DMA-BUF capture dispatches to captureCursorDmabuf.
    CursorSessionState curCs;
    curCs.attach(
        ext_image_copy_capture_manager_v1_create_pointer_cursor_session(client.copyCaptureMgr, outSrc, client.pointer));
    CaptureSessionState curSess;
    curSess.attach(ext_image_copy_capture_cursor_session_v1_get_capture_session(curCs.cursorSession));
    pump(comp, {&client});
    QCOMPARE(curSess.doneCount, 1);
    QVERIFY(curSess.hasDmabufDevice);
    {
        wl_buffer* curBuf =
            makeMockDmabuf(static_cast<std::int32_t>(curSess.width), static_cast<std::int32_t>(curSess.height),
                           curSess.width * 4u, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
        QVERIFY(curBuf != nullptr);
        CaptureFrameState f;
        f.attach(ext_image_copy_capture_session_v1_create_frame(curSess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(f.frame, curBuf);
        ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, static_cast<std::int32_t>(curSess.width),
                                                      static_cast<std::int32_t>(curSess.height));
        ext_image_copy_capture_frame_v1_capture(f.frame);
        pump(comp, {&client});
        comp.fulfillPendingImageCaptures(5'000'000'000ULL);
        pump(comp, {&client});
        QVERIFY(!f.failed);
        QVERIFY(f.ready);
        QCOMPARE(mock.cursorDmabufCalls, 1);
        f.destroy();
        wl_buffer_destroy(curBuf);
        pump(comp, {&client});
    }

    // 10. Clearing capture DMA-BUF config drops constraints and fails idle pending DMA-BUF frames immediately.
    {
        wl_buffer* idleBuf = makeMockDmabuf(320, 240, 320 * 4, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
        QVERIFY(idleBuf != nullptr);
        CaptureFrameState idleFrame;
        idleFrame.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(idleFrame.frame, idleBuf);
        ext_image_copy_capture_frame_v1_damage_buffer(idleFrame.frame, 0, 0, 320, 240);
        ext_image_copy_capture_frame_v1_capture(idleFrame.frame);
        pump(comp, {&client});
        QVERIFY(!idleFrame.failed);
        QVERIFY(!idleFrame.ready);

        const int doneBeforeClear = sess.doneCount;
        sess.clearPendingConstraints();
        comp.setImageCaptureDmabufConfig(0, {});
        pump(comp, {&client});
        QVERIFY(sess.doneCount > doneBeforeClear);
        QVERIFY(!sess.hasDmabufDevice);
        QVERIFY(sess.dmabufFormats.empty());
        QVERIFY(idleFrame.failed);
        QVERIFY(!idleFrame.ready);
        QCOMPARE(idleFrame.failReason,
                 std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});

        idleFrame.destroy();
        wl_buffer_destroy(idleBuf);
        pump(comp, {&client});
    }

    // 11. Changing the DMA-BUF device or clearing captureOutputDmabuf fails idle pending frames immediately.
    {
        sess.clearPendingConstraints();
        comp.setImageCaptureDmabufConfig(fakeDev, captureDmabufFormats);
        pump(comp, {&client});
        QVERIFY(sess.hasDmabufDevice);
        QCOMPARE(sess.dmabufDevice, fakeDev);

        wl_buffer* devIdleBuf = makeMockDmabuf(320, 240, 320 * 4, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
        QVERIFY(devIdleBuf != nullptr);
        CaptureFrameState devIdleFrame;
        devIdleFrame.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(devIdleFrame.frame, devIdleBuf);
        ext_image_copy_capture_frame_v1_damage_buffer(devIdleFrame.frame, 0, 0, 320, 240);
        ext_image_copy_capture_frame_v1_capture(devIdleFrame.frame);
        pump(comp, {&client});
        QVERIFY(!devIdleFrame.failed);
        QVERIFY(!devIdleFrame.ready);

        const dev_t nextDev = makedev(226, 129);
        const int doneBeforeDevChange = sess.doneCount;
        sess.clearPendingConstraints();
        comp.setImageCaptureDmabufConfig(nextDev, captureDmabufFormats);
        pump(comp, {&client});
        QVERIFY(sess.doneCount > doneBeforeDevChange);
        QVERIFY(sess.hasDmabufDevice);
        QCOMPARE(sess.dmabufDevice, nextDev);
        QVERIFY(devIdleFrame.failed);
        QVERIFY(!devIdleFrame.ready);
        QCOMPARE(devIdleFrame.failReason,
                 std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});
        devIdleFrame.destroy();
        wl_buffer_destroy(devIdleBuf);
        pump(comp, {&client});

        wl_buffer* hookIdleBuf = makeMockDmabuf(320, 240, 320 * 4, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
        QVERIFY(hookIdleBuf != nullptr);
        CaptureFrameState hookIdleFrame;
        hookIdleFrame.attach(ext_image_copy_capture_session_v1_create_frame(sess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(hookIdleFrame.frame, hookIdleBuf);
        ext_image_copy_capture_frame_v1_damage_buffer(hookIdleFrame.frame, 0, 0, 320, 240);
        ext_image_copy_capture_frame_v1_capture(hookIdleFrame.frame);
        pump(comp, {&client});
        QVERIFY(!hookIdleFrame.failed);
        QVERIFY(!hookIdleFrame.ready);

        const int doneBeforeHookClear = sess.doneCount;
        sess.clearPendingConstraints();
        hooks.captureOutputDmabuf = nullptr;
        comp.setImageCaptureHooks(hooks);
        pump(comp, {&client});
        QVERIFY(sess.doneCount > doneBeforeHookClear);
        QVERIFY(!sess.hasDmabufDevice);
        QVERIFY(sess.dmabufFormats.empty());
        QVERIFY(hookIdleFrame.failed);
        QVERIFY(!hookIdleFrame.ready);
        QCOMPARE(hookIdleFrame.failReason,
                 std::uint32_t{EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS});
        hookIdleFrame.destroy();
        wl_buffer_destroy(hookIdleBuf);
        pump(comp, {&client});
    }
#endif
}

void Phase13aCaptureVrrTearingTest::extImageCopyCaptureDmabufVulkanEndToEnd()
{
#ifndef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    QSKIP("ext-image-copy-capture-v1 XML not available in wayland-protocols");
#else
    ScopedTestEnv env;
    QVERIFY(env.dir.isValid());

    // 1. Verify QRhi::Null and software/headless Vulkan without DRM node omit dmabuf_device / dmabuf_format cleanly.
    {
        Compositor nullComp;
        nullComp.setDecorationMode(DecorationMode::ClientSide);
        QVERIFY(nullComp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(160, 120)})));
        GpuDevice nullGpu;
        QVERIFY(nullGpu.initNull());
        Renderer nullRenderer;
        QVERIFY(nullRenderer.init(&nullGpu));
        nullRenderer.attachCompositor(nullComp);
        auto nullDetach = qScopeGuard([&]() {
            nullRenderer.detachCompositor(nullComp);
        });
        QCOMPARE(nullComp.imageCaptureDmabufDevice(), dev_t{0});
        QVERIFY(nullComp.imageCaptureDmabufFormats().empty());

        TestClient nullClient;
        QVERIFY(nullClient.connect(nullComp.display().socketName()));
        pump(nullComp, {&nullClient});
        QVERIFY(nullClient.outputCaptureMgr != nullptr);
        QVERIFY(nullClient.output != nullptr);
        QVERIFY(nullClient.copyCaptureMgr != nullptr);
        ext_image_capture_source_v1* nullSrc =
            ext_output_image_capture_source_manager_v1_create_source(nullClient.outputCaptureMgr, nullClient.output);
        auto nullSrcGuard = qScopeGuard([&]() {
            if (nullSrc) {
                ext_image_capture_source_v1_destroy(nullSrc);
            }
        });
        QVERIFY(nullSrc != nullptr);
        CaptureSessionState nullSess;
        nullSess.attach(ext_image_copy_capture_manager_v1_create_session(nullClient.copyCaptureMgr, nullSrc, 0));
        pump(nullComp, {&nullClient});
        QCOMPARE(nullSess.doneCount, 1);
        QVERIFY(!nullSess.hasDmabufDevice);
        QVERIFY(nullSess.dmabufFormats.empty());
    }
    {
        Compositor swComp;
        swComp.setDecorationMode(DecorationMode::ClientSide);
        QVERIFY(swComp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(160, 120)})));
        GpuDevice swGpu;
        if (swGpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)
            && swGpu.capabilities().drmRenderNodeDev == 0 && swGpu.capabilities().drmPrimaryNodeDev == 0) {
            Renderer swRenderer;
            QVERIFY(swRenderer.init(&swGpu));
            swRenderer.attachCompositor(swComp);
            auto swDetach = qScopeGuard([&]() {
                swRenderer.detachCompositor(swComp);
            });
            QCOMPARE(swComp.imageCaptureDmabufDevice(), dev_t{0});
            QVERIFY(swComp.imageCaptureDmabufFormats().empty());

            TestClient swClient;
            QVERIFY(swClient.connect(swComp.display().socketName()));
            pump(swComp, {&swClient});
            QVERIFY(swClient.outputCaptureMgr != nullptr);
            QVERIFY(swClient.output != nullptr);
            QVERIFY(swClient.copyCaptureMgr != nullptr);
            QVERIFY(swClient.shm != nullptr);
            ext_image_capture_source_v1* swSrc =
                ext_output_image_capture_source_manager_v1_create_source(swClient.outputCaptureMgr, swClient.output);
            auto swSrcGuard = qScopeGuard([&]() {
                if (swSrc) {
                    ext_image_capture_source_v1_destroy(swSrc);
                }
            });
            QVERIFY(swSrc != nullptr);
            CaptureSessionState swSess;
            swSess.attach(ext_image_copy_capture_manager_v1_create_session(swClient.copyCaptureMgr, swSrc, 0));
            pump(swComp, {&swClient});
            QCOMPARE(swSess.doneCount, 1);
            QVERIFY(!swSess.hasDmabufDevice);
            QVERIFY(swSess.dmabufFormats.empty());
            QVERIFY(swRenderer.renderFrame(swComp, 16, true) >= 1u);
            ShmBuffer swShm;
            QVERIFY(swShm.create(swClient.shm, 160, 120, 0x00000000u, WL_SHM_FORMAT_ARGB8888));
            CaptureFrameState swFrame;
            swFrame.attach(ext_image_copy_capture_session_v1_create_frame(swSess.session));
            ext_image_copy_capture_frame_v1_attach_buffer(swFrame.frame, swShm.buffer);
            ext_image_copy_capture_frame_v1_damage_buffer(swFrame.frame, 0, 0, 160, 120);
            ext_image_copy_capture_frame_v1_capture(swFrame.frame);
            pump(swComp, {&swClient});
            QVERIFY(swRenderer.renderFrame(swComp, 32, true) >= 1u);
            pump(swComp, {&swClient});
            QVERIFY(!swFrame.failed);
            QVERIFY(swFrame.ready);
            QCOMPARE(swGpu.validationErrorCount(), std::uint64_t{0});
        }
    }

    // 2. Full GPU-side Vulkan DMA-BUF capture (prefer hardware GPU, fall back to software Vulkan).
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/false)) {
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP("No Vulkan device available for DMA-BUF capture end-to-end test");
        }
    }
    if (!gpu.canImportDmabuf() || !gpu.canExportDmabuf()) {
        QSKIP("Vulkan device lacks DMA-BUF import/export extensions");
    }

    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    comp.setBackgroundColor({0.05f, 0.08f, 0.12f, 1.0f});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)})));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto detachGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
    });

    const auto destFormats = renderer.dmabufPool().queryCaptureDestinationFormats();
    if (destFormats.empty()) {
        QSKIP("Vulkan device reports no importable DMA-BUF capture destination formats");
    }
    const dev_t hwDev = gpu.capabilities().drmRenderNodeDev != 0 ? gpu.capabilities().drmRenderNodeDev
                                                                 : gpu.capabilities().drmPrimaryNodeDev;
    if (hwDev != 0) {
        QCOMPARE(comp.imageCaptureDmabufDevice(), hwDev);
        QVERIFY(!comp.imageCaptureDmabufFormats().empty());
    } else {
        // Supply a synthetic DRM device ID on software Vulkan runners without
        // VK_EXT_physical_device_drm so this test exercises the Vulkan DMA-BUF capture path.
        comp.setImageCaptureDmabufConfig(makedev(226, 128), destFormats);
    }

    const auto hasLinearFormat = [&](std::uint32_t fmt) {
        return std::any_of(destFormats.begin(), destFormats.end(), [fmt](const DrmFormatModifier& fm) {
            return fm.drmFormat == fmt && fm.modifier == DRM_FORMAT_MOD_LINEAR;
        });
    };
    QVERIFY(hasLinearFormat(DRM_FORMAT_ARGB8888));
    QVERIFY(hasLinearFormat(DRM_FORMAT_XRGB8888));

    TestClient client;
    QVERIFY(client.connect(comp.display().socketName()));
    pump(comp, {&client});
    QVERIFY(client.dmabuf != nullptr);
    QVERIFY(client.output != nullptr);
    QVERIFY(client.outputCaptureMgr != nullptr);
    QVERIFY(client.toplevelCaptureMgr != nullptr);
    QVERIFY(client.copyCaptureMgr != nullptr);

    // Map a solid green window at (80, 60, 160, 120).
    ToplevelWindow greenWin;
    QVERIFY(greenWin.mapSolid(client, comp, 160, 120, 0xFF20E040u, "GreenDma", "org.example.GreenDma"));
    QVERIFY(!comp.views().ids().empty());
    const ViewId greenVid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(greenVid, RectI{80, 60, 160, 120}));
    QVERIFY(renderer.renderFrame(comp, 16, true) >= 1u);

    ext_image_capture_source_v1* outSrc =
        ext_output_image_capture_source_manager_v1_create_source(client.outputCaptureMgr, client.output);
    auto outSrcGuard = qScopeGuard([&]() {
        if (outSrc) {
            ext_image_capture_source_v1_destroy(outSrc);
        }
    });
    QVERIFY(outSrc != nullptr);
    CaptureSessionState outSess;
    outSess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, outSrc, 0));
    pump(comp, {&client});
    QCOMPARE(outSess.doneCount, 1);
    QVERIFY(outSess.hasDmabufDevice);
    QCOMPARE(outSess.dmabufDevice, comp.imageCaptureDmabufDevice());
    QVERIFY(outSess.dmabufFormats.contains(DRM_FORMAT_ARGB8888));
    QVERIFY(outSess.dmabufFormats.contains(DRM_FORMAT_XRGB8888));

    // Allocate real client DMA-BUF via Vulkan linear export and import over zwp_linux_dmabuf_v1.
    VulkanCaptureDmabuf outCapBuf;
    if (!outCapBuf.create(gpu, 320, 240, DRM_FORMAT_ARGB8888, 0xDEADBEEFu)) {
        QSKIP("Vulkan device cannot allocate host-visible linear exportable DMA-BUF for test readback");
    }
    QVERIFY(outCapBuf.importToWayland(client.dmabuf));
    pump(comp, {&client});
    QCOMPARE(wl_display_get_error(client.display), 0);

    auto captureOutputDmabufFrame = [&](wl_buffer* buf, std::uint32_t tsMs) -> bool {
        CaptureFrameState f;
        f.attach(ext_image_copy_capture_session_v1_create_frame(outSess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(f.frame, buf);
        ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 320, 240);
        ext_image_copy_capture_frame_v1_capture(f.frame);
        pump(comp, {&client});
        comp.damageAllOutputs();
        if (renderer.renderFrame(comp, tsMs, true) < 1u) {
            return false;
        }
        pump(comp, {&client});
        const bool ok = !f.failed && f.ready;
        f.destroy();
        return ok;
    };

    // Capture the green window into an ARGB8888 DMA-BUF.
    QVERIFY(captureOutputDmabufFrame(outCapBuf.wlBuffer, 32));
    QCOMPARE(renderer.stats().dmabufCaptures, std::uint64_t{1});
    QCOMPARE(renderer.dmabufPool().stats().captureTargetsImported, std::uint64_t{1});
    QCOMPARE(renderer.dmabufPool().stats().captureTargetBlits, std::uint64_t{1});

    const std::uint32_t centerPx = outCapBuf.readPixel(160, 120);
    const std::uint8_t cB = static_cast<std::uint8_t>(centerPx & 0xFFu);
    const std::uint8_t cG = static_cast<std::uint8_t>((centerPx >> 8) & 0xFFu);
    const std::uint8_t cR = static_cast<std::uint8_t>((centerPx >> 16) & 0xFFu);
    const std::uint8_t cA = static_cast<std::uint8_t>((centerPx >> 24) & 0xFFu);
    QVERIFY2(cR < 60 && cG > 190 && cB < 90 && cA == 0xFFu,
             qPrintable(QStringLiteral("Expected green ARGB8888 DMA-BUF center, got BGRA(%1,%2,%3,%4)")
                            .arg(cB)
                            .arg(cG)
                            .arg(cR)
                            .arg(cA)));

    const std::uint32_t bgPx = outCapBuf.readPixel(10, 10);
    const std::uint8_t bgG = static_cast<std::uint8_t>((bgPx >> 8) & 0xFFu);
    QVERIFY2(bgG < 50, qPrintable(QStringLiteral("Expected dark background corner, got G=%1").arg(bgG)));

    // Update the window to red and reuse the same DMA-BUF buffer without re-importing it.
    {
        auto* px = reinterpret_cast<std::uint32_t*>(greenWin.shmBuf.data);
        std::fill_n(px, static_cast<std::size_t>(greenWin.shmBuf.width) * greenWin.shmBuf.height, 0xFFE02020u);
        wl_surface_attach(greenWin.surface, greenWin.shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(greenWin.surface, 0, 0, greenWin.shmBuf.width, greenWin.shmBuf.height);
        wl_surface_commit(greenWin.surface);
        pump(comp, {&client});
    }
    QVERIFY(captureOutputDmabufFrame(outCapBuf.wlBuffer, 48));
    QCOMPARE(renderer.stats().dmabufCaptures, std::uint64_t{2});
    QCOMPARE(renderer.dmabufPool().stats().captureTargetsImported, std::uint64_t{1});
    QCOMPARE(renderer.dmabufPool().stats().captureTargetBlits, std::uint64_t{2});
    const std::uint32_t redCenter = outCapBuf.readPixel(160, 120);
    QVERIFY(static_cast<std::uint8_t>((redCenter >> 16) & 0xFFu) > 190);
    QVERIFY(static_cast<std::uint8_t>((redCenter >> 8) & 0xFFu) < 60);

    // Verify GPU privacy redaction in Blackout and Omit modes.
    QVERIFY(comp.setViewPrivate(greenVid, true));
    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blackout);
    QVERIFY(captureOutputDmabufFrame(outCapBuf.wlBuffer, 64));
    QCOMPARE(outCapBuf.readPixel(160, 120), 0xFF000000u);

    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Omit);
    QVERIFY(captureOutputDmabufFrame(outCapBuf.wlBuffer, 80));
    const std::uint32_t omitPx = outCapBuf.readPixel(160, 120);
    QVERIFY(static_cast<std::uint8_t>((omitPx >> 16) & 0xFFu) < 50);

    // Verify GPU Kawase blur redaction blends alternating red and green stripes into mid-range R and G.
    {
        auto* px = reinterpret_cast<std::uint32_t*>(greenWin.shmBuf.data);
        for (std::int32_t y = 0; y < greenWin.shmBuf.height; ++y) {
            for (std::int32_t x = 0; x < greenWin.shmBuf.width; ++x) {
                px[static_cast<std::size_t>(y) * static_cast<std::size_t>(greenWin.shmBuf.width)
                   + static_cast<std::size_t>(x)] = ((x / 4) % 2 == 0) ? 0xFFE02020u : 0xFF20E020u;
            }
        }
        wl_surface_attach(greenWin.surface, greenWin.shmBuf.buffer, 0, 0);
        wl_surface_damage_buffer(greenWin.surface, 0, 0, greenWin.shmBuf.width, greenWin.shmBuf.height);
        wl_surface_commit(greenWin.surface);
        pump(comp, {&client});
    }
    comp.setPrivacyRedactionMode(PrivacyRedactionMode::Blur);
    QVERIFY(captureOutputDmabufFrame(outCapBuf.wlBuffer, 88));
    const std::uint32_t blurPx = outCapBuf.readPixel(160, 120);
    const std::uint8_t blR = static_cast<std::uint8_t>((blurPx >> 16) & 0xFFu);
    const std::uint8_t blG = static_cast<std::uint8_t>((blurPx >> 8) & 0xFFu);
    const std::uint8_t blB = static_cast<std::uint8_t>(blurPx & 0xFFu);
    QVERIFY2(blR > 70 && blR < 180 && blG > 70 && blG < 180 && blB < 80,
             qPrintable(QStringLiteral("Expected GPU blurred red/green mix in DMA-BUF, got RGB(%1,%2,%3)")
                            .arg(blR)
                            .arg(blG)
                            .arg(blB)));
    QVERIFY(comp.setViewPrivate(greenVid, false));

    // 3. Verify ARGB8888 preserves toplevel alpha and XRGB8888 forces opaque alpha.
    ToplevelWindow alphaWin;
    QVERIFY(alphaWin.mapSolid(client, comp, 128, 96, 0x802060A0u, "AlphaDma", "org.example.AlphaDma"));
    pump(comp, {&client});
    QVERIFY(renderer.renderFrame(comp, 96, true) >= 1u);

    ext_foreign_toplevel_handle_v1* alphaForeign = nullptr;
    for (const auto& rec : client.foreignHandles) {
        if (rec->appId == "org.example.AlphaDma") {
            alphaForeign = rec->handle;
            break;
        }
    }
    QVERIFY(alphaForeign != nullptr);
    ext_image_capture_source_v1* tlSrc =
        ext_foreign_toplevel_image_capture_source_manager_v1_create_source(client.toplevelCaptureMgr, alphaForeign);
    auto tlSrcGuard = qScopeGuard([&]() {
        if (tlSrc) {
            ext_image_capture_source_v1_destroy(tlSrc);
        }
    });
    QVERIFY(tlSrc != nullptr);
    CaptureSessionState tlSess;
    tlSess.attach(ext_image_copy_capture_manager_v1_create_session(client.copyCaptureMgr, tlSrc, 0));
    pump(comp, {&client});
    QCOMPARE(tlSess.doneCount, 1);
    QVERIFY(tlSess.hasDmabufDevice);

    VulkanCaptureDmabuf tlArgbBuf;
    QVERIFY(tlArgbBuf.create(gpu, 128, 96, DRM_FORMAT_ARGB8888, 0x11223344u));
    QVERIFY(tlArgbBuf.importToWayland(client.dmabuf));
    VulkanCaptureDmabuf tlXrgbBuf;
    QVERIFY(tlXrgbBuf.create(gpu, 128, 96, DRM_FORMAT_XRGB8888, 0x11223344u));
    QVERIFY(tlXrgbBuf.importToWayland(client.dmabuf));
    pump(comp, {&client});

    auto captureToplevelDmabuf = [&](wl_buffer* buf, std::uint32_t tsMs) -> bool {
        CaptureFrameState f;
        f.attach(ext_image_copy_capture_session_v1_create_frame(tlSess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(f.frame, buf);
        ext_image_copy_capture_frame_v1_damage_buffer(f.frame, 0, 0, 128, 96);
        ext_image_copy_capture_frame_v1_capture(f.frame);
        pump(comp, {&client});
        comp.damageAllOutputs();
        if (renderer.renderFrame(comp, tsMs, true) < 1u) {
            return false;
        }
        pump(comp, {&client});
        const bool ok = !f.failed && f.ready;
        f.destroy();
        return ok;
    };

    QVERIFY(captureToplevelDmabuf(tlArgbBuf.wlBuffer, 112));
    const std::uint32_t argbPx = tlArgbBuf.readPixel(64, 48);
    const std::uint8_t argbA = static_cast<std::uint8_t>((argbPx >> 24) & 0xFFu);
    const std::uint8_t argbR = static_cast<std::uint8_t>((argbPx >> 16) & 0xFFu);
    const std::uint8_t argbG = static_cast<std::uint8_t>((argbPx >> 8) & 0xFFu);
    const std::uint8_t argbB = static_cast<std::uint8_t>(argbPx & 0xFFu);
    QVERIFY2(argbA >= 0x78u && argbA <= 0x88u && argbR < 50 && argbG > 70 && argbG < 120 && argbB > 130,
             qPrintable(QStringLiteral("Expected ARGB8888 toplevel pixel ~(A=128,R=32,G=96,B=160), got (%1,%2,%3,%4)")
                            .arg(argbA)
                            .arg(argbR)
                            .arg(argbG)
                            .arg(argbB)));

    // Commit new buffer damage on the toplevel so the second capture frame sees fresh damage.
    wl_surface_damage_buffer(alphaWin.surface, 0, 0, 128, 96);
    wl_surface_commit(alphaWin.surface);
    pump(comp, {&client});
    QVERIFY(captureToplevelDmabuf(tlXrgbBuf.wlBuffer, 128));
    const std::uint32_t xrgbPx = tlXrgbBuf.readPixel(64, 48);
    const std::uint8_t xrgbA = static_cast<std::uint8_t>((xrgbPx >> 24) & 0xFFu);
    const std::uint8_t xrgbR = static_cast<std::uint8_t>((xrgbPx >> 16) & 0xFFu);
    const std::uint8_t xrgbG = static_cast<std::uint8_t>((xrgbPx >> 8) & 0xFFu);
    const std::uint8_t xrgbB = static_cast<std::uint8_t>(xrgbPx & 0xFFu);
    QCOMPARE(xrgbA, std::uint8_t{0xFFu});
    QVERIFY2(xrgbR < 50 && xrgbG > 70 && xrgbG < 120 && xrgbB > 130,
             qPrintable(QStringLiteral("Expected XRGB8888 toplevel pixel ~(A=255,R=32,G=96,B=160), got (%1,%2,%3,%4)")
                            .arg(xrgbA)
                            .arg(xrgbR)
                            .arg(xrgbG)
                            .arg(xrgbB)));

    // Session lock fills DMA-BUF toplevel capture with solid black.
    comp.setSessionLocked(true);
    QVERIFY(captureToplevelDmabuf(tlArgbBuf.wlBuffer, 144));
    QCOMPARE(tlArgbBuf.readPixel(64, 48), 0xFF000000u);
    comp.setSessionLocked(false);

    // 4. Cursor capture into DMA-BUF renders fallback cursor swatch on GPU without CPU readback.
    QVERIFY(client.pointer != nullptr);
    SoftwareCursorState curState = comp.softwareCursor();
    curState.visible = true;
    curState.width = 24;
    curState.height = 24;
    curState.shape = 0;
    curState.surface = SurfaceId{};
    curState.fallbackColor = {0.2f, 0.8f, 0.4f, 1.0f};
    comp.setSoftwareCursor(curState);

    CursorSessionState curCs;
    curCs.attach(
        ext_image_copy_capture_manager_v1_create_pointer_cursor_session(client.copyCaptureMgr, outSrc, client.pointer));
    CaptureSessionState curSess;
    curSess.attach(ext_image_copy_capture_cursor_session_v1_get_capture_session(curCs.cursorSession));
    pump(comp, {&client});
    QCOMPARE(curSess.doneCount, 1);
    QVERIFY(curSess.hasDmabufDevice);

    VulkanCaptureDmabuf curCapBuf;
    QVERIFY(curCapBuf.create(gpu, static_cast<std::int32_t>(curSess.width), static_cast<std::int32_t>(curSess.height),
                             DRM_FORMAT_ARGB8888, 0x00000000u));
    QVERIFY(curCapBuf.importToWayland(client.dmabuf));
    pump(comp, {&client});
    {
        CaptureFrameState curFrame;
        curFrame.attach(ext_image_copy_capture_session_v1_create_frame(curSess.session));
        ext_image_copy_capture_frame_v1_attach_buffer(curFrame.frame, curCapBuf.wlBuffer);
        ext_image_copy_capture_frame_v1_damage_buffer(curFrame.frame, 0, 0, static_cast<std::int32_t>(curSess.width),
                                                      static_cast<std::int32_t>(curSess.height));
        ext_image_copy_capture_frame_v1_capture(curFrame.frame);
        pump(comp, {&client});
        comp.damageAllOutputs();
        QVERIFY(renderer.renderFrame(comp, 152, true) >= 1u);
        pump(comp, {&client});
        QVERIFY(!curFrame.failed);
        QVERIFY(curFrame.ready);
        const std::uint32_t curPx = curCapBuf.readPixel(12, 12);
        const std::uint8_t curA = static_cast<std::uint8_t>((curPx >> 24) & 0xFFu);
        const std::uint8_t curR = static_cast<std::uint8_t>((curPx >> 16) & 0xFFu);
        const std::uint8_t curG = static_cast<std::uint8_t>((curPx >> 8) & 0xFFu);
        const std::uint8_t curB = static_cast<std::uint8_t>(curPx & 0xFFu);
        QCOMPARE(curA, std::uint8_t{0xFFu});
        QVERIFY2(curR > 35 && curR < 70 && curG > 185 && curG < 225 && curB > 80 && curB < 125,
                 qPrintable(QStringLiteral("Expected cursor DMA-BUF swatch ~(51,204,102), got (%1,%2,%3)")
                                .arg(curR)
                                .arg(curG)
                                .arg(curB)));
    }

    // Destroy client DMA-BUF buffers and render two frames to verify deferred GPU teardown.
    curCapBuf.reset();
    outCapBuf.reset();
    tlArgbBuf.reset();
    tlXrgbBuf.reset();
    pump(comp, {&client});
    QVERIFY(renderer.renderFrame(comp, 160, true) >= 1u);
    QVERIFY(renderer.renderFrame(comp, 176, true) >= 1u);
    QVERIFY(outId.isValid());
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
#endif
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    Phase13aCaptureVrrTearingTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_phase13a_capture_vrr_tearing.moc"
