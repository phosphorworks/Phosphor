// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ProcessLimits.h"

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>

#include "xdg-output-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
#include "xdg-toplevel-tag-v1-client-protocol.h"
#endif
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
#include "xdg-session-management-v1-client-protocol.h"
#endif
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
#include "pointer-warp-v1-client-protocol.h"
#endif
#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
#include "xdg-system-bell-v1-client-protocol.h"
#endif
#include <wayland-client.h>
#include <wayland-server-core.h>

#include <QByteArray>
#include <QElapsedTimer>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace Phosphor;

namespace {

class ScopedRuntimeDir
{
public:
    ScopedRuntimeDir()
        : m_dir(QStringLiteral("/tmp/phosphor-wl-XXXXXX"))
    {
        if (m_dir.isValid()) {
            const QByteArray path = m_dir.path().toUtf8();
            ::chmod(path.constData(), 0700);
            m_hadPrev = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
            m_prev = qgetenv("XDG_RUNTIME_DIR");
            qputenv("XDG_RUNTIME_DIR", path);
        }
    }

    ~ScopedRuntimeDir()
    {
        if (m_hadPrev) {
            qputenv("XDG_RUNTIME_DIR", m_prev);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_dir.isValid();
    }

    [[nodiscard]] QString path() const
    {
        return m_dir.path();
    }

private:
    QTemporaryDir m_dir;
    QByteArray m_prev;
    bool m_hadPrev = false;
};

int createShmFile(std::size_t size)
{
    const int fd = memfd_create("phosphor-test-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

struct ClientState
{
    wl_compositor* compositor = nullptr;
    std::uint32_t compositorVersion = 0;
    wl_subcompositor* subcompositor = nullptr;
    wl_shm* shm = nullptr;
    std::uint32_t shmVersion = 0;
    xdg_wm_base* xdgWmBase = nullptr;
    std::uint32_t xdgWmBaseVersion = 0;
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
    xdg_toplevel_tag_manager_v1* xdgToplevelTagMgr = nullptr;
    std::uint32_t xdgToplevelTagVersion = 0;
#endif
#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
    xdg_system_bell_v1* xdgSystemBell = nullptr;
    std::uint32_t xdgSystemBellVersion = 0;
    std::uint32_t xdgSystemBellGlobalName = 0;
#endif
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    xdg_session_manager_v1* xdgSessionMgr = nullptr;
    std::uint32_t xdgSessionMgrVersion = 0;
#endif
    zxdg_output_manager_v1* xdgOutputMgr = nullptr;
    std::vector<wl_output*> outputs;
    std::vector<std::string> outputNames;
    std::vector<std::string> xdgOutputNames;
    std::uint32_t lastConfigureSerial = 0;
    bool configureReceived = false;
    bool popupConfigured = false;
    bool frameDone = false;
    int bufferReleaseCount = 0;
    int surfaceEnterCount = 0;
    int surfaceLeaveCount = 0;
    std::int32_t preferredScale = 0;
    std::uint32_t preferredTransform = 999;
};

void handleOutputGeometry(void*, wl_output*, std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t,
                          const char*, const char*, std::int32_t)
{
}
void handleOutputMode(void*, wl_output*, std::uint32_t, std::int32_t, std::int32_t, std::int32_t)
{
}
void handleOutputDone(void*, wl_output*)
{
}
void handleOutputScale(void*, wl_output*, std::int32_t)
{
}
void handleOutputName(void* data, wl_output*, const char* name)
{
    static_cast<ClientState*>(data)->outputNames.emplace_back(name ? name : "");
}
void handleOutputDescription(void*, wl_output*, const char*)
{
}

const wl_output_listener kOutputListener = {
    .geometry = handleOutputGeometry,
    .mode = handleOutputMode,
    .done = handleOutputDone,
    .scale = handleOutputScale,
    .name = handleOutputName,
    .description = handleOutputDescription,
};

void handleXdgOutPos(void*, zxdg_output_v1*, std::int32_t, std::int32_t)
{
}
void handleXdgOutSize(void*, zxdg_output_v1*, std::int32_t, std::int32_t)
{
}
void handleXdgOutDone(void*, zxdg_output_v1*)
{
}
void handleXdgOutName(void* data, zxdg_output_v1*, const char* name)
{
    static_cast<ClientState*>(data)->xdgOutputNames.emplace_back(name ? name : "");
}
void handleXdgOutDesc(void*, zxdg_output_v1*, const char*)
{
}

const zxdg_output_v1_listener kXdgOutputListener = {
    .logical_position = handleXdgOutPos,
    .logical_size = handleXdgOutSize,
    .done = handleXdgOutDone,
    .name = handleXdgOutName,
    .description = handleXdgOutDesc,
};

void handleWmBasePing(void*, xdg_wm_base* wmBase, std::uint32_t serial)
{
    xdg_wm_base_pong(wmBase, serial);
}

const xdg_wm_base_listener kWmBaseListener = {
    .ping = handleWmBasePing,
};

void handleRegistryGlobal(void* data, wl_registry* registry, std::uint32_t name, const char* interface,
                          std::uint32_t version)
{
    auto* st = static_cast<ClientState*>(data);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
        st->compositorVersion = version;
        st->compositor = static_cast<wl_compositor*>(
            wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 6u)));
    } else if (std::strcmp(interface, wl_subcompositor_interface.name) == 0) {
        st->subcompositor =
            static_cast<wl_subcompositor*>(wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
        st->shmVersion = std::min(version, 2u);
        st->shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, st->shmVersion));
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
        st->xdgWmBaseVersion = version;
        st->xdgWmBase =
            static_cast<xdg_wm_base*>(wl_registry_bind(registry, name, &xdg_wm_base_interface, std::min(version, 6u)));
        xdg_wm_base_add_listener(st->xdgWmBase, &kWmBaseListener, st);
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
    } else if (std::strcmp(interface, xdg_toplevel_tag_manager_v1_interface.name) == 0) {
        st->xdgToplevelTagVersion = version;
        st->xdgToplevelTagMgr = static_cast<xdg_toplevel_tag_manager_v1*>(
            wl_registry_bind(registry, name, &xdg_toplevel_tag_manager_v1_interface, std::min(version, 1u)));
#endif
#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
    } else if (std::strcmp(interface, xdg_system_bell_v1_interface.name) == 0) {
        st->xdgSystemBellVersion = version;
        st->xdgSystemBellGlobalName = name;
        st->xdgSystemBell = static_cast<xdg_system_bell_v1*>(
            wl_registry_bind(registry, name, &xdg_system_bell_v1_interface, std::min(version, 1u)));
#endif
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    } else if (std::strcmp(interface, xdg_session_manager_v1_interface.name) == 0) {
        st->xdgSessionMgrVersion = version;
        st->xdgSessionMgr = static_cast<xdg_session_manager_v1*>(
            wl_registry_bind(registry, name, &xdg_session_manager_v1_interface, std::min(version, 1u)));
#endif
    } else if (std::strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        st->xdgOutputMgr = static_cast<zxdg_output_manager_v1*>(
            wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface, std::min(version, 3u)));
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
        auto* out =
            static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 4u)));
        wl_output_add_listener(out, &kOutputListener, st);
        st->outputs.push_back(out);
    }
}

void handleRegistryRemove(void*, wl_registry*, std::uint32_t)
{
}

const wl_registry_listener kRegistryListener = {
    .global = handleRegistryGlobal,
    .global_remove = handleRegistryRemove,
};

void handleXdgSurfaceConfigure(void* data, xdg_surface* xdgSurface, std::uint32_t serial)
{
    auto* st = static_cast<ClientState*>(data);
    st->lastConfigureSerial = serial;
    st->configureReceived = true;
    xdg_surface_ack_configure(xdgSurface, serial);
}

const xdg_surface_listener kXdgSurfaceListener = {
    .configure = handleXdgSurfaceConfigure,
};

void handleToplevelConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
{
}
void handleToplevelClose(void*, xdg_toplevel*)
{
}
void handleToplevelConfigureBounds(void*, xdg_toplevel*, std::int32_t, std::int32_t)
{
}
void handleToplevelWmCaps(void*, xdg_toplevel*, wl_array*)
{
}

const xdg_toplevel_listener kToplevelListener = {
    .configure = handleToplevelConfigure,
    .close = handleToplevelClose,
    .configure_bounds = handleToplevelConfigureBounds,
    .wm_capabilities = handleToplevelWmCaps,
};

void handlePopupConfigure(void* data, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t)
{
    static_cast<ClientState*>(data)->popupConfigured = true;
}
void handlePopupDone(void*, xdg_popup*)
{
}
void handlePopupRepositioned(void*, xdg_popup*, std::uint32_t)
{
}

const xdg_popup_listener kPopupListener = {
    .configure = handlePopupConfigure,
    .popup_done = handlePopupDone,
    .repositioned = handlePopupRepositioned,
};

void handleFrameDone(void* data, wl_callback* cb, std::uint32_t)
{
    static_cast<ClientState*>(data)->frameDone = true;
    wl_callback_destroy(cb);
}

const wl_callback_listener kFrameListener = {
    .done = handleFrameDone,
};

void handleBufferRelease(void* data, wl_buffer*)
{
    ++static_cast<ClientState*>(data)->bufferReleaseCount;
}

const wl_buffer_listener kBufferListener = {
    .release = handleBufferRelease,
};

void handleSurfaceEnter(void* data, wl_surface*, wl_output*)
{
    ++static_cast<ClientState*>(data)->surfaceEnterCount;
}
void handleSurfaceLeave(void* data, wl_surface*, wl_output*)
{
    ++static_cast<ClientState*>(data)->surfaceLeaveCount;
}
void handleSurfacePreferredScale(void* data, wl_surface*, std::int32_t factor)
{
    static_cast<ClientState*>(data)->preferredScale = factor;
}
void handleSurfacePreferredTransform(void* data, wl_surface*, std::uint32_t transform)
{
    static_cast<ClientState*>(data)->preferredTransform = transform;
}

const wl_surface_listener kSurfaceListener = {
    .enter = handleSurfaceEnter,
    .leave = handleSurfaceLeave,
    .preferred_buffer_scale = handleSurfacePreferredScale,
    .preferred_buffer_transform = handleSurfacePreferredTransform,
};

void destroyClientGlobals(ClientState& st, wl_registry* registry)
{
    for (wl_output* out : st.outputs) {
        wl_output_release(out);
    }
    st.outputs.clear();
    if (st.xdgOutputMgr) {
        zxdg_output_manager_v1_destroy(st.xdgOutputMgr);
        st.xdgOutputMgr = nullptr;
    }
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
    if (st.xdgToplevelTagMgr) {
        xdg_toplevel_tag_manager_v1_destroy(st.xdgToplevelTagMgr);
        st.xdgToplevelTagMgr = nullptr;
    }
#endif
#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
    if (st.xdgSystemBell) {
        xdg_system_bell_v1_destroy(st.xdgSystemBell);
        st.xdgSystemBell = nullptr;
    }
#endif
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    if (st.xdgSessionMgr) {
        xdg_session_manager_v1_destroy(st.xdgSessionMgr);
        st.xdgSessionMgr = nullptr;
    }
#endif
    if (st.xdgWmBase) {
        xdg_wm_base_destroy(st.xdgWmBase);
        st.xdgWmBase = nullptr;
    }
    if (st.shm) {
#ifdef WL_SHM_RELEASE_SINCE_VERSION
        if (st.shmVersion >= WL_SHM_RELEASE_SINCE_VERSION) {
            wl_shm_release(st.shm);
        } else {
            wl_shm_destroy(st.shm);
        }
#else
        wl_shm_destroy(st.shm);
#endif
        st.shm = nullptr;
    }
    if (st.subcompositor) {
        wl_subcompositor_destroy(st.subcompositor);
        st.subcompositor = nullptr;
    }
    if (st.compositor) {
        wl_compositor_destroy(st.compositor);
        st.compositor = nullptr;
    }
    if (registry) {
        wl_registry_destroy(registry);
    }
}

struct RunningServer
{
    Compositor compositor;
    std::atomic<bool> stop{false};
    std::thread thread;

    bool start(const std::vector<OutputSpec>& specs)
    {
        if (!compositor.init(std::make_unique<HeadlessBackend>(specs))) {
            return false;
        }
        thread = std::thread([this]() {
            std::uint32_t ts = 1;
            while (!stop.load()) {
                compositor.display().dispatchPending(5);
                compositor.tickFrame(ts++);
            }
        });
        return true;
    }

    ~RunningServer()
    {
        stop.store(true);
        if (thread.joinable()) {
            thread.join();
        }
    }
};

#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
struct WarpWindow
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    std::int32_t width = 0;
    std::int32_t height = 0;
    bool configured = false;

    static void onXdgConfigure(void* data, xdg_surface* xs, std::uint32_t serial)
    {
        auto* w = static_cast<WarpWindow*>(data);
        xdg_surface_ack_configure(xs, serial);
        w->configured = true;
    }
    static void onTlConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
    {
    }
    static void onTlClose(void*, xdg_toplevel*)
    {
    }
    static void onTlConfigureBounds(void*, xdg_toplevel*, std::int32_t, std::int32_t)
    {
    }
    static void onTlWmCapabilities(void*, xdg_toplevel*, wl_array*)
    {
    }
    static constexpr xdg_surface_listener kXdgListener = {
        .configure = onXdgConfigure,
    };
    static constexpr xdg_toplevel_listener kTlListener = {
        .configure = onTlConfigure,
        .close = onTlClose,
        .configure_bounds = onTlConfigureBounds,
        .wm_capabilities = onTlWmCapabilities,
    };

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
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
            toplevel = nullptr;
        }
        if (xdgSurface) {
            xdg_surface_destroy(xdgSurface);
            xdgSurface = nullptr;
        }
        if (surface) {
            wl_surface_destroy(surface);
            surface = nullptr;
        }
    }
};

struct WarpClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wp_pointer_warp_v1* warpMgr = nullptr;
    std::uint32_t maxSeatBindVersion = 11;
    std::uint32_t boundSeatVersion = 0;
    std::uint32_t warpVersion = 0;

    wl_surface* enteredSurface = nullptr;
    std::uint32_t lastEnterSerial = 0;
    int enterCount = 0;
    int motionCount = 0;
    std::uint32_t lastMotionTime = 0;
    double lastMotionX = 0.0;
    double lastMotionY = 0.0;
    int warpCount = 0;
    double lastWarpX = 0.0;
    double lastWarpY = 0.0;
    int frameCount = 0;
    int buttonCount = 0;
    std::vector<std::string> eventLog;

    void resetEventCounters() noexcept
    {
        motionCount = 0;
        lastMotionTime = 0;
        warpCount = 0;
        frameCount = 0;
        eventLog.clear();
    }

    static void onWmPing(void*, xdg_wm_base* wm, std::uint32_t serial)
    {
        xdg_wm_base_pong(wm, serial);
    }
    static constexpr xdg_wm_base_listener kWmListener = {.ping = onWmPing};

    static void onPtrEnter(void* data, wl_pointer*, std::uint32_t serial, wl_surface* surf, wl_fixed_t, wl_fixed_t)
    {
        auto* c = static_cast<WarpClient*>(data);
        c->enteredSurface = surf;
        c->lastEnterSerial = serial;
        ++c->enterCount;
    }
    static void onPtrLeave(void* data, wl_pointer*, std::uint32_t, wl_surface*)
    {
        static_cast<WarpClient*>(data)->enteredSurface = nullptr;
    }
    static void onPtrMotion(void* data, wl_pointer*, std::uint32_t timeMs, wl_fixed_t sx, wl_fixed_t sy)
    {
        auto* c = static_cast<WarpClient*>(data);
        c->lastMotionTime = timeMs;
        c->lastMotionX = wl_fixed_to_double(sx);
        c->lastMotionY = wl_fixed_to_double(sy);
        ++c->motionCount;
        c->eventLog.emplace_back("motion");
    }
    static void onPtrButton(void* data, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t)
    {
        ++static_cast<WarpClient*>(data)->buttonCount;
    }
    static void onPtrAxis(void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t)
    {
    }
    static void onPtrFrame(void* data, wl_pointer*)
    {
        auto* c = static_cast<WarpClient*>(data);
        ++c->frameCount;
        c->eventLog.emplace_back("frame");
    }
    static void onPtrAxisSource(void*, wl_pointer*, std::uint32_t)
    {
    }
    static void onPtrAxisStop(void*, wl_pointer*, std::uint32_t, std::uint32_t)
    {
    }
    static void onPtrAxisDiscrete(void*, wl_pointer*, std::uint32_t, std::int32_t)
    {
    }
    static void onPtrAxisValue120(void*, wl_pointer*, std::uint32_t, std::int32_t)
    {
    }
    static void onPtrAxisRelDir(void*, wl_pointer*, std::uint32_t, std::uint32_t)
    {
    }
#ifdef WL_POINTER_WARP_SINCE_VERSION
    static void onPtrWarp(void* data, wl_pointer*, wl_fixed_t sx, wl_fixed_t sy)
    {
        auto* c = static_cast<WarpClient*>(data);
        c->lastWarpX = wl_fixed_to_double(sx);
        c->lastWarpY = wl_fixed_to_double(sy);
        ++c->warpCount;
        c->eventLog.emplace_back("warp");
    }
#endif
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
#ifdef WL_POINTER_WARP_SINCE_VERSION
            v.warp = onPtrWarp;
#endif
            return v;
        }();
        return listener;
    }

    static void onSeatCaps(void* data, wl_seat* s, std::uint32_t caps)
    {
        auto* c = static_cast<WarpClient*>(data);
        if ((caps & WL_SEAT_CAPABILITY_POINTER) && !c->pointer) {
            c->pointer = wl_seat_get_pointer(s);
            wl_pointer_add_listener(c->pointer, &ptrListener(), c);
        }
    }
    static void onSeatName(void*, wl_seat*, const char*)
    {
    }
    static constexpr wl_seat_listener kSeatListener = {
        .capabilities = onSeatCaps,
        .name = onSeatName,
    };

    static void onGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver)
    {
        auto* c = static_cast<WarpClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            c->compositor =
                static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 6u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            c->wmBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 6u)));
            xdg_wm_base_add_listener(c->wmBase, &kWmListener, c);
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            c->boundSeatVersion = std::min(ver, c->maxSeatBindVersion);
            c->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, c->boundSeatVersion));
            wl_seat_add_listener(c->seat, &kSeatListener, c);
        } else if (std::strcmp(iface, wp_pointer_warp_v1_interface.name) == 0) {
            c->warpVersion = ver;
            c->warpMgr = static_cast<wp_pointer_warp_v1*>(
                wl_registry_bind(reg, name, &wp_pointer_warp_v1_interface, std::min(ver, 1u)));
        }
    }
    static void onGlobalRemove(void*, wl_registry*, std::uint32_t)
    {
    }
    static constexpr wl_registry_listener kRegListener = {
        .global = onGlobal,
        .global_remove = onGlobalRemove,
    };

    void pump(Compositor& compositorRef)
    {
        if (!display) {
            return;
        }
        wl_display_flush(display);
        compositorRef.display().dispatchPending(5);
        compositorRef.applyCommits();
        compositorRef.display().flushClients();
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

    bool connect(const std::string& sockName, Compositor& compositorRef, std::uint32_t seatMaxVer)
    {
        maxSeatBindVersion = seatMaxVer;
        display = wl_display_connect(sockName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &kRegListener, this);
        for (int i = 0; i < 4; ++i) {
            pump(compositorRef);
        }
        return compositor != nullptr && shm != nullptr && wmBase != nullptr && seat != nullptr && pointer != nullptr
            && warpMgr != nullptr;
    }

    bool createToplevel(WarpWindow& win, Compositor& compositorRef, std::int32_t w, std::int32_t h)
    {
        win.width = w;
        win.height = h;
        win.surface = wl_compositor_create_surface(compositor);
        win.xdgSurface = xdg_wm_base_get_xdg_surface(wmBase, win.surface);
        xdg_surface_add_listener(win.xdgSurface, &WarpWindow::kXdgListener, &win);
        win.toplevel = xdg_surface_get_toplevel(win.xdgSurface);
        xdg_toplevel_add_listener(win.toplevel, &WarpWindow::kTlListener, &win);
        wl_surface_commit(win.surface);
        for (int i = 0; i < 4 && !win.configured; ++i) {
            pump(compositorRef);
        }
        if (!win.configured) {
            return false;
        }
        const std::int32_t stride = w * 4;
        const int fd = createShmFile(static_cast<std::size_t>(stride * h));
        if (fd < 0) {
            return false;
        }
        win.pool = wl_shm_create_pool(shm, fd, stride * h);
        win.buffer = wl_shm_pool_create_buffer(win.pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
        close(fd);
        wl_surface_attach(win.surface, win.buffer, 0, 0);
        wl_surface_damage_buffer(win.surface, 0, 0, w, h);
        wl_surface_commit(win.surface);
        for (int i = 0; i < 3; ++i) {
            pump(compositorRef);
        }
        return true;
    }

    void destroy()
    {
        if (warpMgr) {
            wp_pointer_warp_v1_destroy(warpMgr);
            warpMgr = nullptr;
        }
        if (pointer) {
            wl_pointer_release(pointer);
            pointer = nullptr;
        }
        if (seat) {
            wl_seat_release(seat);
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
};
#endif // PHOSPHOR_HAVE_WP_POINTER_WARP

} // namespace

class TestWaylandProtocols : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /// A client can bind an output after it went away, because it did not read the removal yet. libwayland ends a
    /// client that binds a destroyed global, and that client can be Xwayland with all its windows.
    void outputThatGoesAwayBeforeTheClientBindsIt()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 1280;
        spec.height = 720;
        OutputSpec second = spec;
        second.name = "HEADLESS-2";
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-late-bind"));
        const auto shutdown = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        struct Client
        {
            wl_display* display = nullptr;
            wl_registry* registry = nullptr;
            zxdg_output_manager_v1* xdgOutputs = nullptr;
            std::vector<std::uint32_t> outputs;
            std::vector<std::uint32_t> removed;

            explicit Client(const std::string& socket)
                : display(wl_display_connect(socket.c_str()))
            {
                static constexpr wl_registry_listener kListener = {
                    .global =
                        [](void* data, wl_registry* reg, std::uint32_t name, const char* interface, std::uint32_t) {
                            auto* const self = static_cast<Client*>(data);
                            if (std::strcmp(interface, wl_output_interface.name) == 0) {
                                self->outputs.push_back(name);
                            } else if (std::strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
                                self->xdgOutputs = static_cast<zxdg_output_manager_v1*>(
                                    wl_registry_bind(reg, name, &zxdg_output_manager_v1_interface, 3));
                            }
                        },
                    .global_remove =
                        [](void* data, wl_registry*, std::uint32_t name) {
                            static_cast<Client*>(data)->removed.push_back(name);
                        },
                };
                if (display) {
                    registry = wl_display_get_registry(display);
                    wl_registry_add_listener(registry, &kListener, this);
                }
            }
            ~Client()
            {
                if (xdgOutputs) {
                    zxdg_output_manager_v1_destroy(xdgOutputs);
                }
                if (registry) {
                    wl_registry_destroy(registry);
                }
                if (display) {
                    wl_display_disconnect(display);
                }
            }
            Q_DISABLE_COPY_MOVE(Client)

            wl_output* bind(std::uint32_t name) const
            {
                return static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, 4));
            }
            /// The compositor reads the requests, and the client reads all answers.
            bool roundtrip(Compositor& compositor) const
            {
                bool isDone = false;
                static constexpr wl_callback_listener kDone = {.done = [](void* data, wl_callback*, std::uint32_t) {
                    *static_cast<bool*>(data) = true;
                }};
                wl_callback* const callback = wl_display_sync(display);
                wl_callback_add_listener(callback, &kDone, &isDone);
                const auto destroy = qScopeGuard([callback]() {
                    wl_callback_destroy(callback);
                });
                QElapsedTimer timer;
                timer.start();
                while (!isDone && wl_display_get_error(display) == 0 && timer.elapsed() < 5000) {
                    wl_display_flush(display);
                    compositor.display().dispatchPending(1);
                    compositor.display().flushClients();
                    pollfd pfd{wl_display_get_fd(display), POLLIN, 0};
                    if (poll(&pfd, 1, 5) > 0 && wl_display_dispatch(display) < 0) {
                        return false;
                    }
                }
                return isDone;
            }
        };

        Client client(comp.display().socketName());
        QVERIFY(client.display);
        QVERIFY(client.roundtrip(comp));
        QVERIFY(client.xdgOutputs);
        QCOMPARE(client.outputs.size(), std::size_t{1});

        const OutputId away = comp.addOutput(second);
        QVERIFY(away.isValid());
        QVERIFY(client.roundtrip(comp));
        QCOMPARE(client.outputs.size(), std::size_t{2});
        QVERIFY(comp.removeOutput(away));
        // The client still has the removal to read.
        QVERIFY(client.removed.empty());
        wl_output* const late = client.bind(client.outputs[1]);
        int events = 0;
        static constexpr wl_output_listener kOutput = {
            .geometry =
                [](void* data, wl_output*, std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t,
                   const char*, const char*, std::int32_t) {
                    ++*static_cast<int*>(data);
                },
            .mode = [](void*, wl_output*, std::uint32_t, std::int32_t, std::int32_t, std::int32_t) { },
            .done = [](void*, wl_output*) { },
            .scale = [](void*, wl_output*, std::int32_t) { },
            .name = [](void*, wl_output*, const char*) { },
            .description = [](void*, wl_output*, const char*) { },
        };
        wl_output_add_listener(late, &kOutput, &events);
        zxdg_output_v1* const lateXdg = zxdg_output_manager_v1_get_xdg_output(client.xdgOutputs, late);
        QVERIFY(client.roundtrip(comp));
        QCOMPARE(wl_display_get_error(client.display), 0);
        QCOMPARE(events, 0);
        QCOMPARE(client.removed, std::vector<std::uint32_t>{client.outputs[1]});
        zxdg_output_v1_destroy(lateXdg);
        wl_output_release(late);
        QVERIFY(client.roundtrip(comp));

        // Many more go away. The last one still accepts a late bind, and a new client sees only the output in use.
        for (int i = 0; i < 100; ++i) {
            const OutputId again = comp.addOutput(second);
            QVERIFY(again.isValid());
            QVERIFY(client.roundtrip(comp));
            QVERIFY(comp.removeOutput(again));
        }
        wl_output_release(client.bind(client.outputs.back()));
        QVERIFY(client.roundtrip(comp));
        QCOMPARE(client.removed.size(), std::size_t{101});
        Client next(comp.display().socketName());
        QVERIFY(next.display);
        QVERIFY(next.roundtrip(comp));
        QCOMPARE(next.outputs, std::vector<std::uint32_t>{client.outputs[0]});
    }

    void clientBindsCoreGlobalsCreatesToplevelPopupSubsurfaceAndTracksOutputs()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        std::vector<OutputSpec> specs;
        specs.push_back(*parseOutputSpec("1920x1080@1+0,0"));
        specs.push_back(*parseOutputSpec("2560x1440@2+1920,0"));

        RunningServer srv;
        QVERIFY(srv.start(specs));
        const std::string socket = srv.compositor.display().socketName();
        QVERIFY(!socket.empty());

        wl_display* clientDpy = wl_display_connect(socket.c_str());
        QVERIFY(clientDpy != nullptr);
        auto disconnectDpy = qScopeGuard([&]() {
            wl_display_disconnect(clientDpy);
        });

        ClientState st;
        wl_registry* registry = wl_display_get_registry(clientDpy);
        wl_registry_add_listener(registry, &kRegistryListener, &st);
        auto cleanupGlobals = qScopeGuard([&]() {
            destroyClientGlobals(st, registry);
        });

        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
        // Second roundtrip delivers wl_output initial events.
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);

        QVERIFY(st.compositor != nullptr);
#if defined(WL_COMPOSITOR_RELEASE_SINCE_VERSION) && defined(WL_SURFACE_GET_RELEASE_SINCE_VERSION)
        QCOMPARE(st.compositorVersion, 7u);
#else
        QCOMPARE(st.compositorVersion, 6u);
#endif
        QVERIFY(st.subcompositor != nullptr);
        QVERIFY(st.shm != nullptr);
        QVERIFY(st.xdgWmBase != nullptr);
#ifdef XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT_SINCE_VERSION
        QCOMPARE(st.xdgWmBaseVersion, 7u);
#else
        QCOMPARE(st.xdgWmBaseVersion, 6u);
#endif
        QVERIFY(st.xdgOutputMgr != nullptr);
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
        QVERIFY(st.xdgToplevelTagMgr != nullptr);
        QCOMPARE(st.xdgToplevelTagVersion, 1u);
#endif
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QVERIFY(st.xdgSessionMgr != nullptr);
        QCOMPARE(st.xdgSessionMgrVersion, 1u);
#endif
        QCOMPARE(st.outputs.size(), std::size_t{2});
        QCOMPARE(st.outputNames.size(), std::size_t{2});

        // Query zxdg_output_v1 for both outputs.
        std::vector<zxdg_output_v1*> xdgOuts;
        auto cleanupXdgOuts = qScopeGuard([&]() {
            for (zxdg_output_v1* xo : xdgOuts) {
                zxdg_output_v1_destroy(xo);
            }
        });
        for (wl_output* out : st.outputs) {
            auto* xo = zxdg_output_manager_v1_get_xdg_output(st.xdgOutputMgr, out);
            zxdg_output_v1_add_listener(xo, &kXdgOutputListener, &st);
            xdgOuts.push_back(xo);
        }
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
        QCOMPARE(st.xdgOutputNames.size(), std::size_t{2});

        // Create xdg_toplevel surface and perform initial empty commit -> preferred hints + configure.
        wl_surface* surface = wl_compositor_create_surface(st.compositor);
        wl_surface_add_listener(surface, &kSurfaceListener, &st);
        xdg_surface* xdgSurf = xdg_wm_base_get_xdg_surface(st.xdgWmBase, surface);
        xdg_surface_add_listener(xdgSurf, &kXdgSurfaceListener, &st);
        xdg_toplevel* toplevel = xdg_surface_get_toplevel(xdgSurf);
        xdg_toplevel_add_listener(toplevel, &kToplevelListener, &st);
        xdg_toplevel_set_title(toplevel, "Phosphor Test Window");
        xdg_toplevel_set_app_id(toplevel, "org.phosphor.test");
        wl_surface_commit(surface);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
        QVERIFY(st.configureReceived);
        QCOMPARE(st.preferredScale, 1);
        QCOMPARE(st.preferredTransform, 0u);

        // Attach SHM buffer 1, request frame callback, and commit.
        const std::int32_t w = 64;
        const std::int32_t h = 64;
        const std::int32_t stride = w * 4;
        const int fd = createShmFile(static_cast<std::size_t>(stride * h * 2));
        QVERIFY(fd >= 0);
        wl_shm_pool* pool = wl_shm_create_pool(st.shm, fd, stride * h * 2);
        wl_buffer* buf1 = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
        wl_buffer* buf2 = wl_shm_pool_create_buffer(pool, stride * h, w, h, stride, WL_SHM_FORMAT_ARGB8888);
        wl_buffer_add_listener(buf1, &kBufferListener, &st);
        close(fd);

        wl_callback* frameCb = wl_surface_frame(surface);
        wl_callback_add_listener(frameCb, &kFrameListener, &st);
        wl_surface_attach(surface, buf1, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
        QVERIFY(st.frameDone);
        QVERIFY(st.surfaceEnterCount >= 1);

        // Replacing buf1 with buf2 must emit wl_buffer.release on buf1.
        wl_surface_attach(surface, buf2, 0, 0);
        wl_surface_commit(surface);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
        QCOMPARE(st.bufferReleaseCount, 1);

        // Destroying committed buf2 BEFORE destroying surface must not crash or UAF on teardown.
        wl_buffer_destroy(buf2);
        wl_buffer_destroy(buf1);
        wl_shm_pool_destroy(pool);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);

        // Create a child subsurface, place below parent, and commit.
        wl_surface* subSurf = wl_compositor_create_surface(st.compositor);
        wl_subsurface* sub = wl_subcompositor_get_subsurface(st.subcompositor, subSurf, surface);
        wl_subsurface_set_position(sub, 8, 8);
        wl_subsurface_place_below(sub, surface);
        wl_surface_commit(subSurf);
        wl_surface_commit(surface);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);

        // Create an xdg_popup with an xdg_positioner.
        xdg_positioner* pos = xdg_wm_base_create_positioner(st.xdgWmBase);
        xdg_positioner_set_size(pos, 120, 80);
        xdg_positioner_set_anchor_rect(pos, 10, 10, 20, 20);
        xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
        xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        wl_surface* popSurf = wl_compositor_create_surface(st.compositor);
        xdg_surface* popXdg = xdg_wm_base_get_xdg_surface(st.xdgWmBase, popSurf);
        xdg_surface_add_listener(popXdg, &kXdgSurfaceListener, &st);
        xdg_popup* popup = xdg_surface_get_popup(popXdg, xdgSurf, pos);
        xdg_popup_add_listener(popup, &kPopupListener, &st);
        wl_surface_commit(popSurf);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
        QVERIFY(st.popupConfigured);

        // Detaching buffer with NULL unmaps the toplevel, sends wl_surface.leave,
        // and must NOT emit an unsolicited configure until the next empty commit.
        st.configureReceived = false;
        wl_surface_attach(surface, nullptr, 0, 0);
        wl_surface_commit(surface);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
        QVERIFY(st.surfaceLeaveCount >= 1);
        QVERIFY(!st.configureReceived);

        // Next empty commit starts a fresh initial configure sequence.
        wl_surface_commit(surface);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
        QVERIFY(st.configureReceived);

        // Clean up surface-level client resources in protocol order.
        xdg_popup_destroy(popup);
        xdg_surface_destroy(popXdg);
        wl_surface_destroy(popSurf);
        xdg_positioner_destroy(pos);
        wl_subsurface_destroy(sub);
        wl_surface_destroy(subSurf);
        xdg_toplevel_destroy(toplevel);
        xdg_surface_destroy(xdgSurf);
        wl_surface_destroy(surface);
        QVERIFY(wl_display_roundtrip(clientDpy) >= 0);
    }

    void clientDisconnectWithPendingFrameCallbackDoesNotCrash()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        std::vector<OutputSpec> specs;
        specs.push_back(*parseOutputSpec("1280x720"));

        RunningServer srv;
        QVERIFY(srv.start(specs));
        const std::string socket = srv.compositor.display().socketName();

        wl_display* dpy = wl_display_connect(socket.c_str());
        QVERIFY(dpy != nullptr);
        ClientState st;
        wl_registry* reg = wl_display_get_registry(dpy);
        wl_registry_add_listener(reg, &kRegistryListener, &st);
        QVERIFY(wl_display_roundtrip(dpy) >= 0);

        wl_surface* surf = wl_compositor_create_surface(st.compositor);
        wl_callback* cb = wl_surface_frame(surf);
        wl_surface_commit(surf);
        wl_display_flush(dpy);

        // Disconnect abruptly without destroying wl_callback or waiting for done.
        wl_callback_destroy(cb);
        wl_surface_destroy(surf);
        destroyClientGlobals(st, reg);
        wl_display_disconnect(dpy);

        // Connect a second client and roundtrip to ensure server is completely healthy.
        wl_display* dpy2 = wl_display_connect(socket.c_str());
        QVERIFY(dpy2 != nullptr);
        QVERIFY(wl_display_roundtrip(dpy2) >= 0);
        wl_display_disconnect(dpy2);
    }

    void xdgShellProtocolErrorsDisconnectViolatingClients()
    {
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        std::vector<OutputSpec> specs;
        specs.push_back(*parseOutputSpec("1280x720"));

        RunningServer srv;
        QVERIFY(srv.start(specs));
        const std::string socket = srv.compositor.display().socketName();

        auto expectProtocolError = [&](const wl_interface* expectedIface, std::uint32_t expectedCode, auto&& action) {
            wl_display* dpy = wl_display_connect(socket.c_str());
            QVERIFY(dpy != nullptr);
            auto disconnect = qScopeGuard([&]() {
                wl_display_disconnect(dpy);
            });
            ClientState st;
            wl_registry* reg = wl_display_get_registry(dpy);
            wl_registry_add_listener(reg, &kRegistryListener, &st);
            auto cleanupGlobals = qScopeGuard([&]() {
                destroyClientGlobals(st, reg);
            });
            QVERIFY(wl_display_roundtrip(dpy) >= 0);

            auto cleanupAction = action(dpy, st);
            auto runCleanupAction = qScopeGuard([&]() {
                cleanupAction();
            });
            wl_display_roundtrip(dpy);
            QVERIFY(wl_display_get_error(dpy) == EPROTO);
            const wl_interface* iface = nullptr;
            std::uint32_t objId = 0;
            const std::uint32_t code = wl_display_get_protocol_error(dpy, &iface, &objId);
            QCOMPARE(code, expectedCode);
            if (expectedIface != nullptr) {
                QVERIFY(iface != nullptr);
                QCOMPARE(std::strcmp(iface->name, expectedIface->name), 0);
            }
        };

        // 1. Destroying xdg_wm_base while xdg_surface is alive -> DEFUNCT_SURFACES.
        // Client-side destroy frees the proxy immediately, so wayland-client reports nullptr iface.
        expectProtocolError(nullptr, XDG_WM_BASE_ERROR_DEFUNCT_SURFACES, [&](wl_display*, ClientState& st) {
            wl_surface* s = wl_compositor_create_surface(st.compositor);
            xdg_surface* xs = xdg_wm_base_get_xdg_surface(st.xdgWmBase, s);
            xdg_wm_base_destroy(st.xdgWmBase);
            st.xdgWmBase = nullptr;
            return [xs, s]() {
                xdg_surface_destroy(xs);
                wl_surface_destroy(s);
            };
        });

        // 2. Destroying xdg_surface before its xdg_toplevel -> DEFUNCT_ROLE_OBJECT.
        expectProtocolError(nullptr, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT, [&](wl_display*, ClientState& st) {
            wl_surface* s = wl_compositor_create_surface(st.compositor);
            xdg_surface* xs = xdg_wm_base_get_xdg_surface(st.xdgWmBase, s);
            xdg_toplevel* tl = xdg_surface_get_toplevel(xs);
            xdg_surface_destroy(xs);
            return [tl, s]() {
                xdg_toplevel_destroy(tl);
                wl_surface_destroy(s);
            };
        });

        // 3. ack_configure with unknown serial -> INVALID_SERIAL.
        expectProtocolError(&xdg_surface_interface, XDG_SURFACE_ERROR_INVALID_SERIAL,
                            [&](wl_display*, ClientState& st) {
                                wl_surface* s = wl_compositor_create_surface(st.compositor);
                                xdg_surface* xs = xdg_wm_base_get_xdg_surface(st.xdgWmBase, s);
                                xdg_toplevel* tl = xdg_surface_get_toplevel(xs);
                                xdg_surface_ack_configure(xs, 999999u);
                                return [tl, xs, s]() {
                                    xdg_toplevel_destroy(tl);
                                    xdg_surface_destroy(xs);
                                    wl_surface_destroy(s);
                                };
                            });

        // 4. Attaching a buffer before configure is acknowledged -> UNCONFIGURED_BUFFER.
        expectProtocolError(&xdg_surface_interface, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                            [&](wl_display*, ClientState& st) {
                                wl_surface* s = wl_compositor_create_surface(st.compositor);
                                xdg_surface* xs = xdg_wm_base_get_xdg_surface(st.xdgWmBase, s);
                                xdg_toplevel* tl = xdg_surface_get_toplevel(xs);
                                const int fd = createShmFile(64 * 4);
                                wl_shm_pool* pool = wl_shm_create_pool(st.shm, fd, 64 * 4);
                                wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, 8, 8, 32, WL_SHM_FORMAT_ARGB8888);
                                close(fd);
                                wl_surface_attach(s, buf, 0, 0);
                                wl_surface_commit(s);
                                return [buf, pool, tl, xs, s]() {
                                    wl_buffer_destroy(buf);
                                    wl_shm_pool_destroy(pool);
                                    xdg_toplevel_destroy(tl);
                                    xdg_surface_destroy(xs);
                                    wl_surface_destroy(s);
                                };
                            });
        // 5. Creating xdg_surface on a wl_surface with an existing buffer -> INVALID_SURFACE_STATE.
        expectProtocolError(&xdg_wm_base_interface, XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE,
                            [&](wl_display*, ClientState& st) {
                                wl_surface* s = wl_compositor_create_surface(st.compositor);
                                const int fd = createShmFile(64 * 4);
                                wl_shm_pool* pool = wl_shm_create_pool(st.shm, fd, 64 * 4);
                                wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, 8, 8, 32, WL_SHM_FORMAT_ARGB8888);
                                close(fd);
                                wl_surface_attach(s, buf, 0, 0);
                                wl_surface_commit(s);
                                xdg_surface* xs = xdg_wm_base_get_xdg_surface(st.xdgWmBase, s);
                                return [xs, buf, pool, s]() {
                                    xdg_surface_destroy(xs);
                                    wl_buffer_destroy(buf);
                                    wl_shm_pool_destroy(pool);
                                    wl_surface_destroy(s);
                                };
                            });

        // 6. Committing xdg_toplevel with min_size > max_size -> XDG_TOPLEVEL_ERROR_INVALID_SIZE.
        expectProtocolError(&xdg_toplevel_interface, XDG_TOPLEVEL_ERROR_INVALID_SIZE,
                            [&](wl_display*, ClientState& st) {
                                wl_surface* s = wl_compositor_create_surface(st.compositor);
                                xdg_surface* xs = xdg_wm_base_get_xdg_surface(st.xdgWmBase, s);
                                xdg_toplevel* tl = xdg_surface_get_toplevel(xs);
                                xdg_toplevel_set_max_size(tl, 100, 100);
                                xdg_toplevel_set_min_size(tl, 200, 50);
                                wl_surface_commit(s);
                                return [tl, xs, s]() {
                                    xdg_toplevel_destroy(tl);
                                    xdg_surface_destroy(xs);
                                    wl_surface_destroy(s);
                                };
                            });
    }

    void waylandInfoListsHeadlessOutputs()
    {
        const QString waylandInfoBin = QStandardPaths::findExecutable(QStringLiteral("wayland-info"));
        if (waylandInfoBin.isEmpty()) {
            QSKIP("wayland-info not installed");
        }

        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        QProcess server;
        QProcessEnvironment serverEnv = QProcessEnvironment::systemEnvironment();
        serverEnv.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtimeDir.path());
        serverEnv.insert(QStringLiteral("XDG_STATE_HOME"), runtimeDir.path() + QStringLiteral("/state"));
        serverEnv.remove(QStringLiteral("WAYLAND_DISPLAY"));
        server.setProcessEnvironment(serverEnv);

        server.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
                     QStringList{QStringLiteral("--output"), QStringLiteral("1920x1080@1+0,0"),
                                 QStringLiteral("--output"), QStringLiteral("2560x1440@2+1920,0"),
                                 QStringLiteral("--print-socket")});
        auto stopProcess = qScopeGuard([&]() {
            if (server.state() != QProcess::NotRunning) {
                server.terminate();
                if (!server.waitForFinished(ProcessLimits::kAnswerMs)) {
                    server.kill();
                    server.waitForFinished(2000);
                }
            }
        });
        QVERIFY2(server.waitForStarted(ProcessLimits::kAnswerMs), "phosphor binary failed to start");

        QElapsedTimer deadline;
        deadline.start();
        // Software Vulkan (lavapipe) renders an initial frame on both large
        // headless outputs before printing the Wayland socket.
        while (!server.canReadLine() && server.state() != QProcess::NotRunning
               && deadline.elapsed() < ProcessLimits::kAnswerMs) {
            server.waitForReadyRead(200);
        }
        const QByteArray serverStderr = server.readAllStandardError();
        QVERIFY2(server.canReadLine(),
                 qPrintable(QStringLiteral("phosphor did not print socket name (state=%1, elapsed=%2 ms, stderr=%3)")
                                .arg(static_cast<int>(server.state()))
                                .arg(deadline.elapsed())
                                .arg(QString::fromUtf8(serverStderr))));
        const QString socketName = QString::fromUtf8(server.readLine()).trimmed();
        QVERIFY(!socketName.isEmpty());

        QProcess info;
        QProcessEnvironment infoEnv = QProcessEnvironment::systemEnvironment();
        infoEnv.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtimeDir.path());
        infoEnv.insert(QStringLiteral("WAYLAND_DISPLAY"), socketName);
        info.setProcessEnvironment(infoEnv);
        info.start(waylandInfoBin);
        QVERIFY2(info.waitForFinished(ProcessLimits::kAnswerMs), "wayland-info timed out");
        const QString output = QString::fromUtf8(info.readAllStandardOutput());
        QCOMPARE(info.exitStatus(), QProcess::NormalExit);
        QCOMPARE(info.exitCode(), 0);
        QVERIFY(output.contains(QStringLiteral("wl_compositor")));
        QVERIFY(output.contains(QStringLiteral("wl_subcompositor")));
        QVERIFY(output.contains(QStringLiteral("wl_shm")));
        QVERIFY(output.contains(QStringLiteral("xdg_wm_base")));
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
        QVERIFY(output.contains(QStringLiteral("xdg_toplevel_tag_manager_v1")));
#endif
#ifdef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
        QVERIFY(output.contains(QStringLiteral("xdg_system_bell_v1")));
#endif
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QVERIFY(output.contains(QStringLiteral("xdg_session_manager_v1")));
#endif
        QVERIFY(output.contains(QStringLiteral("zxdg_output_manager_v1")));
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
        QVERIFY(output.contains(QStringLiteral("wp_pointer_warp_v1")));
#endif
        QVERIFY(output.contains(QStringLiteral("HEADLESS-1")));
        QVERIFY(output.contains(QStringLiteral("HEADLESS-2")));
        QVERIFY(output.contains(QStringLiteral("width: 1920 px, height: 1080 px")));
        QVERIFY(output.contains(QStringLiteral("width: 2560 px, height: 1440 px")));
        QVERIFY(output.contains(QStringLiteral("logical_width: 1280, logical_height: 720")));
    }

    void xdgToplevelTagLifecycle()
    {
#ifndef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
        QSKIP("wayland-protocols does not provide xdg-toplevel-tag-v1");
#else
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        std::vector<OutputSpec> specs;
        specs.push_back(*parseOutputSpec("1280x720"));

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        auto compGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        int metadataChangedCount = 0;
        PlacementObserver obs{};
        obs.userData = &metadataChangedCount;
        obs.onViewMetadataChanged = [](void* ud, ViewId) {
            ++(*static_cast<int*>(ud));
        };
        comp.setPlacementObserver(obs);
        auto clearObs = qScopeGuard([&]() {
            comp.setPlacementObserver(PlacementObserver{});
        });

        auto pump = [&](wl_display* dpy, int rounds = 4) -> bool {
            const int fd = wl_display_get_fd(dpy);
            for (int i = 0; i < rounds; ++i) {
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
                if (wl_display_dispatch_pending(dpy) < 0) {
                    return false;
                }
                if (wl_display_get_error(dpy) != 0) {
                    return false;
                }
            }
            return wl_display_get_error(dpy) == 0;
        };

        const std::string socket = comp.display().socketName();
        wl_display* dpy = wl_display_connect(socket.c_str());
        QVERIFY(dpy != nullptr);
        auto disconnectDpy = qScopeGuard([&]() {
            wl_display_disconnect(dpy);
        });

        ClientState st;
        wl_registry* reg = wl_display_get_registry(dpy);
        wl_registry_add_listener(reg, &kRegistryListener, &st);
        auto cleanupGlobals = qScopeGuard([&]() {
            destroyClientGlobals(st, reg);
        });
        QVERIFY(pump(dpy));
        QCOMPARE(wl_display_get_error(dpy), 0);
        QVERIFY(st.compositor != nullptr);
        QVERIFY(st.shm != nullptr);
        QVERIFY(st.xdgWmBase != nullptr);
        QVERIFY(st.xdgToplevelTagMgr != nullptr);
        QCOMPARE(st.xdgToplevelTagVersion, 1u);

        wl_surface* surf = wl_compositor_create_surface(st.compositor);
        xdg_surface* xdgSurf = xdg_wm_base_get_xdg_surface(st.xdgWmBase, surf);
        xdg_surface_add_listener(xdgSurf, &kXdgSurfaceListener, &st);
        xdg_toplevel* toplevel = xdg_surface_get_toplevel(xdgSurf);
        xdg_toplevel_add_listener(toplevel, &kToplevelListener, &st);

        // 1. Set tag and description before initial commit/map.
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(st.xdgToplevelTagMgr, toplevel, "settings");
        xdg_toplevel_tag_manager_v1_set_toplevel_description(st.xdgToplevelTagMgr, toplevel, "Settings Dialog");
        QVERIFY(pump(dpy));
        QCOMPARE(wl_display_get_error(dpy), 0);

        QCOMPARE(comp.xdgToplevels().size(), std::size_t{1});
        QCOMPARE(comp.views().size(), std::size_t{1});
        const XdgToplevelId tlId = comp.xdgToplevels().ids().front();
        const ViewId viewId = comp.views().ids().front();
        QCOMPARE(comp.xdgToplevels().cold(tlId)->tag, std::string("settings"));
        QCOMPARE(comp.xdgToplevels().cold(tlId)->description, std::string("Settings Dialog"));
        QCOMPARE(comp.views().cold(viewId)->windowTag, std::string("settings"));
        QCOMPARE(comp.views().cold(viewId)->windowDescription, std::string("Settings Dialog"));
        QCOMPARE(metadataChangedCount, 2);

        // 2. Setting identical values produces no redundant metadata notification.
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(st.xdgToplevelTagMgr, toplevel, "settings");
        xdg_toplevel_tag_manager_v1_set_toplevel_description(st.xdgToplevelTagMgr, toplevel, "Settings Dialog");
        QVERIFY(pump(dpy));
        QCOMPARE(metadataChangedCount, 2);

        // 3. Initial commit + map retains the pre-map tag and description.
        wl_surface_commit(surf);
        QVERIFY(pump(dpy));
        QVERIFY(st.configureReceived);

        const int fd = createShmFile(64 * 64 * 4);
        QVERIFY(fd >= 0);
        wl_shm_pool* pool = wl_shm_create_pool(st.shm, fd, 64 * 64 * 4);
        wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, 64, 64, 64 * 4, WL_SHM_FORMAT_ARGB8888);
        close(fd);
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_commit(surf);
        QVERIFY(pump(dpy));
        QVERIFY(comp.views().hot(viewId)->mapped);
        QCOMPARE(comp.views().cold(viewId)->windowTag, std::string("settings"));
        QCOMPARE(comp.views().cold(viewId)->windowDescription, std::string("Settings Dialog"));

        // 4. Updating after map takes effect immediately without requiring wl_surface.commit.
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(st.xdgToplevelTagMgr, toplevel, "e-mail composer");
        xdg_toplevel_tag_manager_v1_set_toplevel_description(st.xdgToplevelTagMgr, toplevel, "E-mail Composer");
        QVERIFY(pump(dpy));
        QCOMPARE(comp.xdgToplevels().cold(tlId)->tag, std::string("e-mail composer"));
        QCOMPARE(comp.xdgToplevels().cold(tlId)->description, std::string("E-mail Composer"));
        QCOMPARE(comp.views().cold(viewId)->windowTag, std::string("e-mail composer"));
        QCOMPARE(comp.views().cold(viewId)->windowDescription, std::string("E-mail Composer"));
        QCOMPARE(metadataChangedCount, 4);

        // 5. Clearing with empty strings clears stored tag and description, and repeat clear is a no-op.
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(st.xdgToplevelTagMgr, toplevel, "");
        xdg_toplevel_tag_manager_v1_set_toplevel_description(st.xdgToplevelTagMgr, toplevel, "");
        QVERIFY(pump(dpy));
        QVERIFY(comp.xdgToplevels().cold(tlId)->tag.empty());
        QVERIFY(comp.xdgToplevels().cold(tlId)->description.empty());
        QVERIFY(comp.views().cold(viewId)->windowTag.empty());
        QVERIFY(comp.views().cold(viewId)->windowDescription.empty());
        QCOMPARE(metadataChangedCount, 6);

        xdg_toplevel_tag_manager_v1_set_toplevel_tag(st.xdgToplevelTagMgr, toplevel, "");
        QVERIFY(pump(dpy));
        QCOMPARE(metadataChangedCount, 6);

        // 6. Over-length multi-byte UTF-8 tag and description inputs clamp on a codepoint boundary.
        const std::string euro = "\xE2\x82\xAC"; // 3-byte UTF-8 U+20AC
        std::string longTagUtf8;
        while (longTagUtf8.size() <= XdgToplevelTagGlobal::kMaxTagBytes + 12) {
            longTagUtf8 += euro;
        }
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(st.xdgToplevelTagMgr, toplevel, longTagUtf8.c_str());
        QVERIFY(pump(dpy));
        const std::string& clampedTag = comp.views().cold(viewId)->windowTag;
        QCOMPARE(clampedTag.size(), (XdgToplevelTagGlobal::kMaxTagBytes / 3u) * 3u);
        const QString decodedTag = QString::fromUtf8(clampedTag.data(), static_cast<qsizetype>(clampedTag.size()));
        QCOMPARE(decodedTag.toUtf8().toStdString(), clampedTag);

        std::string longDescUtf8;
        while (longDescUtf8.size() <= XdgToplevelTagGlobal::kMaxDescriptionBytes + 12) {
            longDescUtf8 += euro;
        }
        xdg_toplevel_tag_manager_v1_set_toplevel_description(st.xdgToplevelTagMgr, toplevel, longDescUtf8.c_str());
        QVERIFY(pump(dpy));
        const std::string& clampedDesc = comp.views().cold(viewId)->windowDescription;
        QCOMPARE(clampedDesc.size(), (XdgToplevelTagGlobal::kMaxDescriptionBytes / 3u) * 3u);
        const QString decodedDesc = QString::fromUtf8(clampedDesc.data(), static_cast<qsizetype>(clampedDesc.size()));
        QCOMPARE(decodedDesc.toUtf8().toStdString(), clampedDesc);

        // 7. Destroying the manager object preserves existing toplevel tags and descriptions.
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(st.xdgToplevelTagMgr, toplevel, "main window");
        xdg_toplevel_tag_manager_v1_set_toplevel_description(st.xdgToplevelTagMgr, toplevel, "Main Window");
        QVERIFY(pump(dpy));
        xdg_toplevel_tag_manager_v1_destroy(st.xdgToplevelTagMgr);
        st.xdgToplevelTagMgr = nullptr;
        QVERIFY(pump(dpy));
        QCOMPARE(comp.xdgToplevels().cold(tlId)->tag, std::string("main window"));
        QCOMPARE(comp.xdgToplevels().cold(tlId)->description, std::string("Main Window"));
        QCOMPARE(comp.views().cold(viewId)->windowTag, std::string("main window"));
        QCOMPARE(comp.views().cold(viewId)->windowDescription, std::string("Main Window"));

        // 8. Null-buffer unmap and remap preserve toplevel tag and description across xdg_surface reset.
        wl_surface_attach(surf, nullptr, 0, 0);
        wl_surface_commit(surf);
        QVERIFY(pump(dpy));
        QVERIFY(!comp.views().hot(viewId)->mapped);
        QCOMPARE(comp.xdgToplevels().cold(tlId)->tag, std::string("main window"));
        QCOMPARE(comp.xdgToplevels().cold(tlId)->description, std::string("Main Window"));
        QCOMPARE(comp.views().cold(viewId)->windowTag, std::string("main window"));
        QCOMPARE(comp.views().cold(viewId)->windowDescription, std::string("Main Window"));

        st.configureReceived = false;
        wl_surface_commit(surf);
        QVERIFY(pump(dpy));
        QVERIFY(st.configureReceived);
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_commit(surf);
        QVERIFY(pump(dpy));
        QVERIFY(comp.views().hot(viewId)->mapped);
        QCOMPARE(comp.xdgToplevels().cold(tlId)->tag, std::string("main window"));
        QCOMPARE(comp.xdgToplevels().cold(tlId)->description, std::string("Main Window"));
        QCOMPARE(comp.views().cold(viewId)->windowTag, std::string("main window"));
        QCOMPARE(comp.views().cold(viewId)->windowDescription, std::string("Main Window"));

        // 9. Destroying the toplevel cleans up without leaks or errors. Stale IDs are safe no-ops.
        wl_buffer_destroy(buf);
        wl_shm_pool_destroy(pool);
        xdg_toplevel_destroy(toplevel);
        xdg_surface_destroy(xdgSurf);
        wl_surface_destroy(surf);
        QVERIFY(pump(dpy));
        QCOMPARE(wl_display_get_error(dpy), 0);
        QVERIFY(comp.xdgToplevels().empty());
        QVERIFY(comp.views().empty());

        const int beforeInert = metadataChangedCount;
        comp.setToplevelTag(XdgToplevelId{}, "ignored");
        comp.setToplevelTag(tlId, "stale");
        comp.setToplevelDescription(XdgToplevelId{}, "ignored");
        comp.setToplevelDescription(tlId, "stale");
        QCOMPARE(metadataChangedCount, beforeInert);

        // 10. Abrupt client disconnect while manager is bound cleans up server tracking safely.
        {
            wl_display* dpy2 = wl_display_connect(socket.c_str());
            QVERIFY(dpy2 != nullptr);
            ClientState st2;
            wl_registry* reg2 = wl_display_get_registry(dpy2);
            wl_registry_add_listener(reg2, &kRegistryListener, &st2);
            QVERIFY(pump(dpy2));
            QVERIFY(st2.xdgToplevelTagMgr != nullptr);
            // Disconnect without sending xdg_toplevel_tag_manager_v1.destroy so the server resource
            // destructor runs on client teardown.
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(st2.xdgToplevelTagMgr));
            st2.xdgToplevelTagMgr = nullptr;
            destroyClientGlobals(st2, reg2);
            wl_display_disconnect(dpy2);
            comp.display().dispatchPending(0);
            comp.display().flushClients();
            QVERIFY(pump(dpy));
            QCOMPARE(wl_display_get_error(dpy), 0);
        }

        // 11. Leaving a manager bound across Compositor::shutdown exercises destroy() and clearBindings().
        {
            wl_display* dpy3 = wl_display_connect(socket.c_str());
            QVERIFY(dpy3 != nullptr);
            ClientState st3;
            wl_registry* reg3 = wl_display_get_registry(dpy3);
            wl_registry_add_listener(reg3, &kRegistryListener, &st3);
            QVERIFY(pump(dpy3));
            QVERIFY(st3.xdgToplevelTagMgr != nullptr);

            // Shut down the compositor while dpy3 still holds a live server-side manager resource.
            comp.shutdown();
            QVERIFY(!comp.xdgToplevelTag().isActive());

            destroyClientGlobals(st3, reg3);
            wl_display_disconnect(dpy3);
        }
#endif
    }

    void pointerWarpProtocolHonorsValidWarpsAndRejectsInvalidRequests()
    {
#ifndef PHOSPHOR_HAVE_WP_POINTER_WARP
        QSKIP("pointer-warp-v1 XML not available in wayland-protocols");
#else
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        std::vector<OutputSpec> specs;
        specs.push_back(*parseOutputSpec("1280x720@1+0,0"));

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        const std::string socket = comp.display().socketName();
        QVERIFY(!socket.empty());

        WarpClient clientA;
        WarpClient clientB;
        WarpWindow winA1;
        WarpWindow winA2;
        WarpWindow winB;
        auto cleanupClients = qScopeGuard([&]() {
            winA1.destroy();
            winA2.destroy();
            winB.destroy();
            clientA.destroy();
            clientB.destroy();
        });

        QVERIFY(clientA.connect(socket, comp, WlSeatGlobal::SeatVersion));
        QCOMPARE(clientA.warpVersion, 1u);
        QVERIFY(clientB.connect(socket, comp, 9u));
        QCOMPARE(clientB.boundSeatVersion, 9u);
        QCOMPARE(clientB.warpVersion, 1u);

        QVERIFY(clientA.createToplevel(winA1, comp, 200, 150));
        QVERIFY(clientA.createToplevel(winA2, comp, 200, 150));
        QVERIFY(clientB.createToplevel(winB, comp, 200, 150));

        // Position the three views cleanly without overlap.
        const std::vector<ViewId> views = comp.views().ids();
        QCOMPARE(views.size(), std::size_t{3});
        const ViewId viewA1 = views[0];
        const ViewId viewA2 = views[1];
        const ViewId viewB = views[2];
        comp.setViewGeometry(viewA1, RectI{100, 100, 200, 150});
        comp.setViewGeometry(viewA2, RectI{350, 100, 200, 150});
        comp.setViewGeometry(viewB, RectI{600, 100, 200, 150});

        // 1. Valid warp on focused xdg_toplevel (v11 wl_pointer.warp + frame when available).
        comp.injectPointerMotionAbsolute(1, 120.0, 120.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        QCOMPARE(clientA.enteredSurface, winA1.surface);
        const std::uint32_t serialA1 = clientA.lastEnterSerial;

        clientA.resetEventCounters();
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA1.surface, clientA.pointer, wl_fixed_from_double(150.5),
                                        wl_fixed_from_double(75.25), serialA1);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 250.5);
        QCOMPARE(comp.input().pointerY(), 175.25);
        QCOMPARE(comp.softwareCursor().logicalX, static_cast<std::int32_t>(std::lround(250.5)));
        QCOMPARE(comp.softwareCursor().logicalY, static_cast<std::int32_t>(std::lround(175.25)));
        QVERIFY(clientA.frameCount >= 1);
#ifdef WL_POINTER_WARP_SINCE_VERSION
        if (clientA.boundSeatVersion >= WL_POINTER_WARP_SINCE_VERSION) {
            QCOMPARE(clientA.warpCount, 1);
            QCOMPARE(clientA.lastWarpX, 150.5);
            QCOMPARE(clientA.lastWarpY, 75.25);
            QCOMPARE(clientA.motionCount, 0);
        } else {
            QCOMPARE(clientA.motionCount, 1);
            QCOMPARE(clientA.lastMotionX, 150.5);
            QCOMPARE(clientA.lastMotionY, 75.25);
        }
#else
        QCOMPARE(clientA.motionCount, 1);
        QCOMPARE(clientA.lastMotionX, 150.5);
        QCOMPARE(clientA.lastMotionY, 75.25);
#endif

        // 2. Valid warp on wl_seat v9 client emits wl_pointer.motion with monotonic timestamp + frame.
        comp.injectPointerMotionAbsolute(2, 620.0, 120.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        clientB.pump(comp);
        QCOMPARE(clientB.enteredSurface, winB.surface);
        const std::uint32_t serialB = clientB.lastEnterSerial;

        comp.setClockOverrideNs(42'000'000'000ULL);
        clientB.resetEventCounters();
        wp_pointer_warp_v1_warp_pointer(clientB.warpMgr, winB.surface, clientB.pointer, wl_fixed_from_double(80.0),
                                        wl_fixed_from_double(90.0), serialB);
        clientB.pump(comp);
        comp.setClockOverrideNs(std::nullopt);
        QCOMPARE(wl_display_get_error(clientB.display), 0);
        QCOMPARE(comp.input().pointerX(), 680.0);
        QCOMPARE(comp.input().pointerY(), 190.0);
        QCOMPARE(clientB.motionCount, 1);
        QCOMPARE(clientB.lastMotionTime, 42000u);
        QCOMPARE(clientB.lastMotionX, 80.0);
        QCOMPARE(clientB.lastMotionY, 90.0);
        QCOMPARE(clientB.warpCount, 0);
        QVERIFY(clientB.frameCount >= 1);

        // 2b. wl_pointer.warp frame isolation when m_pointerFrameDirty is true.
        comp.injectPointerMotionAbsolute(20, 120.0, 120.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        clientB.pump(comp);
        const std::uint32_t serialFrameIso = clientA.lastEnterSerial;
        clientA.resetEventCounters();
        // Inject motion without flushing wl_pointer.frame so m_pointerFrameDirty is true.
        comp.injectPointerMotionAbsolute(21, 130.0, 130.0);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA1.surface, clientA.pointer, wl_fixed_from_double(70.0),
                                        wl_fixed_from_double(80.0), serialFrameIso);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 170.0);
        QCOMPARE(comp.input().pointerY(), 180.0);
#ifdef WL_POINTER_WARP_SINCE_VERSION
        if (clientA.boundSeatVersion >= WL_POINTER_WARP_SINCE_VERSION) {
            const std::vector<std::string> expected{"motion", "frame", "warp", "frame"};
            QCOMPARE(clientA.eventLog, expected);
        }
#endif

        // 2c. Multiple wl_pointer resources on one client: releasing one keeps the other working.
        wl_pointer* extraPointer = wl_seat_get_pointer(clientA.seat);
        QVERIFY(extraPointer != nullptr);
        clientA.pump(comp);
        wl_pointer_release(extraPointer);
        clientA.pump(comp);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA1.surface, clientA.pointer, wl_fixed_from_double(55.0),
                                        wl_fixed_from_double(45.0), serialFrameIso);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 155.0);
        QCOMPARE(comp.input().pointerY(), 145.0);

        // 2d. Custom wl_surface.set_input_region: reject inside surface bounds but outside input region.
        wl_region* customInput = wl_compositor_create_region(clientA.compositor);
        wl_region_add(customInput, 0, 0, 100, 100);
        wl_surface_set_input_region(winA1.surface, customInput);
        wl_region_destroy(customInput);
        wl_surface_commit(winA1.surface);
        clientA.pump(comp);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA1.surface, clientA.pointer, wl_fixed_from_double(150.0),
                                        wl_fixed_from_double(120.0), serialFrameIso);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 155.0);
        QCOMPARE(comp.input().pointerY(), 145.0);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA1.surface, clientA.pointer, wl_fixed_from_double(50.0),
                                        wl_fixed_from_double(50.0), serialFrameIso);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 150.0);
        QCOMPARE(comp.input().pointerY(), 150.0);
        // Restore full input region.
        wl_surface_set_input_region(winA1.surface, nullptr);
        wl_surface_commit(winA1.surface);
        clientA.pump(comp);

        // 2e. Occluded target coordinate rejection when another view overlaps the focused surface.
        comp.setViewGeometry(viewB, RectI{200, 100, 200, 150});
        comp.raiseView(viewB);
        comp.injectPointerMotionAbsolute(22, 120.0, 120.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        clientB.pump(comp);
        QCOMPARE(clientA.enteredSurface, winA1.surface);
        const std::uint32_t serialOccluded = clientA.lastEnterSerial;
        // (150, 50) in winA1 maps to global (250, 150), which is covered by viewB.
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA1.surface, clientA.pointer, wl_fixed_from_double(150.0),
                                        wl_fixed_from_double(50.0), serialOccluded);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 120.0);
        QCOMPARE(comp.input().pointerY(), 120.0);
        // Restore viewB position.
        comp.setViewGeometry(viewB, RectI{600, 100, 200, 150});

        // 3. Valid warp during an implicit pointer grab (mouse button held).
        comp.injectPointerMotionAbsolute(3, 120.0, 120.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        clientB.pump(comp);
        QCOMPARE(clientA.enteredSurface, winA1.surface);
        const std::uint32_t serialA1Grab = clientA.lastEnterSerial;

        comp.injectPointerButton(4, 272 /* BTN_LEFT */, true);
        comp.injectPointerFrame();
        clientA.pump(comp);
        QVERIFY(!comp.input().pressedButtons().empty());

        clientA.resetEventCounters();
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA1.surface, clientA.pointer, wl_fixed_from_double(40.0),
                                        wl_fixed_from_double(60.0), serialA1Grab);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 140.0);
        QCOMPARE(comp.input().pointerY(), 160.0);
        QVERIFY(clientA.frameCount >= 1);

        comp.injectPointerButton(5, 272 /* BTN_LEFT */, false);
        comp.injectPointerFrame();
        clientA.pump(comp);
        QVERIFY(comp.input().pressedButtons().empty());

        // 4. Valid warp using an enter serial from another surface of the SAME client.
        comp.injectPointerMotionAbsolute(6, 370.0, 120.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        QCOMPARE(clientA.enteredSurface, winA2.surface);
        const std::uint32_t serialA2 = clientA.lastEnterSerial;
        QVERIFY(serialA2 != serialA1Grab);

        clientA.resetEventCounters();
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(110.0),
                                        wl_fixed_from_double(50.0), serialA1Grab);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 460.0);
        QCOMPARE(comp.input().pointerY(), 150.0);
        QVERIFY(clientA.frameCount >= 1);

        // 5a. Reject warp targeting unfocused surface of same client or different client.
        clientA.resetEventCounters();
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA1.surface, clientA.pointer, wl_fixed_from_double(20.0),
                                        wl_fixed_from_double(20.0), serialA2);
        wp_pointer_warp_v1_warp_pointer(clientB.warpMgr, winB.surface, clientB.pointer, wl_fixed_from_double(20.0),
                                        wl_fixed_from_double(20.0), serialB);
        clientA.pump(comp);
        clientB.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(wl_display_get_error(clientB.display), 0);
        QCOMPARE(comp.input().pointerX(), 460.0);
        QCOMPARE(comp.input().pointerY(), 150.0);
        QCOMPARE(clientA.warpCount, 0);
        QCOMPARE(clientA.motionCount, 0);

        // 5b. Reject wrong serial.
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(25.0),
                                        wl_fixed_from_double(25.0), serialA2 + 999u);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(25.0),
                                        wl_fixed_from_double(25.0), 0u);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 460.0);
        QCOMPARE(comp.input().pointerY(), 150.0);

        // 5c. Reject stale enter serial after focus left clientA and returned.
        comp.injectPointerMotionAbsolute(7, 620.0, 120.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        clientB.pump(comp);
        comp.injectPointerMotionAbsolute(8, 370.0, 120.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        clientB.pump(comp);
        const std::uint32_t serialA2Fresh = clientA.lastEnterSerial;
        QVERIFY(serialA2Fresh != serialA2);

        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(30.0),
                                        wl_fixed_from_double(30.0), serialA2);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(30.0),
                                        wl_fixed_from_double(30.0), serialA1Grab);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 370.0);
        QCOMPARE(comp.input().pointerY(), 120.0);

        // 5d. Reject out-of-bounds coordinates (negative, == width/height, > width/height).
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(-1.0),
                                        wl_fixed_from_double(10.0), serialA2Fresh);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(10.0),
                                        wl_fixed_from_double(-0.5), serialA2Fresh);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(200.0),
                                        wl_fixed_from_double(10.0), serialA2Fresh);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(10.0),
                                        wl_fixed_from_double(150.0), serialA2Fresh);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(500.0),
                                        wl_fixed_from_double(500.0), serialA2Fresh);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 370.0);
        QCOMPARE(comp.input().pointerY(), 120.0);

        // 5e. Reject warp when no surface has pointer focus.
        comp.injectPointerMotionAbsolute(9, 10.0, 10.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        QVERIFY(!comp.input().pointerFocus().isValid());
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(10.0),
                                        wl_fixed_from_double(10.0), serialA2Fresh);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 10.0);
        QCOMPARE(comp.input().pointerY(), 10.0);

        // 5f. Reject warp on unmapped surface and on mismatched client/pointer resources.
        comp.injectPointerMotionAbsolute(10, 370.0, 120.0);
        comp.injectPointerFrame();
        clientA.pump(comp);
        const std::uint32_t serialBeforeUnmap = clientA.lastEnterSerial;
        const SurfaceId focusedA2 = comp.input().pointerFocus();
        QVERIFY(focusedA2.isValid());
        const ViewHot* const vhB = comp.views().hot(viewB);
        QVERIFY(vhB != nullptr);
        wl_resource* const surfA2Res = comp.surfaces().cold(focusedA2)->resource;
        wl_resource* const surfBRes = comp.surfaces().cold(vhB->surface)->resource;
        QVERIFY(surfA2Res != nullptr);
        QVERIFY(surfBRes != nullptr);
        wl_client* const cliA = wl_resource_get_client(surfA2Res);
        wl_client* const cliB = wl_resource_get_client(surfBRes);
        QVERIFY(cliA != cliB);
        // Mismatched client, same-client non-pointer resource, and non-finite coordinates all reject cleanly.
        QVERIFY(!comp.warpPointerForClient(cliB, surfA2Res, surfBRes, 50.0, 50.0, serialBeforeUnmap));
        QVERIFY(!comp.warpPointerForClient(cliA, surfA2Res, surfBRes, 50.0, 50.0, serialBeforeUnmap));
        QVERIFY(!comp.warpPointerForClient(cliA, surfA2Res, surfA2Res, 50.0, 50.0, serialBeforeUnmap));
        QVERIFY(!comp.warpPointerForClient(cliA, surfA2Res, surfA2Res, std::numeric_limits<double>::quiet_NaN(), 50.0,
                                           serialBeforeUnmap));
        QCOMPARE(comp.input().pointerX(), 370.0);
        QCOMPARE(comp.input().pointerY(), 120.0);

        wl_surface_attach(winA2.surface, nullptr, 0, 0);
        wl_surface_commit(winA2.surface);
        clientA.pump(comp);
        wp_pointer_warp_v1_warp_pointer(clientA.warpMgr, winA2.surface, clientA.pointer, wl_fixed_from_double(40.0),
                                        wl_fixed_from_double(40.0), serialBeforeUnmap);
        clientA.pump(comp);
        QCOMPARE(wl_display_get_error(clientA.display), 0);
        QCOMPARE(comp.input().pointerX(), 370.0);
        QCOMPARE(comp.input().pointerY(), 120.0);

        // 6. Abrupt client disconnect with bound wp_pointer_warp_v1 and Compositor::shutdown() with active binding.
        // Shut down clientA's socket before proxy teardown so the server observes an abrupt disconnect
        // with wp_pointer_warp_v1 still bound, while client-side proxies still free cleanly.
        ::shutdown(wl_display_get_fd(clientA.display), SHUT_RDWR);
        winA1.destroy();
        winA2.destroy();
        clientA.destroy();

        comp.display().dispatchPending(5);
        comp.injectPointerMotionAbsolute(11, 620.0, 120.0);
        comp.injectPointerFrame();
        clientB.pump(comp);
        const std::uint32_t serialBAfterDisconnect = clientB.lastEnterSerial;
        wp_pointer_warp_v1_warp_pointer(clientB.warpMgr, winB.surface, clientB.pointer, wl_fixed_from_double(55.0),
                                        wl_fixed_from_double(65.0), serialBAfterDisconnect);
        clientB.pump(comp);
        QCOMPARE(wl_display_get_error(clientB.display), 0);
        QCOMPARE(comp.input().pointerX(), 655.0);
        QCOMPARE(comp.input().pointerY(), 165.0);

        // Shut down compositor while clientB still holds a live bound wp_pointer_warp_v1 resource.
        comp.shutdown();

        // 7. Negative-origin multi-output warping and clamping consistency.
        {
            std::vector<OutputSpec> negSpecs;
            negSpecs.push_back(*parseOutputSpec("1280x720@1+-1280,0"));
            negSpecs.push_back(*parseOutputSpec("1280x720@1+0,0"));

            Compositor negComp;
            QVERIFY(negComp.init(std::make_unique<HeadlessBackend>(negSpecs)));
            auto shutdownNeg = qScopeGuard([&]() {
                negComp.shutdown();
            });
            const std::string negSock = negComp.display().socketName();
            QVERIFY(!negSock.empty());

            WarpClient negClient;
            WarpWindow negWin;
            auto cleanupNeg = qScopeGuard([&]() {
                negWin.destroy();
                negClient.destroy();
            });
            QVERIFY(negClient.connect(negSock, negComp, WlSeatGlobal::SeatVersion));
            QVERIFY(negClient.createToplevel(negWin, negComp, 200, 150));

            const std::vector<ViewId> negViews = negComp.views().ids();
            QCOMPARE(negViews.size(), std::size_t{1});
            negComp.setViewGeometry(negViews[0], RectI{-500, 100, 200, 150});

            negComp.injectPointerMotionAbsolute(1, -480.0, 120.0);
            negComp.injectPointerFrame();
            negClient.pump(negComp);
            QCOMPARE(negClient.enteredSurface, negWin.surface);
            const std::uint32_t negSerial = negClient.lastEnterSerial;

            negClient.resetEventCounters();
            wp_pointer_warp_v1_warp_pointer(negClient.warpMgr, negWin.surface, negClient.pointer,
                                            wl_fixed_from_double(50.0), wl_fixed_from_double(60.0), negSerial);
            negClient.pump(negComp);
            QCOMPARE(wl_display_get_error(negClient.display), 0);
            QCOMPARE(negComp.input().pointerX(), -450.0);
            QCOMPARE(negComp.input().pointerY(), 160.0);

            // Position window straddling the left edge of the negative-origin output (-1330..-1130)
            // so a requested local x=10 (global -1320) clamps to -1280 (local x=50).
            negComp.setViewGeometry(negViews[0], RectI{-1330, 100, 200, 150});
            negClient.resetEventCounters();
            wp_pointer_warp_v1_warp_pointer(negClient.warpMgr, negWin.surface, negClient.pointer,
                                            wl_fixed_from_double(10.0), wl_fixed_from_double(40.0), negSerial);
            negClient.pump(negComp);
            QCOMPARE(wl_display_get_error(negClient.display), 0);
            QCOMPARE(negComp.input().pointerX(), -1280.0);
            QCOMPARE(negComp.input().pointerY(), 140.0);
#ifdef WL_POINTER_WARP_SINCE_VERSION
            if (negClient.boundSeatVersion >= WL_POINTER_WARP_SINCE_VERSION) {
                QCOMPARE(negClient.warpCount, 1);
                QCOMPARE(negClient.lastWarpX, 50.0);
                QCOMPARE(negClient.lastWarpY, 40.0);
            }
#endif
        }
#endif
    }

    void xdgSystemBellLifecycleAndRateLimit()
    {
#ifndef PHOSPHOR_HAVE_XDG_SYSTEM_BELL
        QSKIP("wayland-protocols does not ship xdg-system-bell-v1.xml");
#else
        ScopedRuntimeDir runtimeDir;
        QVERIFY(runtimeDir.isValid());

        std::vector<OutputSpec> specs;
        specs.push_back(*parseOutputSpec("1280x720"));
        auto backend = std::make_unique<HeadlessBackend>(std::move(specs));
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        QVERIFY(comp.xdgSystemBell().isActive());

        std::uint64_t nowNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(nowNs);

        std::vector<SystemBellEvent> events;
        SystemBellObserver bellObs;
        bellObs.userData = &events;
        bellObs.onSystemBell = [](void* ud, const SystemBellEvent& ev) {
            static_cast<std::vector<SystemBellEvent>*>(ud)->push_back(ev);
        };
        comp.setSystemBellObserver(bellObs);
        auto clearBellObserver = qScopeGuard([&]() {
            comp.setSystemBellObserver(SystemBellObserver{});
        });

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
                if (wl_display_dispatch_pending(dpy) < 0) {
                    return false;
                }
                if (wl_display_get_error(dpy) != 0) {
                    return false;
                }
            }
            return wl_display_get_error(dpy) == 0;
        };

        const std::string socket = comp.display().socketName();
        wl_display* dpy1 = wl_display_connect(socket.c_str());
        QVERIFY(dpy1 != nullptr);
        auto disconnectDpy1 = qScopeGuard([&]() {
            wl_display_disconnect(dpy1);
        });

        ClientState st1;
        wl_registry* reg1 = wl_display_get_registry(dpy1);
        wl_registry_add_listener(reg1, &kRegistryListener, &st1);
        auto cleanupGlobals1 = qScopeGuard([&]() {
            destroyClientGlobals(st1, reg1);
        });
        QVERIFY(pump(dpy1));
        QCOMPARE(wl_display_get_error(dpy1), 0);
        QVERIFY(st1.compositor != nullptr);
        QVERIFY(st1.subcompositor != nullptr);
        QVERIFY(st1.shm != nullptr);
        QVERIFY(st1.xdgWmBase != nullptr);
        QVERIFY(st1.xdgSystemBell != nullptr);
        QCOMPARE(st1.xdgSystemBellVersion, 1u);

        // 1. ring(null) delivers a bell event with empty window metadata and no protocol error.
        xdg_system_bell_v1_ring(st1.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy1));
        QCOMPARE(wl_display_get_error(dpy1), 0);
        QCOMPARE(events.size(), std::size_t{1});
        QVERIFY(!events[0].viewId.isValid());
        QVERIFY(events[0].windowId.empty());
        QVERIFY(events[0].appId.empty());
        QVERIFY(events[0].outputName.empty());
        QCOMPARE(events[0].timestampMs, nowNs / 1'000'000ULL);
        QCOMPARE(comp.xdgSystemBell().trackedClientCount(), std::size_t{1});

        // 2. Rapid burst from the same client is suppressed until per-client cooldown elapses.
        xdg_system_bell_v1_ring(st1.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy1));
        QCOMPARE(events.size(), std::size_t{1});

        nowNs += XdgSystemBellGlobal::kPerClientCooldownNs - 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(st1.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy1));
        QCOMPARE(events.size(), std::size_t{1});

        nowNs += 1'000'000ULL;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(st1.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy1));
        QCOMPARE(events.size(), std::size_t{2});
        QCOMPARE(events[1].timestampMs, nowNs / 1'000'000ULL);

        // 2b. Destroying and rebinding xdg_system_bell_v1 on the same client preserves per-client cooldown.
        QVERIFY(st1.xdgSystemBellGlobalName != 0);
        xdg_system_bell_v1_destroy(st1.xdgSystemBell);
        st1.xdgSystemBell = nullptr;
        QVERIFY(pump(dpy1));
        QCOMPARE(wl_display_get_error(dpy1), 0);
        st1.xdgSystemBell = static_cast<xdg_system_bell_v1*>(
            wl_registry_bind(reg1, st1.xdgSystemBellGlobalName, &xdg_system_bell_v1_interface, 1));
        QVERIFY(st1.xdgSystemBell != nullptr);
        QVERIFY(pump(dpy1));

        nowNs += XdgSystemBellGlobal::kGlobalCooldownNs;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(st1.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy1));
        QCOMPARE(events.size(), std::size_t{2});

        nowNs += XdgSystemBellGlobal::kPerClientCooldownNs - XdgSystemBellGlobal::kGlobalCooldownNs;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(st1.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy1));
        QCOMPARE(events.size(), std::size_t{3});

        // 3. Map a toplevel with app_id and title, plus a child subsurface.
        wl_surface* surf = wl_compositor_create_surface(st1.compositor);
        xdg_surface* xdgSurf = xdg_wm_base_get_xdg_surface(st1.xdgWmBase, surf);
        xdg_surface_add_listener(xdgSurf, &kXdgSurfaceListener, &st1);
        xdg_toplevel* toplevel = xdg_surface_get_toplevel(xdgSurf);
        xdg_toplevel_add_listener(toplevel, &kToplevelListener, &st1);
        xdg_toplevel_set_app_id(toplevel, "org.phosphor_works.Terminal");
        xdg_toplevel_set_title(toplevel, "Build Console");
        wl_surface_commit(surf);
        QVERIFY(pump(dpy1));
        QVERIFY(st1.configureReceived);

        const int fd = createShmFile(64 * 64 * 4);
        QVERIFY(fd >= 0);
        wl_shm_pool* pool = wl_shm_create_pool(st1.shm, fd, 64 * 64 * 4);
        wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, 64, 64, 64 * 4, WL_SHM_FORMAT_ARGB8888);
        close(fd);
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_commit(surf);
        QVERIFY(pump(dpy1));

        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId viewId = comp.views().ids().front();
        QVERIFY(comp.views().hot(viewId)->mapped);
        const std::string expectedWindowId = comp.views().cold(viewId)->stableId;
        QVERIFY(!expectedWindowId.empty());

        nowNs += XdgSystemBellGlobal::kPerClientCooldownNs;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(st1.xdgSystemBell, surf);
        QVERIFY(pump(dpy1));
        QCOMPARE(wl_display_get_error(dpy1), 0);
        QCOMPARE(events.size(), std::size_t{4});
        QCOMPARE(events[3].viewId, viewId);
        QCOMPARE(events[3].windowId, expectedWindowId);
        QCOMPARE(events[3].appId, std::string("org.phosphor_works.Terminal"));
        QCOMPARE(events[3].outputName, std::string("HEADLESS-1"));

        // 4. Ringing on a child subsurface resolves to the parent toplevel view.
        wl_surface* childSurf = wl_compositor_create_surface(st1.compositor);
        wl_subsurface* sub = wl_subcompositor_get_subsurface(st1.subcompositor, childSurf, surf);
        wl_surface_commit(childSurf);
        wl_surface_commit(surf);
        QVERIFY(pump(dpy1));

        nowNs += XdgSystemBellGlobal::kPerClientCooldownNs;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(st1.xdgSystemBell, childSurf);
        QVERIFY(pump(dpy1));
        QCOMPARE(events.size(), std::size_t{5});
        QCOMPARE(events[4].viewId, viewId);
        QCOMPARE(events[4].windowId, expectedWindowId);
        QCOMPARE(events[4].appId, std::string("org.phosphor_works.Terminal"));
        QCOMPARE(events[4].outputName, std::string("HEADLESS-1"));

        // 4b. Ringing on an xdg_popup resolves up to its parent toplevel view.
        wl_surface* popupSurf = wl_compositor_create_surface(st1.compositor);
        xdg_surface* popupXdgSurf = xdg_wm_base_get_xdg_surface(st1.xdgWmBase, popupSurf);
        xdg_positioner* positioner = xdg_wm_base_create_positioner(st1.xdgWmBase);
        xdg_positioner_set_size(positioner, 32, 32);
        xdg_positioner_set_anchor_rect(positioner, 0, 0, 16, 16);
        xdg_popup* popup = xdg_surface_get_popup(popupXdgSurf, xdgSurf, positioner);
        xdg_popup_add_listener(popup, &kPopupListener, &st1);
        xdg_positioner_destroy(positioner);
        wl_surface_commit(popupSurf);
        QVERIFY(pump(dpy1));

        nowNs += XdgSystemBellGlobal::kPerClientCooldownNs;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(st1.xdgSystemBell, popupSurf);
        QVERIFY(pump(dpy1));
        QCOMPARE(wl_display_get_error(dpy1), 0);
        QCOMPARE(events.size(), std::size_t{6});
        QCOMPARE(events[5].viewId, viewId);
        QCOMPARE(events[5].windowId, expectedWindowId);
        QCOMPARE(events[5].appId, std::string("org.phosphor_works.Terminal"));
        QCOMPARE(events[5].outputName, std::string("HEADLESS-1"));

        xdg_popup_destroy(popup);
        xdg_surface_destroy(popupXdgSurf);
        wl_surface_destroy(popupSurf);
        QVERIFY(pump(dpy1));

        // 4c. Ringing on a bare roleless wl_surface succeeds with empty window metadata and zero errors.
        wl_surface* bareSurf = wl_compositor_create_surface(st1.compositor);
        wl_surface_commit(bareSurf);
        QVERIFY(pump(dpy1));

        nowNs += XdgSystemBellGlobal::kPerClientCooldownNs;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(st1.xdgSystemBell, bareSurf);
        QVERIFY(pump(dpy1));
        QCOMPARE(wl_display_get_error(dpy1), 0);
        QCOMPARE(events.size(), std::size_t{7});
        QVERIFY(!events[6].viewId.isValid());
        QVERIFY(events[6].windowId.empty());
        QVERIFY(events[6].appId.empty());

        wl_surface_destroy(bareSurf);
        QVERIFY(pump(dpy1));

        // 5. Global cooldown suppresses rapid cross-client flood, then admits client 2 after 50 ms.
        wl_display* dpy2 = wl_display_connect(socket.c_str());
        QVERIFY(dpy2 != nullptr);
        ClientState st2;
        wl_registry* reg2 = wl_display_get_registry(dpy2);
        wl_registry_add_listener(reg2, &kRegistryListener, &st2);
        wl_surface* surf2 = nullptr;
        auto cleanupDpy2 = qScopeGuard([&]() {
            if (surf2) {
                wl_surface_destroy(surf2);
                surf2 = nullptr;
            }
            if (reg2) {
                destroyClientGlobals(st2, reg2);
                reg2 = nullptr;
            }
            if (dpy2) {
                wl_display_disconnect(dpy2);
                dpy2 = nullptr;
            }
        });
        QVERIFY(pump(dpy2));
        QVERIFY(st2.xdgSystemBell != nullptr);

        // Immediately after client 1 rang (0 ms elapsed), client 2 is blocked by global cooldown.
        xdg_system_bell_v1_ring(st2.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy2));
        QCOMPARE(events.size(), std::size_t{7});

        // Advance past global cooldown (50 ms) while client 1 is still inside its 100 ms cooldown.
        nowNs += XdgSystemBellGlobal::kGlobalCooldownNs;
        comp.setClockOverrideNs(nowNs);
        xdg_system_bell_v1_ring(st1.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy1));
        QCOMPARE(events.size(), std::size_t{7});

        xdg_system_bell_v1_ring(st2.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy2));
        QCOMPARE(events.size(), std::size_t{8});
        QCOMPARE(comp.xdgSystemBell().trackedClientCount(), std::size_t{2});

        // 6. Cross-client surface rejection and inert resource safety (no errors, no cooldown burn).
        const SurfaceId surf1Id = comp.views().hot(viewId)->surface;
        wl_resource* const surf1Res = comp.surfaces().cold(surf1Id)->resource;
        QVERIFY(surf1Res != nullptr);
        surf2 = wl_compositor_create_surface(st2.compositor);
        QVERIFY(pump(dpy2));
        wl_resource* surf2Res = nullptr;
        for (const SurfaceId sid : comp.surfaces().ids()) {
            wl_resource* const candidate = comp.surfaces().cold(sid)->resource;
            if (candidate && wl_resource_get_client(candidate) != wl_resource_get_client(surf1Res)) {
                surf2Res = candidate;
                break;
            }
        }
        QVERIFY(surf2Res != nullptr);
        wl_client* const client1 = wl_resource_get_client(surf1Res);
        wl_client* const client2 = wl_resource_get_client(surf2Res);
        QVERIFY(client1 != nullptr && client2 != nullptr && client1 != client2);

        nowNs += XdgSystemBellGlobal::kPerClientCooldownNs;
        comp.setClockOverrideNs(nowNs);
        QVERIFY(!comp.xdgSystemBell().handleRing(client2, surf1Res));
        QCOMPARE(events.size(), std::size_t{8});

        // Non-surface resource owned by client1 (xdg_toplevel resource) is ignored cleanly.
        wl_resource* const toplevelRes = comp.xdgToplevels().cold(comp.xdgToplevels().ids().front())->resource;
        QVERIFY(toplevelRes != nullptr);
        QVERIFY(!comp.xdgSystemBell().handleRing(client1, toplevelRes));
        QCOMPARE(events.size(), std::size_t{8});

        // Because the invalid rings did not consume cooldown, client2's valid ring succeeds immediately.
        xdg_system_bell_v1_ring(st2.xdgSystemBell, nullptr);
        QVERIFY(pump(dpy2));
        QCOMPARE(events.size(), std::size_t{9});

        // 7. Abrupt disconnect of client 2 removes its cooldown tracking entry.
        wl_surface_destroy(surf2);
        surf2 = nullptr;
        wl_proxy_destroy(reinterpret_cast<wl_proxy*>(st2.xdgSystemBell));
        st2.xdgSystemBell = nullptr;
        destroyClientGlobals(st2, reg2);
        reg2 = nullptr;
        wl_display_disconnect(dpy2);
        dpy2 = nullptr;
        comp.display().dispatchPending(0);
        comp.display().flushClients();
        QCOMPARE(comp.xdgSystemBell().trackedClientCount(), std::size_t{1});

        // Clean up client 1 surfaces.
        wl_subsurface_destroy(sub);
        wl_surface_destroy(childSurf);
        wl_buffer_destroy(buf);
        wl_shm_pool_destroy(pool);
        xdg_toplevel_destroy(toplevel);
        xdg_surface_destroy(xdgSurf);
        wl_surface_destroy(surf);
        QVERIFY(pump(dpy1));
        QCOMPARE(wl_display_get_error(dpy1), 0);

        // 8. 129-client LRU eviction: trackedClientCount stays capped at 128, and disconnecting an
        // evicted client leaves the 129th client's cooldown tracking intact.
        {
            struct LruClient
            {
                wl_display* dpy = nullptr;
                wl_registry* reg = nullptr;
                xdg_system_bell_v1* bell = nullptr;
            };
            static const wl_registry_listener kBellOnlyRegistryListener = {
                .global =
                    [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t) {
                        if (std::strcmp(iface, xdg_system_bell_v1_interface.name) == 0) {
                            auto* c = static_cast<LruClient*>(data);
                            c->bell = static_cast<xdg_system_bell_v1*>(
                                wl_registry_bind(reg, name, &xdg_system_bell_v1_interface, 1));
                        }
                    },
                .global_remove = [](void*, wl_registry*, std::uint32_t) { },
            };

            const std::size_t kTotalClients = XdgSystemBellGlobal::kMaxTrackedClients + 1;
            std::vector<LruClient> lruClients(kTotalClients);
            auto cleanupLru = qScopeGuard([&]() {
                for (LruClient& c : lruClients) {
                    if (c.bell) {
                        xdg_system_bell_v1_destroy(c.bell);
                        c.bell = nullptr;
                    }
                    if (c.reg) {
                        wl_registry_destroy(c.reg);
                        c.reg = nullptr;
                    }
                    if (c.dpy) {
                        wl_display_disconnect(c.dpy);
                        c.dpy = nullptr;
                    }
                }
                comp.display().dispatchPending(0);
                comp.display().flushClients();
            });

            // Connect and bind all 129 clients, draining server accept() as we go so
            // the Unix socket listen backlog never fills.
            for (LruClient& c : lruClients) {
                c.dpy = wl_display_connect(socket.c_str());
                QVERIFY(c.dpy != nullptr);
                c.reg = wl_display_get_registry(c.dpy);
                wl_registry_add_listener(c.reg, &kBellOnlyRegistryListener, &c);
                QVERIFY(wl_display_flush(c.dpy) >= 0 || errno == EAGAIN);
                comp.display().dispatchPending(0);
                comp.display().flushClients();
            }
            for (int iter = 0; iter < 32; ++iter) {
                comp.display().dispatchPending(0);
                comp.display().flushClients();
                bool allBound = true;
                for (LruClient& c : lruClients) {
                    if (c.bell != nullptr) {
                        continue;
                    }
                    allBound = false;
                    while (wl_display_prepare_read(c.dpy) != 0) {
                        QVERIFY(wl_display_dispatch_pending(c.dpy) >= 0);
                    }
                    QVERIFY(wl_display_flush(c.dpy) >= 0 || errno == EAGAIN);
                    pollfd pfd{wl_display_get_fd(c.dpy), POLLIN, 0};
                    if (poll(&pfd, 1, 2) > 0 && (pfd.revents & POLLIN) != 0) {
                        QVERIFY(wl_display_read_events(c.dpy) == 0);
                    } else {
                        wl_display_cancel_read(c.dpy);
                    }
                    QVERIFY(wl_display_dispatch_pending(c.dpy) >= 0);
                    QVERIFY(wl_display_flush(c.dpy) >= 0 || errno == EAGAIN);
                }
                if (allBound) {
                    break;
                }
            }
            for (int drain = 0; drain < 16; ++drain) {
                comp.display().dispatchPending(0);
                comp.display().flushClients();
            }
            for (const LruClient& c : lruClients) {
                QVERIFY(c.bell != nullptr);
            }

            // Ring all 129 clients: dpy1 already occupies 1 slot, so lruClients[0..126] fill 128,
            // lruClients[127] evicts dpy1, and lruClients[128] evicts lruClients[0].
            const std::size_t eventsBeforeLru = events.size();
            for (std::size_t i = 0; i < kTotalClients; ++i) {
                nowNs += XdgSystemBellGlobal::kGlobalCooldownNs;
                comp.setClockOverrideNs(nowNs);
                xdg_system_bell_v1_ring(lruClients[i].bell, nullptr);
                QVERIFY(wl_display_flush(lruClients[i].dpy) >= 0 || errno == EAGAIN);
                for (int tries = 0; tries < 8 && events.size() < eventsBeforeLru + i + 1; ++tries) {
                    comp.display().dispatchPending(0);
                    comp.display().flushClients();
                }
            }
            QCOMPARE(events.size(), eventsBeforeLru + kTotalClients);
            QCOMPARE(comp.xdgSystemBell().trackedClientCount(), XdgSystemBellGlobal::kMaxTrackedClients);

            // Disconnect lruClients[0] (already evicted by lruClients[128]): tracked count must remain 128.
            xdg_system_bell_v1_destroy(lruClients[0].bell);
            lruClients[0].bell = nullptr;
            wl_registry_destroy(lruClients[0].reg);
            lruClients[0].reg = nullptr;
            wl_display_disconnect(lruClients[0].dpy);
            lruClients[0].dpy = nullptr;
            for (int drain = 0; drain < 8; ++drain) {
                comp.display().dispatchPending(0);
                comp.display().flushClients();
            }
            QCOMPARE(comp.xdgSystemBell().trackedClientCount(), XdgSystemBellGlobal::kMaxTrackedClients);

            // The 129th client's per-client cooldown (100 ms) must still hold after 50 ms global cooldown.
            nowNs += XdgSystemBellGlobal::kGlobalCooldownNs;
            comp.setClockOverrideNs(nowNs);
            xdg_system_bell_v1_ring(lruClients[kTotalClients - 1].bell, nullptr);
            QVERIFY(wl_display_flush(lruClients[kTotalClients - 1].dpy) >= 0 || errno == EAGAIN);
            for (int drain = 0; drain < 4; ++drain) {
                comp.display().dispatchPending(0);
                comp.display().flushClients();
            }
            QCOMPARE(events.size(), eventsBeforeLru + kTotalClients);
        }
        // Drain server disconnect events for all 129 LRU clients (epoll_wait handles up to 32 per call).
        for (int drain = 0; drain < 16 && comp.xdgSystemBell().trackedClientCount() > 0; ++drain) {
            comp.display().dispatchPending(0);
            comp.display().flushClients();
        }
        QCOMPARE(comp.xdgSystemBell().trackedClientCount(), std::size_t{0});

        // 9. Live destroy() + clearBindings() while a client and resource remain connected before disconnect.
        {
            wl_display* dpyLive = wl_display_connect(socket.c_str());
            QVERIFY(dpyLive != nullptr);
            ClientState stLive;
            wl_registry* regLive = wl_display_get_registry(dpyLive);
            wl_registry_add_listener(regLive, &kRegistryListener, &stLive);
            auto cleanupLive = qScopeGuard([&]() {
                destroyClientGlobals(stLive, regLive);
                wl_display_disconnect(dpyLive);
            });
            QVERIFY(pump(dpyLive));
            QVERIFY(stLive.xdgSystemBell != nullptr);

            // Record one accepted ring so dpyLive has an active client cooldown listener.
            nowNs += XdgSystemBellGlobal::kPerClientCooldownNs;
            comp.setClockOverrideNs(nowNs);
            const std::size_t beforeLive = events.size();
            xdg_system_bell_v1_ring(stLive.xdgSystemBell, nullptr);
            QVERIFY(pump(dpyLive));
            QCOMPARE(events.size(), beforeLive + 1);
            QCOMPARE(comp.xdgSystemBell().trackedClientCount(), std::size_t{1});

            // Destroy global and clear bindings while dpyLive is still connected.
            comp.xdgSystemBell().destroy();
            QVERIFY(!comp.xdgSystemBell().isActive());
            nowNs += XdgSystemBellGlobal::kPerClientCooldownNs;
            comp.setClockOverrideNs(nowNs);
            xdg_system_bell_v1_ring(stLive.xdgSystemBell, nullptr);
            QVERIFY(pump(dpyLive));
            QCOMPARE(events.size(), beforeLive + 1);

            comp.xdgSystemBell().clearBindings();
            QCOMPARE(comp.xdgSystemBell().trackedClientCount(), std::size_t{0});
            xdg_system_bell_v1_ring(stLive.xdgSystemBell, nullptr);
            QVERIFY(pump(dpyLive));
            QCOMPARE(events.size(), beforeLive + 1);
            QCOMPARE(wl_display_get_error(dpyLive), 0);
        }

        // 10. Re-init global and shut down compositor while a client still holds a bound xdg_system_bell_v1.
        QVERIFY(comp.xdgSystemBell().init(comp, comp.display().wlDisplay()));
        QVERIFY(comp.xdgSystemBell().isActive());
        {
            wl_display* dpy3 = wl_display_connect(socket.c_str());
            QVERIFY(dpy3 != nullptr);
            ClientState st3;
            wl_registry* reg3 = wl_display_get_registry(dpy3);
            wl_registry_add_listener(reg3, &kRegistryListener, &st3);
            auto cleanupDpy3 = qScopeGuard([&]() {
                destroyClientGlobals(st3, reg3);
                wl_display_disconnect(dpy3);
            });
            QVERIFY(pump(dpy3));
            QVERIFY(st3.xdgSystemBell != nullptr);

            comp.shutdown();
            QVERIFY(!comp.xdgSystemBell().isActive());
            QCOMPARE(comp.xdgSystemBell().trackedClientCount(), std::size_t{0});
        }
#endif
    }
};

QTEST_GUILESS_MAIN(TestWaylandProtocols)
#include "test_wayland_protocols.moc"
