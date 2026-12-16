// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/Effects.h>
#include <core/FramePlan.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <gpu/SurfaceDecorationController.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <PhosphorSurface/DecorationProfile.h>
#include <PhosphorSurface/DecorationProfileTree.h>

#include <QColor>
#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"

#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

struct ScopedTestEnv
{
    QTemporaryDir dir;
    QByteArray prevRuntime;
    bool hadRuntime = false;

    ScopedTestEnv()
    {
        hadRuntime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        if (hadRuntime) {
            prevRuntime = qgetenv("XDG_RUNTIME_DIR");
        }
        if (dir.isValid()) {
            qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        }
    }

    ~ScopedTestEnv()
    {
        if (hadRuntime) {
            qputenv("XDG_RUNTIME_DIR", prevRuntime);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }
};

OutputSpec makeOutputSpec(std::int32_t w, std::int32_t h)
{
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = w;
    spec.height = h;
    spec.refreshMilliHz = 60000;
    spec.scale = 1.0;
    return spec;
}

int createShmFile(std::size_t bytes)
{
    char tmpl[] = "/tmp/phosphor-p14-3d-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    ::unlink(tmpl);
    if (::ftruncate(fd, static_cast<off_t>(bytes)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

struct ShmClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;

    static void onGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver)
    {
        auto* self = static_cast<ShmClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min<std::uint32_t>(ver, 4)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->wmBase = static_cast<xdg_wm_base*>(
                wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min<std::uint32_t>(ver, 2)));
        }
    }

    static void onGlobalRemove(void*, wl_registry*, std::uint32_t)
    {
    }

    static void onPing(void*, xdg_wm_base* base, std::uint32_t serial)
    {
        xdg_wm_base_pong(base, serial);
    }

    bool connectTo(Compositor& comp)
    {
        display = wl_display_connect(comp.display().socketName().c_str());
        if (!display) {
            return false;
        }
        static constexpr wl_registry_listener regListener{&ShmClient::onGlobal, &ShmClient::onGlobalRemove};
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &regListener, this);
        pump(comp);
        if (wmBase) {
            static constexpr xdg_wm_base_listener wmListener{&ShmClient::onPing};
            xdg_wm_base_add_listener(wmBase, &wmListener, this);
        }
        return compositor && shm && wmBase;
    }

    void pump(Compositor& comp, int rounds = 12)
    {
        if (!display) {
            return;
        }
        wl_display_flush(display);
        for (int i = 0; i < rounds; ++i) {
            comp.display().dispatchPending(0);
            comp.applyCommits();
            wl_display_flush(display);
            if (wl_display_prepare_read(display) == 0) {
                pollfd pfd{wl_display_get_fd(display), POLLIN, 0};
                if (::poll(&pfd, 1, 2) > 0) {
                    wl_display_read_events(display);
                } else {
                    wl_display_cancel_read(display);
                }
            }
            wl_display_dispatch_pending(display);
        }
        comp.display().dispatchPending(0);
        comp.applyCommits();
    }

    struct Window
    {
        wl_surface* surface = nullptr;
        xdg_surface* xdgSurface = nullptr;
        xdg_toplevel* toplevel = nullptr;
        wl_shm_pool* pool = nullptr;
        wl_buffer* buffer = nullptr;
        void* shmMem = nullptr;
        std::size_t shmBytes = 0;
        std::uint32_t lastConfigureSerial = 0;

        static void onXdgConfigure(void* data, xdg_surface* xs, std::uint32_t serial)
        {
            auto* w = static_cast<Window*>(data);
            w->lastConfigureSerial = serial;
            xdg_surface_ack_configure(xs, serial);
        }
        static void onToplevelConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
        {
        }
        static void onToplevelClose(void*, xdg_toplevel*)
        {
        }
    };

    bool createWindow(Compositor& comp, Window& out, std::int32_t w, std::int32_t h, std::uint32_t argbPixel,
                      const char* title = "3D Test", bool opaqueRegion = false)
    {
        out.surface = wl_compositor_create_surface(compositor);
        out.xdgSurface = xdg_wm_base_get_xdg_surface(wmBase, out.surface);
        static constexpr xdg_surface_listener xsl{&Window::onXdgConfigure};
        xdg_surface_add_listener(out.xdgSurface, &xsl, &out);
        out.toplevel = xdg_surface_get_toplevel(out.xdgSurface);
        static constexpr xdg_toplevel_listener xtl{&Window::onToplevelConfigure, &Window::onToplevelClose, nullptr,
                                                   nullptr};
        xdg_toplevel_add_listener(out.toplevel, &xtl, &out);
        if (title) {
            xdg_toplevel_set_title(out.toplevel, title);
        }
        wl_surface_commit(out.surface);
        pump(comp);

        const std::int32_t stride = w * 4;
        out.shmBytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        const int fd = createShmFile(out.shmBytes);
        if (fd < 0) {
            return false;
        }
        out.shmMem = ::mmap(nullptr, out.shmBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (out.shmMem == MAP_FAILED) {
            out.shmMem = nullptr;
            ::close(fd);
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(out.shmMem);
        for (std::int32_t i = 0; i < w * h; ++i) {
            px[i] = argbPixel;
        }
        out.pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(out.shmBytes));
        ::close(fd);
        out.buffer = wl_shm_pool_create_buffer(out.pool, 0, w, h, stride,
                                               opaqueRegion ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888);
        if (opaqueRegion) {
            wl_region* reg = wl_compositor_create_region(compositor);
            wl_region_add(reg, 0, 0, w, h);
            wl_surface_set_opaque_region(out.surface, reg);
            wl_region_destroy(reg);
        }
        wl_surface_attach(out.surface, out.buffer, 0, 0);
        wl_surface_damage_buffer(out.surface, 0, 0, w, h);
        wl_surface_commit(out.surface);
        pump(comp);
        return true;
    }

    void destroyWindow(Window& w)
    {
        if (w.buffer) {
            wl_buffer_destroy(w.buffer);
            w.buffer = nullptr;
        }
        if (w.pool) {
            wl_shm_pool_destroy(w.pool);
            w.pool = nullptr;
        }
        if (w.shmMem) {
            ::munmap(w.shmMem, w.shmBytes);
            w.shmMem = nullptr;
        }
        if (w.toplevel) {
            xdg_toplevel_destroy(w.toplevel);
            w.toplevel = nullptr;
        }
        if (w.xdgSurface) {
            xdg_surface_destroy(w.xdgSurface);
            w.xdgSurface = nullptr;
        }
        if (w.surface) {
            wl_surface_destroy(w.surface);
            w.surface = nullptr;
        }
    }

    void disconnect()
    {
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

struct CubeRig
{
    GpuDevice gpu;
    Compositor comp;
    Renderer renderer;
    MotionRuntime motion;
    SurfaceDecorationController surfaceCtrl;
    OutputId outId;
    bool gpuReady = false;
    bool compReady = false;
    bool rendererReady = false;
    bool rendererAttached = false;
    bool motionAttached = false;
    bool surfaceAttached = false;

    bool initGpu()
    {
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            return false;
        }
        gpuReady = true;
        return true;
    }

    bool initCompositorAndRenderer(std::int32_t w = 640, std::int32_t h = 480, bool attachSurfaceCtrl = false)
    {
        if (!gpuReady) {
            return false;
        }
        std::vector<OutputSpec> specs{makeOutputSpec(w, h)};
        if (!comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p14-3d")) {
            return false;
        }
        compReady = true;
        if (comp.outputs().ids().empty()) {
            return false;
        }
        outId = comp.outputs().ids().front();
        if (!renderer.init(&gpu)) {
            return false;
        }
        rendererReady = true;
        renderer.attachCompositor(comp);
        rendererAttached = true;
        renderer.onOutputAdded(outId, w, h);

        motion.attachCompositor(comp);
        motionAttached = true;
        if (attachSurfaceCtrl) {
            surfaceCtrl.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR));
            surfaceCtrl.attach(comp, renderer);
            surfaceAttached = true;
        }
        return true;
    }

    bool waitForSurfacePack(const QString& packId, int timeoutMs = 8000)
    {
        const std::uint64_t progId = surfaceCtrl.requestBakePack(packId);
        if (progId == 0) {
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto baked = renderer.shaderBaker().lookup(progId);
            if (baked && baked->state == ShaderBakeState::Ready) {
                return true;
            }
            if (baked && baked->state == ShaderBakeState::Failed) {
                return false;
            }
            QTest::qWait(10);
        }
        return false;
    }

    ~CubeRig()
    {
        if (surfaceAttached) {
            surfaceCtrl.detach();
        }
        if (motionAttached) {
            motion.detachCompositor(comp);
        }
        if (rendererAttached) {
            renderer.detachCompositor(comp);
        }
        if (rendererReady) {
            renderer.shutdown();
        }
        if (compReady) {
            comp.shutdown();
        }
        if (gpuReady) {
            gpu.shutdown();
        }
    }
};

bool isPredominantlyRed(const QColor& c)
{
    return c.red() >= 140 && c.green() <= 80 && c.blue() <= 80;
}

bool isPredominantlyGreen(const QColor& c)
{
    return c.green() >= 130 && c.red() <= 80 && c.blue() <= 90;
}

bool isPredominantlyBlue(const QColor& c)
{
    return c.blue() >= 140 && c.red() <= 80 && c.green() <= 110;
}

bool isPredominantlyYellow(const QColor& c)
{
    return c.red() >= 140 && c.green() >= 120 && c.blue() <= 70;
}

bool isBrightGreenBorder(const QColor& c)
{
    return c.green() >= 170 && c.red() <= 60 && c.blue() <= 80;
}

bool isDarkBlueInterior(const QColor& c)
{
    return c.blue() >= 55 && c.blue() > c.red() + 20 && c.green() < 80;
}

int columnSpanMatching(const QImage& img, int x, const auto& pred)
{
    if (x < 0 || x >= img.width()) {
        return 0;
    }
    int firstY = -1;
    int lastY = -1;
    for (int y = 0; y < img.height(); ++y) {
        if (pred(img.pixelColor(x, y))) {
            if (firstY < 0) {
                firstY = y;
            }
            lastY = y;
        }
    }
    return (firstY >= 0) ? (lastY - firstY + 1) : 0;
}

int rowSpanMatching(const QImage& img, int y, const auto& pred)
{
    if (y < 0 || y >= img.height()) {
        return 0;
    }
    int firstX = -1;
    int lastX = -1;
    for (int x = 0; x < img.width(); ++x) {
        if (pred(img.pixelColor(x, y))) {
            if (firstX < 0) {
                firstX = x;
            }
            lastX = x;
        }
    }
    return (firstX >= 0) ? (lastX - firstX + 1) : 0;
}

int countPixelsMatching(const QImage& img, const auto& pred)
{
    int count = 0;
    for (int y = 0; y < img.height(); ++y) {
        for (int x = 0; x < img.width(); ++x) {
            if (pred(img.pixelColor(x, y))) {
                ++count;
            }
        }
    }
    return count;
}

} // namespace

class TestPhase14Transform3DCube : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void transform3DRenderBackfaceCullAndHitTest();
    void onDemandDepthAttachmentLifecycleAndZeroIdleOverhead();
    void interactiveWorkspaceCubeMotionDragAndClick();
    void interactiveOverview3DWallRenderAndClick();
    void shaderPackComposabilityWithTransform3D();
    void overlappingTranslucent3DViewsDoNotClipRear();
};

void TestPhase14Transform3DCube::transform3DRenderBackfaceCullAndHitTest()
{
    CubeRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    rig.comp.setBackgroundColor({0.05f, 0.05f, 0.05f, 1.0f});

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    QVERIFY(client.createWindow(rig.comp, win, 320, 240, 0xFFE63030u, "Tilted View"));

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    const RectI viewGeom{160, 120, 320, 240};
    rig.comp.setViewGeometry(vid, viewGeom);
    rig.comp.setViewServerDecorations(vid, false);
    rig.comp.focusView(vid);

    // 1. Tilt the view around Y and verify perspective foreshortening via GPU pixel readback.
    Transform3DState tr;
    tr.view = vid;
    tr.active = true;
    tr.rotateYDeg = 35.0f;
    tr.cameraDistancePx = 900.0f;
    tr.backfaceCull = true;
    rig.comp.setViewTransform3D(vid, tr);

    QCOMPARE(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage tiltedImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, tiltedImg));
    QCOMPARE(tiltedImg.size(), QSize(640, 480));

    // With rotateYDeg = +35, negative X (left side) moves closer to the camera (taller vertical span)
    // and positive X (right side) moves farther away (shorter vertical span).
    const int leftSpan = columnSpanMatching(tiltedImg, 230, isPredominantlyRed);
    const int rightSpan = columnSpanMatching(tiltedImg, 410, isPredominantlyRed);
    const int horizSpan = rowSpanMatching(tiltedImg, 240, isPredominantlyRed);
    QVERIFY2(leftSpan > rightSpan + 20,
             qPrintable(QStringLiteral("Expected perspective foreshortening: leftSpan=%1 rightSpan=%2")
                            .arg(leftSpan)
                            .arg(rightSpan)));
    QVERIFY2(horizSpan > 200 && horizSpan < 290,
             qPrintable(QStringLiteral("Expected foreshortened horizontal span, got %1").arg(horizSpan)));

    // 2. Verify Compositor ray-to-plane pointer hit-testing unprojects accurately into the tilted view.
    double projX = 0.0;
    double projY = 0.0;
    const double targetGlobalX = 200.0; // surface local X = 40
    const double targetGlobalY = 240.0; // surface local Y = 120
    QVERIFY(tr.projectPoint(viewGeom, targetGlobalX, targetGlobalY, projX, projY));

    double surfX = 0.0;
    double surfY = 0.0;
    const SurfaceId hitSurf = rig.comp.surfaceAt(projX, projY, surfX, surfY);
    const ViewHot* const vh = rig.comp.views().hot(vid);
    QVERIFY(vh != nullptr);
    QCOMPARE(hitSurf, vh->surface);
    QVERIFY2(std::abs(surfX - 40.0) < 1.0 && std::abs(surfY - 120.0) < 1.0,
             qPrintable(QStringLiteral("Unprojected local=(%1, %2) expected (40, 120)").arg(surfX).arg(surfY)));

    // A point inside the untransformed 2D right margin but outside the foreshortened 3D quad must miss.
    QVERIFY(!rig.comp.surfaceAt(476.0, 130.0, surfX, surfY).isValid());

    // 3. Verify GPU back-face culling hides rotateYDeg = 150 when enabled and shows it when disabled.
    tr.rotateYDeg = 150.0f;
    tr.backfaceCull = true;
    rig.comp.setViewTransform3D(vid, tr);
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage culledImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, culledImg));
    QCOMPARE(countPixelsMatching(culledImg, isPredominantlyRed), 0);

    tr.backfaceCull = false;
    rig.comp.setViewTransform3D(vid, tr);
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 48, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage unculledImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, unculledImg));
    QVERIFY(countPixelsMatching(unculledImg, isPredominantlyRed) > 20000);

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14Transform3DCube::onDemandDepthAttachmentLifecycleAndZeroIdleOverhead()
{
    CubeRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    QVERIFY(client.createWindow(rig.comp, win, 640, 480, 0xFF2050A0u, "Fullscreen 2D", /*opaqueRegion=*/true));

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{0, 0, 640, 480});
    rig.comp.setViewServerDecorations(vid, false);
    rig.comp.focusView(vid);

    // 1. Plain 2D idle frame: zero depth attachments and direct scanout stays eligible.
    {
        FrameArena arena;
        OutputFramePlan plan(arena.resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), arena, plan);
        QVERIFY(!plan.needsDepthBuffer);
        QVERIFY(plan.quad3Ds.empty());
        QCOMPARE(plan.directScanout.status, DirectScanoutStatus::Candidate);
    }
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});
    QCOMPARE(rig.renderer.activeDepthAttachmentCount(), std::size_t{0});

    // 2. Active Transform3D: allocates depth attachment on demand and disqualifies direct scanout.
    Transform3DState tr;
    tr.view = vid;
    tr.active = true;
    tr.rotateYDeg = 28.0f;
    tr.cameraDistancePx = 1000.0f;
    rig.comp.setViewTransform3D(vid, tr);
    {
        FrameArena arena;
        OutputFramePlan plan(arena.resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), arena, plan);
        QVERIFY(plan.needsDepthBuffer);
        QVERIFY(!plan.quad3Ds.empty());
        QCOMPARE(plan.directScanout.status, DirectScanoutStatus::Ineligible);
        QVERIFY(!plan.directScanoutEligible);
    }
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true), std::uint32_t{1});
    QVERIFY(rig.renderer.activeDepthAttachmentCount() >= std::size_t{1});

    // 3. Returning to 2D drops the depth attachment back to 0 immediately.
    rig.comp.clearViewTransform3D(vid);
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 48, /*forceRenderAll=*/true), std::uint32_t{1});
    QCOMPARE(rig.renderer.activeDepthAttachmentCount(), std::size_t{0});

    // 4. Entering Workspace Cube allocates depth on demand, exiting drops it back to 0.
    rig.comp.setWorkspaceCube(true);
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 64, /*forceRenderAll=*/true), std::uint32_t{1});
    QVERIFY(rig.renderer.activeDepthAttachmentCount() >= std::size_t{1});

    rig.comp.setWorkspaceCube(false);
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 80, /*forceRenderAll=*/true), std::uint32_t{1});
    QCOMPARE(rig.renderer.activeDepthAttachmentCount(), std::size_t{0});

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14Transform3DCube::interactiveWorkspaceCubeMotionDragAndClick()
{
    CubeRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    rig.comp.setBackgroundColor({0.03f, 0.03f, 0.04f, 1.0f});

    // Ensure 4 workspaces exist on the output.
    std::vector<WorkspaceId> workspaces = rig.comp.workspaces().ids();
    while (workspaces.size() < 4) {
        const WorkspaceId created = rig.comp.createWorkspace();
        QVERIFY(created.isValid());
        workspaces.push_back(created);
    }
    QCOMPARE(workspaces.size(), std::size_t{4});

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    const std::array<std::uint32_t, 4> wsColors{0xFFE63030u, 0xFF30D640u, 0xFF3060F0u, 0xFFEED020u};
    std::array<ShmClient::Window, 4> wins{};
    auto winsGuard = qScopeGuard([&]() {
        for (auto& w : wins) {
            client.destroyWindow(w);
        }
    });

    for (std::size_t i = 0; i < 4; ++i) {
        rig.comp.activateWorkspace(workspaces[i]);
        QVERIFY(client.createWindow(rig.comp, wins[i], 560, 400, wsColors[i], "Cube Face"));
        QCOMPARE(rig.comp.views().size(), i + 1);
        const ViewId vid = rig.comp.views().ids().back();
        rig.comp.setViewGeometry(vid, RectI{40, 40, 560, 400});
        rig.comp.setViewServerDecorations(vid, false);
        rig.comp.moveViewToWorkspace(vid, workspaces[i]);
    }

    rig.comp.activateWorkspace(workspaces[0]);
    std::uint64_t nowNs = rig.comp.currentMonotonicNs();
    rig.comp.advanceEffects(nowNs);

    // 0. Verify animationsEnabled = false snaps cube rotation immediately with zero active tracks.
    {
        EffectsConfig noAnim = rig.comp.effectsConfig();
        noAnim.animationsEnabled = false;
        rig.comp.setEffectsConfig(noAnim);
    }
    rig.comp.setWorkspaceCube(true);
    QVERIFY(rig.comp.isWorkspaceCubeActive());
    QCOMPARE(rig.comp.workspaceStream().mode, WorkspaceStreamMode::Cube);

    rig.comp.rotateWorkspaceCubeToWorkspace(workspaces[1]);
    QCOMPARE(rig.comp.workspaceStream().cubeYawDeg, 90.0f);
    QCOMPARE(rig.comp.workspaceStream().cubeYawTrackId, std::uint64_t{0});
    QCOMPARE(rig.comp.workspaceStream().cubePitchTrackId, std::uint64_t{0});
    QVERIFY(!rig.comp.workspaceStream().cubeYawAnimating);
    QVERIFY(!rig.comp.workspaceStream().cubePitchAnimating);

    rig.comp.rotateWorkspaceCubeToWorkspace(workspaces[0]);
    QCOMPARE(rig.comp.workspaceStream().cubeYawDeg, 0.0f);

    // Enable animations for spring-driven cube motion and mid-flight retargeting checks.
    {
        EffectsConfig withAnim = rig.comp.effectsConfig();
        withAnim.animationsEnabled = true;
        rig.comp.setEffectsConfig(withAnim);
    }

    // 1. At yaw = 0, strictly back-facing cube faces skip offscreen passes before rendering.
    {
        FramePlan cubePlan(rig.comp.frameArena().resource());
        rig.comp.buildWorkspaceStreamPlan(rig.outId, rig.comp.frameArena(), cubePlan);
        QVERIFY2(cubePlan.offscreenPasses.size() < 4,
                 qPrintable(QStringLiteral("Expected culled cube offscreen passes (<4), got %1")
                                .arg(cubePlan.offscreenPasses.size())));
    }

    QCOMPARE(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage cubeFrontImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, cubeFrontImg));
    QVERIFY2(
        isPredominantlyRed(cubeFrontImg.pixelColor(320, 240)),
        qPrintable(
            QStringLiteral("Expected red front face at center, got %1").arg(cubeFrontImg.pixelColor(320, 240).name())));
    QCOMPARE(countPixelsMatching(cubeFrontImg, isPredominantlyBlue), 0);

    // 2. Drive spring rotation via MotionRuntime on OutputClock with mid-flight velocity-preserving retargeting.
    rig.comp.rotateWorkspaceCubeToWorkspace(workspaces[1]); // target yaw = 90 deg
    nowNs = std::max(nowNs, rig.comp.currentMonotonicNs());
    QVERIFY(rig.comp.workspaceStream().cubeYawTrackId != 0);

    float midYaw = 0.0f;
    for (int step = 0; step < 5; ++step) {
        nowNs += 16'666'667ULL;
        rig.comp.advanceEffects(nowNs);
    }
    midYaw = rig.comp.workspaceStream().cubeYawDeg;
    QVERIFY2(midYaw > 5.0f && midYaw < 85.0f,
             qPrintable(QStringLiteral("Expected smooth spring motion mid-flight, got yaw=%1").arg(midYaw)));

    // Retarget mid-flight to workspace 2 (yaw = 180 deg) and confirm continuous forward velocity without reset.
    rig.comp.rotateWorkspaceCubeToWorkspace(workspaces[2]);
    nowNs = std::max(nowNs, rig.comp.currentMonotonicNs());
    nowNs += 16'666'667ULL;
    rig.comp.advanceEffects(nowNs);
    const float postRetargetYaw = rig.comp.workspaceStream().cubeYawDeg;
    QVERIFY2(postRetargetYaw > midYaw,
             qPrintable(QStringLiteral("Expected continuous velocity after retarget: before=%1 after=%2")
                            .arg(midYaw)
                            .arg(postRetargetYaw)));

    for (int step = 0; step < 120 && rig.comp.hasActiveEffects(); ++step) {
        nowNs += 16'666'667ULL;
        rig.comp.advanceEffects(nowNs);
    }
    QVERIFY2(
        std::abs(rig.comp.workspaceStream().cubeYawDeg - 180.0f) < 1.5f,
        qPrintable(QStringLiteral("Expected settle near 180 deg, got %1").arg(rig.comp.workspaceStream().cubeYawDeg)));

    // Render settled face 2 (blue) and confirm it is front-facing while face 0 (red) is culled.
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 64, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage cubeFace2Img;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, cubeFace2Img));
    QVERIFY(isPredominantlyBlue(cubeFace2Img.pixelColor(320, 240)));
    QCOMPARE(countPixelsMatching(cubeFace2Img, isPredominantlyRed), 0);

    // 3. Interactive drag to a 45-degree corner showing ws0 (red) and ws1 (green) together, then release snap.
    rig.comp.rotateWorkspaceCubeToWorkspace(workspaces[0]);
    nowNs = std::max(nowNs, rig.comp.currentMonotonicNs());
    for (int step = 0; step < 120 && rig.comp.hasActiveEffects(); ++step) {
        nowNs += 16'666'667ULL;
        rig.comp.advanceEffects(nowNs);
    }
    QVERIFY(std::abs(rig.comp.workspaceStream().cubeYawDeg) < 1.5f);

    rig.comp.beginWorkspaceCubeDrag(320.0, 240.0);
    // Drag left by 125 px (0.35 deg/px -> +43.75 deg yaw) to view both face 0 (left) and face 1 (right).
    rig.comp.updateWorkspaceCubeDrag(195.0, 220.0);
    QVERIFY(rig.comp.workspaceStream().cubeDragging);
    QVERIFY2(
        rig.comp.workspaceStream().cubeYawDeg > 35.0f && rig.comp.workspaceStream().cubeYawDeg < 55.0f,
        qPrintable(QStringLiteral("Expected ~45 deg drag yaw, got %1").arg(rig.comp.workspaceStream().cubeYawDeg)));

    QCOMPARE(rig.renderer.renderFrame(rig.comp, 96, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage cornerImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, cornerImg));
    QVERIFY2(countPixelsMatching(cornerImg, isPredominantlyRed) > 10000, "Expected red ws0 face visible at corner");
    QVERIFY2(countPixelsMatching(cornerImg, isPredominantlyGreen) > 10000, "Expected green ws1 face visible at corner");
    QCOMPARE(countPixelsMatching(cornerImg, isPredominantlyBlue), 0);
    QCOMPARE(countPixelsMatching(cornerImg, isPredominantlyYellow), 0);

    // 4. Ray-to-plane hit-test and click selection on the tilted green face (ws1).
    const OutputHot* const oh = rig.comp.outputs().hot(rig.outId);
    QVERIFY(oh != nullptr);
    std::vector<WorkspaceCubeFace> faces;
    rig.comp.workspaceStream().computeCubeFaces(workspaces, workspaces[0], oh->logicalGeometry, faces);
    QCOMPARE(faces.size(), std::size_t{4});

    double ws1ProjX = 0.0;
    double ws1ProjY = 0.0;
    QVERIFY(faces[1].transform.projectPoint(
        faces[1].logicalBounds, faces[1].logicalBounds.x + faces[1].logicalBounds.width * 0.5,
        faces[1].logicalBounds.y + faces[1].logicalBounds.height * 0.5, ws1ProjX, ws1ProjY));
    WorkspaceId hitWs;
    double localX = 0.0;
    double localY = 0.0;
    QVERIFY(rig.comp.hitTestWorkspaceStream3D(ws1ProjX, ws1ProjY, hitWs, localX, localY));
    QCOMPARE(hitWs, workspaces[1]);

    // Release drag before clicking to verify spring snap to nearest 90-degree face first.
    rig.comp.endWorkspaceCubeDrag();
    nowNs = std::max(nowNs, rig.comp.currentMonotonicNs());
    QVERIFY(!rig.comp.workspaceStream().cubeDragging);
    for (int step = 0; step < 120 && rig.comp.hasActiveEffects(); ++step) {
        nowNs += 16'666'667ULL;
        rig.comp.advanceEffects(nowNs);
    }
    const float snappedYaw = rig.comp.workspaceStream().cubeYawDeg;
    const float mod90 = std::abs(std::fmod(snappedYaw, 90.0f));
    QVERIFY2(mod90 < 1.5f || std::abs(mod90 - 90.0f) < 1.5f,
             qPrintable(QStringLiteral("Expected release snap to 90 deg face, got yaw=%1").arg(snappedYaw)));

    // Tilt back to ~40 deg so ws1 is visible on the right, then click ws1 to activate and exit cube.
    rig.comp.beginWorkspaceCubeDrag(320.0, 240.0);
    rig.comp.updateWorkspaceCubeDrag(205.0, 240.0);
    std::vector<WorkspaceCubeFace> clickFaces;
    rig.comp.workspaceStream().computeCubeFaces(workspaces, rig.comp.activeWorkspace(), oh->logicalGeometry,
                                                clickFaces);
    double clickX = 0.0;
    double clickY = 0.0;
    // Pick whichever of ws0/ws1 is NOT currently active to prove activation changes workspace.
    const std::size_t targetIdx = (rig.comp.activeWorkspace() == workspaces[1]) ? 0 : 1;
    QVERIFY(clickFaces[targetIdx].transform.projectPoint(
        clickFaces[targetIdx].logicalBounds,
        clickFaces[targetIdx].logicalBounds.x + clickFaces[targetIdx].logicalBounds.width * 0.5,
        clickFaces[targetIdx].logicalBounds.y + clickFaces[targetIdx].logicalBounds.height * 0.5, clickX, clickY));
    QVERIFY(rig.comp.handleWorkspaceStream3DClick(clickX, clickY));
    QCOMPARE(rig.comp.activeWorkspace(), workspaces[targetIdx]);
    QVERIFY(!rig.comp.isWorkspaceCubeActive());

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14Transform3DCube::interactiveOverview3DWallRenderAndClick()
{
    CubeRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    rig.comp.setBackgroundColor({0.03f, 0.03f, 0.05f, 1.0f});

    std::vector<WorkspaceId> workspaces = rig.comp.workspaces().ids();
    while (workspaces.size() < 4) {
        const WorkspaceId created = rig.comp.createWorkspace();
        QVERIFY(created.isValid());
        workspaces.push_back(created);
    }

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    const std::array<std::uint32_t, 4> wsColors{0xFFE63030u, 0xFF30D640u, 0xFF3060F0u, 0xFFEED020u};
    std::array<ShmClient::Window, 4> wins{};
    auto winsGuard = qScopeGuard([&]() {
        for (auto& w : wins) {
            client.destroyWindow(w);
        }
    });

    for (std::size_t i = 0; i < 4; ++i) {
        rig.comp.activateWorkspace(workspaces[i]);
        QVERIFY(client.createWindow(rig.comp, wins[i], 560, 400, wsColors[i], "Wall Face"));
        QCOMPARE(rig.comp.views().size(), i + 1);
        const ViewId vid = rig.comp.views().ids().back();
        rig.comp.setViewGeometry(vid, RectI{40, 40, 560, 400});
        rig.comp.setViewServerDecorations(vid, false);
        rig.comp.moveViewToWorkspace(vid, workspaces[i]);
    }
    rig.comp.activateWorkspace(workspaces[0]);

    rig.comp.setWorkspaceOverview3D(true);
    QVERIFY(rig.comp.isWorkspaceOverview3DActive());
    QCOMPARE(rig.comp.workspaceStream().mode, WorkspaceStreamMode::Overview3D);

    QCOMPARE(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage wallImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, wallImg));
    QCOMPARE(wallImg.size(), QSize(640, 480));
    QVERIFY(rig.renderer.activeDepthAttachmentCount() >= std::size_t{1});

    const OutputHot* const oh = rig.comp.outputs().hot(rig.outId);
    QVERIFY(oh != nullptr);
    std::vector<WorkspaceCubeFace> faces;
    rig.comp.workspaceStream().computeOverview3DFaces(workspaces, workspaces[0], oh->logicalGeometry, faces);
    QCOMPARE(faces.size(), std::size_t{4});
    // Active workspace receives positive depth emphasis ahead of inactive tiles.
    QVERIFY(faces[0].transform.translateZ > faces[1].transform.translateZ + 30.0f);

    struct TileCheck
    {
        std::size_t idx;
        bool (*pred)(const QColor&);
        const char* label;
    };
    const std::array<TileCheck, 4> checks{{
        {0, &isPredominantlyRed, "ws0-red"},
        {1, &isPredominantlyGreen, "ws1-green"},
        {2, &isPredominantlyBlue, "ws2-blue"},
        {3, &isPredominantlyYellow, "ws3-yellow"},
    }};
    for (const TileCheck& tc : checks) {
        double px = 0.0;
        double py = 0.0;
        QVERIFY(faces[tc.idx].transform.projectPoint(
            faces[tc.idx].logicalBounds, faces[tc.idx].logicalBounds.x + faces[tc.idx].logicalBounds.width * 0.5,
            faces[tc.idx].logicalBounds.y + faces[tc.idx].logicalBounds.height * 0.5, px, py));
        const int ix = std::clamp(static_cast<int>(std::lround(px)), 0, wallImg.width() - 1);
        const int iy = std::clamp(static_cast<int>(std::lround(py)), 0, wallImg.height() - 1);
        const QColor c = wallImg.pixelColor(ix, iy);
        QVERIFY2(tc.pred(c),
                 qPrintable(QStringLiteral("Wall tile %1 at (%2,%3) color=%4")
                                .arg(QString::fromLatin1(tc.label))
                                .arg(ix)
                                .arg(iy)
                                .arg(c.name())));

        WorkspaceId hitWs;
        double lx = 0.0;
        double ly = 0.0;
        QVERIFY(rig.comp.hitTestWorkspaceStream3D(px, py, hitWs, lx, ly));
        QCOMPARE(hitWs, workspaces[tc.idx]);
        QVERIFY(lx >= 0.0 && lx <= 640.0 && ly >= 0.0 && ly <= 480.0);
    }

    // Rotate Overview3D wall to yaw = 20 deg so overlapping cards test back-to-front blending without corner clipping.
    rig.comp.beginWorkspaceCubeDrag(320.0, 240.0);
    // Drag left by ~57 px (0.35 deg/px -> +20 deg yaw).
    rig.comp.updateWorkspaceCubeDrag(263.0, 240.0);
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage rotWallImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, rotWallImg));
    QCOMPARE(rotWallImg.size(), QSize(640, 480));
    std::vector<WorkspaceCubeFace> rotFaces;
    rig.comp.workspaceStream().computeOverview3DFaces(workspaces, workspaces[0], oh->logicalGeometry, rotFaces);
    QCOMPARE(rotFaces.size(), std::size_t{4});
    for (const TileCheck& tc : checks) {
        double px = 0.0;
        double py = 0.0;
        QVERIFY(rotFaces[tc.idx].transform.projectPoint(
            rotFaces[tc.idx].logicalBounds,
            rotFaces[tc.idx].logicalBounds.x + rotFaces[tc.idx].logicalBounds.width * 0.5,
            rotFaces[tc.idx].logicalBounds.y + rotFaces[tc.idx].logicalBounds.height * 0.5, px, py));
        const int ix = std::clamp(static_cast<int>(std::lround(px)), 0, rotWallImg.width() - 1);
        const int iy = std::clamp(static_cast<int>(std::lround(py)), 0, rotWallImg.height() - 1);
        QVERIFY2(tc.pred(rotWallImg.pixelColor(ix, iy)),
                 qPrintable(QStringLiteral("Rotated Overview3D tile %1 at (%2,%3) color=%4")
                                .arg(QString::fromLatin1(tc.label))
                                .arg(ix)
                                .arg(iy)
                                .arg(rotWallImg.pixelColor(ix, iy).name())));
    }
    // Reset drag back to yaw = 0 before click test below.
    rig.comp.updateWorkspaceCubeDrag(320.0, 240.0);
    rig.comp.endWorkspaceCubeDrag();

    // Click workspace 2's tilted wall tile and verify activation and overview exit.
    double ws2X = 0.0;
    double ws2Y = 0.0;
    QVERIFY(faces[2].transform.projectPoint(
        faces[2].logicalBounds, faces[2].logicalBounds.x + faces[2].logicalBounds.width * 0.5,
        faces[2].logicalBounds.y + faces[2].logicalBounds.height * 0.5, ws2X, ws2Y));
    QVERIFY(rig.comp.handleWorkspaceStream3DClick(ws2X, ws2Y));
    QCOMPARE(rig.comp.activeWorkspace(), workspaces[2]);
    QVERIFY(!rig.comp.isWorkspaceOverview3DActive());

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14Transform3DCube::shaderPackComposabilityWithTransform3D()
{
    CubeRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480, /*attachSurfaceCtrl=*/true));
    QVERIFY2(rig.waitForSurfacePack(QStringLiteral("border")), "Failed to bake surface border shader pack");
    rig.comp.setBackgroundColor({0.05f, 0.05f, 0.05f, 1.0f});

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    QVERIFY(client.createWindow(rig.comp, win, 320, 240, 0xFF182448u, "Decorated 3D Window"));

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    const RectI viewGeom{160, 120, 320, 240};
    rig.comp.setViewGeometry(vid, viewGeom);
    rig.comp.setViewServerDecorations(vid, false);
    rig.comp.focusView(vid);

    PhosphorSurfaceShaders::DecorationProfile prof;
    prof.chain = QStringList{QStringLiteral("border")};
    QVariantMap bp;
    bp.insert(QStringLiteral("borderWidth"), 8);
    bp.insert(QStringLiteral("cornerRadius"), 0);
    bp.insert(QStringLiteral("activeColor"), QStringLiteral("#ff00ff00"));
    bp.insert(QStringLiteral("useThemeNeutral"), false);
    bp.insert(QStringLiteral("useSystemAccent"), false);
    prof.parameters = QVariantMap{{QStringLiteral("border"), bp}};
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setBaseline(prof);
    rig.surfaceCtrl.setDecorationTree(tree);

    Transform3DState tr;
    tr.view = vid;
    tr.active = true;
    tr.rotateYDeg = 35.0f;
    tr.cameraDistancePx = 900.0f;
    tr.backfaceCull = true;
    rig.comp.setViewTransform3D(vid, tr);

    // Frame 1: Tier 2 offscreen border composite emitted as Quad3D.
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});
    QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::OffscreenChain);
    QVERIFY(rig.renderer.activeDepthAttachmentCount() >= std::size_t{1});

    QImage img1;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img1));
    QVERIFY2(
        isDarkBlueInterior(img1.pixelColor(320, 240)),
        qPrintable(
            QStringLiteral("Expected dark blue interior at center, got %1").arg(img1.pixelColor(320, 240).name())));
    const int greenBorderPx1 = countPixelsMatching(img1, isBrightGreenBorder);
    QVERIFY2(greenBorderPx1 > 1000,
             qPrintable(QStringLiteral("Expected bright green GLSL border pixels, got %1").arg(greenBorderPx1)));

    // Verify the left tilted edge of the decorated window is taller than the right tilted edge.
    const auto isDecoratedWindowPx = [](const QColor& c) {
        return isBrightGreenBorder(c) || isDarkBlueInterior(c);
    };
    const int leftSpan = columnSpanMatching(img1, 220, isDecoratedWindowPx);
    const int rightSpan = columnSpanMatching(img1, 420, isDecoratedWindowPx);
    QVERIFY2(leftSpan > rightSpan + 20,
             qPrintable(QStringLiteral("Expected 3D perspective on decorated window: left=%1 right=%2")
                            .arg(leftSpan)
                            .arg(rightSpan)));

    // Frame 2: Re-tilt to exercise the cached static composite -> Quad3D fast path.
    const std::uint64_t hitsBefore = rig.surfaceCtrl.staticCompositeCacheHits();
    tr.rotateYDeg = 22.0f;
    rig.comp.setViewTransform3D(vid, tr);
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true), std::uint32_t{1});
    QVERIFY2(rig.surfaceCtrl.staticCompositeCacheHits() > hitsBefore,
             qPrintable(QStringLiteral("Expected static composite cache hit: before=%1 after=%2")
                            .arg(hitsBefore)
                            .arg(rig.surfaceCtrl.staticCompositeCacheHits())));
    QImage img2;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img2));
    QVERIFY(isDarkBlueInterior(img2.pixelColor(320, 240)));
    QVERIFY(countPixelsMatching(img2, isBrightGreenBorder) > 1000);

    const int leftSpan2 = columnSpanMatching(img2, 220, isDecoratedWindowPx);
    const int rightSpan2 = columnSpanMatching(img2, 420, isDecoratedWindowPx);
    QVERIFY2(leftSpan2 > rightSpan2 + 10,
             qPrintable(QStringLiteral("Expected 3D perspective on cached composite: left=%1 right=%2")
                            .arg(leftSpan2)
                            .arg(rightSpan2)));

    // Frame 3: Verify Transform3DState::opacity modulates the decorated 3D quad.
    const QColor opaqueCenter = img2.pixelColor(320, 240);
    tr.opacity = 0.5f;
    rig.comp.setViewTransform3D(vid, tr);
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 48, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage img3;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img3));
    const QColor halfOpaqueCenter = img3.pixelColor(320, 240);
    QVERIFY2(halfOpaqueCenter.blue() < opaqueCenter.blue() - 10,
             qPrintable(QStringLiteral("Expected tr3d.opacity=0.5 to dim center blue channel: opaque=%1 half=%2")
                            .arg(opaqueCenter.blue())
                            .arg(halfOpaqueCenter.blue())));

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14Transform3DCube::overlappingTranslucent3DViewsDoNotClipRear()
{
    CubeRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    rig.comp.setBackgroundColor({0.04f, 0.04f, 0.04f, 1.0f});

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window frontWin;
    ShmClient::Window rearWin;
    auto winsGuard = qScopeGuard([&]() {
        client.destroyWindow(frontWin);
        client.destroyWindow(rearWin);
    });

    // Create the front ARGB window first (lower in stack so it draws BEFORE rearWin, exercising depth writes)
    // with a 40px fully transparent outer margin and an opaque green inner core.
    QVERIFY(client.createWindow(rig.comp, frontWin, 280, 200, 0x00000000u, "Front Transparent Margin"));
    {
        auto* px = static_cast<std::uint32_t*>(frontWin.shmMem);
        for (int y = 40; y < 160; ++y) {
            for (int x = 40; x < 240; ++x) {
                px[y * 280 + x] = 0xFF20D640u;
            }
        }
        wl_surface_attach(frontWin.surface, frontWin.buffer, 0, 0);
        wl_surface_damage_buffer(frontWin.surface, 0, 0, 280, 200);
        wl_surface_commit(frontWin.surface);
        client.pump(rig.comp);
    }

    QVERIFY(client.createWindow(rig.comp, rearWin, 420, 320, 0xFFE63030u, "Rear Red View", /*opaqueRegion=*/true));
    QCOMPARE(rig.comp.views().size(), std::size_t{2});
    const ViewId frontVid = rig.comp.views().ids()[0];
    const ViewId rearVid = rig.comp.views().ids()[1];

    rig.comp.setViewGeometry(frontVid, RectI{180, 140, 280, 200});
    rig.comp.setViewServerDecorations(frontVid, false);
    rig.comp.setViewGeometry(rearVid, RectI{110, 80, 420, 320});
    rig.comp.setViewServerDecorations(rearVid, false);

    // Front translucent view sits ahead in Z (+60) over rear view (-40).
    Transform3DState frontTr;
    frontTr.view = frontVid;
    frontTr.active = true;
    frontTr.translateZ = 60.0f;
    frontTr.rotateYDeg = 10.0f;
    frontTr.cameraDistancePx = 1000.0f;
    rig.comp.setViewTransform3D(frontVid, frontTr);

    Transform3DState rearTr;
    rearTr.view = rearVid;
    rearTr.active = true;
    rearTr.translateZ = -40.0f;
    rearTr.rotateYDeg = 10.0f;
    rearTr.cameraDistancePx = 1000.0f;
    rig.comp.setViewTransform3D(rearVid, rearTr);

    QCOMPARE(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage img;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
    QCOMPARE(img.size(), QSize(640, 480));

    // A point inside frontWin's transparent outer margin (local x=15, y=100 -> global x=195, y=240)
    // must show the rear red view cleanly without being clipped by frontWin's transparent pixels.
    double marginProjX = 0.0;
    double marginProjY = 0.0;
    QVERIFY(frontTr.projectPoint(RectI{180, 140, 280, 200}, 195.0, 240.0, marginProjX, marginProjY));
    const int mx = std::clamp(static_cast<int>(std::lround(marginProjX)), 0, img.width() - 1);
    const int my = std::clamp(static_cast<int>(std::lround(marginProjY)), 0, img.height() - 1);
    const QColor marginColor = img.pixelColor(mx, my);
    QVERIFY2(isPredominantlyRed(marginColor),
             qPrintable(QStringLiteral("Transparent 3D margin clipped rear red view at (%1,%2): got %3")
                            .arg(mx)
                            .arg(my)
                            .arg(marginColor.name())));

    // Now raise frontWin above rearWin in stacking order and verify both green core and red margin render cleanly.
    rig.comp.raiseView(frontVid);
    QCOMPARE(rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true), std::uint32_t{1});
    QImage stackedImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, stackedImg));
    QVERIFY2(
        isPredominantlyGreen(stackedImg.pixelColor(320, 240)),
        qPrintable(
            QStringLiteral("Expected green front core at center, got %1").arg(stackedImg.pixelColor(320, 240).name())));
    QVERIFY2(isPredominantlyRed(stackedImg.pixelColor(mx, my)),
             qPrintable(QStringLiteral("Expected red rear view through transparent margin, got %1")
                            .arg(stackedImg.pixelColor(mx, my).name())));

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

int main(int argc, char** argv)
{
    ScopedTestEnv env;
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase14Transform3DCube tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase14_transform3d_cube.moc"
