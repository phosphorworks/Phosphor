// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/AccessibilityState.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <ipc/AccessibilityIpcTarget.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>

#include "input-method-unstable-v2-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

class ScopedRuntimeDir
{
public:
    ScopedRuntimeDir()
        : m_dir(QStringLiteral("/tmp/test_phase13c-XXXXXX"))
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
        if (!m_dir.isValid()) {
            return;
        }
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

private:
    QTemporaryDir m_dir;
    QByteArray m_prev;
    bool m_hadPrev = false;
};

struct ClientShmBuf
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    void* mapped = nullptr;
    std::size_t size = 0;

    ~ClientShmBuf()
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
        if (mapped && mapped != MAP_FAILED) {
            ::munmap(mapped, size);
            mapped = nullptr;
        }
        size = 0;
    }

    bool createSolid(wl_shm* shm, int w, int h, std::uint32_t argb, std::uint32_t shmFmt = WL_SHM_FORMAT_ARGB8888)
    {
        destroy();
        if (!shm || w <= 0 || h <= 0) {
            return false;
        }
        const int stride = w * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        const int fd = ::memfd_create("phosphor-test-13c-shm", MFD_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            ::close(fd);
            return false;
        }
        mapped = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            mapped = nullptr;
            ::close(fd);
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(mapped);
        std::fill(px, px + static_cast<std::size_t>(w) * static_cast<std::size_t>(h), argb);
        pool = wl_shm_create_pool(shm, fd, static_cast<int>(size));
        ::close(fd);
        if (!pool) {
            destroy();
            return false;
        }
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, shmFmt);
        if (!buffer) {
            destroy();
            return false;
        }
        return true;
    }

    bool createQuadrants(wl_shm* shm, int w, int h, std::uint32_t tl, std::uint32_t tr, std::uint32_t bl,
                         std::uint32_t br, std::uint32_t shmFmt = WL_SHM_FORMAT_XRGB8888)
    {
        if (!createSolid(shm, w, h, tl, shmFmt)) {
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(mapped);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const bool right = (x >= w / 2);
                const bool bottom = (y >= h / 2);
                px[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] =
                    (!bottom && !right)  ? tl
                    : (!bottom && right) ? tr
                    : (bottom && !right) ? bl
                                         : br;
            }
        }
        return true;
    }
};

struct TestWlClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_subcompositor* subcompositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    xdg_wm_base* wmBase = nullptr;
    zwp_text_input_manager_v3* textInputMgr = nullptr;
    zwp_input_method_manager_v2* inputMethodMgr = nullptr;
    zwp_virtual_keyboard_manager_v1* vkbMgr = nullptr;
    bool sawTextInputGlobal = false;
    bool sawInputMethodGlobal = false;
    std::uint32_t textInputGlobalVersion = 0;
    std::uint32_t inputMethodGlobalVersion = 0;

    ~TestWlClient()
    {
        destroy();
    }

    void destroy()
    {
        if (vkbMgr) {
            zwp_virtual_keyboard_manager_v1_destroy(vkbMgr);
            vkbMgr = nullptr;
        }
        if (inputMethodMgr) {
            zwp_input_method_manager_v2_destroy(inputMethodMgr);
            inputMethodMgr = nullptr;
        }
        if (textInputMgr) {
            zwp_text_input_manager_v3_destroy(textInputMgr);
            textInputMgr = nullptr;
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
            wmBase = nullptr;
        }
        if (seat) {
            wl_seat_destroy(seat);
            seat = nullptr;
        }
        if (shm) {
            wl_shm_destroy(shm);
            shm = nullptr;
        }
        if (subcompositor) {
            wl_subcompositor_destroy(subcompositor);
            subcompositor = nullptr;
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

    static void onGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version)
    {
        auto* self = static_cast<TestWlClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 4u)));
        } else if (std::strcmp(iface, wl_subcompositor_interface.name) == 0) {
            self->subcompositor =
                static_cast<wl_subcompositor*>(wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            self->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 7u)));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->wmBase = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
        } else if (std::strcmp(iface, zwp_text_input_manager_v3_interface.name) == 0) {
            self->sawTextInputGlobal = true;
            self->textInputGlobalVersion = version;
            self->textInputMgr = static_cast<zwp_text_input_manager_v3*>(
                wl_registry_bind(reg, name, &zwp_text_input_manager_v3_interface, std::min(version, 1u)));
        } else if (std::strcmp(iface, zwp_input_method_manager_v2_interface.name) == 0) {
            self->sawInputMethodGlobal = true;
            self->inputMethodGlobalVersion = version;
            self->inputMethodMgr = static_cast<zwp_input_method_manager_v2*>(
                wl_registry_bind(reg, name, &zwp_input_method_manager_v2_interface, std::min(version, 1u)));
        } else if (std::strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
            self->vkbMgr = static_cast<zwp_virtual_keyboard_manager_v1*>(
                wl_registry_bind(reg, name, &zwp_virtual_keyboard_manager_v1_interface, 1));
        }
    }

    static void onGlobalRemove(void*, wl_registry*, std::uint32_t)
    {
    }

    bool connect(Compositor& comp, bool sandboxed = false)
    {
        int sv[2] = {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
            return false;
        }
        wl_client* srvClient = wl_client_create(comp.display().wlDisplay(), sv[0]);
        if (!srvClient) {
            ::close(sv[0]);
            ::close(sv[1]);
            return false;
        }
        if (sandboxed) {
            comp.setClientSandboxed(srvClient, true);
        }
        display = wl_display_connect_to_fd(sv[1]);
        if (!display) {
            ::close(sv[1]);
            return false;
        }
        registry = wl_display_get_registry(display);
        static constexpr wl_registry_listener kRegListener = {&onGlobal, &onGlobalRemove};
        wl_registry_add_listener(registry, &kRegListener, this);
        return true;
    }
};

void pumpPair(Compositor& comp, std::initializer_list<TestWlClient*> clients, int rounds = 8)
{
    for (int i = 0; i < rounds; ++i) {
        for (TestWlClient* c : clients) {
            if (c && c->display) {
                wl_display_flush(c->display);
            }
        }
        comp.display().dispatchPending(0);
        comp.applyCommits();
        comp.display().flushClients();
        for (TestWlClient* c : clients) {
            if (c && c->display) {
                wl_display_dispatch_pending(c->display);
                if (wl_display_prepare_read(c->display) == 0) {
                    pollfd pfd{};
                    pfd.fd = wl_display_get_fd(c->display);
                    pfd.events = POLLIN;
                    if (::poll(&pfd, 1, 2) > 0) {
                        wl_display_read_events(c->display);
                    } else {
                        wl_display_cancel_read(c->display);
                    }
                    wl_display_dispatch_pending(c->display);
                }
            }
        }
    }
}

struct XdgAckTracker
{
    int configures = 0;
    static void onConfigure(void* data, xdg_surface* xs, std::uint32_t serial)
    {
        auto* self = static_cast<XdgAckTracker*>(data);
        ++self->configures;
        xdg_surface_ack_configure(xs, serial);
    }
};

static const xdg_surface_listener kXdgSurfaceListener = {&XdgAckTracker::onConfigure};
static void noopToplevelConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
{
}
static void noopToplevelClose(void*, xdg_toplevel*)
{
}
static const xdg_toplevel_listener kXdgToplevelListener = {&noopToplevelConfigure, &noopToplevelClose, nullptr,
                                                           nullptr};

} // namespace

class Phase13cInputMethodZoomTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testAccessibilityStateMath();
    void testTextInputAndInputMethodRelay();
    void testInputMethodKeyboardGrabAndVirtualKeyboardNoLoop();
    void testInputPopupPlacementRoleErrorAndSessionLock();
    void testConfigAndAccessibilityIpc();
    void testGpuZoomInvertGrayscaleAndHdrReadback();
};

void Phase13cInputMethodZoomTest::testAccessibilityStateMath()
{
    QCOMPARE(clampZoomFactor(std::numeric_limits<float>::quiet_NaN()), kMinZoomFactor);
    QCOMPARE(clampZoomFactor(std::numeric_limits<float>::infinity()), kMinZoomFactor);
    QCOMPARE(clampZoomFactor(0.25f), kMinZoomFactor);
    QCOMPARE(clampZoomFactor(32.0f), kMaxZoomFactor);
    QCOMPARE(clampZoomStep(std::numeric_limits<float>::quiet_NaN()), kDefaultZoomStep);
    QCOMPARE(clampZoomStep(0.001f), kMinZoomStep);
    QCOMPARE(clampZoomStep(10.0f), kMaxZoomStep);

    QCOMPARE(parseZoomTrackingMode("centered"), std::optional<ZoomTrackingMode>(ZoomTrackingMode::Centered));
    QCOMPARE(parseZoomTrackingMode("Proportional"), std::optional<ZoomTrackingMode>(ZoomTrackingMode::Proportional));
    QCOMPARE(parseZoomTrackingMode("PUSH"), std::optional<ZoomTrackingMode>(ZoomTrackingMode::Push));
    QVERIFY(!parseZoomTrackingMode("invalid").has_value());
    QCOMPARE(zoomTrackingModeName(ZoomTrackingMode::Push), std::string_view("push"));

    // 1x zoom returns identity UV.
    const ZoomSrcUv uv1 = computeZoomSrcUv(1.0f, 0.2f, 0.8f);
    QCOMPARE(uv1, (ZoomSrcUv{0.0f, 0.0f, 1.0f, 1.0f}));

    // 2x centered zoom covers [0.25, 0.75] on both axes.
    const ZoomSrcUv uv2 = computeZoomSrcUv(2.0f, 0.5f, 0.5f);
    QVERIFY(std::fabs(uv2.u0 - 0.25f) < 1e-5f);
    QVERIFY(std::fabs(uv2.v0 - 0.25f) < 1e-5f);
    QVERIFY(std::fabs(uv2.u1 - 0.75f) < 1e-5f);
    QVERIFY(std::fabs(uv2.v1 - 0.75f) < 1e-5f);

    // 2x zoom clamped to top-left corner stays inside [0, 1].
    const ZoomSrcUv uvCorner = computeZoomSrcUv(2.0f, 0.0f, 0.0f);
    QVERIFY(std::fabs(uvCorner.u0 - 0.0f) < 1e-5f);
    QVERIFY(std::fabs(uvCorner.v0 - 0.0f) < 1e-5f);
    QVERIFY(std::fabs(uvCorner.u1 - 0.5f) < 1e-5f);
    QVERIFY(std::fabs(uvCorner.v1 - 0.5f) < 1e-5f);

    // Pointer tracking: Centered vs Proportional vs Push.
    AccessibilityState st;
    st.zoomFactor = 2.0f;
    st.trackingMode = ZoomTrackingMode::Centered;
    updateZoomCenterForPointer(st, 0.6f, 0.4f);
    QVERIFY(std::fabs(st.centerX - 0.6f) < 1e-5f);
    QVERIFY(std::fabs(st.centerY - 0.4f) < 1e-5f);

    st.trackingMode = ZoomTrackingMode::Proportional;
    updateZoomCenterForPointer(st, 0.0f, 1.0f);
    QVERIFY(std::fabs(st.centerX - 0.25f) < 1e-5f);
    QVERIFY(std::fabs(st.centerY - 0.75f) < 1e-5f);

    st.trackingMode = ZoomTrackingMode::Push;
    st.centerX = 0.5f;
    st.centerY = 0.5f;
    // Small move inside safe zone should not move the viewport.
    updateZoomCenterForPointer(st, 0.55f, 0.55f);
    QVERIFY(std::fabs(st.centerX - 0.5f) < 1e-5f);
    QVERIFY(std::fabs(st.centerY - 0.5f) < 1e-5f);
    // Large move outside safe zone pushes the viewport right/down.
    updateZoomCenterForPointer(st, 0.9f, 0.9f);
    QVERIFY(st.centerX > 0.6f);
    QVERIFY(st.centerY > 0.6f);
}

void Phase13cInputMethodZoomTest::testTextInputAndInputMethodRelay()
{
    ScopedRuntimeDir runtimeDir;
    QVERIFY(runtimeDir.isValid());

    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 800;
    spec.height = 600;
    Compositor comp;
    comp.setTestMode(true);
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    QVERIFY(outId.isValid());

    TestWlClient appClient;
    TestWlClient imClient;
    TestWlClient secondImClient;
    TestWlClient sandboxedClient;
    QVERIFY(appClient.connect(comp, /*sandboxed=*/false));
    QVERIFY(imClient.connect(comp, /*sandboxed=*/false));
    QVERIFY(secondImClient.connect(comp, /*sandboxed=*/false));
    QVERIFY(sandboxedClient.connect(comp, /*sandboxed=*/true));
    pumpPair(comp, {&appClient, &imClient, &secondImClient, &sandboxedClient});

    QVERIFY(appClient.sawTextInputGlobal);
#if defined(ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION)                                                     \
    && defined(ZWP_TEXT_INPUT_V3_SHOW_INPUT_PANEL_SINCE_VERSION)                                                       \
    && defined(ZWP_TEXT_INPUT_V3_HIDE_INPUT_PANEL_SINCE_VERSION)
    QCOMPARE(appClient.textInputGlobalVersion, 2u);
#else
    QCOMPARE(appClient.textInputGlobalVersion, 1u);
#endif
    QVERIFY(imClient.sawInputMethodGlobal);
    QCOMPARE(imClient.inputMethodGlobalVersion, 1u);
    // Sandboxed client sees zwp_text_input_manager_v3, NOT privileged zwp_input_method_manager_v2.
    QVERIFY(sandboxedClient.sawTextInputGlobal);
    QVERIFY(!sandboxedClient.sawInputMethodGlobal);

    // Map an xdg_toplevel for appClient and focus it.
    wl_surface* appSurf = wl_compositor_create_surface(appClient.compositor);
    xdg_surface* appXdg = xdg_wm_base_get_xdg_surface(appClient.wmBase, appSurf);
    XdgAckTracker ack;
    xdg_surface_add_listener(appXdg, &kXdgSurfaceListener, &ack);
    xdg_toplevel* appTop = xdg_surface_get_toplevel(appXdg);
    xdg_toplevel_add_listener(appTop, &kXdgToplevelListener, nullptr);
    wl_surface_commit(appSurf);
    pumpPair(comp, {&appClient, &imClient, &secondImClient});

    ClientShmBuf appBuf;
    QVERIFY(appBuf.createSolid(appClient.shm, 400, 300, 0xFF203040u));
    wl_surface_attach(appSurf, appBuf.buffer, 0, 0);
    wl_surface_damage(appSurf, 0, 0, 400, 300);
    wl_surface_commit(appSurf);
    pumpPair(comp, {&appClient, &imClient, &secondImClient});

    struct TiEvents
    {
        int enters = 0;
        int leaves = 0;
        int dones = 0;
        std::uint32_t lastDoneSerial = 0;
        std::string preedit;
        std::int32_t preeditBegin = 0;
        std::int32_t preeditEnd = 0;
        std::string commit;
        std::uint32_t deleteBefore = 0;
        std::uint32_t deleteAfter = 0;
    } tiEv;

    static constexpr zwp_text_input_v3_listener kTiListener = {
        .enter =
            [](void* d, zwp_text_input_v3*, wl_surface*) {
                ++static_cast<TiEvents*>(d)->enters;
            },
        .leave =
            [](void* d, zwp_text_input_v3*, wl_surface*) {
                ++static_cast<TiEvents*>(d)->leaves;
            },
        .preedit_string =
            [](void* d, zwp_text_input_v3*, const char* text, std::int32_t b, std::int32_t e) {
                auto* ev = static_cast<TiEvents*>(d);
                ev->preedit = text ? text : "";
                ev->preeditBegin = b;
                ev->preeditEnd = e;
            },
        .commit_string =
            [](void* d, zwp_text_input_v3*, const char* text) {
                static_cast<TiEvents*>(d)->commit = text ? text : "";
            },
        .delete_surrounding_text =
            [](void* d, zwp_text_input_v3*, std::uint32_t before, std::uint32_t after) {
                auto* ev = static_cast<TiEvents*>(d);
                ev->deleteBefore = before;
                ev->deleteAfter = after;
            },
        .done =
            [](void* d, zwp_text_input_v3*, std::uint32_t serial) {
                auto* ev = static_cast<TiEvents*>(d);
                ++ev->dones;
                ev->lastDoneSerial = serial;
            },
#ifdef ZWP_TEXT_INPUT_V3_ACTION_SINCE_VERSION
        .action = nullptr,
        .language = nullptr,
        .preedit_hint = nullptr,
#endif
    };

    zwp_text_input_v3* ti = zwp_text_input_manager_v3_get_text_input(appClient.textInputMgr, appClient.seat);
    zwp_text_input_v3_add_listener(ti, &kTiListener, &tiEv);

    struct ImEvents
    {
        int activates = 0;
        int deactivates = 0;
        int dones = 0;
        int unavailables = 0;
        std::string surrounding;
        std::uint32_t cursor = 0;
        std::uint32_t anchor = 0;
        std::uint32_t changeCause = 0;
        std::uint32_t contentHint = 0;
        std::uint32_t contentPurpose = 0;
    } imEv, secondImEv;

    static constexpr zwp_input_method_v2_listener kImListener = {
        .activate =
            [](void* d, zwp_input_method_v2*) {
                ++static_cast<ImEvents*>(d)->activates;
            },
        .deactivate =
            [](void* d, zwp_input_method_v2*) {
                ++static_cast<ImEvents*>(d)->deactivates;
            },
        .surrounding_text =
            [](void* d, zwp_input_method_v2*, const char* text, std::uint32_t cursor, std::uint32_t anchor) {
                auto* ev = static_cast<ImEvents*>(d);
                ev->surrounding = text ? text : "";
                ev->cursor = cursor;
                ev->anchor = anchor;
            },
        .text_change_cause =
            [](void* d, zwp_input_method_v2*, std::uint32_t cause) {
                static_cast<ImEvents*>(d)->changeCause = cause;
            },
        .content_type =
            [](void* d, zwp_input_method_v2*, std::uint32_t hint, std::uint32_t purpose) {
                auto* ev = static_cast<ImEvents*>(d);
                ev->contentHint = hint;
                ev->contentPurpose = purpose;
            },
        .done =
            [](void* d, zwp_input_method_v2*) {
                ++static_cast<ImEvents*>(d)->dones;
            },
        .unavailable =
            [](void* d, zwp_input_method_v2*) {
                ++static_cast<ImEvents*>(d)->unavailables;
            },
    };

    zwp_input_method_v2* im = zwp_input_method_manager_v2_get_input_method(imClient.inputMethodMgr, imClient.seat);
    zwp_input_method_v2_add_listener(im, &kImListener, &imEv);
    pumpPair(comp, {&appClient, &imClient, &secondImClient});

    // Second IM on the same seat must receive unavailable immediately.
    zwp_input_method_v2* im2 =
        zwp_input_method_manager_v2_get_input_method(secondImClient.inputMethodMgr, secondImClient.seat);
    zwp_input_method_v2_add_listener(im2, &kImListener, &secondImEv);
    pumpPair(comp, {&appClient, &imClient, &secondImClient});

    QCOMPARE(secondImEv.unavailables, 1);
    QCOMPARE(secondImEv.activates, 0);
    QCOMPARE(tiEv.enters, 1);

    // Enable text input with full double-buffered state.
    zwp_text_input_v3_enable(ti);
    zwp_text_input_v3_set_surrounding_text(ti, "hello world", 5, 5);
    zwp_text_input_v3_set_text_change_cause(ti, ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
    zwp_text_input_v3_set_content_type(ti, ZWP_TEXT_INPUT_V3_CONTENT_HINT_SPELLCHECK,
                                       ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
    zwp_text_input_v3_set_cursor_rectangle(ti, 40, 20, 2, 18);
    zwp_text_input_v3_commit(ti);
    pumpPair(comp, {&appClient, &imClient, &secondImClient});

    QCOMPARE(imEv.activates, 1);
    QCOMPARE(imEv.dones, 1);
    QCOMPARE(imEv.surrounding, std::string("hello world"));
    QCOMPARE(imEv.cursor, 5u);
    QCOMPARE(imEv.anchor, 5u);
    QCOMPARE(imEv.changeCause, static_cast<std::uint32_t>(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER));
    QCOMPARE(imEv.contentHint, static_cast<std::uint32_t>(ZWP_TEXT_INPUT_V3_CONTENT_HINT_SPELLCHECK));
    QVERIFY(comp.textInputMethod().isInputMethodActive());

    // Stale serial (0 != 1) must be ignored.
    zwp_input_method_v2_commit_string(im, "stale");
    zwp_input_method_v2_commit(im, 0);
    pumpPair(comp, {&appClient, &imClient, &secondImClient});
    QCOMPARE(tiEv.dones, 0);

    // Matching serial (1) forwards preedit + commit + delete_surrounding + done(1).
    zwp_input_method_v2_set_preedit_string(im, "nihon", 0, 5);
    zwp_input_method_v2_commit_string(im, "jp");
    zwp_input_method_v2_delete_surrounding_text(im, 1, 0);
    zwp_input_method_v2_commit(im, 1);
    pumpPair(comp, {&appClient, &imClient, &secondImClient});

    QCOMPARE(tiEv.dones, 1);
    QCOMPARE(tiEv.lastDoneSerial, 1u);
    QCOMPARE(tiEv.preedit, std::string("nihon"));
    QCOMPARE(tiEv.preeditBegin, 0);
    QCOMPARE(tiEv.preeditEnd, 5);
    QCOMPARE(tiEv.commit, std::string("jp"));
    QCOMPARE(tiEv.deleteBefore, 1u);
    QCOMPARE(tiEv.deleteAfter, 0u);

    // Disable text input -> IM receives deactivate + done.
    zwp_text_input_v3_disable(ti);
    zwp_text_input_v3_commit(ti);
    pumpPair(comp, {&appClient, &imClient, &secondImClient});
    QCOMPARE(imEv.deactivates, 1);
    QCOMPARE(imEv.dones, 2);
    QVERIFY(!comp.textInputMethod().isInputMethodActive());

    // Leaving focus emits leave.
    comp.seat().setKeyboardFocus(SurfaceId{});
    pumpPair(comp, {&appClient, &imClient, &secondImClient});
    QCOMPARE(tiEv.leaves, 1);

    zwp_input_method_v2_destroy(im2);
    zwp_input_method_v2_destroy(im);
    zwp_text_input_v3_destroy(ti);
    xdg_toplevel_destroy(appTop);
    xdg_surface_destroy(appXdg);
    wl_surface_destroy(appSurf);
    appBuf.destroy();
    pumpPair(comp, {&appClient, &imClient, &secondImClient});

    sandboxedClient.destroy();
    secondImClient.destroy();
    imClient.destroy();
    appClient.destroy();
    comp.shutdown();
}

void Phase13cInputMethodZoomTest::testInputMethodKeyboardGrabAndVirtualKeyboardNoLoop()
{
    ScopedRuntimeDir runtimeDir;
    QVERIFY(runtimeDir.isValid());

    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 800;
    spec.height = 600;
    Compositor comp;
    comp.setTestMode(true);
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    QVERIFY(!comp.outputs().ids().empty());

    TestWlClient appClient;
    TestWlClient imClient;
    QVERIFY(appClient.connect(comp));
    QVERIFY(imClient.connect(comp));
    pumpPair(comp, {&appClient, &imClient});

    // Map app window and get its wl_keyboard.
    wl_surface* appSurf = wl_compositor_create_surface(appClient.compositor);
    xdg_surface* appXdg = xdg_wm_base_get_xdg_surface(appClient.wmBase, appSurf);
    XdgAckTracker ack;
    xdg_surface_add_listener(appXdg, &kXdgSurfaceListener, &ack);
    xdg_toplevel* appTop = xdg_surface_get_toplevel(appXdg);
    xdg_toplevel_add_listener(appTop, &kXdgToplevelListener, nullptr);
    wl_surface_commit(appSurf);
    pumpPair(comp, {&appClient, &imClient});

    ClientShmBuf appBuf;
    QVERIFY(appBuf.createSolid(appClient.shm, 300, 200, 0xFF112233u));
    wl_surface_attach(appSurf, appBuf.buffer, 0, 0);
    wl_surface_commit(appSurf);

    struct SeatKbEvents
    {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> keys;
        int modifierEvents = 0;
        std::uint32_t lastDepressed = 0;
    } seatKbEv;

    static constexpr wl_keyboard_listener kWlKbListener = {
        .keymap =
            [](void*, wl_keyboard*, std::uint32_t, int fd, std::uint32_t) {
                if (fd >= 0) {
                    ::close(fd);
                }
            },
        .enter = [](void*, wl_keyboard*, std::uint32_t, wl_surface*, wl_array*) { },
        .leave = [](void*, wl_keyboard*, std::uint32_t, wl_surface*) { },
        .key =
            [](void* d, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t key, std::uint32_t state) {
                static_cast<SeatKbEvents*>(d)->keys.emplace_back(key, state);
            },
        .modifiers =
            [](void* d, wl_keyboard*, std::uint32_t, std::uint32_t depressed, std::uint32_t, std::uint32_t,
               std::uint32_t) {
                auto* ev = static_cast<SeatKbEvents*>(d);
                ++ev->modifierEvents;
                ev->lastDepressed = depressed;
            },
        .repeat_info = [](void*, wl_keyboard*, std::int32_t, std::int32_t) { },
    };
    QVERIFY(appClient.seat != nullptr);
    QVERIFY(imClient.inputMethodMgr != nullptr);
    QVERIFY(imClient.seat != nullptr);
    wl_keyboard* appKb = wl_seat_get_keyboard(appClient.seat);
    wl_keyboard_add_listener(appKb, &kWlKbListener, &seatKbEv);
    pumpPair(comp, {&appClient, &imClient});

    // Press key 36 BEFORE grab_keyboard so we can verify its release still goes to app wl_keyboard.
    comp.injectKey(50, 36, true);
    pumpPair(comp, {&appClient, &imClient});
    QCOMPARE(seatKbEv.keys.size(), std::size_t{1});
    QCOMPARE(seatKbEv.keys[0].first, 36u);

    // IM creates zwp_input_method_v2 and grabs keyboard.
    zwp_input_method_v2* im = zwp_input_method_manager_v2_get_input_method(imClient.inputMethodMgr, imClient.seat);
    struct GrabEvents
    {
        int keymaps = 0;
        int repeatInfos = 0;
        std::int32_t lastRate = 0;
        std::int32_t lastDelay = 0;
        int modifiers = 0;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> keys;
    } grabEv;

    static constexpr zwp_input_method_keyboard_grab_v2_listener kGrabListener = {
        .keymap =
            [](void* d, zwp_input_method_keyboard_grab_v2*, std::uint32_t, int fd, std::uint32_t) {
                if (fd >= 0) {
                    ::close(fd);
                }
                ++static_cast<GrabEvents*>(d)->keymaps;
            },
        .key =
            [](void* d, zwp_input_method_keyboard_grab_v2*, std::uint32_t, std::uint32_t, std::uint32_t key,
               std::uint32_t state) {
                static_cast<GrabEvents*>(d)->keys.emplace_back(key, state);
            },
        .modifiers =
            [](void* d, zwp_input_method_keyboard_grab_v2*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
               std::uint32_t) {
                ++static_cast<GrabEvents*>(d)->modifiers;
            },
        .repeat_info =
            [](void* d, zwp_input_method_keyboard_grab_v2*, std::int32_t rate, std::int32_t delay) {
                auto* ev = static_cast<GrabEvents*>(d);
                ++ev->repeatInfos;
                ev->lastRate = rate;
                ev->lastDelay = delay;
            },
    };
    zwp_input_method_keyboard_grab_v2* grab = zwp_input_method_v2_grab_keyboard(im);
    zwp_input_method_keyboard_grab_v2_add_listener(grab, &kGrabListener, &grabEv);
    pumpPair(comp, {&appClient, &imClient});

    QCOMPARE(grabEv.keymaps, 1);
    QCOMPARE(grabEv.repeatInfos, 1);
    QVERIFY(grabEv.modifiers >= 1);
    QVERIFY(comp.textInputMethod().hasKeyboardGrab());

    // Releasing pre-grab key 36 must deliver release to app wl_keyboard (never swallowed by IM grab).
    comp.injectKey(60, 36, false);
    pumpPair(comp, {&appClient, &imClient});
    QCOMPARE(seatKbEv.keys.size(), std::size_t{2});
    QCOMPARE(seatKbEv.keys[1].first, 36u);
    QCOMPARE(seatKbEv.keys[1].second, static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_RELEASED));
    QCOMPARE(grabEv.keys.size(), std::size_t{0});

    // Physical key press/release goes ONLY to IM grab, never to app wl_keyboard.
    comp.injectKey(100, 30, true);
    comp.injectKey(110, 30, false);
    pumpPair(comp, {&appClient, &imClient});
    QCOMPARE(grabEv.keys.size(), std::size_t{2});
    QCOMPARE(grabEv.keys[0].first, 30u);
    QCOMPARE(grabEv.keys[0].second, static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_PRESSED));
    QCOMPARE(grabEv.keys[1].first, 30u);
    QCOMPARE(grabEv.keys[1].second, static_cast<std::uint32_t>(WL_KEYBOARD_KEY_STATE_RELEASED));
    QCOMPARE(seatKbEv.keys.size(), std::size_t{2});

    // Regression: IM forwarding the SAME keycode (35) via virtual keyboard while physical 35 is held,
    // plus forwarding Shift modifiers while physical Shift (42) is held, must reach app wl_keyboard
    // without being dropped or looping back into the IM grab.
    QVERIFY(imClient.vkbMgr != nullptr);
    zwp_virtual_keyboard_v1* vkb =
        zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(imClient.vkbMgr, imClient.seat);
    const XkbKeymapState& km = comp.input().keymap();
    QVERIFY(km.isValid());
    zwp_virtual_keyboard_v1_keymap(vkb, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, km.keymapFd(), km.keymapSize());

    comp.injectKey(190, 42, true); // Physical Left Shift held
    comp.injectKey(195, 35, true); // Physical key 35 held
    pumpPair(comp, {&appClient, &imClient});
    const int seatModsBefore = seatKbEv.modifierEvents;
    const std::size_t grabKeysBeforeVkb = grabEv.keys.size();
    zwp_virtual_keyboard_v1_modifiers(vkb, comp.input().keymap().wireState().depressed, 0, 0, 0);
    zwp_virtual_keyboard_v1_key(vkb, 200, 35, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(vkb, 210, 35, WL_KEYBOARD_KEY_STATE_RELEASED);
    pumpPair(comp, {&appClient, &imClient});

    QCOMPARE(grabEv.keys.size(), grabKeysBeforeVkb);
    QVERIFY(seatKbEv.modifierEvents > seatModsBefore);
    QCOMPARE(seatKbEv.lastDepressed, comp.input().keymap().wireState().depressed);
    QCOMPARE(seatKbEv.keys.size(), std::size_t{4});
    QCOMPARE(seatKbEv.keys[2].first, 35u);
    QCOMPARE(seatKbEv.keys[3].first, 35u);

    // Physical release of 35 and Shift (42) goes to IM grab and never duplicates to app wl_keyboard.
    comp.injectKey(220, 35, false);
    comp.injectKey(225, 42, false);
    pumpPair(comp, {&appClient, &imClient});
    QCOMPARE(grabEv.keys.size(), grabKeysBeforeVkb + 2);
    QCOMPARE(seatKbEv.keys.size(), std::size_t{4});

    // Regression: session lock suspends IM keyboard grab so lockscreen keys reach wl_seat directly.
    comp.setSessionLocked(true);
    const SurfaceId appSurfId = comp.views().hot(comp.views().ids().front())->surface;
    comp.seat().setKeyboardFocus(appSurfId);
    const std::size_t grabKeysAtLock = grabEv.keys.size();
    comp.injectKey(250, 37, true);
    comp.injectKey(260, 37, false);
    pumpPair(comp, {&appClient, &imClient});
    QCOMPARE(grabEv.keys.size(), grabKeysAtLock);
    QCOMPARE(seatKbEv.keys.size(), std::size_t{6});
    QCOMPARE(seatKbEv.keys[4].first, 37u);
    QCOMPARE(seatKbEv.keys[5].first, 37u);
    comp.setSessionLocked(false);
    pumpPair(comp, {&appClient, &imClient});

    // Updating keyboard repeat broadcasts to active IM grab.
    comp.setKeyboardRepeat(33, 420);
    pumpPair(comp, {&appClient, &imClient});
    QCOMPARE(grabEv.lastRate, 33);
    QCOMPARE(grabEv.lastDelay, 420);

    // Releasing grab while key 32 is held must NOT leak an unmatched release to wl_seat.
    comp.injectKey(300, 32, true);
    pumpPair(comp, {&appClient, &imClient});
    zwp_input_method_keyboard_grab_v2_release(grab);
    pumpPair(comp, {&appClient, &imClient});
    QVERIFY(!comp.textInputMethod().hasKeyboardGrab());

    comp.injectKey(310, 32, false);
    pumpPair(comp, {&appClient, &imClient});
    QCOMPARE(seatKbEv.keys.size(), std::size_t{6});

    zwp_virtual_keyboard_v1_destroy(vkb);
    zwp_input_method_v2_destroy(im);
    wl_keyboard_destroy(appKb);
    xdg_toplevel_destroy(appTop);
    xdg_surface_destroy(appXdg);
    wl_surface_destroy(appSurf);
    appBuf.destroy();
    pumpPair(comp, {&appClient, &imClient});

    imClient.destroy();
    appClient.destroy();
    comp.shutdown();
}

void Phase13cInputMethodZoomTest::testInputPopupPlacementRoleErrorAndSessionLock()
{
    ScopedRuntimeDir runtimeDir;
    QVERIFY(runtimeDir.isValid());

    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 800;
    spec.height = 600;
    Compositor comp;
    comp.setTestMode(true);
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    QVERIFY(!comp.outputs().ids().empty());

    TestWlClient appClient;
    TestWlClient imClient;
    QVERIFY(appClient.connect(comp));
    QVERIFY(imClient.connect(comp));
    pumpPair(comp, {&appClient, &imClient});

    // Map app window at (0, 0).
    wl_surface* appSurf = wl_compositor_create_surface(appClient.compositor);
    xdg_surface* appXdg = xdg_wm_base_get_xdg_surface(appClient.wmBase, appSurf);
    XdgAckTracker ack;
    xdg_surface_add_listener(appXdg, &kXdgSurfaceListener, &ack);
    xdg_toplevel* appTop = xdg_surface_get_toplevel(appXdg);
    xdg_toplevel_add_listener(appTop, &kXdgToplevelListener, nullptr);
    wl_surface_commit(appSurf);
    pumpPair(comp, {&appClient, &imClient});

    ClientShmBuf appBuf;
    QVERIFY(appBuf.createSolid(appClient.shm, 800, 600, 0xFF202020u));
    wl_surface_attach(appSurf, appBuf.buffer, 0, 0);
    wl_surface_commit(appSurf);
    pumpPair(comp, {&appClient, &imClient});

    // Pin the app view to (0, 0) for deterministic cursor rect coordinates.
    const std::vector<ViewId> viewIds = comp.views().ids();
    QVERIFY(!viewIds.empty());
    comp.setViewGeometry(viewIds.front(), RectI{0, 0, 800, 600});

    zwp_text_input_v3* ti = zwp_text_input_manager_v3_get_text_input(appClient.textInputMgr, appClient.seat);
    zwp_input_method_v2* im = zwp_input_method_manager_v2_get_input_method(imClient.inputMethodMgr, imClient.seat);

    wl_surface* popupSurf = wl_compositor_create_surface(imClient.compositor);
    ClientShmBuf popupBuf;
    QVERIFY(popupBuf.createSolid(imClient.shm, 120, 80, 0xFF4488CCu));
    wl_surface_attach(popupSurf, popupBuf.buffer, 0, 0);
    wl_surface_commit(popupSurf);

    struct PopupEvents
    {
        int rectCount = 0;
        RectI lastRect;
    } popEv;
    static constexpr zwp_input_popup_surface_v2_listener kPopListener = {
        .text_input_rectangle =
            [](void* d, zwp_input_popup_surface_v2*, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h) {
                auto* ev = static_cast<PopupEvents*>(d);
                ++ev->rectCount;
                ev->lastRect = RectI{x, y, w, h};
            },
    };
    zwp_input_popup_surface_v2* popup = zwp_input_method_v2_get_input_popup_surface(im, popupSurf);
    zwp_input_popup_surface_v2_add_listener(popup, &kPopListener, &popEv);
    pumpPair(comp, {&appClient, &imClient});

    QCOMPARE(comp.textInputMethod().popupCount(), std::size_t{1});

    // Find the popup surface id in compositor.
    SurfaceId popupSurfId;
    for (const SurfaceId sid : comp.surfaces().ids()) {
        if (const SurfaceHot* const sh = comp.surfaces().hot(sid); sh && sh->role == SurfaceRole::InputPopup) {
            popupSurfId = sid;
            break;
        }
    }
    auto isNodeEnabled = [&](NodeId nid) {
        const NodeHot* const nh = comp.scene().hot(nid);
        return nh && hasNodeFlag(nh->flags, NodeFlags::Enabled);
    };
    QVERIFY(popupSurfId.isValid());
    // Hidden while IM is inactive.
    QVERIFY(!isNodeEnabled(comp.surfaces().hot(popupSurfId)->containerNode));

    // Activate text input with cursor rect near top (50, 40, 4, 20) -> popup below at (50, 60).
    zwp_text_input_v3_enable(ti);
    zwp_text_input_v3_set_cursor_rectangle(ti, 50, 40, 4, 20);
    zwp_text_input_v3_commit(ti);
    pumpPair(comp, {&appClient, &imClient});

    const SurfaceHot* popHot = comp.surfaces().hot(popupSurfId);
    QVERIFY(popHot != nullptr);
    QVERIFY(isNodeEnabled(popHot->containerNode));
    const RectI geomBelow = comp.scene().globalGeometry(popHot->containerNode);
    QCOMPARE(geomBelow.x, 50);
    QCOMPARE(geomBelow.y, 60);
    QVERIFY(popEv.rectCount >= 1);
    QCOMPARE(popEv.lastRect, (RectI{0, -20, 4, 20}));

    // Regression: under FollowMouse, hovering over an InputPopup must not clear keyboard focus or hide the popup.
    comp.setFocusPolicy(FocusPolicy::FollowMouse);
    comp.injectPointerMotionAbsolute(150, 70.0, 80.0);
    pumpPair(comp, {&appClient, &imClient});
    QVERIFY(comp.textInputMethod().isInputMethodActive());
    QVERIFY(isNodeEnabled(popHot->containerNode));
    comp.setFocusPolicy(FocusPolicy::Click);

    // Move cursor near bottom (50, 560, 4, 20) -> 80px popup flips ABOVE cursor at y = 480.
    zwp_text_input_v3_set_cursor_rectangle(ti, 50, 560, 4, 20);
    zwp_text_input_v3_commit(ti);
    pumpPair(comp, {&appClient, &imClient});
    const RectI geomAbove = comp.scene().globalGeometry(popHot->containerNode);
    QCOMPARE(geomAbove.x, 50);
    QCOMPARE(geomAbove.y, 480);

    // A subsurface that maps above and left of the surface moves the origin of the tree on its own commit: the
    // surface moves inside the frame, and the popup follows the cursor in the surface.
    QVERIFY(appClient.subcompositor != nullptr);
    wl_surface* const sideSurf = wl_compositor_create_surface(appClient.compositor);
    wl_subsurface* const side = wl_subcompositor_get_subsurface(appClient.subcompositor, sideSurf, appSurf);
    wl_subsurface_set_position(side, -20, -10);
    wl_subsurface_set_desync(side);
    wl_surface_commit(appSurf);
    pumpPair(comp, {&appClient, &imClient});
    QCOMPARE(comp.scene().globalGeometry(popHot->containerNode), geomAbove);
    ClientShmBuf sideBuf;
    QVERIFY(sideBuf.createSolid(appClient.shm, 40, 30, 0xFF884422u));
    wl_surface_attach(sideSurf, sideBuf.buffer, 0, 0);
    wl_surface_commit(sideSurf);
    pumpPair(comp, {&appClient, &imClient});
    const RectI appSurfRect =
        comp.scene().globalGeometry(comp.surfaces().hot(comp.views().hot(viewIds.front())->surface)->contentNode);
    QCOMPARE(appSurfRect.x, comp.views().hot(viewIds.front())->geometry.x + 20);
    QCOMPARE(appSurfRect.y, comp.views().hot(viewIds.front())->geometry.y + 10);
    const RectI geomInset = comp.scene().globalGeometry(popHot->containerNode);
    QCOMPARE(geomInset.x, appSurfRect.x + 50);
    QCOMPARE(geomInset.y, appSurfRect.y + 480);
    wl_subsurface_destroy(side);
    wl_surface_destroy(sideSurf);
    sideBuf.destroy();
    pumpPair(comp, {&appClient, &imClient});

    // Session lock deactivates text input and hides input popup; after unlock,
    // popup stays hidden until the client re-enables text input after enter.
    comp.setSessionLocked(true);
    pumpPair(comp, {&appClient, &imClient});
    QVERIFY(!isNodeEnabled(popHot->containerNode));
    comp.setSessionLocked(false);
    pumpPair(comp, {&appClient, &imClient});
    QVERIFY(!isNodeEnabled(popHot->containerNode));
    zwp_text_input_v3_enable(ti);
    zwp_text_input_v3_set_cursor_rectangle(ti, 50, 40, 4, 20);
    zwp_text_input_v3_commit(ti);
    pumpPair(comp, {&appClient, &imClient});
    QVERIFY(isNodeEnabled(popHot->containerNode));

    // Attempting to assign a second input_popup role to the same surface triggers ERROR_ROLE.
    zwp_input_popup_surface_v2* dupPopup = zwp_input_method_v2_get_input_popup_surface(im, popupSurf);
    pumpPair(comp, {&appClient, &imClient});
    const int err = wl_display_get_error(imClient.display);
    QCOMPARE(err, EPROTO);
    std::uint32_t objId = 0;
    const wl_interface* protoIface = nullptr;
    const std::uint32_t protoCode = wl_display_get_protocol_error(imClient.display, &protoIface, &objId);
    QCOMPARE(protoCode, static_cast<std::uint32_t>(ZWP_INPUT_METHOD_V2_ERROR_ROLE));

    zwp_input_popup_surface_v2_destroy(dupPopup);
    zwp_input_popup_surface_v2_destroy(popup);
    wl_surface_destroy(popupSurf);
    popupBuf.destroy();
    zwp_input_method_v2_destroy(im);
    zwp_text_input_v3_destroy(ti);
    xdg_toplevel_destroy(appTop);
    xdg_surface_destroy(appXdg);
    wl_surface_destroy(appSurf);
    appBuf.destroy();
    pumpPair(comp, {&appClient});

    imClient.destroy();
    appClient.destroy();
    comp.shutdown();
}

void Phase13cInputMethodZoomTest::testConfigAndAccessibilityIpc()
{
    ScopedRuntimeDir runtimeDir;
    QVERIFY(runtimeDir.isValid());

    QTemporaryDir cfgDir;
    QVERIFY(cfgDir.isValid());
    const QString cfgPath = cfgDir.path() + QStringLiteral("/config.json");
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"({
            "accessibility": {
                "zoom": 2.5,
                "zoomStep": 0.5,
                "zoomTracking": "push",
                "followPointer": false,
                "invertColors": true,
                "grayscale": true
            }
        })");
    }

    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 800;
    spec.height = 600;
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    QVERIFY(!comp.outputs().ids().empty());

    PhosphorConfigManager cfgMgr(cfgPath);
    QVERIFY(cfgMgr.reload());
    cfgMgr.applyTo(comp);

    QVERIFY(std::fabs(comp.accessibilityState().zoomFactor - 2.5f) < 1e-5f);
    QVERIFY(std::fabs(comp.accessibilityState().zoomStep - 0.5f) < 1e-5f);
    QCOMPARE(comp.accessibilityState().trackingMode, ZoomTrackingMode::Push);
    QCOMPARE(comp.accessibilityState().followPointer, false);
    QCOMPARE(comp.accessibilityState().invertColors, true);
    QCOMPARE(comp.accessibilityState().grayscale, true);

    const QVariantMap cfgMap = cfgMgr.toVariantMap();
    const QVariantMap a11yMap = cfgMap.value(QStringLiteral("accessibility")).toMap();
    QVERIFY(std::fabs(a11yMap.value(QStringLiteral("zoom")).toDouble() - 2.5) < 1e-5);
    QCOMPARE(a11yMap.value(QStringLiteral("zoomTracking")).toString(), QStringLiteral("push"));

    // Regression: huge finite JSON numbers never reach the float cast (no float-cast-overflow UB). They are wrong
    // values, so the ones from before stay.
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"({
            "accessibility": {
                "zoom": 1e300,
                "zoomStep": 1e300,
                "followPointer": false
            }
        })");
    }
    QVERIFY(cfgMgr.reload());
    QCOMPARE(cfgMgr.data().accessibility.zoomFactor, 2.5f);
    QCOMPARE(cfgMgr.data().accessibility.zoomStep, 0.5f);

    // Regression: config applyTo() preserves runtime zoom pan centerX/centerY.
    comp.setZoomFollowPointer(false);
    comp.setZoomCenter(0.2f, 0.8f);
    cfgMgr.applyTo(comp);
    QVERIFY(std::fabs(comp.accessibilityState().centerX - 0.2f) < 1e-5f);
    QVERIFY(std::fabs(comp.accessibilityState().centerY - 0.8f) < 1e-5f);

    // A wrong value keeps the one from before. A key that is gone has its default.
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"({
            "accessibility": {
                "zoom": "huge",
                "zoomTracking": "unknown",
                "grayscale": 123
            }
        })");
    }
    QVERIFY(cfgMgr.reload());
    QCOMPARE(cfgMgr.data().accessibility.zoomFactor, 2.5f);
    QCOMPARE(cfgMgr.data().accessibility.zoomStep, AccessibilityState{}.zoomStep);
    QCOMPARE(cfgMgr.data().accessibility.trackingMode, ZoomTrackingMode::Centered);
    QCOMPARE(cfgMgr.data().accessibility.grayscale, false);

    // IPC target tests.
    PhosphorIpc::IpcRouter router;
    AccessibilityIpcTarget target(&comp, &router);
    QSignalSpy changedSpy(&target, &AccessibilityIpcTarget::changed);

    QVERIFY(target.resetZoom());
    QVERIFY(target.setInvertColors(false));
    QVERIFY(target.setGrayscale(false));
    // Regression: exact documented lower bound 0.05 must be accepted (no float32 rounding rejection).
    QVERIFY(target.setZoomStep(0.05));
    QVERIFY(target.setZoomStep(0.5));
    QVERIFY(target.zoomIn());
    QVERIFY(std::fabs(comp.accessibilityState().zoomFactor - 1.5f) < 1e-5f);
    QVERIFY(target.zoomOut());
    QVERIFY(std::fabs(comp.accessibilityState().zoomFactor - 1.0f) < 1e-5f);
    QVERIFY(target.setZoom(3.0));
    QVERIFY(target.setZoomTracking(QStringLiteral("proportional")));
    QVERIFY(target.setFollowPointer(true));
    QVERIFY(target.setZoomCenter(0.25, 0.75));
    // One event for all changes of this turn.
    QTRY_COMPARE(changedSpy.count(), 1);
    QCOMPARE(changedSpy.first().first().toMap(), target.status());

    // Invalid IPC inputs return false.
    QVERIFY(!target.setZoom(0.5));
    QVERIFY(!target.setZoom(32.0));
    QVERIFY(!target.setZoomStep(0.01));
    QVERIFY(!target.setZoomTracking(QStringLiteral("bogus")));
    QVERIFY(!target.setZoomCenter(-0.1, 0.5));

    const QVariantMap st = target.status();
    QVERIFY(std::fabs(st.value(QStringLiteral("zoom")).toDouble() - 3.0) < 1e-5);
    QCOMPARE(st.value(QStringLiteral("zoomTracking")).toString(), QStringLiteral("proportional"));
    QCOMPARE(st.value(QStringLiteral("activePostPass")).toBool(), true);

    comp.shutdown();
}

void Phase13cInputMethodZoomTest::testGpuZoomInvertGrayscaleAndHdrReadback()
{
    ScopedRuntimeDir runtimeDir;
    QVERIFY(runtimeDir.isValid());

    constexpr int kW = 128;
    constexpr int kH = 128;
    OutputSpec spec;
    spec.name = "HEADLESS-GPU";
    spec.width = kW;
    spec.height = kH;
    spec.hdrCapable = true;
    spec.hdrMaxLuminanceNits = 1000.0f;
    spec.hdrMaxFallNits = 500.0f;
    spec.hdrMinLuminanceNits = 0.05f;

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*requireDmabuf=*/false)) {
        QSKIP("Vulkan/QRhi GPU device unavailable in this test environment");
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));

    Compositor comp;
    comp.setTestMode(true);
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    renderer.attachCompositor(comp);
    auto cleanupGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        comp.shutdown();
        renderer.shutdown();
        gpu.shutdown();
    });
    renderer.onOutputAdded(outId, kW, kH);

    // Client with 4 distinct solid quadrants:
    // TL = red (220, 20, 20), TR = green (20, 220, 20), BL = blue (20, 20, 220), BR = white (240, 240, 240).
    TestWlClient client;
    QVERIFY(client.connect(comp));
    pumpPair(comp, {&client});
    QVERIFY(client.compositor != nullptr);
    QVERIFY(client.wmBase != nullptr);
    QVERIFY(client.shm != nullptr);

    wl_surface* surf = wl_compositor_create_surface(client.compositor);
    xdg_surface* xdg = xdg_wm_base_get_xdg_surface(client.wmBase, surf);
    XdgAckTracker ack;
    xdg_surface_add_listener(xdg, &kXdgSurfaceListener, &ack);
    xdg_toplevel* top = xdg_surface_get_toplevel(xdg);
    xdg_toplevel_add_listener(top, &kXdgToplevelListener, nullptr);
    wl_surface_commit(surf);
    pumpPair(comp, {&client});

    ClientShmBuf quadBuf;
    QVERIFY(quadBuf.createQuadrants(client.shm, kW, kH, 0xFFDC1414u, 0xFF14DC14u, 0xFF1414DCu, 0xFFF0F0F0u,
                                    WL_SHM_FORMAT_XRGB8888));
    wl_surface_attach(surf, quadBuf.buffer, 0, 0);
    wl_surface_damage(surf, 0, 0, kW, kH);
    wl_surface_commit(surf);
    pumpPair(comp, {&client});

    const std::vector<ViewId> viewIds = comp.views().ids();
    QVERIFY(!viewIds.empty());
    comp.setViewGeometry(viewIds.front(), RectI{0, 0, kW, kH});

    auto renderAndSample = [&](int sx, int sy) -> std::array<std::uint8_t, 4> {
        comp.damageAllOutputs();
        const std::uint32_t n = renderer.renderFrame(comp, 16);
        Q_UNUSED(n);
        QImage img;
        if (!renderer.captureOutput(comp, outId, img) || img.isNull()) {
            return {0, 0, 0, 0};
        }
        const QRgb p = img.pixel(sx, sy);
        return {static_cast<std::uint8_t>(qRed(p)), static_cast<std::uint8_t>(qGreen(p)),
                static_cast<std::uint8_t>(qBlue(p)), static_cast<std::uint8_t>(qAlpha(p))};
    };

    // 1. Baseline 1x render: TL is red, BR is white, and opaque XRGB8888 is a direct scanout candidate.
    const auto baseTl = renderAndSample(16, 16);
    const auto baseBr = renderAndSample(112, 112);
    QVERIFY2(baseTl[0] > 190 && baseTl[1] < 40 && baseTl[2] < 40, "Expected red at top-left");
    QVERIFY2(baseBr[0] > 220 && baseBr[1] > 220 && baseBr[2] > 220, "Expected white at bottom-right");
    QCOMPARE(comp.evaluateOutputDirectScanout(outId).status, DirectScanoutStatus::Candidate);

    // 2. Zoom 2x centered on top-left quadrant (0.25, 0.25) -> entire output magnifies red.
    comp.setZoomFollowPointer(false);
    comp.setZoomCenter(0.25f, 0.25f);
    comp.setZoomFactor(2.0f);
    const auto zoomCenter = renderAndSample(64, 64);
    const auto zoomBr = renderAndSample(112, 112);
    QVERIFY2(zoomCenter[0] > 190 && zoomCenter[1] < 40 && zoomCenter[2] < 40, "Expected magnified red at center");
    QVERIFY2(zoomBr[0] > 190 && zoomBr[1] < 40 && zoomBr[2] < 40, "Expected magnified red at bottom-right");

    // Direct scanout must be disabled while accessibility zoom is active.
    QCOMPARE(comp.evaluateOutputDirectScanout(outId).status, DirectScanoutStatus::Ineligible);

    // 3. Pointer tracking in Centered mode moves magnified viewport to bottom-right white quadrant.
    comp.setZoomFollowPointer(true);
    comp.setZoomTrackingMode(ZoomTrackingMode::Centered);
    comp.injectPointerMotionAbsolute(100, 112.0, 112.0);
    const auto trackedCenter = renderAndSample(64, 64);
    QVERIFY2(trackedCenter[0] > 210 && trackedCenter[1] > 210 && trackedCenter[2] > 210,
             "Expected pointer-tracked white quadrant");

    // 4. Color inversion at 1x: red (220, 20, 20) -> cyan (~35, ~235, ~235).
    comp.resetZoom();
    comp.setInvertColors(true);
    const auto invTl = renderAndSample(16, 16);
    QVERIFY2(invTl[0] < 60 && invTl[1] > 200 && invTl[2] > 200, "Expected inverted cyan at top-left");

    // Regression: DPMS-off output stays pure black even when invertColors is enabled.
    if (OutputHot* const oh = comp.outputs().hot(outId)) {
        oh->powerOn = false;
    }
    const auto dpmsBlack = renderAndSample(64, 64);
    QCOMPARE(dpmsBlack[0], std::uint8_t{0});
    QCOMPARE(dpmsBlack[1], std::uint8_t{0});
    QCOMPARE(dpmsBlack[2], std::uint8_t{0});
    QCOMPARE(dpmsBlack[3], std::uint8_t{255});
    if (OutputHot* const oh = comp.outputs().hot(outId)) {
        oh->powerOn = true;
    }

    // 5. Grayscale at 1x: red (220, 20, 20) -> neutral gray (R == G == B).
    comp.setInvertColors(false);
    comp.setGrayscale(true);
    const auto grayTl = renderAndSample(16, 16);
    QVERIFY(std::abs(static_cast<int>(grayTl[0]) - static_cast<int>(grayTl[1])) <= 3);
    QVERIFY(std::abs(static_cast<int>(grayTl[1]) - static_cast<int>(grayTl[2])) <= 3);
    QVERIFY(grayTl[0] > 30 && grayTl[0] < 110);

    // 6. HDR output + zoom + invertColors via Compositor::setOutputHdr works cleanly within PQ peak bounds.
    comp.setGrayscale(false);
    QVERIFY(comp.setOutputHdr(outId, true));
    comp.setZoomFollowPointer(false);
    comp.setZoomCenter(0.25f, 0.25f);
    comp.setZoomFactor(2.0f);
    comp.setInvertColors(true);
    const auto hdrZoomInv = renderAndSample(64, 64);
    // sRGB red (220,20,20) in BT.2020 PQ inverted against pqMax(1000 nits) (~192/255) yields
    // R ~65, G ~112, B ~134. Channels stay inverted (R < G && R < B) and within the 1000-nit PQ ceiling.
    QVERIFY2(hdrZoomInv[0] < 90 && hdrZoomInv[1] > 90 && hdrZoomInv[2] > 110 && hdrZoomInv[0] < hdrZoomInv[1]
                 && hdrZoomInv[1] <= 200 && hdrZoomInv[2] <= 200,
             qPrintable(QStringLiteral("Unexpected HDR PQ zoomed inverted pixel: %1,%2,%3")
                            .arg(hdrZoomInv[0])
                            .arg(hdrZoomInv[1])
                            .arg(hdrZoomInv[2])));

    xdg_toplevel_destroy(top);
    xdg_surface_destroy(xdg);
    wl_surface_destroy(surf);
    quadBuf.destroy();
    pumpPair(comp, {&client});
    client.destroy();
}

int main(int argc, char* argv[])
{
    qputenv("QT_QPA_PLATFORM", "phosphor");
    QGuiApplication app(argc, argv);
    Phase13cInputMethodZoomTest tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase13c_input_method_zoom.moc"
