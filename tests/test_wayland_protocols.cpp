// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>

#include "xdg-output-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
#include "xdg-toplevel-tag-v1-client-protocol.h"
#endif
#include <wayland-client.h>

#include <QByteArray>
#include <QElapsedTimer>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/mman.h>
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

} // namespace

class TestWaylandProtocols : public QObject
{
    Q_OBJECT

private Q_SLOTS:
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
        serverEnv.remove(QStringLiteral("WAYLAND_DISPLAY"));
        server.setProcessEnvironment(serverEnv);

        server.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
                     QStringList{QStringLiteral("--output"), QStringLiteral("1920x1080@1+0,0"),
                                 QStringLiteral("--output"), QStringLiteral("2560x1440@2+1920,0"),
                                 QStringLiteral("--print-socket")});
        auto stopProcess = qScopeGuard([&]() {
            if (server.state() != QProcess::NotRunning) {
                server.terminate();
                if (!server.waitForFinished(3000)) {
                    server.kill();
                    server.waitForFinished(2000);
                }
            }
        });
        QVERIFY2(server.waitForStarted(5000), "phosphor binary failed to start");

        QElapsedTimer deadline;
        deadline.start();
        // Software Vulkan (lavapipe) renders an initial frame on both large
        // headless outputs before printing the Wayland socket, so allow extra
        // startup time under parallel CI test load.
        while (!server.canReadLine() && server.state() != QProcess::NotRunning && deadline.elapsed() < 20000) {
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
        QVERIFY2(info.waitForFinished(10000), "wayland-info timed out");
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
        QVERIFY(output.contains(QStringLiteral("zxdg_output_manager_v1")));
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
};

QTEST_GUILESS_MAIN(TestWaylandProtocols)
#include "test_wayland_protocols.moc"
