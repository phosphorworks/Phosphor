// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/CursorTheme.h>

#include "cursor-shape-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
#include "color-management-v1-client-protocol.h"
#endif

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

#include <wayland-client.h>

#include <QByteArray>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <drm_fourcc.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace Phosphor;

namespace {

struct ScopedRuntimeDir
{
    QTemporaryDir dir;
    QByteArray prevRuntime;
    bool hadRuntime = false;

    ScopedRuntimeDir()
        : dir(QStringLiteral("/tmp/phosphor-proto-up-XXXXXX"))
    {
        if (dir.isValid()) {
            const QByteArray p = dir.path().toUtf8();
            ::chmod(p.constData(), 0700);
            hadRuntime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
            prevRuntime = qgetenv("XDG_RUNTIME_DIR");
            qputenv("XDG_RUNTIME_DIR", p);
        }
    }

    ~ScopedRuntimeDir()
    {
        if (hadRuntime) {
            qputenv("XDG_RUNTIME_DIR", prevRuntime);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }
};

struct ShmBufferHolder
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    int fd = -1;
    std::size_t size = 0;
    int releaseCount = 0;

    static void onRelease(void* data, wl_buffer*)
    {
        ++static_cast<ShmBufferHolder*>(data)->releaseCount;
    }

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h)
    {
        const std::int32_t stride = w * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        fd = ::memfd_create("phosphor-proto-up-shm", MFD_CLOEXEC);
        if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
            return false;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
        static const wl_buffer_listener kBufListener = {
            .release = &onRelease,
        };
        wl_buffer_add_listener(buffer, &kBufListener, this);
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
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    ~ShmBufferHolder()
    {
        destroy();
    }
};

struct GlobalVersions
{
    std::uint32_t compositor = 0;
    std::uint32_t dataDeviceMgr = 0;
    std::uint32_t seat = 0;
    std::uint32_t colorMgr = 0;
    std::uint32_t xdgWmBase = 0;
    std::uint32_t layerShell = 0;
    std::uint32_t xdgDecoration = 0;
    std::uint32_t linuxDmabuf = 0;
    std::uint32_t presentation = 0;
    std::uint32_t cursorShape = 0;
    std::uint32_t textInput = 0;

    std::uint32_t compositorName = 0;
    std::uint32_t shmName = 0;
    std::uint32_t outputName = 0;
    std::uint32_t dataDeviceMgrName = 0;
    std::uint32_t seatName = 0;
    std::uint32_t constraintsName = 0;
    std::uint32_t colorMgrName = 0;
    std::uint32_t xdgWmBaseName = 0;
    std::uint32_t layerShellName = 0;
    std::uint32_t xdgDecorationName = 0;
    std::uint32_t linuxDmabufName = 0;
    std::uint32_t presentationName = 0;
    std::uint32_t cursorShapeName = 0;
    std::uint32_t textInputName = 0;
};

struct TestClient
{
    wl_display* dpy = nullptr;
    wl_registry* registry = nullptr;
    GlobalVersions globals;

    bool connect(const std::string& socketName)
    {
        dpy = wl_display_connect(socketName.c_str());
        if (!dpy) {
            return false;
        }
        registry = wl_display_get_registry(dpy);
        static const wl_registry_listener kRegListener = {
            .global =
                [](void* data, wl_registry*, std::uint32_t name, const char* iface, std::uint32_t ver) {
                    auto* g = &static_cast<TestClient*>(data)->globals;
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        g->compositor = ver;
                        g->compositorName = name;
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        g->shmName = name;
                    } else if (std::strcmp(iface, wl_output_interface.name) == 0) {
                        g->outputName = name;
                    } else if (std::strcmp(iface, wl_data_device_manager_interface.name) == 0) {
                        g->dataDeviceMgr = ver;
                        g->dataDeviceMgrName = name;
                    } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
                        g->seat = ver;
                        g->seatName = name;
                    } else if (std::strcmp(iface, zwp_pointer_constraints_v1_interface.name) == 0) {
                        g->constraintsName = name;
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        g->xdgWmBase = ver;
                        g->xdgWmBaseName = name;
                    } else if (std::strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
                        g->layerShell = ver;
                        g->layerShellName = name;
                    } else if (std::strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
                        g->xdgDecoration = ver;
                        g->xdgDecorationName = name;
                    } else if (std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
                        g->linuxDmabuf = ver;
                        g->linuxDmabufName = name;
                    } else if (std::strcmp(iface, wp_presentation_interface.name) == 0) {
                        g->presentation = ver;
                        g->presentationName = name;
                    } else if (std::strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
                        g->cursorShape = ver;
                        g->cursorShapeName = name;
                    } else if (std::strcmp(iface, zwp_text_input_manager_v3_interface.name) == 0) {
                        g->textInput = ver;
                        g->textInputName = name;
                    }
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
                    else if (std::strcmp(iface, wp_color_manager_v1_interface.name) == 0) {
                        g->colorMgr = ver;
                        g->colorMgrName = name;
                    }
#endif
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegListener, this);
        return true;
    }

    void disconnect()
    {
        if (registry) {
            wl_registry_destroy(registry);
            registry = nullptr;
        }
        if (dpy) {
            wl_display_disconnect(dpy);
            dpy = nullptr;
        }
    }

    ~TestClient()
    {
        disconnect();
    }
};

void pump(Compositor& comp, const std::vector<TestClient*>& clients, int rounds = 6)
{
    for (int i = 0; i < rounds; ++i) {
        for (TestClient* c : clients) {
            if (c && c->dpy && wl_display_get_error(c->dpy) == 0) {
                (void)wl_display_flush(c->dpy);
            }
        }
        comp.display().dispatchPending(2);
        comp.display().flushClients();
        for (TestClient* c : clients) {
            if (c && c->dpy && wl_display_get_error(c->dpy) == 0) {
                while (wl_display_prepare_read(c->dpy) != 0) {
                    (void)wl_display_dispatch_pending(c->dpy);
                }
                (void)wl_display_flush(c->dpy);
                if (wl_display_read_events(c->dpy) == 0) {
                    (void)wl_display_dispatch_pending(c->dpy);
                }
            }
        }
    }
}

bool initCompositor(Compositor& comp, bool withDmabuf = false)
{
    if (!comp.init(std::make_unique<HeadlessBackend>(), "phosphor-proto-up-0")) {
        return false;
    }
    if (withDmabuf) {
        comp.dmabuf().setFeedbackConfig(static_cast<dev_t>(0xE280),
                                        {DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
                                         DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR}});
    }
    return true;
}

class MockScanoutBackend final : public IBackend
{
public:
    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "mock-scanout";
    }
    [[nodiscard]] bool start(Compositor& compositor) override
    {
        return m_headless.start(compositor);
    }
    void stop(Compositor& compositor) override
    {
        m_headless.stop(compositor);
    }
    [[nodiscard]] bool deliversAsyncPresentation() const noexcept override
    {
        return true;
    }
    [[nodiscard]] bool supportsDirectScanout(OutputId) const noexcept override
    {
        return true;
    }
    bool presentDirectScanout(OutputId, const DirectScanoutBuffer&, int acquireSyncFd,
                              const OutputDamageRing::DamageList&, bool) override
    {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
        }
        return true;
    }

private:
    HeadlessBackend m_headless;
};

} // namespace

class TestWaylandProtocolUpgrades : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testAdvertisedVersions()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp, /*withDmabuf=*/true));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});

#if defined(WL_COMPOSITOR_RELEASE_SINCE_VERSION) && defined(WL_SURFACE_GET_RELEASE_SINCE_VERSION)
        QCOMPARE(c.globals.compositor, 7u);
#else
        QCOMPARE(c.globals.compositor, 6u);
#endif

#ifdef WL_DATA_DEVICE_MANAGER_RELEASE_SINCE_VERSION
        QCOMPARE(c.globals.dataDeviceMgr, 4u);
#else
        QCOMPARE(c.globals.dataDeviceMgr, 3u);
#endif

#if defined(WL_POINTER_WARP_SINCE_VERSION)
        QCOMPARE(c.globals.seat, 11u);
#elif defined(WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION)
        QCOMPARE(c.globals.seat, 10u);
#else
        QCOMPARE(c.globals.seat, 9u);
#endif

#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
#if defined(WP_COLOR_MANAGER_V1_CREATE_WINDOWS_BT2100_SINCE_VERSION)
        QCOMPARE(c.globals.colorMgr, 3u);
#elif defined(WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION)
        QCOMPARE(c.globals.colorMgr, 2u);
#else
        QCOMPARE(c.globals.colorMgr, 1u);
#endif
#endif

#ifdef XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT_SINCE_VERSION
        QCOMPARE(c.globals.xdgWmBase, 7u);
#else
        QCOMPARE(c.globals.xdgWmBase, 6u);
#endif

#ifdef ZWLR_LAYER_SURFACE_V1_SET_EXCLUSIVE_EDGE_SINCE_VERSION
        QCOMPARE(c.globals.layerShell, 5u);
#else
        QCOMPARE(c.globals.layerShell, 4u);
#endif

        QCOMPARE(c.globals.xdgDecoration,
                 std::min<std::uint32_t>(2u, static_cast<std::uint32_t>(zxdg_decoration_manager_v1_interface.version)));

#if defined(ZWP_LINUX_BUFFER_PARAMS_V1_SET_SAMPLING_DEVICE_SINCE_VERSION)                                              \
    && defined(ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING_SINCE_VERSION)
        QCOMPARE(c.globals.linuxDmabuf, 6u);
#else
        QCOMPARE(c.globals.linuxDmabuf, 5u);
#endif

#if defined(WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION)                                                    \
    && defined(WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE_SINCE_VERSION)
        QCOMPARE(c.globals.presentation, 3u);
#else
        QCOMPARE(c.globals.presentation, 2u);
#endif

#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION
        QCOMPARE(c.globals.cursorShape, 2u);
#else
        QCOMPARE(c.globals.cursorShape, 1u);
#endif

#if defined(ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION)                                                     \
    && defined(ZWP_TEXT_INPUT_V3_SHOW_INPUT_PANEL_SINCE_VERSION)                                                       \
    && defined(ZWP_TEXT_INPUT_V3_HIDE_INPUT_PANEL_SINCE_VERSION)
        QCOMPARE(c.globals.textInput, 2u);
#else
        QCOMPARE(c.globals.textInput, 1u);
#endif
    }

    void testWlCompositorV7AndDataDeviceManagerV4()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});

        auto* wlComp = static_cast<wl_compositor*>(
            wl_registry_bind(c.registry, c.globals.compositorName, &wl_compositor_interface, c.globals.compositor));
        auto* shm = static_cast<wl_shm*>(wl_registry_bind(c.registry, c.globals.shmName, &wl_shm_interface, 1));
        auto* ddm = static_cast<wl_data_device_manager*>(wl_registry_bind(
            c.registry, c.globals.dataDeviceMgrName, &wl_data_device_manager_interface, c.globals.dataDeviceMgr));
        QVERIFY(wlComp != nullptr);
        QVERIFY(shm != nullptr);
        QVERIFY(ddm != nullptr);

        wl_surface* surf = wl_compositor_create_surface(wlComp);
        wl_data_source* src = wl_data_device_manager_create_data_source(ddm);
        QVERIFY(surf != nullptr);
        QVERIFY(src != nullptr);

#ifdef WL_COMPOSITOR_RELEASE_SINCE_VERSION
        wl_compositor_release(wlComp);
        wlComp = nullptr;
#endif
#ifdef WL_DATA_DEVICE_MANAGER_RELEASE_SINCE_VERSION
        wl_data_device_manager_release(ddm);
        ddm = nullptr;
#endif
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);

        // Existing surface and data source stay usable after releasing managers.
        wl_data_source_offer(src, "text/plain");
        ShmBufferHolder buf1;
        ShmBufferHolder buf2;
        QVERIFY(buf1.create(shm, 16, 16));
        QVERIFY(buf2.create(shm, 16, 16));

#ifdef WL_SURFACE_GET_RELEASE_SINCE_VERSION
        int relDoneCount = 0;
        std::uint32_t relDoneData = 999u;
        static const wl_callback_listener kCbListener = {
            .done =
                [](void* data, wl_callback* cb, std::uint32_t cbData) {
                    auto* pair = static_cast<std::pair<int*, std::uint32_t*>*>(data);
                    ++(*pair->first);
                    *pair->second = cbData;
                    wl_callback_destroy(cb);
                },
        };
        std::pair<int*, std::uint32_t*> relCtx{&relDoneCount, &relDoneData};

        wl_surface_attach(surf, buf1.buffer, 0, 0);
        wl_callback* relCb = wl_surface_get_release(surf);
        wl_callback_add_listener(relCb, &kCbListener, &relCtx);
        wl_surface_commit(surf);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QCOMPARE(relDoneCount, 0);

        // Replacing the buffer fires the first commit's get_release callback with data == 0.
        wl_surface_attach(surf, buf2.buffer, 0, 0);
        wl_surface_commit(surf);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QCOMPARE(relDoneCount, 1);
        QCOMPARE(relDoneData, 0u);

        // Destroying a committed SHM buffer while still latched fires its get_release callback.
        ShmBufferHolder buf3;
        QVERIFY(buf3.create(shm, 16, 16));
        int relDestroyCount = 0;
        std::uint32_t relDestroyData = 999u;
        std::pair<int*, std::uint32_t*> relDestroyCtx{&relDestroyCount, &relDestroyData};
        wl_surface_attach(surf, buf3.buffer, 0, 0);
        wl_callback* relDestroyCb = wl_surface_get_release(surf);
        wl_callback_add_listener(relDestroyCb, &kCbListener, &relDestroyCtx);
        wl_surface_commit(surf);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QCOMPARE(relDestroyCount, 0);

        buf3.destroy();
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QCOMPARE(relDestroyCount, 1);
        QCOMPARE(relDestroyData, 0u);

        // Unpinning a direct-scanout buffer fires pending get_release even when another surface holds it.
        {
            Compositor scanoutComp;
            QVERIFY(scanoutComp.init(std::make_unique<MockScanoutBackend>(), "phosphor-proto-up-scanout"));
            scanoutComp.dmabuf().setFeedbackConfig(static_cast<dev_t>(0xE280), {DrmFormatModifier {
                                                       DRM_FORMAT_XRGB8888,
                                                       DRM_FORMAT_MOD_LINEAR
                                                   }});
            auto scanoutGuard = qScopeGuard([&]() {
                scanoutComp.shutdown();
            });

            TestClient sc;
            QVERIFY(sc.connect(scanoutComp.display().socketName()));
            pump(scanoutComp, {&sc});

            auto* scComp = static_cast<wl_compositor*>(wl_registry_bind(
                sc.registry, sc.globals.compositorName, &wl_compositor_interface, sc.globals.compositor));
            auto* scShm = static_cast<wl_shm*>(wl_registry_bind(sc.registry, sc.globals.shmName, &wl_shm_interface, 1));
            auto* scDmabuf = static_cast<zwp_linux_dmabuf_v1*>(
                wl_registry_bind(sc.registry, sc.globals.linuxDmabufName, &zwp_linux_dmabuf_v1_interface, 4));
            QVERIFY(scComp && scShm && scDmabuf);

            const int dmaFd = ::memfd_create("phosphor-proto-up-dmabuf", MFD_CLOEXEC);
            QVERIFY(dmaFd >= 0);
            QCOMPARE(::ftruncate(dmaFd, 16 * 16 * 4), 0);
            zwp_linux_buffer_params_v1* params = zwp_linux_dmabuf_v1_create_params(scDmabuf);
            zwp_linux_buffer_params_v1_add(params, dmaFd, 0, 0, 16 * 4, 0, 0);
            wl_buffer* dmaBuf = zwp_linux_buffer_params_v1_create_immed(params, 16, 16, DRM_FORMAT_XRGB8888, 0);
            zwp_linux_buffer_params_v1_destroy(params);
            ::close(dmaFd);
            QVERIFY(dmaBuf != nullptr);

            ShmBufferHolder repBuf;
            QVERIFY(repBuf.create(scShm, 16, 16));

            wl_surface* s1 = wl_compositor_create_surface(scComp);
            wl_surface* s2 = wl_compositor_create_surface(scComp);
            QVERIFY(s1 && s2);

            int relPinCount = 0;
            std::uint32_t relPinData = 999u;
            std::pair<int*, std::uint32_t*> relPinCtx{&relPinCount, &relPinData};
            wl_surface_attach(s1, dmaBuf, 0, 0);
            wl_callback* relPinCb = wl_surface_get_release(s1);
            wl_callback_add_listener(relPinCb, &kCbListener, &relPinCtx);
            wl_surface_commit(s1);
            wl_surface_attach(s2, dmaBuf, 0, 0);
            wl_surface_commit(s2);
            pump(scanoutComp, {&sc});
            QCOMPARE(wl_display_get_error(sc.dpy), 0);
            QCOMPARE(relPinCount, 0);

            const auto outIds = scanoutComp.outputs().ids();
            QVERIFY(!outIds.empty());
            const OutputId outId = outIds.front();
            SurfaceId s1Id;
            BufferId dmaBufId;
            for (const SurfaceId sid : scanoutComp.surfaces().ids()) {
                const SurfaceHot* sh = scanoutComp.surfaces().hot(sid);
                if (sh && sh->committed.buffer.isValid()) {
                    s1Id = sid;
                    dmaBufId = sh->committed.buffer;
                    break;
                }
            }
            QVERIFY(s1Id.isValid() && dmaBufId.isValid());

            DirectScanoutPlan plan;
            plan.status = DirectScanoutStatus::Candidate;
            plan.surface = s1Id;
            plan.buffer = dmaBufId;
            plan.isDmabuf = true;
            plan.transformMatchesOutput = true;
            plan.dstPixels = RectI{0, 0, 16, 16};
            plan.srcW = 16.0;
            plan.srcH = 16.0;
            QVERIFY(scanoutComp.trySubmitDirectScanout(outId, plan, 1'000'000ULL));
            scanoutComp.onBackendPageFlipped(outId, 1'000'000ULL, 1, WP_PRESENTATION_FEEDBACK_KIND_VSYNC, true);

            wl_surface_attach(s1, repBuf.buffer, 0, 0);
            wl_surface_commit(s1);
            pump(scanoutComp, {&sc});
            QCOMPARE(relPinCount, 0);

            // Second page flip unpins dmaBuf from scanout while s2 still holds it -> relPinCb must fire.
            scanoutComp.onBackendPageFlipped(outId, 2'000'000ULL, 2, WP_PRESENTATION_FEEDBACK_KIND_VSYNC, true);
            pump(scanoutComp, {&sc});
            QCOMPARE(wl_display_get_error(sc.dpy), 0);
            QCOMPARE(relPinCount, 1);
            QCOMPARE(relPinData, 0u);

            wl_surface_destroy(s1);
            wl_surface_destroy(s2);
            wl_buffer_destroy(dmaBuf);
            repBuf.destroy();
            zwp_linux_dmabuf_v1_destroy(scDmabuf);
            wl_shm_destroy(scShm);
            wl_compositor_release(scComp);
            pump(scanoutComp, {&sc});
        }

        // Calling get_release without attaching a non-null buffer must raise WL_SURFACE_ERROR_NO_BUFFER.
        TestClient bad;
        QVERIFY(bad.connect(comp.display().socketName()));
        pump(comp, {&bad});
        auto* badComp = static_cast<wl_compositor*>(wl_registry_bind(bad.registry, bad.globals.compositorName,
                                                                     &wl_compositor_interface, bad.globals.compositor));
        wl_surface* badSurf = wl_compositor_create_surface(badComp);
        wl_callback* badRelCb = wl_surface_get_release(badSurf);
        wl_surface_commit(badSurf);
        pump(comp, {&bad});
        QCOMPARE(wl_display_get_error(bad.dpy), EPROTO);
        const wl_interface* errIface = nullptr;
        std::uint32_t errId = 0;
        const std::uint32_t errCode = wl_display_get_protocol_error(bad.dpy, &errIface, &errId);
        QVERIFY(errIface != nullptr);
        QCOMPARE(std::string(errIface->name), std::string("wl_surface"));
        QCOMPARE(errCode, static_cast<std::uint32_t>(WL_SURFACE_ERROR_NO_BUFFER));
        wl_callback_destroy(badRelCb);
        wl_surface_destroy(badSurf);
        wl_compositor_release(badComp);
#endif

        wl_surface_destroy(surf);
        wl_data_source_destroy(src);
        buf1.destroy();
        buf2.destroy();
        if (wlComp) {
            wl_compositor_destroy(wlComp);
        }
        if (ddm) {
            wl_data_device_manager_destroy(ddm);
        }
        wl_shm_destroy(shm);
        pump(comp, {&c});
    }

    void testWlSeatV10KeyRepeatAndV11PointerWarp()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        struct SeatClientState
        {
            std::vector<std::uint32_t> keyStates;
            int warpCount = 0;
            double lastWarpX = -1.0;
            double lastWarpY = -1.0;
            int motionCount = 0;
            int frameCount = 0;
            bool warpSharedFrameWithMotionOrEnter = false;
            bool sawEnterInFrame = false;
            bool sawMotionInFrame = false;
            bool sawWarpInFrame = false;
            bool locked = false;
        };

        auto makeClient = [&](std::uint32_t seatVer, TestClient& tc, SeatClientState& st, wl_compositor*& outComp,
                              wl_shm*& outShm, wl_seat*& outSeat, wl_keyboard*& outKb, wl_pointer*& outPtr,
                              xdg_wm_base*& outWm, zwp_pointer_constraints_v1*& outConstraints, wl_surface*& outSurf,
                              xdg_surface*& outXdgSurf, xdg_toplevel*& outTl, ShmBufferHolder& outBuf) -> bool {
            if (!tc.connect(comp.display().socketName())) {
                return false;
            }
            pump(comp, {&tc});
            if (tc.globals.seat < 9u || tc.globals.compositor < 6u || tc.globals.xdgWmBase < 6u
                || tc.globals.constraintsName == 0u) {
                return false;
            }
            const std::uint32_t boundSeatVer = std::min(seatVer, tc.globals.seat);
            outComp = static_cast<wl_compositor*>(
                wl_registry_bind(tc.registry, tc.globals.compositorName, &wl_compositor_interface, 6));
            outShm = static_cast<wl_shm*>(wl_registry_bind(tc.registry, tc.globals.shmName, &wl_shm_interface, 1));
            outSeat = static_cast<wl_seat*>(
                wl_registry_bind(tc.registry, tc.globals.seatName, &wl_seat_interface, boundSeatVer));
            outWm = static_cast<xdg_wm_base*>(
                wl_registry_bind(tc.registry, tc.globals.xdgWmBaseName, &xdg_wm_base_interface, 6));
            outConstraints = static_cast<zwp_pointer_constraints_v1*>(
                wl_registry_bind(tc.registry, tc.globals.constraintsName, &zwp_pointer_constraints_v1_interface, 1));
            if (!outComp || !outShm || !outSeat || !outWm || !outConstraints) {
                return false;
            }
            outKb = wl_seat_get_keyboard(outSeat);
            outPtr = wl_seat_get_pointer(outSeat);
            if (!outKb || !outPtr) {
                return false;
            }

            static const wl_keyboard_listener kKbListener = {
                .keymap =
                    [](void*, wl_keyboard*, std::uint32_t, std::int32_t fd, std::uint32_t) {
                        if (fd >= 0) {
                            ::close(fd);
                        }
                    },
                .enter = [](void*, wl_keyboard*, std::uint32_t, wl_surface*, wl_array*) { },
                .leave = [](void*, wl_keyboard*, std::uint32_t, wl_surface*) { },
                .key =
                    [](void* data, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t state) {
                        static_cast<SeatClientState*>(data)->keyStates.push_back(state);
                    },
                .modifiers = [](void*, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                                std::uint32_t) { },
                .repeat_info = [](void*, wl_keyboard*, std::int32_t, std::int32_t) { },
            };
            wl_keyboard_add_listener(outKb, &kKbListener, &st);

            static const wl_pointer_listener kPtrListener = {
                .enter =
                    [](void* data, wl_pointer*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) {
                        static_cast<SeatClientState*>(data)->sawEnterInFrame = true;
                    },
                .leave = [](void*, wl_pointer*, std::uint32_t, wl_surface*) { },
                .motion =
                    [](void* data, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) {
                        auto* s = static_cast<SeatClientState*>(data);
                        ++s->motionCount;
                        s->sawMotionInFrame = true;
                    },
                .button = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) { },
                .axis = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) { },
                .frame =
                    [](void* data, wl_pointer*) {
                        auto* s = static_cast<SeatClientState*>(data);
                        ++s->frameCount;
                        if (s->sawWarpInFrame && (s->sawEnterInFrame || s->sawMotionInFrame)) {
                            s->warpSharedFrameWithMotionOrEnter = true;
                        }
                        s->sawEnterInFrame = false;
                        s->sawMotionInFrame = false;
                        s->sawWarpInFrame = false;
                    },
                .axis_source = [](void*, wl_pointer*, std::uint32_t) { },
                .axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { },
                .axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { },
                .axis_value120 = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { },
                .axis_relative_direction = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { },
#ifdef WL_POINTER_WARP_SINCE_VERSION
                .warp =
                    [](void* data, wl_pointer*, wl_fixed_t sx, wl_fixed_t sy) {
                        auto* s = static_cast<SeatClientState*>(data);
                        ++s->warpCount;
                        s->lastWarpX = wl_fixed_to_double(sx);
                        s->lastWarpY = wl_fixed_to_double(sy);
                        s->sawWarpInFrame = true;
                    },
#endif
            };
            wl_pointer_add_listener(outPtr, &kPtrListener, &st);

            outSurf = wl_compositor_create_surface(outComp);
            outXdgSurf = xdg_wm_base_get_xdg_surface(outWm, outSurf);
            static const xdg_surface_listener kXdgSurfListener = {
                .configure =
                    [](void*, xdg_surface* xs, std::uint32_t serial) {
                        xdg_surface_ack_configure(xs, serial);
                    },
            };
            xdg_surface_add_listener(outXdgSurf, &kXdgSurfListener, nullptr);
            outTl = xdg_surface_get_toplevel(outXdgSurf);
            static const xdg_toplevel_listener kTlListener = {
                .configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
                .close = [](void*, xdg_toplevel*) { },
                .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
                .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
            };
            xdg_toplevel_add_listener(outTl, &kTlListener, nullptr);
            wl_surface_commit(outSurf);
            pump(comp, {&tc});

            if (!outBuf.create(outShm, 200, 200)) {
                return false;
            }
            wl_surface_attach(outSurf, outBuf.buffer, 0, 0);
            wl_surface_commit(outSurf);
            pump(comp, {&tc});
            return wl_display_get_error(tc.dpy) == 0;
        };

        // v11 client (clamped to advertised seat version inside makeClient)
        TestClient c11;
        SeatClientState st11;
        wl_compositor* comp11 = nullptr;
        wl_shm* shm11 = nullptr;
        wl_seat* seat11 = nullptr;
        wl_keyboard* kb11 = nullptr;
        wl_pointer* ptr11 = nullptr;
        xdg_wm_base* wm11 = nullptr;
        zwp_pointer_constraints_v1* con11 = nullptr;
        wl_surface* surf11 = nullptr;
        xdg_surface* xdg11 = nullptr;
        xdg_toplevel* tl11 = nullptr;
        ShmBufferHolder buf11;
        QVERIFY(
            makeClient(11u, c11, st11, comp11, shm11, seat11, kb11, ptr11, wm11, con11, surf11, xdg11, tl11, buf11));

        // v9 client
        TestClient c9;
        SeatClientState st9;
        wl_compositor* comp9 = nullptr;
        wl_shm* shm9 = nullptr;
        wl_seat* seat9 = nullptr;
        wl_keyboard* kb9 = nullptr;
        wl_pointer* ptr9 = nullptr;
        xdg_wm_base* wm9 = nullptr;
        zwp_pointer_constraints_v1* con9 = nullptr;
        wl_surface* surf9 = nullptr;
        xdg_surface* xdg9 = nullptr;
        xdg_toplevel* tl9 = nullptr;
        ShmBufferHolder buf9;
        QVERIFY(makeClient(9u, c9, st9, comp9, shm9, seat9, kb9, ptr9, wm9, con9, surf9, xdg9, tl9, buf9));

        const auto viewIds = comp.views().ids();
        QCOMPARE(viewIds.size(), std::size_t{2});
        const ViewHot* vh11 = comp.views().hot(viewIds[0]);
        const ViewHot* vh9 = comp.views().hot(viewIds[1]);
        QVERIFY(vh11 && vh9);

        // 1. Key repeat on v11 (v10+) vs v9.
        // With repeatRate > 0 (client-side repeat), compositor must NOT emit WL_KEYBOARD_KEY_STATE_REPEATED.
        comp.setKeyboardRepeat(25, 400);
        comp.seat().setKeyboardFocus(vh11->surface);
        pump(comp, {&c11, &c9});
        st11.keyStates.clear();
        comp.injectKey(100, 30, true);
        comp.injectKeyRepeat(200, 30);
        comp.injectKey(300, 30, false);
        pump(comp, {&c11});
        QCOMPARE(st11.keyStates.size(), std::size_t{2});
        QCOMPARE(st11.keyStates[0], static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_PRESSED));
        QCOMPARE(st11.keyStates[1], static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_RELEASED));

        // With repeatRate == 0, v10+ client receives WL_KEYBOARD_KEY_STATE_REPEATED.
        comp.setKeyboardRepeat(0, 0);
        pump(comp, {&c11, &c9});
        st11.keyStates.clear();
        comp.injectKey(310, 30, true);
        comp.injectKeyRepeat(320, 30);
        comp.injectKey(330, 30, false);
        pump(comp, {&c11});
#ifdef WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION
        QCOMPARE(st11.keyStates.size(), std::size_t{3});
        QCOMPARE(st11.keyStates[0], static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_PRESSED));
        QCOMPARE(st11.keyStates[1], static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_REPEATED));
        QCOMPARE(st11.keyStates[2], static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_RELEASED));
#endif

        comp.seat().setKeyboardFocus(vh9->surface);
        pump(comp, {&c11, &c9});
        st9.keyStates.clear();
        comp.injectKey(400, 30, true);
        comp.injectKeyRepeat(500, 30);
        comp.injectKey(600, 30, false);
        pump(comp, {&c9});
        // v9 client must NEVER receive WL_KEYBOARD_KEY_STATE_REPEATED.
        QCOMPARE(st9.keyStates.size(), std::size_t{2});
        QCOMPARE(st9.keyStates[0], static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_PRESSED));
        QCOMPARE(st9.keyStates[1], static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_RELEASED));

        // 2. Pointer warp on v11 vs fallback motion on v9 (via pointer lock cursor_position_hint).
        const SurfaceHot* sh11 = comp.surfaces().hot(vh11->surface);
        QVERIFY(sh11 != nullptr);
        const RectI g11 = comp.scene().globalGeometry(sh11->contentNode);
        comp.input().setPointerPosition(g11.x + 10.0, g11.y + 10.0);
        comp.seat().setPointerFocus(vh11->surface, 10.0, 10.0);
        pump(comp, {&c11});
        st11.motionCount = 0;
        st11.warpCount = 0;
        st11.warpSharedFrameWithMotionOrEnter = false;

        zwp_locked_pointer_v1* lock11 = zwp_pointer_constraints_v1_lock_pointer(
            con11, surf11, ptr11, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        static const zwp_locked_pointer_v1_listener kLockListener = {
            .locked =
                [](void* data, zwp_locked_pointer_v1*) {
                    static_cast<SeatClientState*>(data)->locked = true;
                },
            .unlocked =
                [](void* data, zwp_locked_pointer_v1*) {
                    static_cast<SeatClientState*>(data)->locked = false;
                },
        };
        zwp_locked_pointer_v1_add_listener(lock11, &kLockListener, &st11);
        zwp_locked_pointer_v1_set_cursor_position_hint(lock11, wl_fixed_from_double(75.0), wl_fixed_from_double(85.0));
        wl_surface_commit(surf11);
        pump(comp, {&c11});
        QVERIFY(st11.locked);

        // Destroying lock applies cursor_position_hint via sendPointerWarp.
        zwp_locked_pointer_v1_destroy(lock11);
        pump(comp, {&c11});
        QCOMPARE(wl_display_get_error(c11.dpy), 0);
#ifdef WL_POINTER_WARP_SINCE_VERSION
        QCOMPARE(st11.warpCount, 1);
        QCOMPARE(st11.motionCount, 0);
        QVERIFY(!st11.warpSharedFrameWithMotionOrEnter);
        QVERIFY(std::abs(st11.lastWarpX - 75.0) < 1.0);
        QVERIFY(std::abs(st11.lastWarpY - 85.0) < 1.0);
#endif

        // Same lock-hint unlock on v9 client emits fallback motion instead of warp.
        const SurfaceHot* sh9 = comp.surfaces().hot(vh9->surface);
        QVERIFY(sh9 != nullptr);
        const RectI g9 = comp.scene().globalGeometry(sh9->contentNode);
        comp.input().setPointerPosition(g9.x + 10.0, g9.y + 10.0);
        comp.seat().setPointerFocus(vh9->surface, 10.0, 10.0);
        pump(comp, {&c9});
        st9.motionCount = 0;
        st9.warpCount = 0;

        zwp_locked_pointer_v1* lock9 = zwp_pointer_constraints_v1_lock_pointer(
            con9, surf9, ptr9, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        zwp_locked_pointer_v1_add_listener(lock9, &kLockListener, &st9);
        zwp_locked_pointer_v1_set_cursor_position_hint(lock9, wl_fixed_from_double(60.0), wl_fixed_from_double(70.0));
        wl_surface_commit(surf9);
        pump(comp, {&c9});
        QVERIFY(st9.locked);

        zwp_locked_pointer_v1_destroy(lock9);
        pump(comp, {&c9});
        QCOMPARE(wl_display_get_error(c9.dpy), 0);
        QCOMPARE(st9.warpCount, 0);
        QCOMPARE(st9.motionCount, 1);

        xdg_toplevel_destroy(tl11);
        xdg_surface_destroy(xdg11);
        wl_surface_destroy(surf11);
        zwp_pointer_constraints_v1_destroy(con11);
        xdg_wm_base_destroy(wm11);
        wl_pointer_release(ptr11);
        wl_keyboard_release(kb11);
        wl_seat_release(seat11);
        wl_shm_destroy(shm11);
        wl_compositor_destroy(comp11);

        xdg_toplevel_destroy(tl9);
        xdg_surface_destroy(xdg9);
        wl_surface_destroy(surf9);
        zwp_pointer_constraints_v1_destroy(con9);
        xdg_wm_base_destroy(wm9);
        wl_pointer_release(ptr9);
        wl_keyboard_release(kb9);
        wl_seat_release(seat9);
        wl_shm_destroy(shm9);
        wl_compositor_destroy(comp9);
        pump(comp, {&c11, &c9});
    }

    void testWpColorManagementV2AndV3()
    {
#ifndef PHOSPHOR_HAVE_COLOR_MANAGEMENT
        QSKIP("wp_color_manager_v1 not available in wayland-protocols");
#else
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        struct MgrEvents
        {
            std::vector<std::uint32_t> intents;
            std::vector<std::uint32_t> features;
            std::vector<std::uint32_t> tfs;
            bool done = false;
        };
        static const wp_color_manager_v1_listener kMgrListener = {
            .supported_intent =
                [](void* d, wp_color_manager_v1*, std::uint32_t v) {
                    static_cast<MgrEvents*>(d)->intents.push_back(v);
                },
            .supported_feature =
                [](void* d, wp_color_manager_v1*, std::uint32_t v) {
                    static_cast<MgrEvents*>(d)->features.push_back(v);
                },
            .supported_tf_named =
                [](void* d, wp_color_manager_v1*, std::uint32_t v) {
                    static_cast<MgrEvents*>(d)->tfs.push_back(v);
                },
            .supported_primaries_named = [](void*, wp_color_manager_v1*, std::uint32_t){},
            .done =
                [](void* d, wp_color_manager_v1*) {
                    static_cast<MgrEvents*>(d)->done = true;
                },
        };

        struct DescEvents
        {
            int ready1Count = 0;
            int ready2Count = 0;
            int failedCount = 0;
            std::uint64_t id = 0;
        };
        static const wp_image_description_v1_listener kDescListener = {
            .failed =
                [](void* d, wp_image_description_v1*, std::uint32_t, const char*) {
                    ++static_cast<DescEvents*>(d)->failedCount;
                },
            .ready =
                [](void* d, wp_image_description_v1*, std::uint32_t id) {
                    auto* e = static_cast<DescEvents*>(d);
                    ++e->ready1Count;
                    e->id = id;
                },
#ifdef WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION
            .ready2 =
                [](void* d, wp_image_description_v1*, std::uint32_t hi, std::uint32_t lo) {
                    auto* e = static_cast<DescEvents*>(d);
                    ++e->ready2Count;
                    e->id = (static_cast<std::uint64_t>(hi) << 32) | static_cast<std::uint64_t>(lo);
                },
#endif
        };

        struct FbEvents
        {
            int pref1Count = 0;
            int pref2Count = 0;
            std::uint64_t id = 0;
        };
        static const wp_color_management_surface_feedback_v1_listener kFbListener = {
            .preferred_changed =
                [](void* d, wp_color_management_surface_feedback_v1*, std::uint32_t id) {
                    auto* e = static_cast<FbEvents*>(d);
                    ++e->pref1Count;
                    e->id = id;
                },
#ifdef WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION
            .preferred_changed2 =
                [](void* d, wp_color_management_surface_feedback_v1*, std::uint32_t hi, std::uint32_t lo) {
                    auto* e = static_cast<FbEvents*>(d);
                    ++e->pref2Count;
                    e->id = (static_cast<std::uint64_t>(hi) << 32) | static_cast<std::uint64_t>(lo);
                },
#endif
        };

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});

        auto* wlComp = static_cast<wl_compositor*>(
            wl_registry_bind(c.registry, c.globals.compositorName, &wl_compositor_interface, 6));
        auto* mgr1 = static_cast<wp_color_manager_v1*>(
            wl_registry_bind(c.registry, c.globals.colorMgrName, &wp_color_manager_v1_interface, 1));
        auto* mgr3 = static_cast<wp_color_manager_v1*>(
            wl_registry_bind(c.registry, c.globals.colorMgrName, &wp_color_manager_v1_interface, c.globals.colorMgr));
        MgrEvents ev1;
        MgrEvents ev3;
        wp_color_manager_v1_add_listener(mgr1, &kMgrListener, &ev1);
        wp_color_manager_v1_add_listener(mgr3, &kMgrListener, &ev3);
        pump(comp, {&c});
        QVERIFY(ev1.done);
        QVERIFY(ev3.done);

        [[maybe_unused]] auto contains = [](const std::vector<std::uint32_t>& vec, std::uint32_t val) {
            return std::find(vec.begin(), vec.end(), val) != vec.end();
        };

#ifdef WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION_SINCE_VERSION
        QVERIFY(!contains(ev1.intents, WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION));
        QVERIFY(contains(ev3.intents, WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION));
#endif
#ifdef WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION
        QVERIFY(contains(ev1.tfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB));
        QVERIFY(contains(ev1.tfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_SRGB));
        QVERIFY(!contains(ev1.tfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4));
        QVERIFY(!contains(ev3.tfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB));
        QVERIFY(!contains(ev3.tfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_SRGB));
        QVERIFY(contains(ev3.tfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4));
#endif
#ifdef WP_COLOR_MANAGER_V1_CREATE_WINDOWS_BT2100_SINCE_VERSION
        QVERIFY(!contains(ev1.features, WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_BT2100));
        QVERIFY(contains(ev3.features, WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_BT2100));
#endif

        // v1 feedback & image description get v1 events (ready / preferred_changed).
        wl_surface* surf1 = wl_compositor_create_surface(wlComp);
        wp_color_management_surface_feedback_v1* fb1 = wp_color_manager_v1_get_surface_feedback(mgr1, surf1);
        FbEvents fbEv1;
        wp_color_management_surface_feedback_v1_add_listener(fb1, &kFbListener, &fbEv1);
        wp_image_description_v1* pref1 = wp_color_management_surface_feedback_v1_get_preferred(fb1);
        DescEvents prefEv1;
        wp_image_description_v1_add_listener(pref1, &kDescListener, &prefEv1);

        // v3 feedback & Windows-BT.2100 get v2+ events (ready2 / preferred_changed2).
        wl_surface* surf3 = wl_compositor_create_surface(wlComp);
        wp_color_management_surface_v1* cmSurf3 = wp_color_manager_v1_get_surface(mgr3, surf3);
        wp_color_management_surface_feedback_v1* fb3 = wp_color_manager_v1_get_surface_feedback(mgr3, surf3);
        FbEvents fbEv3;
        wp_color_management_surface_feedback_v1_add_listener(fb3, &kFbListener, &fbEv3);
        pump(comp, {&c});

        QCOMPARE(prefEv1.ready1Count, 1);
        QCOMPARE(prefEv1.ready2Count, 0);
        QVERIFY(prefEv1.id != 0);

        // Trigger a fallback SDR brightness change -> preferred_changed on v1, preferred_changed2 on v3.
        comp.setGlobalSdrBrightness(260.0f);
        pump(comp, {&c});
        QCOMPARE(fbEv1.pref1Count, 1);
        QCOMPARE(fbEv1.pref2Count, 0);
#ifdef WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION
        QCOMPARE(fbEv3.pref1Count, 0);
        QCOMPARE(fbEv3.pref2Count, 1);
        QVERIFY(fbEv3.id != 0);
#endif

#ifdef WP_COLOR_MANAGER_V1_CREATE_WINDOWS_BT2100_SINCE_VERSION
        wp_image_description_v1* bt2100 = wp_color_manager_v1_create_windows_bt2100(mgr3);
        DescEvents btEv;
        wp_image_description_v1_add_listener(bt2100, &kDescListener, &btEv);
        wp_color_management_surface_v1_set_image_description(cmSurf3, bt2100,
                                                             WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION);
        wl_surface_commit(surf3);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QCOMPARE(btEv.ready1Count, 0);
        QCOMPARE(btEv.ready2Count, 1);
        QVERIFY(btEv.id != 0);

        // Verify compositor latched Windows-BT.2100 with BT.2020 + PQ + 203 nits + AbsoluteNoAdaptation.
        bool foundBt2100 = false;
        for (const SurfaceId sid : comp.surfaces().ids()) {
            const SurfaceHot* sh = comp.surfaces().hot(sid);
            if (sh && sh->committed.hasColorDescription && sh->committed.colorDescription.isWindowsBt2100) {
                foundBt2100 = true;
                QCOMPARE(sh->committed.colorDescription.primaries, ColorPrimaries::Bt2020);
                QCOMPARE(sh->committed.colorDescription.transfer, TransferFunction::St2084Pq);
                QCOMPARE(sh->committed.colorDescription.referenceLuminanceNits, 203.0f);
                QCOMPARE(sh->committed.renderIntent, RenderIntent::AbsoluteNoAdaptation);
            }
        }
        QVERIFY(foundBt2100);
        wp_image_description_v1_destroy(bt2100);

        // get_information on a Windows-BT.2100 description must raise NO_INFORMATION.
        {
            TestClient badInfo;
            QVERIFY(badInfo.connect(comp.display().socketName()));
            pump(comp, {&badInfo});
            auto* badMgr = static_cast<wp_color_manager_v1*>(
                wl_registry_bind(badInfo.registry, badInfo.globals.colorMgrName, &wp_color_manager_v1_interface,
                                 badInfo.globals.colorMgr));
            wp_image_description_v1* badBt = wp_color_manager_v1_create_windows_bt2100(badMgr);
            pump(comp, {&badInfo});
            wp_image_description_info_v1* badInfoObj = wp_image_description_v1_get_information(badBt);
            pump(comp, {&badInfo});
            QCOMPARE(wl_display_get_error(badInfo.dpy), EPROTO);
            const wl_interface* infoErrIface = nullptr;
            std::uint32_t infoErrId = 0;
            const std::uint32_t infoErrCode = wl_display_get_protocol_error(badInfo.dpy, &infoErrIface, &infoErrId);
            QVERIFY(infoErrIface != nullptr);
            QCOMPARE(infoErrCode, static_cast<std::uint32_t>(WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION));
            wp_image_description_info_v1_destroy(badInfoObj);
            wp_image_description_v1_destroy(badBt);
            wp_color_manager_v1_destroy(badMgr);
        }
#endif

#ifdef WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION
        wp_image_description_creator_params_v1* params3 = wp_color_manager_v1_create_parametric_creator(mgr3);
        wp_image_description_creator_params_v1_set_primaries_named(params3, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
        wp_image_description_creator_params_v1_set_tf_named(params3,
                                                            WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4);
        wp_image_description_v1* cpDesc = wp_image_description_creator_params_v1_create(params3);
        DescEvents cpEv;
        wp_image_description_v1_add_listener(cpDesc, &kDescListener, &cpEv);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QCOMPARE(cpEv.ready2Count, 1);
        wp_image_description_v1_destroy(cpDesc);

        // v1 creator requesting COMPOUND_POWER_2_4 must raise INVALID_TF.
        TestClient badV1;
        QVERIFY(badV1.connect(comp.display().socketName()));
        pump(comp, {&badV1});
        auto* badMgr1 = static_cast<wp_color_manager_v1*>(
            wl_registry_bind(badV1.registry, badV1.globals.colorMgrName, &wp_color_manager_v1_interface, 1));
        wp_image_description_creator_params_v1* badParams = wp_color_manager_v1_create_parametric_creator(badMgr1);
        wp_image_description_creator_params_v1_set_tf_named(badParams,
                                                            WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4);
        pump(comp, {&badV1});
        QCOMPARE(wl_display_get_error(badV1.dpy), EPROTO);
        const wl_interface* errIface = nullptr;
        std::uint32_t errId = 0;
        const std::uint32_t errCode = wl_display_get_protocol_error(badV1.dpy, &errIface, &errId);
        QVERIFY(errIface != nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF));
        wp_image_description_creator_params_v1_destroy(badParams);
        wp_color_manager_v1_destroy(badMgr1);

        // v2+ creator requesting deprecated SRGB or EXT_SRGB must raise INVALID_TF.
        for (const std::uint32_t deprecatedTf : {
                 static_cast<std::uint32_t>(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB),
                 static_cast<std::uint32_t>(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_SRGB),
             }) {
            TestClient badDeprecated;
            QVERIFY(badDeprecated.connect(comp.display().socketName()));
            pump(comp, {&badDeprecated});
            auto* badMgrV3 = static_cast<wp_color_manager_v1*>(
                wl_registry_bind(badDeprecated.registry, badDeprecated.globals.colorMgrName,
                                 &wp_color_manager_v1_interface, badDeprecated.globals.colorMgr));
            wp_image_description_creator_params_v1* badP = wp_color_manager_v1_create_parametric_creator(badMgrV3);
            wp_image_description_creator_params_v1_set_tf_named(badP, deprecatedTf);
            pump(comp, {&badDeprecated});
            QCOMPARE(wl_display_get_error(badDeprecated.dpy), EPROTO);
            const wl_interface* depErrIface = nullptr;
            std::uint32_t depErrId = 0;
            const std::uint32_t depErrCode = wl_display_get_protocol_error(badDeprecated.dpy, &depErrIface, &depErrId);
            QVERIFY(depErrIface != nullptr);
            QCOMPARE(depErrCode, static_cast<std::uint32_t>(WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF));
            wp_image_description_creator_params_v1_destroy(badP);
            wp_color_manager_v1_destroy(badMgrV3);
        }

        // v2+ relaxes max_cll/max_fall against mastering display luminance range; v1 still rejects it.
        {
            wp_image_description_creator_params_v1* hdrP3 = wp_color_manager_v1_create_parametric_creator(mgr3);
            wp_image_description_creator_params_v1_set_primaries_named(hdrP3, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
            wp_image_description_creator_params_v1_set_tf_named(hdrP3, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
            wp_image_description_creator_params_v1_set_mastering_luminance(hdrP3, 50u, 1000u);
            wp_image_description_creator_params_v1_set_max_cll(hdrP3, 1500u);
            wp_image_description_creator_params_v1_set_max_fall(hdrP3, 400u);
            wp_image_description_v1* hdrDesc3 = wp_image_description_creator_params_v1_create(hdrP3);
            DescEvents hdrEv3;
            wp_image_description_v1_add_listener(hdrDesc3, &kDescListener, &hdrEv3);
            pump(comp, {&c});
            QCOMPARE(wl_display_get_error(c.dpy), 0);
            QCOMPARE(hdrEv3.ready2Count, 1);
            wp_image_description_v1_destroy(hdrDesc3);

            TestClient badLum1;
            QVERIFY(badLum1.connect(comp.display().socketName()));
            pump(comp, {&badLum1});
            auto* badLumMgr = static_cast<wp_color_manager_v1*>(
                wl_registry_bind(badLum1.registry, badLum1.globals.colorMgrName, &wp_color_manager_v1_interface, 1));
            wp_image_description_creator_params_v1* hdrP1 = wp_color_manager_v1_create_parametric_creator(badLumMgr);
            wp_image_description_creator_params_v1_set_primaries_named(hdrP1, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
            wp_image_description_creator_params_v1_set_tf_named(hdrP1, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
            wp_image_description_creator_params_v1_set_mastering_luminance(hdrP1, 50u, 1000u);
            wp_image_description_creator_params_v1_set_max_cll(hdrP1, 1500u);
            wp_image_description_creator_params_v1_set_max_fall(hdrP1, 400u);
            wp_image_description_v1* hdrDesc1 = wp_image_description_creator_params_v1_create(hdrP1);
            pump(comp, {&badLum1});
            QCOMPARE(wl_display_get_error(badLum1.dpy), EPROTO);
            // create() is a destructor request, so libwayland-client already destroyed the proxy;
            // wl_display_get_protocol_error still returns the protocol error code (with null interface and id 0).
            const std::uint32_t lumErrCode = wl_display_get_protocol_error(badLum1.dpy, nullptr, nullptr);
            QCOMPARE(lumErrCode,
                     static_cast<std::uint32_t>(WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE));
            wp_image_description_v1_destroy(hdrDesc1);
            wp_color_manager_v1_destroy(badLumMgr);
        }
#endif

        // ColorImageDescription equivalence for CompoundPower24 direct scanout and Windows-BT.2100 HDR flags.
        {
            ColorImageDescription srgbDesc;
            ColorImageDescription cp24Desc;
            cp24Desc.transfer = TransferFunction::CompoundPower24;
            QVERIFY(cp24Desc.isDefaultSrgb());
            QVERIFY(cp24Desc.matchesForDirectScanout(srgbDesc));
            QVERIFY(srgbDesc.matchesForDirectScanout(cp24Desc));

            ColorImageDescription winBt2100Desc;
            winBt2100Desc.primaries = ColorPrimaries::Bt2020;
            winBt2100Desc.primariesCoords = namedPrimariesCoords(ColorPrimaries::Bt2020);
            winBt2100Desc.transfer = TransferFunction::St2084Pq;
            winBt2100Desc.minLuminanceNits = 0.0f;
            winBt2100Desc.maxLuminanceNits = 10000.0f;
            winBt2100Desc.referenceLuminanceNits = 203.0f;
            winBt2100Desc.isWindowsBt2100 = true;
            QVERIFY(!winBt2100Desc.isDefaultSrgb());
            QVERIFY(winBt2100Desc.isHdr());
            QVERIFY(!winBt2100Desc.matchesForDirectScanout(srgbDesc));
        }

        wp_image_description_v1_destroy(pref1);
        wp_color_management_surface_feedback_v1_destroy(fb1);
        wp_color_management_surface_feedback_v1_destroy(fb3);
        wp_color_management_surface_v1_destroy(cmSurf3);
        wl_surface_destroy(surf1);
        wl_surface_destroy(surf3);
        wp_color_manager_v1_destroy(mgr1);
        wp_color_manager_v1_destroy(mgr3);
        wl_compositor_destroy(wlComp);
        pump(comp, {&c});
#endif
    }

    void testXdgWmBaseV7ConstrainedStates()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        // Mark all views as tiled via placement observer so tiled + constrained states are emitted.
        PlacementObserver obs{};
        obs.isViewManagedByPlacement = [](void*, ViewId) -> bool {
            return true;
        };
        comp.setPlacementObserver(obs);

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});

        auto* wlComp = static_cast<wl_compositor*>(
            wl_registry_bind(c.registry, c.globals.compositorName, &wl_compositor_interface, 6));
        auto* wm6 =
            static_cast<xdg_wm_base*>(wl_registry_bind(c.registry, c.globals.xdgWmBaseName, &xdg_wm_base_interface, 6));
        auto* wm7 = static_cast<xdg_wm_base*>(
            wl_registry_bind(c.registry, c.globals.xdgWmBaseName, &xdg_wm_base_interface, c.globals.xdgWmBase));

        std::vector<std::uint32_t> states6;
        std::vector<std::uint32_t> states7;
        static const xdg_surface_listener kXdgSurfListener = {
            .configure =
                [](void*, xdg_surface* xs, std::uint32_t serial) {
                    xdg_surface_ack_configure(xs, serial);
                },
        };
        static const xdg_toplevel_listener kTlListener = {
            .configure =
                [](void* data, xdg_toplevel*, std::int32_t, std::int32_t, wl_array* states) {
                    auto* dst = static_cast<std::vector<std::uint32_t>*>(data);
                    dst->clear();
                    const auto* ptr = static_cast<const std::uint32_t*>(states->data);
                    const std::size_t n = states->size / sizeof(std::uint32_t);
                    dst->assign(ptr, ptr + n);
                },
            .close = [](void*, xdg_toplevel*) { },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };

        wl_surface* s6 = wl_compositor_create_surface(wlComp);
        xdg_surface* xs6 = xdg_wm_base_get_xdg_surface(wm6, s6);
        xdg_surface_add_listener(xs6, &kXdgSurfListener, nullptr);
        xdg_toplevel* tl6 = xdg_surface_get_toplevel(xs6);
        xdg_toplevel_add_listener(tl6, &kTlListener, &states6);
        wl_surface_commit(s6);

        wl_surface* s7 = wl_compositor_create_surface(wlComp);
        xdg_surface* xs7 = xdg_wm_base_get_xdg_surface(wm7, s7);
        xdg_surface_add_listener(xs7, &kXdgSurfListener, nullptr);
        xdg_toplevel* tl7 = xdg_surface_get_toplevel(xs7);
        xdg_toplevel_add_listener(tl7, &kTlListener, &states7);
        wl_surface_commit(s7);
        pump(comp, {&c});

        auto hasState = [](const std::vector<std::uint32_t>& v, std::uint32_t st) {
            return std::find(v.begin(), v.end(), st) != v.end();
        };

        QVERIFY(hasState(states6, XDG_TOPLEVEL_STATE_TILED_LEFT));
        QVERIFY(hasState(states7, XDG_TOPLEVEL_STATE_TILED_LEFT));
#ifdef XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT_SINCE_VERSION
        QVERIFY(!hasState(states6, XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT));
        QVERIFY(!hasState(states6, XDG_TOPLEVEL_STATE_CONSTRAINED_RIGHT));
        QVERIFY(!hasState(states6, XDG_TOPLEVEL_STATE_CONSTRAINED_TOP));
        QVERIFY(!hasState(states6, XDG_TOPLEVEL_STATE_CONSTRAINED_BOTTOM));

        QVERIFY(hasState(states7, XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT));
        QVERIFY(hasState(states7, XDG_TOPLEVEL_STATE_CONSTRAINED_RIGHT));
        QVERIFY(hasState(states7, XDG_TOPLEVEL_STATE_CONSTRAINED_TOP));
        QVERIFY(hasState(states7, XDG_TOPLEVEL_STATE_CONSTRAINED_BOTTOM));
#endif

        xdg_toplevel_destroy(tl6);
        xdg_surface_destroy(xs6);
        wl_surface_destroy(s6);
        xdg_toplevel_destroy(tl7);
        xdg_surface_destroy(xs7);
        wl_surface_destroy(s7);
        xdg_wm_base_destroy(wm6);
        xdg_wm_base_destroy(wm7);
        wl_compositor_destroy(wlComp);
        pump(comp, {&c});
    }

    void testWlrLayerShellV5ExclusiveEdge()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});

        auto* wlComp = static_cast<wl_compositor*>(
            wl_registry_bind(c.registry, c.globals.compositorName, &wl_compositor_interface, 6));
        auto* shm = static_cast<wl_shm*>(wl_registry_bind(c.registry, c.globals.shmName, &wl_shm_interface, 1));
        auto* layerShell = static_cast<zwlr_layer_shell_v1*>(wl_registry_bind(
            c.registry, c.globals.layerShellName, &zwlr_layer_shell_v1_interface, c.globals.layerShell));

        wl_surface* surf = wl_compositor_create_surface(wlComp);
        zwlr_layer_surface_v1* ls = zwlr_layer_shell_v1_get_layer_surface(
            layerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "corner-panel");
        static const zwlr_layer_surface_v1_listener kLsListener = {
            .configure =
                [](void*, zwlr_layer_surface_v1* s, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                    zwlr_layer_surface_v1_ack_configure(s, serial);
                },
            .closed = [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(ls, &kLsListener, nullptr);

        // Anchor to top-left corner with positive exclusive zone (no explicit exclusive_edge yet -> 0 inset).
        zwlr_layer_surface_v1_set_size(ls, 200, 40);
        zwlr_layer_surface_v1_set_anchor(ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        zwlr_layer_surface_v1_set_exclusive_zone(ls, 40);
        wl_surface_commit(surf);
        pump(comp, {&c});

        ShmBufferHolder buf;
        QVERIFY(buf.create(shm, 200, 40));
        wl_surface_attach(surf, buf.buffer, 0, 0);
        wl_surface_commit(surf);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);

        const auto outIds = comp.outputs().ids();
        QVERIFY(!outIds.empty());
        const OutputId outId = outIds.front();
        const OutputHot* outHot = comp.outputHot(outId);
        QVERIFY(outHot != nullptr);
        QCOMPARE(outHot->exclusiveInsets.top, 0);
        QCOMPARE(outHot->exclusiveInsets.left, 0);

#ifdef ZWLR_LAYER_SURFACE_V1_SET_EXCLUSIVE_EDGE_SINCE_VERSION
        // Set exclusive edge to TOP -> reserves 40px from top edge.
        zwlr_layer_surface_v1_set_exclusive_edge(ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);
        wl_surface_commit(surf);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        outHot = comp.outputHot(outId);
        QVERIFY(outHot != nullptr);
        QCOMPARE(outHot->exclusiveInsets.top, 40);
        QCOMPARE(outHot->exclusiveInsets.left, 0);

        // Switch exclusive edge to LEFT -> reserves 40px from left edge instead.
        zwlr_layer_surface_v1_set_exclusive_edge(ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        wl_surface_commit(surf);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        outHot = comp.outputHot(outId);
        QVERIFY(outHot != nullptr);
        QCOMPARE(outHot->exclusiveInsets.top, 0);
        QCOMPARE(outHot->exclusiveInsets.left, 40);

        // Setting an edge not in anchor (BOTTOM) must raise INVALID_EXCLUSIVE_EDGE on commit.
        TestClient bad;
        QVERIFY(bad.connect(comp.display().socketName()));
        pump(comp, {&bad});
        auto* badComp = static_cast<wl_compositor*>(
            wl_registry_bind(bad.registry, bad.globals.compositorName, &wl_compositor_interface, 6));
        auto* badShell = static_cast<zwlr_layer_shell_v1*>(wl_registry_bind(
            bad.registry, bad.globals.layerShellName, &zwlr_layer_shell_v1_interface, bad.globals.layerShell));
        wl_surface* badSurf = wl_compositor_create_surface(badComp);
        zwlr_layer_surface_v1* badLs = zwlr_layer_shell_v1_get_layer_surface(badShell, badSurf, nullptr,
                                                                             ZWLR_LAYER_SHELL_V1_LAYER_TOP, "bad-edge");
        zwlr_layer_surface_v1_set_size(badLs, 100, 40);
        zwlr_layer_surface_v1_set_anchor(badLs, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        zwlr_layer_surface_v1_set_exclusive_edge(badLs, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
        wl_surface_commit(badSurf);
        pump(comp, {&bad});
        QCOMPARE(wl_display_get_error(bad.dpy), EPROTO);
        const wl_interface* errIface = nullptr;
        std::uint32_t errId = 0;
        const std::uint32_t errCode = wl_display_get_protocol_error(bad.dpy, &errIface, &errId);
        QVERIFY(errIface != nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE));
        zwlr_layer_surface_v1_destroy(badLs);
        wl_surface_destroy(badSurf);
        zwlr_layer_shell_v1_destroy(badShell);
        wl_compositor_destroy(badComp);
#endif

        zwlr_layer_surface_v1_destroy(ls);
        wl_surface_destroy(surf);
        buf.destroy();
        zwlr_layer_shell_v1_destroy(layerShell);
        wl_shm_destroy(shm);
        wl_compositor_destroy(wlComp);
        pump(comp, {&c});
    }

    void testXdgDecorationV2BufferAttachedAndReset()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp));
        comp.setDecorationMode(DecorationMode::ServerSide);
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        // 1. v2 allows get_toplevel_decoration AFTER a buffer is already attached/committed.
        if (zxdg_decoration_manager_v1_interface.version >= 2) {
            TestClient c;
            QVERIFY(c.connect(comp.display().socketName()));
            pump(comp, {&c});

            auto* wlComp = static_cast<wl_compositor*>(
                wl_registry_bind(c.registry, c.globals.compositorName, &wl_compositor_interface, 6));
            auto* shm = static_cast<wl_shm*>(wl_registry_bind(c.registry, c.globals.shmName, &wl_shm_interface, 1));
            auto* wm = static_cast<xdg_wm_base*>(
                wl_registry_bind(c.registry, c.globals.xdgWmBaseName, &xdg_wm_base_interface, 6));
            auto* decMgr2 = static_cast<zxdg_decoration_manager_v1*>(
                wl_registry_bind(c.registry, c.globals.xdgDecorationName, &zxdg_decoration_manager_v1_interface, 2));

            wl_surface* surf = wl_compositor_create_surface(wlComp);
            xdg_surface* xs = xdg_wm_base_get_xdg_surface(wm, surf);
            static const xdg_surface_listener kXdgListener = {
                .configure =
                    [](void*, xdg_surface* s, std::uint32_t serial) {
                        xdg_surface_ack_configure(s, serial);
                    },
            };
            xdg_surface_add_listener(xs, &kXdgListener, nullptr);
            xdg_toplevel* tl = xdg_surface_get_toplevel(xs);
            wl_surface_commit(surf);
            pump(comp, {&c});

            ShmBufferHolder buf;
            QVERIFY(buf.create(shm, 100, 80));
            wl_surface_attach(surf, buf.buffer, 0, 0);
            wl_surface_commit(surf);
            pump(comp, {&c});

            std::uint32_t configuredMode = 0;
            static const zxdg_toplevel_decoration_v1_listener kDecListener = {
                .configure =
                    [](void* d, zxdg_toplevel_decoration_v1*, std::uint32_t mode) {
                        *static_cast<std::uint32_t*>(d) = mode;
                    },
            };
            zxdg_toplevel_decoration_v1* dec = zxdg_decoration_manager_v1_get_toplevel_decoration(decMgr2, tl);
            zxdg_toplevel_decoration_v1_add_listener(dec, &kDecListener, &configuredMode);
            pump(comp, {&c});
            QCOMPARE(wl_display_get_error(c.dpy), 0);
            QCOMPARE(configuredMode, static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE));

            const auto viewIds = comp.views().ids();
            QVERIFY(!viewIds.empty());
            const ViewId vid = viewIds.front();
            const ViewHot* vh = comp.views().hot(vid);
            QVERIFY(vh != nullptr);
            QVERIFY(vh->serverDecorations);

            // Destroy v2 decoration object without committing -> SSD retained until next commit.
            zxdg_toplevel_decoration_v1_destroy(dec);
            pump(comp, {&c});
            vh = comp.views().hot(vid);
            QVERIFY(vh != nullptr);
            QVERIFY(vh->serverDecorations);

            // Re-creating a v2 decoration object before committing retains SSD and succeeds.
            configuredMode = 0;
            dec = zxdg_decoration_manager_v1_get_toplevel_decoration(decMgr2, tl);
            zxdg_toplevel_decoration_v1_add_listener(dec, &kDecListener, &configuredMode);
            pump(comp, {&c});
            QCOMPARE(wl_display_get_error(c.dpy), 0);
            QCOMPARE(configuredMode, static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE));
            vh = comp.views().hot(vid);
            QVERIFY(vh != nullptr);
            QVERIFY(vh->serverDecorations);

            // Destroying again and then committing resets decoration mode to client-side.
            zxdg_toplevel_decoration_v1_destroy(dec);
            pump(comp, {&c});
            vh = comp.views().hot(vid);
            QVERIFY(vh != nullptr);
            QVERIFY(vh->serverDecorations);

            wl_surface_commit(surf);
            pump(comp, {&c});
            vh = comp.views().hot(vid);
            QVERIFY(vh != nullptr);
            QVERIFY(!vh->serverDecorations);

            xdg_toplevel_destroy(tl);
            xdg_surface_destroy(xs);
            wl_surface_destroy(surf);
            buf.destroy();
            zxdg_decoration_manager_v1_destroy(decMgr2);
            xdg_wm_base_destroy(wm);
            wl_shm_destroy(shm);
            wl_compositor_destroy(wlComp);
            pump(comp, {&c});
        }

        // 2. v1 still rejects get_toplevel_decoration after buffer attach with UNCONFIGURED_BUFFER.
        {
            TestClient bad;
            QVERIFY(bad.connect(comp.display().socketName()));
            pump(comp, {&bad});

            auto* wlComp = static_cast<wl_compositor*>(
                wl_registry_bind(bad.registry, bad.globals.compositorName, &wl_compositor_interface, 6));
            auto* shm = static_cast<wl_shm*>(wl_registry_bind(bad.registry, bad.globals.shmName, &wl_shm_interface, 1));
            auto* wm = static_cast<xdg_wm_base*>(
                wl_registry_bind(bad.registry, bad.globals.xdgWmBaseName, &xdg_wm_base_interface, 6));
            auto* decMgr1 = static_cast<zxdg_decoration_manager_v1*>(wl_registry_bind(
                bad.registry, bad.globals.xdgDecorationName, &zxdg_decoration_manager_v1_interface, 1));

            wl_surface* surf = wl_compositor_create_surface(wlComp);
            xdg_surface* xs = xdg_wm_base_get_xdg_surface(wm, surf);
            static const xdg_surface_listener kXdgListener = {
                .configure =
                    [](void*, xdg_surface* s, std::uint32_t serial) {
                        xdg_surface_ack_configure(s, serial);
                    },
            };
            xdg_surface_add_listener(xs, &kXdgListener, nullptr);
            xdg_toplevel* tl = xdg_surface_get_toplevel(xs);
            wl_surface_commit(surf);
            pump(comp, {&bad});

            ShmBufferHolder buf;
            QVERIFY(buf.create(shm, 64, 64));
            wl_surface_attach(surf, buf.buffer, 0, 0);
            wl_surface_commit(surf);
            pump(comp, {&bad});

            zxdg_toplevel_decoration_v1* badDec = zxdg_decoration_manager_v1_get_toplevel_decoration(decMgr1, tl);
            pump(comp, {&bad});
            QCOMPARE(wl_display_get_error(bad.dpy), EPROTO);
            const wl_interface* errIface = nullptr;
            std::uint32_t errId = 0;
            const std::uint32_t errCode = wl_display_get_protocol_error(bad.dpy, &errIface, &errId);
            QVERIFY(errIface != nullptr);
            QCOMPARE(errCode, static_cast<std::uint32_t>(ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER));

            zxdg_toplevel_decoration_v1_destroy(badDec);
            xdg_toplevel_destroy(tl);
            xdg_surface_destroy(xs);
            wl_surface_destroy(surf);
            buf.destroy();
            zxdg_decoration_manager_v1_destroy(decMgr1);
            xdg_wm_base_destroy(wm);
            wl_shm_destroy(shm);
            wl_compositor_destroy(wlComp);
        }
    }

    void testLinuxDmabufV6SamplingTrancheAndDevice()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp, /*withDmabuf=*/true));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        struct FbRec
        {
            std::vector<std::uint32_t> trancheFlags;
            int mainDeviceCount = 0;
            bool done = false;
        };
        static const zwp_linux_dmabuf_feedback_v1_listener kFbListener = {
            .done =
                [](void* d, zwp_linux_dmabuf_feedback_v1*) {
                    static_cast<FbRec*>(d)->done = true;
                },
            .format_table =
                [](void*, zwp_linux_dmabuf_feedback_v1*, std::int32_t fd, std::uint32_t) {
                    if (fd >= 0) {
                        ::close(fd);
                    }
                },
            .main_device =
                [](void* d, zwp_linux_dmabuf_feedback_v1*, wl_array*) {
                    ++static_cast<FbRec*>(d)->mainDeviceCount;
                },
            .tranche_done = [](void*, zwp_linux_dmabuf_feedback_v1*) { },
            .tranche_target_device = [](void*, zwp_linux_dmabuf_feedback_v1*, wl_array*) { },
            .tranche_formats = [](void*, zwp_linux_dmabuf_feedback_v1*, wl_array*) { },
            .tranche_flags =
                [](void* d, zwp_linux_dmabuf_feedback_v1*, std::uint32_t flags) {
                    static_cast<FbRec*>(d)->trancheFlags.push_back(flags);
                },
        };

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});

        auto* dmabuf5 = static_cast<zwp_linux_dmabuf_v1*>(
            wl_registry_bind(c.registry, c.globals.linuxDmabufName, &zwp_linux_dmabuf_v1_interface, 5));
        auto* dmabuf6 = static_cast<zwp_linux_dmabuf_v1*>(wl_registry_bind(
            c.registry, c.globals.linuxDmabufName, &zwp_linux_dmabuf_v1_interface, c.globals.linuxDmabuf));
        FbRec rec5;
        FbRec rec6;
        zwp_linux_dmabuf_feedback_v1* fb5 = zwp_linux_dmabuf_v1_get_default_feedback(dmabuf5);
        zwp_linux_dmabuf_feedback_v1_add_listener(fb5, &kFbListener, &rec5);
        zwp_linux_dmabuf_feedback_v1* fb6 = zwp_linux_dmabuf_v1_get_default_feedback(dmabuf6);
        zwp_linux_dmabuf_feedback_v1_add_listener(fb6, &kFbListener, &rec6);
        pump(comp, {&c});

        QVERIFY(rec5.done);
        QVERIFY(rec6.done);
        QCOMPARE(rec5.mainDeviceCount, 1);
        QCOMPARE(rec5.trancheFlags.size(), std::size_t{1});
        QCOMPARE(rec5.trancheFlags[0], 0u);
        QCOMPARE(rec6.trancheFlags.size(), std::size_t{1});
#ifdef ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING_SINCE_VERSION
        QCOMPARE(rec6.mainDeviceCount, 0);
        QCOMPARE(rec6.trancheFlags[0], static_cast<std::uint32_t>(ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING));
#endif

#ifdef ZWP_LINUX_BUFFER_PARAMS_V1_SET_SAMPLING_DEVICE_SINCE_VERSION
        // Valid sizeof(dev_t) sampling device succeeds.
        zwp_linux_buffer_params_v1* paramsOk = zwp_linux_dmabuf_v1_create_params(dmabuf6);
        wl_array devArr;
        wl_array_init(&devArr);
        dev_t devId = static_cast<dev_t>(0xE280);
        void* p = wl_array_add(&devArr, sizeof(dev_t));
        std::memcpy(p, &devId, sizeof(dev_t));
        zwp_linux_buffer_params_v1_set_sampling_device(paramsOk, &devArr);
        wl_array_release(&devArr);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        zwp_linux_buffer_params_v1_destroy(paramsOk);

        // Wrong dev_t size must raise INVALID_DEV_T_SIZE.
        TestClient bad;
        QVERIFY(bad.connect(comp.display().socketName()));
        pump(comp, {&bad});
        auto* badDmabuf = static_cast<zwp_linux_dmabuf_v1*>(wl_registry_bind(
            bad.registry, bad.globals.linuxDmabufName, &zwp_linux_dmabuf_v1_interface, bad.globals.linuxDmabuf));
        zwp_linux_buffer_params_v1* badParams = zwp_linux_dmabuf_v1_create_params(badDmabuf);
        wl_array badArr;
        wl_array_init(&badArr);
        void* bp = wl_array_add(&badArr, 2);
        std::memset(bp, 0, 2);
        zwp_linux_buffer_params_v1_set_sampling_device(badParams, &badArr);
        wl_array_release(&badArr);
        pump(comp, {&bad});
        QCOMPARE(wl_display_get_error(bad.dpy), EPROTO);
        const wl_interface* errIface = nullptr;
        std::uint32_t errId = 0;
        const std::uint32_t errCode = wl_display_get_protocol_error(bad.dpy, &errIface, &errId);
        QVERIFY(errIface != nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DEV_T_SIZE));
        zwp_linux_buffer_params_v1_destroy(badParams);
        zwp_linux_dmabuf_v1_destroy(badDmabuf);
#endif

        zwp_linux_dmabuf_feedback_v1_destroy(fb5);
        zwp_linux_dmabuf_feedback_v1_destroy(fb6);
        zwp_linux_dmabuf_v1_destroy(dmabuf5);
        zwp_linux_dmabuf_v1_destroy(dmabuf6);
        pump(comp, {&c});
    }

    void testPresentationV3FixedAndVariableRate()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        struct PresRec
        {
            int presentedCount = 0;
            std::uint32_t refresh = 0;
            std::uint32_t flags = 0;
        };
        static const struct wp_presentation_feedback_listener kFbListener = {
            .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) { },
            .presented =
                [](void* d, struct wp_presentation_feedback*, std::uint32_t, std::uint32_t, std::uint32_t,
                   std::uint32_t refresh, std::uint32_t, std::uint32_t, std::uint32_t flags) {
                    auto* r = static_cast<PresRec*>(d);
                    ++r->presentedCount;
                    r->refresh = refresh;
                    r->flags = flags;
                },
            .discarded = [](void*, struct wp_presentation_feedback*) { },
        };

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});

        auto* wlComp = static_cast<wl_compositor*>(
            wl_registry_bind(c.registry, c.globals.compositorName, &wl_compositor_interface, 6));
        auto* shm = static_cast<wl_shm*>(wl_registry_bind(c.registry, c.globals.shmName, &wl_shm_interface, 1));
        auto* wm =
            static_cast<xdg_wm_base*>(wl_registry_bind(c.registry, c.globals.xdgWmBaseName, &xdg_wm_base_interface, 6));
        auto* pres2 = static_cast<wp_presentation*>(
            wl_registry_bind(c.registry, c.globals.presentationName, &wp_presentation_interface, 2));
        auto* pres3 = static_cast<wp_presentation*>(wl_registry_bind(
            c.registry, c.globals.presentationName, &wp_presentation_interface, c.globals.presentation));

        wl_surface* surf = wl_compositor_create_surface(wlComp);
        xdg_surface* xs = xdg_wm_base_get_xdg_surface(wm, surf);
        static const xdg_surface_listener kXdgListener = {
            .configure =
                [](void*, xdg_surface* s, std::uint32_t serial) {
                    xdg_surface_ack_configure(s, serial);
                },
        };
        xdg_surface_add_listener(xs, &kXdgListener, nullptr);
        xdg_toplevel* tl = xdg_surface_get_toplevel(xs);
        wl_surface_commit(surf);
        pump(comp, {&c});

        ShmBufferHolder buf;
        QVERIFY(buf.create(shm, 64, 64));
        const auto outIds = comp.outputs().ids();
        QVERIFY(!outIds.empty());
        const OutputId outId = outIds.front();
        OutputHot* outHot = comp.outputs().hot(outId);
        QVERIFY(outHot != nullptr);

        // 1. Fixed refresh rate presentation.
        PresRec rec2;
        PresRec rec3;
        struct wp_presentation_feedback* fb2 = wp_presentation_feedback(pres2, surf);
        wp_presentation_feedback_add_listener(fb2, &kFbListener, &rec2);
        struct wp_presentation_feedback* fb3 = wp_presentation_feedback(pres3, surf);
        wp_presentation_feedback_add_listener(fb3, &kFbListener, &rec3);
        wl_surface_attach(surf, buf.buffer, 0, 0);
        wl_surface_commit(surf);
        pump(comp, {&c});

        comp.commitOutputFrame(outId, 1, 1'000'000'000ULL);
        pump(comp, {&c});
        QCOMPARE(rec2.presentedCount, 1);
        QCOMPARE(rec3.presentedCount, 1);
        QVERIFY(rec2.refresh > 0u);
        QVERIFY(rec3.refresh > 0u);
#ifdef WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION
        QCOMPARE(rec2.flags & WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE, 0u);
        QVERIFY((rec3.flags & WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE) != 0u);
        QCOMPARE(rec3.flags & WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE, 0u);
#endif

        // 2. Variable refresh rate (VRR) presentation.
        outHot = comp.outputs().hot(outId);
        QVERIFY(outHot != nullptr);
        outHot->adaptiveSync = true;
        PresRec vrrRec2;
        PresRec vrrRec3;
        struct wp_presentation_feedback* vrrFb2 = wp_presentation_feedback(pres2, surf);
        wp_presentation_feedback_add_listener(vrrFb2, &kFbListener, &vrrRec2);
        struct wp_presentation_feedback* vrrFb3 = wp_presentation_feedback(pres3, surf);
        wp_presentation_feedback_add_listener(vrrFb3, &kFbListener, &vrrRec3);
        wl_surface_commit(surf);
        pump(comp, {&c});

        comp.commitOutputFrame(outId, 2, 2'000'000'000ULL);
        pump(comp, {&c});
        QCOMPARE(vrrRec2.presentedCount, 1);
        QCOMPARE(vrrRec3.presentedCount, 1);
#ifdef WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE_SINCE_VERSION
        QCOMPARE(vrrRec2.refresh, 0u);
        QCOMPARE(vrrRec2.flags & WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE, 0u);
        QVERIFY(vrrRec3.refresh > 0u);
        QVERIFY((vrrRec3.flags & WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE) != 0u);
        QCOMPARE(vrrRec3.flags & WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE, 0u);
#endif

        wp_presentation_feedback_destroy(fb2);
        wp_presentation_feedback_destroy(fb3);
        wp_presentation_feedback_destroy(vrrFb2);
        wp_presentation_feedback_destroy(vrrFb3);
        xdg_toplevel_destroy(tl);
        xdg_surface_destroy(xs);
        wl_surface_destroy(surf);
        buf.destroy();
        wp_presentation_destroy(pres2);
        wp_presentation_destroy(pres3);
        xdg_wm_base_destroy(wm);
        wl_shm_destroy(shm);
        wl_compositor_destroy(wlComp);
        pump(comp, {&c});

        // 3. Async tearing flip (no VSYNC) on VRR output must not advertise VARIABLE_RATE or FIXED_RATE.
        {
            Compositor asyncComp;
            QVERIFY(asyncComp.init(std::make_unique<MockScanoutBackend>(), "phosphor-proto-up-async-pres"));
            auto asyncGuard = qScopeGuard([&]() {
                asyncComp.shutdown();
            });

            TestClient ac;
            QVERIFY(ac.connect(asyncComp.display().socketName()));
            pump(asyncComp, {&ac});

            auto* aComp = static_cast<wl_compositor*>(
                wl_registry_bind(ac.registry, ac.globals.compositorName, &wl_compositor_interface, 6));
            auto* aShm = static_cast<wl_shm*>(wl_registry_bind(ac.registry, ac.globals.shmName, &wl_shm_interface, 1));
            auto* aWm = static_cast<xdg_wm_base*>(
                wl_registry_bind(ac.registry, ac.globals.xdgWmBaseName, &xdg_wm_base_interface, 6));
            auto* aPres3 = static_cast<wp_presentation*>(wl_registry_bind(
                ac.registry, ac.globals.presentationName, &wp_presentation_interface, ac.globals.presentation));

            wl_surface* aSurf = wl_compositor_create_surface(aComp);
            xdg_surface* aXs = xdg_wm_base_get_xdg_surface(aWm, aSurf);
            xdg_surface_add_listener(aXs, &kXdgListener, nullptr);
            xdg_toplevel* aTl = xdg_surface_get_toplevel(aXs);
            wl_surface_commit(aSurf);
            pump(asyncComp, {&ac});

            ShmBufferHolder aBuf;
            QVERIFY(aBuf.create(aShm, 64, 64));
            const auto aOutIds = asyncComp.outputs().ids();
            QVERIFY(!aOutIds.empty());
            const OutputId aOutId = aOutIds.front();
            OutputHot* aOutHot = asyncComp.outputs().hot(aOutId);
            QVERIFY(aOutHot != nullptr);
            aOutHot->adaptiveSync = true;

            PresRec tearRec3;
            struct wp_presentation_feedback* tearFb3 = wp_presentation_feedback(aPres3, aSurf);
            wp_presentation_feedback_add_listener(tearFb3, &kFbListener, &tearRec3);
            wl_surface_attach(aSurf, aBuf.buffer, 0, 0);
            wl_surface_commit(aSurf);
            pump(asyncComp, {&ac});

            asyncComp.commitOutputFrame(aOutId, 1, 3'000'000'000ULL);
            asyncComp.onBackendPageFlipped(aOutId, 3'000'000'000ULL, 3, /*flags=*/0u, /*primaryPlaneFlipped=*/true);
            pump(asyncComp, {&ac});
            QCOMPARE(tearRec3.presentedCount, 1);
            QCOMPARE(tearRec3.refresh, 0u);
#ifdef WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE_SINCE_VERSION
            QCOMPARE(tearRec3.flags & WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE, 0u);
            QCOMPARE(tearRec3.flags & WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE, 0u);
#endif

            wp_presentation_feedback_destroy(tearFb3);
            xdg_toplevel_destroy(aTl);
            xdg_surface_destroy(aXs);
            wl_surface_destroy(aSurf);
            aBuf.destroy();
            wp_presentation_destroy(aPres3);
            xdg_wm_base_destroy(aWm);
            wl_shm_destroy(aShm);
            wl_compositor_destroy(aComp);
            pump(asyncComp, {&ac});
        }
    }

    void testCursorShapeV2AndVersionGating()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});

        auto* wlComp = static_cast<wl_compositor*>(
            wl_registry_bind(c.registry, c.globals.compositorName, &wl_compositor_interface, 6));
        auto* shm = static_cast<wl_shm*>(wl_registry_bind(c.registry, c.globals.shmName, &wl_shm_interface, 1));
        auto* seat = static_cast<wl_seat*>(wl_registry_bind(c.registry, c.globals.seatName, &wl_seat_interface, 9));
        auto* wm =
            static_cast<xdg_wm_base*>(wl_registry_bind(c.registry, c.globals.xdgWmBaseName, &xdg_wm_base_interface, 6));
        auto* csMgr2 = static_cast<wp_cursor_shape_manager_v1*>(wl_registry_bind(
            c.registry, c.globals.cursorShapeName, &wp_cursor_shape_manager_v1_interface, c.globals.cursorShape));

        std::uint32_t enterSerial = 0;
        wl_pointer* ptr = wl_seat_get_pointer(seat);
        static const wl_pointer_listener kPtrListener = {
            .enter =
                [](void* d, wl_pointer*, std::uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t) {
                    *static_cast<std::uint32_t*>(d) = serial;
                },
            .leave = [](void*, wl_pointer*, std::uint32_t, wl_surface*) { },
            .motion = [](void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) { },
            .button = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) { },
            .axis = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) { },
            .frame = [](void*, wl_pointer*) { },
            .axis_source = [](void*, wl_pointer*, std::uint32_t) { },
            .axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { },
            .axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { },
            .axis_value120 = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { },
            .axis_relative_direction = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { },
#ifdef WL_POINTER_WARP_SINCE_VERSION
            .warp = [](void*, wl_pointer*, wl_fixed_t, wl_fixed_t){},
#endif
        };
        wl_pointer_add_listener(ptr, &kPtrListener, &enterSerial);

        wl_surface* surf = wl_compositor_create_surface(wlComp);
        xdg_surface* xs = xdg_wm_base_get_xdg_surface(wm, surf);
        static const xdg_surface_listener kXdgListener = {
            .configure =
                [](void*, xdg_surface* s, std::uint32_t serial) {
                    xdg_surface_ack_configure(s, serial);
                },
        };
        xdg_surface_add_listener(xs, &kXdgListener, nullptr);
        xdg_toplevel* tl = xdg_surface_get_toplevel(xs);
        wl_surface_commit(surf);
        pump(comp, {&c});

        ShmBufferHolder buf;
        QVERIFY(buf.create(shm, 100, 100));
        wl_surface_attach(surf, buf.buffer, 0, 0);
        wl_surface_commit(surf);
        pump(comp, {&c});

        const auto viewIds = comp.views().ids();
        QVERIFY(!viewIds.empty());
        const ViewHot* vh = comp.views().hot(viewIds.front());
        QVERIFY(vh != nullptr);
        comp.seat().setPointerFocus(vh->surface, 10.0, 10.0);
        pump(comp, {&c});
        QVERIFY(enterSerial != 0);

#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION
        wp_cursor_shape_device_v1* dev2 = wp_cursor_shape_manager_v1_get_pointer(csMgr2, ptr);
        wp_cursor_shape_device_v1_set_shape(dev2, enterSerial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QCOMPARE(comp.input().cursorState().shape, static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK));
        QCOMPARE(normalizeCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK),
                 static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK));

        wp_cursor_shape_device_v1_set_shape(dev2, enterSerial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QCOMPARE(comp.input().cursorState().shape,
                 static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE));
        QCOMPARE(normalizeCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE),
                 static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE));
        wp_cursor_shape_device_v1_destroy(dev2);

        // v1 cursor shape client requesting v2-only DND_ASK must get INVALID_SHAPE error.
        TestClient badV1;
        QVERIFY(badV1.connect(comp.display().socketName()));
        pump(comp, {&badV1});
        auto* badSeat =
            static_cast<wl_seat*>(wl_registry_bind(badV1.registry, badV1.globals.seatName, &wl_seat_interface, 9));
        auto* badCs1 = static_cast<wp_cursor_shape_manager_v1*>(
            wl_registry_bind(badV1.registry, badV1.globals.cursorShapeName, &wp_cursor_shape_manager_v1_interface, 1));
        wl_pointer* badPtr = wl_seat_get_pointer(badSeat);
        wp_cursor_shape_device_v1* badDev1 = wp_cursor_shape_manager_v1_get_pointer(badCs1, badPtr);
        wp_cursor_shape_device_v1_set_shape(badDev1, enterSerial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK);
        pump(comp, {&badV1});
        QCOMPARE(wl_display_get_error(badV1.dpy), EPROTO);
        const wl_interface* errIface = nullptr;
        std::uint32_t errId = 0;
        const std::uint32_t errCode = wl_display_get_protocol_error(badV1.dpy, &errIface, &errId);
        QVERIFY(errIface != nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE));
        wp_cursor_shape_device_v1_destroy(badDev1);
        wl_pointer_release(badPtr);
        wp_cursor_shape_manager_v1_destroy(badCs1);
        wl_seat_release(badSeat);
#endif

        xdg_toplevel_destroy(tl);
        xdg_surface_destroy(xs);
        wl_surface_destroy(surf);
        buf.destroy();
        wp_cursor_shape_manager_v1_destroy(csMgr2);
        xdg_wm_base_destroy(wm);
        wl_pointer_release(ptr);
        wl_seat_release(seat);
        wl_shm_destroy(shm);
        wl_compositor_destroy(wlComp);
        pump(comp, {&c});
    }

    void testTextInputV3Version2()
    {
        ScopedRuntimeDir env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(initCompositor(comp));
        auto shutdownGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        struct TiEvents
        {
            std::string language;
            std::uint32_t lastAction = 0;
            int actionCount = 0;
            int preeditHintCount = 0;
        };
        static const zwp_text_input_v3_listener kTiListener = {
            .enter = [](void*, zwp_text_input_v3*, wl_surface*) { },
            .leave = [](void*, zwp_text_input_v3*, wl_surface*) { },
            .preedit_string = [](void*, zwp_text_input_v3*, const char*, std::int32_t, std::int32_t) { },
            .commit_string = [](void*, zwp_text_input_v3*, const char*) { },
            .delete_surrounding_text = [](void*, zwp_text_input_v3*, std::uint32_t, std::uint32_t) { },
            .done = [](void*, zwp_text_input_v3*, std::uint32_t) { },
#ifdef ZWP_TEXT_INPUT_V3_ACTION_SINCE_VERSION
            .action =
                [](void* d, zwp_text_input_v3*, std::uint32_t action, std::uint32_t) {
                    auto* e = static_cast<TiEvents*>(d);
                    ++e->actionCount;
                    e->lastAction = action;
                },
            .language =
                [](void* d, zwp_text_input_v3*, const char* lang) {
                    static_cast<TiEvents*>(d)->language = lang ? lang : "";
                },
            .preedit_hint =
                [](void* d, zwp_text_input_v3*, std::uint32_t, std::uint32_t, std::uint32_t) {
                    ++static_cast<TiEvents*>(d)->preeditHintCount;
                },
#endif
        };

        TestClient c;
        QVERIFY(c.connect(comp.display().socketName()));
        pump(comp, {&c});

        auto* wlComp = static_cast<wl_compositor*>(
            wl_registry_bind(c.registry, c.globals.compositorName, &wl_compositor_interface, 6));
        auto* shm = static_cast<wl_shm*>(wl_registry_bind(c.registry, c.globals.shmName, &wl_shm_interface, 1));
        auto* seat = static_cast<wl_seat*>(wl_registry_bind(c.registry, c.globals.seatName, &wl_seat_interface, 9));
        auto* wm =
            static_cast<xdg_wm_base*>(wl_registry_bind(c.registry, c.globals.xdgWmBaseName, &xdg_wm_base_interface, 6));
        auto* tiMgr2 = static_cast<zwp_text_input_manager_v3*>(wl_registry_bind(
            c.registry, c.globals.textInputName, &zwp_text_input_manager_v3_interface, c.globals.textInput));

        wl_surface* surf = wl_compositor_create_surface(wlComp);
        xdg_surface* xs = xdg_wm_base_get_xdg_surface(wm, surf);
        static const xdg_surface_listener kXdgListener = {
            .configure =
                [](void*, xdg_surface* s, std::uint32_t serial) {
                    xdg_surface_ack_configure(s, serial);
                },
        };
        xdg_surface_add_listener(xs, &kXdgListener, nullptr);
        xdg_toplevel* tl = xdg_surface_get_toplevel(xs);
        wl_surface_commit(surf);
        pump(comp, {&c});

        ShmBufferHolder buf;
        QVERIFY(buf.create(shm, 80, 80));
        wl_surface_attach(surf, buf.buffer, 0, 0);
        wl_surface_commit(surf);
        pump(comp, {&c});

        const auto viewIds = comp.views().ids();
        QVERIFY(!viewIds.empty());
        const ViewHot* vh = comp.views().hot(viewIds.front());
        QVERIFY(vh != nullptr);
        comp.seat().setKeyboardFocus(vh->surface);

        zwp_text_input_v3* ti2 = zwp_text_input_manager_v3_get_text_input(tiMgr2, seat);
        TiEvents ev;
        zwp_text_input_v3_add_listener(ti2, &kTiListener, &ev);
        pump(comp, {&c});

#ifdef ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION
        zwp_text_input_v3_enable(ti2);
        const std::uint32_t v2Hints = ZWP_TEXT_INPUT_V3_CONTENT_HINT_ON_SCREEN_INPUT_PROVIDED
            | ZWP_TEXT_INPUT_V3_CONTENT_HINT_NO_EMOJI | ZWP_TEXT_INPUT_V3_CONTENT_HINT_PREEDIT_SHOWN;
        zwp_text_input_v3_set_content_type(ti2, v2Hints, ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
        wl_array actions;
        wl_array_init(&actions);
        auto* slot = static_cast<std::uint32_t*>(wl_array_add(&actions, sizeof(std::uint32_t)));
        *slot = ZWP_TEXT_INPUT_V3_ACTION_SUBMIT;
        zwp_text_input_v3_set_available_actions(ti2, &actions);
        wl_array_release(&actions);
        zwp_text_input_v3_show_input_panel(ti2);
        zwp_text_input_v3_commit(ti2);
        pump(comp, {&c});

        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QCOMPARE(comp.textInputMethod().activeContentHint(), v2Hints);
        QCOMPARE(comp.textInputMethod().activeAvailableActions().size(), std::size_t{1});
        QCOMPARE(comp.textInputMethod().activeAvailableActions()[0],
                 static_cast<std::uint32_t>(ZWP_TEXT_INPUT_V3_ACTION_SUBMIT));
        QVERIFY(comp.textInputMethod().isInputPanelRequested());

        zwp_text_input_v3_hide_input_panel(ti2);
        pump(comp, {&c});
        QVERIFY(!comp.textInputMethod().isInputPanelRequested());

        // v2 two-stage set_cursor_rectangle: staged on ti.commit, applied on wl_surface.commit.
        zwp_text_input_v3_set_cursor_rectangle(ti2, 10, 20, 30, 40);
        zwp_text_input_v3_commit(ti2);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QVERIFY(!comp.textInputMethod().hasActiveCursorRect());

        wl_surface_commit(surf);
        pump(comp, {&c});
        QCOMPARE(wl_display_get_error(c.dpy), 0);
        QVERIFY(comp.textInputMethod().hasActiveCursorRect());
        QCOMPARE(comp.textInputMethod().activeCursorRect(), (RectI{10, 20, 30, 40}));

        // Committed disable invalidates both committed and applied cursor rectangles.
        zwp_text_input_v3_set_cursor_rectangle(ti2, 50, 60, 12, 14);
        zwp_text_input_v3_disable(ti2);
        zwp_text_input_v3_commit(ti2);
        pump(comp, {&c});
        QVERIFY(!comp.textInputMethod().hasActiveCursorRect());
        wl_surface_commit(surf);
        pump(comp, {&c});
        QVERIFY(!comp.textInputMethod().hasActiveCursorRect());

        // Re-enable and stage a cursor rectangle, then verify focus change invalidates it.
        zwp_text_input_v3_enable(ti2);
        zwp_text_input_v3_set_cursor_rectangle(ti2, 5, 6, 7, 8);
        zwp_text_input_v3_commit(ti2);
        pump(comp, {&c});
        QVERIFY(!comp.textInputMethod().hasActiveCursorRect());

        comp.seat().setKeyboardFocus({});
        comp.seat().setKeyboardFocus(vh->surface);
        pump(comp, {&c});
        wl_surface_commit(surf);
        pump(comp, {&c});
        QVERIFY(!comp.textInputMethod().hasActiveCursorRect());

        // Re-enable cleanly so compositor-to-client v2 events below reach the active text input.
        zwp_text_input_v3_enable(ti2);
        zwp_text_input_v3_commit(ti2);
        pump(comp, {&c});

        // Compositor-to-client v2 events: language, preedit_hint, action.
        comp.textInputMethod().setInputLanguage("en-US");
        comp.textInputMethod().sendPreeditHintToActiveTextInput(0, 4, ZWP_TEXT_INPUT_V3_PREEDIT_HINT_WHOLE);
        comp.textInputMethod().sendActionToActiveTextInput(ZWP_TEXT_INPUT_V3_ACTION_SUBMIT);
        pump(comp, {&c});
        QCOMPARE(ev.language, std::string("en-US"));
        QCOMPARE(ev.preeditHintCount, 1);
        QCOMPARE(ev.actionCount, 1);
        QCOMPARE(ev.lastAction, static_cast<std::uint32_t>(ZWP_TEXT_INPUT_V3_ACTION_SUBMIT));

        // Invalid available_actions (ACTION_NONE) must raise INVALID_ACTION protocol error.
        TestClient bad;
        QVERIFY(bad.connect(comp.display().socketName()));
        pump(comp, {&bad});
        auto* badSeat =
            static_cast<wl_seat*>(wl_registry_bind(bad.registry, bad.globals.seatName, &wl_seat_interface, 9));
        auto* badMgr = static_cast<zwp_text_input_manager_v3*>(wl_registry_bind(
            bad.registry, bad.globals.textInputName, &zwp_text_input_manager_v3_interface, bad.globals.textInput));
        zwp_text_input_v3* badTi = zwp_text_input_manager_v3_get_text_input(badMgr, badSeat);
        wl_array badActions;
        wl_array_init(&badActions);
        auto* badSlot = static_cast<std::uint32_t*>(wl_array_add(&badActions, sizeof(std::uint32_t)));
        *badSlot = ZWP_TEXT_INPUT_V3_ACTION_NONE;
        zwp_text_input_v3_set_available_actions(badTi, &badActions);
        wl_array_release(&badActions);
        pump(comp, {&bad});
        QCOMPARE(wl_display_get_error(bad.dpy), EPROTO);
        const wl_interface* errIface = nullptr;
        std::uint32_t errId = 0;
        const std::uint32_t errCode = wl_display_get_protocol_error(bad.dpy, &errIface, &errId);
        QVERIFY(errIface != nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(ZWP_TEXT_INPUT_V3_ERROR_INVALID_ACTION));
        zwp_text_input_v3_destroy(badTi);
        zwp_text_input_manager_v3_destroy(badMgr);
        wl_seat_release(badSeat);
#endif

        zwp_text_input_v3_destroy(ti2);
        xdg_toplevel_destroy(tl);
        xdg_surface_destroy(xs);
        wl_surface_destroy(surf);
        buf.destroy();
        zwp_text_input_manager_v3_destroy(tiMgr2);
        xdg_wm_base_destroy(wm);
        wl_seat_release(seat);
        wl_shm_destroy(shm);
        wl_compositor_destroy(wlComp);
        pump(comp, {&c});
    }
};

QTEST_GUILESS_MAIN(TestWaylandProtocolUpgrades)
#include "test_wayland_protocol_upgrades.moc"
