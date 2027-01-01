// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/DecorationStyle.h>
#include <core/Effects.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <gpu/ShaderParamDecode.h>
#include <gpu/SurfaceDecorationController.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <PhosphorSurface/DecorationProfile.h>
#include <PhosphorSurface/DecorationProfileTree.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTransform>
#include <QVariantMap>
#include <QtPlugin>
#include <QtTest>

#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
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
    spec.hdrCapable = true;
    return spec;
}

int createShmFile(std::size_t bytes)
{
    char tmpl[] = "/tmp/phosphor-p12-surf-XXXXXX";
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
        int closeCount = 0;

        static void onXdgConfigure(void* data, xdg_surface* xs, std::uint32_t serial)
        {
            auto* w = static_cast<Window*>(data);
            w->lastConfigureSerial = serial;
            xdg_surface_ack_configure(xs, serial);
        }
        static void onToplevelConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
        {
        }
        static void onToplevelClose(void* data, xdg_toplevel*)
        {
            auto* w = static_cast<Window*>(data);
            ++w->closeCount;
        }
    };

    bool createWindow(Compositor& comp, Window& out, std::int32_t w, std::int32_t h, std::uint32_t argbPixel,
                      const char* title = "Test Window")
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
        out.buffer = wl_shm_pool_create_buffer(out.pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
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

struct TestRig
{
    ScopedTestEnv env;
    Compositor comp;
    GpuDevice gpu;
    Renderer renderer;
    SurfaceDecorationController surfaceCtrl;
    OutputId outId;
    bool initialized = false;

    bool init(std::int32_t w = 640, std::int32_t h = 480, bool enableValidation = false)
    {
        if (!comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(w, h)}))) {
            return false;
        }
        if (!gpu.initVulkan(enableValidation, /*preferSoftware=*/true)) {
            return false;
        }
        if (!renderer.init(&gpu)) {
            return false;
        }
        renderer.attachCompositor(comp);
        for (const OutputId oid : comp.outputs().ids()) {
            if (const OutputHot* const oh = comp.outputs().hot(oid)) {
                outId = oid;
                renderer.onOutputAdded(oid, oh->pixelWidth, oh->pixelHeight);
                break;
            }
        }
        surfaceCtrl.attach(comp, renderer);
        surfaceCtrl.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR));
        initialized = outId.isValid();
        return initialized;
    }

    ~TestRig()
    {
        surfaceCtrl.detach();
        renderer.detachCompositor(comp);
        renderer.shutdown();
        gpu.shutdown();
        comp.shutdown();
    }

    bool waitForPackBaked(const QString& packId, int timeoutMs = 15000)
    {
        const std::uint64_t progId = surfaceCtrl.requestBakePack(packId);
        if (progId == 0) {
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto prog = renderer.shaderBaker().lookup(progId);
            if (prog && prog->state == ShaderBakeState::Ready) {
                return true;
            }
            if (prog && prog->state == ShaderBakeState::Failed) {
                qWarning("Surface pack '%s' failed to bake: %s", qUtf8Printable(packId), qUtf8Printable(prog->error));
                return false;
            }
            QTest::qSleep(10);
        }
        return false;
    }
};

} // namespace

class Phase12SurfaceDecorationsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void bakeAllBundledSurfacePacksOffMainThread();
    void designLanguageSsdTitlebarChromeAndInteractions();
    void phosphorWindowChromeUrgentButtonsAndIntegratedTabs();
    void singlePackAndPaddedOuterCanvasAndFrozenCloseGhost();
    void dualKawaseBackdropBlurTiledStaticAndFloatingLive();
    void multiPackChainAndLeadingStaticPrefixCacheAndPausedTime();
    void aSecondPlanOfAFrameShowsTheSameTime();
    void aTiltedDecoratedWindowHidesAFartherOne_data();
    void aTiltedDecoratedWindowHidesAFartherOne();
    void scrollTabIndicatorsBarAndChipsModesAndClickHitTest();
    void unchangedFrameResolvesNoDecorationChain();
    void unchangedFrameTranslatesNoStageParams();
    void shaderParamBlockDecodesTranslatedMapOnce();
    void aDecorationKeepsTheColorsOfAnHdrWindow_data();
    void aDecorationKeepsTheColorsOfAnHdrWindow();
    void glassShowsTheSameBackdropOnAnHdrOutput_data();
    void glassShowsTheSameBackdropOnAnHdrOutput();
    void glassFollowsTheBrightnessOfTheOutput();
    void aBorderLetsNothingThroughAtItsInnerEdge_data();
    void aBorderLetsNothingThroughAtItsInnerEdge();
    void aCaptureKeepsTheHueOfAnHdrWallpaperBehindGlass();
    void aDecoratedHdrWindowKeepsItsColorsWhenItCloses();
    void aHighlightIsAsBrightInEachPlaceOfAChain_data();
    void aHighlightIsAsBrightInEachPlaceOfAChain();
};

void Phase12SurfaceDecorationsTest::aDecorationKeepsTheColorsOfAnHdrWindow_data()
{
    QTest::addColumn<QStringList>("chain");
    QTest::addColumn<bool>("isTilted");
    QTest::addColumn<bool>("hdr");
    for (const bool hdr : {false, true}) {
        const char* const output = hdr ? "HDR" : "SDR";
        QTest::addRow("on the main pass, %s", output) << QStringList{QStringLiteral("border-rgb")} << false << hdr;
        QTest::addRow("static, %s", output) << QStringList{QStringLiteral("border-gradient")} << false << hdr;
        QTest::addRow("static and tilted, %s", output) << QStringList{QStringLiteral("border-gradient")} << true << hdr;
        QTest::addRow("two stages, %s", output)
            << QStringList{QStringLiteral("border-gradient"), QStringLiteral("border-sweep")} << false << hdr;
    }
}

void Phase12SurfaceDecorationsTest::aDecorationKeepsTheColorsOfAnHdrWindow()
{
    QFETCH(const QStringList, chain);
    QFETCH(const bool, isTilted);
    QFETCH(const bool, hdr);
    TestRig rig;
    QVERIFY(rig.init(640, 480, /*enableValidation=*/true));
    QVERIFY(rig.comp.setOutputHdr(rig.outId, hdr));
    for (const QString& pack : chain) {
        QVERIFY(rig.waitForPackBaked(pack));
    }
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    ShmClient::Window win;
    const auto cleanup = qScopeGuard([&] {
        client.destroyWindow(win);
        client.disconnect();
    });
    // An orange that is brighter than the white of SDR.
    QVERIFY(client.createWindow(rig.comp, win, 240, 200, 0xFFB08860u));
    const ViewId view = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(view, RectI{80, 80, 240, 200});
    rig.comp.setViewServerDecorations(view, false);
    for (const SurfaceId id : rig.comp.surfaces().ids()) {
        rig.comp.surfaces().hot(id)->committed.hasColorDescription = true;
        rig.comp.surfaces().hot(id)->committed.colorDescription =
            makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    }
    std::uint32_t ms = 0;
    const auto shown = [&] {
        QImage image;
        return rig.renderer.renderFrame(rig.comp, ms += 16, /*forceRenderAll=*/true) >= 1u
                && rig.renderer.captureOutput(rig.comp, rig.outId, image)
            ? image.pixelColor(200, 180)
            : QColor();
    };
    const QColor rest = shown();
    PhosphorSurfaceShaders::DecorationProfile profile;
    profile.chain = chain;
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window"), profile);
    rig.surfaceCtrl.setDecorationTree(tree);
    if (isTilted) {
        Transform3DState tilt;
        tilt.view = view;
        tilt.active = true;
        tilt.rotateYDeg = 20.0f;
        rig.comp.setViewTransform3D(view, tilt);
    }
    // The first frame fills the cache of the static stages, and the next ones read it.
    for (int frame = 0; frame < 3; ++frame) {
        const std::uint64_t before = rig.surfaceCtrl.augmentedChainCount();
        const QColor now = shown();
        QCOMPARE_GT(rig.surfaceCtrl.augmentedChainCount(), before);
        QVERIFY2(
            std::abs(now.red() - rest.red()) <= 2 && std::abs(now.green() - rest.green()) <= 2
                && std::abs(now.blue() - rest.blue()) <= 2,
            qPrintable(QStringLiteral("frame %1: %2, without the pack %3").arg(frame).arg(now.name(), rest.name())));
    }
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void Phase12SurfaceDecorationsTest::glassShowsTheSameBackdropOnAnHdrOutput_data()
{
    QTest::addColumn<QString>("pack");
    QTest::addColumn<bool>("floating");
    for (const QString& pack : {QStringLiteral("blur"), QStringLiteral("frosted-glass"), QStringLiteral("glass"),
                                QStringLiteral("phosphor-glass"), QStringLiteral("rippled-glass")}) {
        QTest::addRow("%s, tiled", qPrintable(pack)) << pack << false;
        QTest::addRow("%s, floating", qPrintable(pack)) << pack << true;
    }
}

void Phase12SurfaceDecorationsTest::glassShowsTheSameBackdropOnAnHdrOutput()
{
    QFETCH(const QString, pack);
    QFETCH(const bool, floating);
    TestRig rig;
    QVERIFY(rig.init(640, 480, /*enableValidation=*/true));
    QVERIFY(rig.waitForPackBaked(pack));
    PhosphorSurfaceShaders::DecorationProfile profile;
    profile.chain = QStringList{pack};
    // The grain of a pixel comes from a hash that magnifies a rounding error. The test compares the backdrop.
    profile.parameters = QVariantMap{{pack, QVariantMap{{QStringLiteral("noiseStrength"), 0.0}}}};
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window"), profile);
    rig.surfaceCtrl.setDecorationTree(tree);
    const NodeId wall = rig.comp.scene().createNode(NodeKind::Rect, rig.comp.layerRoot(0), "test-wallpaper");
    rig.comp.scene().setGeometry(wall, RectI{0, 0, 640, 480});
    rig.comp.scene().setColor(wall, {0.6f, 0.4f, 0.2f, 1.0f});
    rig.comp.scene().setOpaque(wall, true);
    rig.comp.scene().setEnabled(wall, true);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    ShmClient::Window win;
    const auto cleanup = qScopeGuard([&] {
        client.destroyWindow(win);
        client.disconnect();
    });
    QVERIFY(client.createWindow(rig.comp, win, 240, 200, 0x40101010u));
    const ViewId view = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(view, RectI{80, 80, 240, 200});
    rig.comp.setViewFloating(view, floating);
    rig.comp.setViewServerDecorations(view, false);
    std::array<QColor, 2> shown;
    std::uint32_t ms = 0;
    for (const bool hdr : {false, true}) {
        QVERIFY(rig.comp.setOutputHdr(rig.outId, hdr));
        QVERIFY(rig.renderer.renderFrame(rig.comp, ms += 16, /*forceRenderAll=*/true) >= 1u);
        // A capture of the screen is sRGB on each output.
        QImage image(640, 480, QImage::Format_RGBA8888);
        const ImageCaptureHooks& hooks = rig.comp.imageCaptureHooks();
        QVERIFY(hooks.captureOutputRgba(hooks.userData, rig.outId, /*paintCursors=*/false, image.bits(), 640, 480,
                                        static_cast<int>(image.bytesPerLine())));
        shown[hdr ? 1 : 0] = image.pixelColor(200, 180);
    }
    QVERIFY2(std::abs(shown[0].red() - shown[1].red()) <= 3 && std::abs(shown[0].green() - shown[1].green()) <= 3
                 && std::abs(shown[0].blue() - shown[1].blue()) <= 3,
             qPrintable(QStringLiteral("SDR %1, HDR %2").arg(shown[0].name(), shown[1].name())));
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void Phase12SurfaceDecorationsTest::aBorderLetsNothingThroughAtItsInnerEdge_data()
{
    QTest::addColumn<QString>("pack");
    for (const QString& pack : {QStringLiteral("border"), QStringLiteral("border-double")}) {
        QTest::newRow(qPrintable(pack)) << pack;
    }
}

/// A red border is around a blue window on a green desktop. No pixel inside the outer edge shows green.
void Phase12SurfaceDecorationsTest::aBorderLetsNothingThroughAtItsInnerEdge()
{
    QFETCH(const QString, pack);
    TestRig rig;
    QVERIFY(rig.init(320, 240, /*enableValidation=*/true));
    QVERIFY(rig.waitForPackBaked(pack));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("glow")));
    const QString red = QStringLiteral("#ffff0000");
    PhosphorSurfaceShaders::DecorationProfile profile;
    // With a second pack, the chain draws the window in a shader.
    profile.chain = QStringList{pack, QStringLiteral("glow")};
    profile.parameters = QVariantMap{
        {QStringLiteral("glow"), QVariantMap{{QStringLiteral("glowStrength"), 0.0}}},
        {pack,
         QVariantMap{{QStringLiteral("cornerRadius"), 20},
                     {QStringLiteral("borderWidth"), 6},
                     {QStringLiteral("useSystemAccent"), false},
                     {QStringLiteral("activeColor"), red},
                     {QStringLiteral("inactiveColor"), red},
                     {QStringLiteral("outerWidth"), 0},
                     {QStringLiteral("gapWidth"), 1},
                     {QStringLiteral("innerWidth"), 5},
                     {QStringLiteral("colorA"), red},
                     {QStringLiteral("colorB"), red}}},
    };
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window"), profile);
    rig.surfaceCtrl.setDecorationTree(tree);
    rig.comp.setBackgroundColor({0.0f, 1.0f, 0.0f, 1.0f});
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    ShmClient::Window win;
    const auto cleanup = qScopeGuard([&] {
        client.destroyWindow(win);
        client.disconnect();
    });
    QVERIFY(client.createWindow(rig.comp, win, 160, 120, 0xFF0000FFu));
    const ViewId view = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(view, false);
    rig.comp.setViewGeometry(view, RectI{80, 60, 160, 120});
    rig.comp.focusView(view);
    QImage image;
    std::uint32_t ms = 0;
    // The line of a window that gets the focus fades to its full color.
    const auto isFullRed = [&] {
        return rig.renderer.renderFrame(rig.comp, ms += 16, /*forceRenderAll=*/true) != 0
            && rig.renderer.captureOutput(rig.comp, rig.outId, image) && image.pixelColor(83, 120) == QColor(255, 0, 0);
    };
    QTRY_VERIFY(isFullRed());
    QCOMPARE(image.pixelColor(160, 120), QColor(0, 0, 255));
    for (int y = 62; y < 178; ++y) {
        for (int x = 82; x < 238; ++x) {
            // The outer edge has a radius of 26.
            const double dx = std::max({0.0, 80.0 + 26.0 - (x + 0.5), x + 0.5 - (240.0 - 26.0)});
            const double dy = std::max({0.0, 60.0 + 26.0 - (y + 0.5), y + 0.5 - (180.0 - 26.0)});
            if (std::hypot(dx, dy) > 23.5) {
                continue;
            }
            const QColor seen = image.pixelColor(x, y);
            QVERIFY2(seen.green() <= 6, qPrintable(QStringLiteral("%1, %2: %3").arg(x).arg(y).arg(seen.name())));
        }
    }
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void Phase12SurfaceDecorationsTest::glassFollowsTheBrightnessOfTheOutput()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480, /*enableValidation=*/true));
    QVERIFY(rig.comp.setOutputHdr(rig.outId, true));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("frosted-glass")));
    PhosphorSurfaceShaders::DecorationProfile profile;
    profile.chain = QStringList{QStringLiteral("frosted-glass")};
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window"), profile);
    rig.surfaceCtrl.setDecorationTree(tree);
    const NodeId wall = rig.comp.scene().createNode(NodeKind::Rect, rig.comp.layerRoot(0), "test-wallpaper");
    rig.comp.scene().setGeometry(wall, RectI{0, 0, 640, 480});
    rig.comp.scene().setColor(wall, {0.6f, 0.4f, 0.2f, 1.0f});
    rig.comp.scene().setEnabled(wall, true);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    ShmClient::Window win;
    const auto cleanup = qScopeGuard([&] {
        client.destroyWindow(win);
        client.disconnect();
    });
    QVERIFY(client.createWindow(rig.comp, win, 240, 200, 0x40101010u));
    const ViewId view = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(view, RectI{80, 80, 240, 200});
    rig.comp.setViewServerDecorations(view, false);
    std::uint32_t ms = 0;
    const auto rebuildsOfFrame = [&] {
        const std::uint64_t before = rig.renderer.stats().staticBlurCacheRebuilds;
        rig.renderer.renderFrame(rig.comp, ms += 16, /*forceRenderAll=*/true);
        return rig.renderer.stats().staticBlurCacheRebuilds - before;
    };
    const auto shown = [&] {
        QImage image;
        return rig.renderer.captureOutput(rig.comp, rig.outId, image) ? image.pixelColor(200, 180) : QColor();
    };
    QCOMPARE(rebuildsOfFrame(), std::uint64_t{1});
    const QColor dim = shown();
    QCOMPARE(rebuildsOfFrame(), std::uint64_t{0});
    QVERIFY(rig.comp.setOutputSdrBrightness(rig.outId, 400.0f));
    QCOMPARE(rebuildsOfFrame(), std::uint64_t{1});
    const QColor bright = shown();
    QVERIFY2(bright.red() > dim.red() + 5 && bright.green() > dim.green() + 5,
             qPrintable(QStringLiteral("%1, then %2").arg(dim.name(), bright.name())));
    // The glass looks the same as on an output that had this brightness from the start.
    rig.comp.markStaticBackdropDirty();
    rebuildsOfFrame();
    QCOMPARE(shown(), bright);
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void Phase12SurfaceDecorationsTest::aCaptureKeepsTheHueOfAnHdrWallpaperBehindGlass()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480, /*enableValidation=*/true));
    QVERIFY(rig.comp.setOutputHdr(rig.outId, true));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("blur")));
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    std::array<ShmClient::Window, 2> windows;
    const auto cleanup = qScopeGuard([&] {
        for (ShmClient::Window& win : windows) {
            client.destroyWindow(win);
        }
        client.disconnect();
    });
    // The surface of the first window takes the place of a wallpaper. In PQ, its red is about 800 nits.
    QVERIFY(client.createWindow(rig.comp, windows[0], 640, 480, 0xFFC0A060u));
    const SurfaceId wallpaper = rig.comp.surfaces().ids().front();
    SurfaceHot* const sh = rig.comp.surfaces().hot(wallpaper);
    sh->committed.hasColorDescription = true;
    sh->committed.colorDescription = makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    QVERIFY(rig.comp.scene().reparent(sh->containerNode, rig.comp.layerRoot(0)));
    rig.comp.scene().setGeometry(sh->containerNode, RectI{0, 0, 640, 480});
    const ViewId wallpaperView = rig.comp.views().ids().front();
    rig.comp.scene().setEnabled(rig.comp.views().hot(wallpaperView)->viewRootNode, false);

    PhosphorSurfaceShaders::DecorationProfile profile;
    profile.chain = QStringList{QStringLiteral("blur")};
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window"), profile);
    rig.surfaceCtrl.setDecorationTree(tree);
    QVERIFY(client.createWindow(rig.comp, windows[1], 240, 200, 0x10040404u));
    const ViewId view = rig.comp.views().ids().back();
    QVERIFY(view != wallpaperView);
    rig.comp.setViewGeometry(view, RectI{80, 80, 240, 200});
    rig.comp.setViewServerDecorations(view, false);
    std::uint32_t ms = 0;
    const auto shown = [&] {
        QImage image;
        return rig.renderer.renderFrame(rig.comp, ms += 16, /*forceRenderAll=*/true) >= 1u
                && rig.renderer.captureOutput(rig.comp, rig.outId, image)
            ? image.pixelColor(200, 180)
            : QColor();
    };
    shown();

    SnapshotCaptureResult result;
    const std::unique_ptr<QRhiTexture> texture =
        rig.renderer.captureViewPicture(rig.comp, view, /*decorations=*/true, result);
    QVERIFY(texture);
    QCOMPARE(texture->format(), QRhiTexture::RGBA8);
    QRhi* const rhi = rig.gpu.rhi();
    QRhiCommandBuffer* cb = nullptr;
    QCOMPARE(rhi->beginOffscreenFrame(&cb), QRhi::FrameOpSuccess);
    QRhiReadbackResult pixels;
    QRhiResourceUpdateBatch* const batch = rhi->nextResourceUpdateBatch();
    batch->readBackTexture(QRhiReadbackDescription(texture.get()), &pixels);
    cb->resourceUpdate(batch);
    QCOMPARE(rhi->endOffscreenFrame(), QRhi::FrameOpSuccess);
    const QImage image(reinterpret_cast<const uchar*>(pixels.data.constData()), pixels.pixelSize.width(),
                       pixels.pixelSize.height(), QImage::Format_RGBA8888_Premultiplied);
    const QColor picture = image.pixelColor(image.width() / 2, image.height() / 2);
    // Each channel of the wallpaper is above the white of SDR, and a cut at white would make the picture white.
    QVERIFY2(picture.red() > picture.green() + 5 && picture.green() > picture.blue() + 20, qPrintable(picture.name()));

    // A tiled window reads the blur that all of them share. A floating one has buffers of its own, with highlights.
    // The capture has other ones, so the window on the screen keeps them.
    const std::size_t captured = rig.renderer.customShaders().multipassSlotCount();
    QCOMPARE_GT(captured, std::size_t{0});
    rig.comp.setViewFloating(view, true);
    shown();
    const QColor live = shown();
    QCOMPARE(rig.renderer.customShaders().multipassSlotCount(), 2 * captured);
    QVERIFY(rig.renderer.captureViewPicture(rig.comp, view, /*decorations=*/true, result));
    QCOMPARE(rig.renderer.customShaders().multipassSlotCount(), 2 * captured);
    QCOMPARE(shown(), live);
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void Phase12SurfaceDecorationsTest::aDecoratedHdrWindowKeepsItsColorsWhenItCloses()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480, /*enableValidation=*/true));
    QVERIFY(rig.comp.setOutputHdr(rig.outId, true));
    const QString pack = QStringLiteral("border-gradient");
    QVERIFY(rig.waitForPackBaked(pack));
    PhosphorSurfaceShaders::DecorationProfile profile;
    profile.chain = QStringList{pack};
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window"), profile);
    rig.surfaceCtrl.setDecorationTree(tree);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    ShmClient::Window win;
    const auto cleanup = qScopeGuard([&] {
        client.destroyWindow(win);
        client.disconnect();
    });
    QVERIFY(client.createWindow(rig.comp, win, 240, 200, 0xFFB08860u));
    const ViewId view = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(view, RectI{80, 80, 240, 200});
    rig.comp.setViewServerDecorations(view, false);
    for (const SurfaceId id : rig.comp.surfaces().ids()) {
        rig.comp.surfaces().hot(id)->committed.hasColorDescription = true;
        rig.comp.surfaces().hot(id)->committed.colorDescription =
            makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    }
    std::uint64_t nowNs = 1'000'000'000ULL;
    rig.comp.setClockOverrideNs(nowNs);
    EffectsConfig effects = rig.comp.effectsConfig();
    effects.animationsEnabled = true;
    effects.windowAnimMs = 200;
    rig.comp.setEffectsConfig(effects);
    std::uint32_t ms = 0;
    const auto shown = [&] {
        QImage image;
        return rig.renderer.renderFrame(rig.comp, ms += 16, /*forceRenderAll=*/true) >= 1u
                && rig.renderer.captureOutput(rig.comp, rig.outId, image)
            ? image.pixelColor(200, 180)
            : QColor();
    };
    shown();
    const QColor rest = shown();
    const GhostId ghost = rig.comp.spawnCloseGhostIfEligible(view);
    QVERIFY(ghost.isValid());
    QVERIFY(rig.renderer.externalTextureHasWideColors(rig.comp.ghosts().hot(ghost)->snapshotTextureId));
    rig.comp.scene().setEnabled(rig.comp.views().hot(view)->viewRootNode, false);
    const QColor now = shown();
    QVERIFY2(std::abs(now.red() - rest.red()) <= 2 && std::abs(now.green() - rest.green()) <= 2
                 && std::abs(now.blue() - rest.blue()) <= 2,
             qPrintable(QStringLiteral("closing %1, at rest %2").arg(now.name(), rest.name())));
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void Phase12SurfaceDecorationsTest::aHighlightIsAsBrightInEachPlaceOfAChain_data()
{
    QTest::addColumn<QByteArray>("light");
    QTest::newRow("white") << QByteArray("vec3(outputPeak())");
    QTest::newRow("orange") << QByteArray("outputPeak() * vec3(1.0, 0.7, 0.3)");
    QTest::newRow("more than the output can show") << QByteArray("outputPeak() * vec3(1.6, 0.8, 0.2)");
}

void Phase12SurfaceDecorationsTest::aHighlightIsAsBrightInEachPlaceOfAChain()
{
    QFETCH(const QByteArray, light);
    QTemporaryDir packs;
    QVERIFY(packs.isValid());
    QVERIFY(QDir(packs.path()).mkpath(QStringLiteral("light")));
    const auto write = [&](const QString& name, const QByteArray& text) {
        QFile file(packs.filePath(QStringLiteral("light/") + name));
        return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
    };
    QVERIFY(write(QStringLiteral("metadata.json"),
                  R"({"id": "light", "name": "Light", "fragmentShader": "effect.frag", "usesHighlights": true})"));
    QVERIFY(write(QStringLiteral("effect.frag"),
                  "vec4 pSurface(vec2 uv) { return vec4(" + light + ", surfaceTexel(uv).a); }\n"));
    TestRig rig;
    QVERIFY(rig.init(640, 480, /*enableValidation=*/true));
    rig.surfaceCtrl.addPackSearchPath(packs.path());
    QVERIFY(rig.comp.setOutputHdr(rig.outId, true));
    const QString pack = QStringLiteral("light");
    const QString tint = QStringLiteral("opacity-tint");
    QVERIFY(rig.waitForPackBaked(pack));
    QVERIFY(rig.waitForPackBaked(tint));
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    ShmClient::Window win;
    const auto cleanup = qScopeGuard([&] {
        client.destroyWindow(win);
        client.disconnect();
    });
    QVERIFY(client.createWindow(rig.comp, win, 240, 200, 0xFFFFFFFFu));
    const ViewId view = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(view, RectI{80, 80, 240, 200});
    rig.comp.setViewServerDecorations(view, false);
    std::uint32_t ms = 0;
    const auto shown = [&](const QStringList& chain) {
        PhosphorSurfaceShaders::DecorationProfile profile;
        profile.chain = chain;
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        tree.setOverride(QStringLiteral("window"), profile);
        rig.surfaceCtrl.setDecorationTree(tree);
        QImage image;
        for (int frame = 0; frame < 2; ++frame) {
            rig.renderer.renderFrame(rig.comp, ms += 16, /*forceRenderAll=*/true);
        }
        return rig.renderer.captureOutput(rig.comp, rig.outId, image) ? image.pixelColor(200, 180) : QColor();
    };
    const QColor white = shown({tint});
    const QColor last = shown({pack});
    QVERIFY2(last.red() > white.red() + 20,
             qPrintable(QStringLiteral("white %1, light %2").arg(white.name(), last.name())));
    for (const QStringList& chain : {QStringList{pack, tint}, QStringList{pack, tint, tint}}) {
        const QColor first = shown(chain);
        QVERIFY2(std::abs(first.red() - last.red()) <= 2 && std::abs(first.green() - last.green()) <= 2
                     && std::abs(first.blue() - last.blue()) <= 2,
                 qPrintable(QStringLiteral("first %1, last %2").arg(first.name(), last.name())));
    }
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void Phase12SurfaceDecorationsTest::unchangedFrameTranslatesNoStageParams()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480));
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    rig.comp.setDecorationStyle(style);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 200, 140, 0xFF102030u, "A"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids()[0];
    rig.comp.setViewGeometry(vid, RectI{40, 80, 200, 140});
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.focusView(vid);

    QVERIFY(rig.renderer.shaderBaker().waitForIdle());
    std::uint32_t timeMs = 16;
    const auto frame = [&] {
        timeMs += 16;
        QVERIFY(rig.renderer.renderFrame(rig.comp, timeMs, /*forceRenderAll=*/true) >= 1u);
    };
    frame();
    QVERIFY(rig.renderer.shaderBaker().waitForIdle());
    frame();
    frame();

    // The chain of the view has stages, and each stage translated its parameters when the chain resolved.
    const std::uint64_t settled = rig.surfaceCtrl.paramTranslationCount();
    QVERIFY(settled >= 1);
    const std::uint64_t drawsBefore = rig.surfaceCtrl.augmentedChainCount();

    // Rendered frames with no change draw the chain again and translate nothing: the translation builds
    // a QVariantMap and its keys, which was more than 1000 heap allocations in each frame of a session.
    for (int i = 0; i < 20; ++i) {
        frame();
    }
    QVERIFY(rig.surfaceCtrl.augmentedChainCount() > drawsBefore);
    QCOMPARE(rig.surfaceCtrl.paramTranslationCount(), settled);

    // A change of a chain input translates again.
    style.borderWidth = style.borderWidth + 2;
    rig.comp.setDecorationStyle(style);
    frame();
    frame();
    QVERIFY(rig.surfaceCtrl.paramTranslationCount() > settled);
}

void Phase12SurfaceDecorationsTest::shaderParamBlockDecodesTranslatedMapOnce()
{
    QVariantMap translated;
    translated.insert(QStringLiteral("customParams1_x"), 0.5);
    translated.insert(QStringLiteral("customParams3_w"), 7);
    translated.insert(QStringLiteral("customParams8_z"), QStringLiteral("2.25"));
    translated.insert(QStringLiteral("customParams2_y"), QStringLiteral("not a number"));
    translated.insert(QStringLiteral("customParams9_x"), 1.0); // outside the 8 vectors
    translated.insert(QStringLiteral("customColor1"), QColor(255, 0, 0, 255));
    translated.insert(QStringLiteral("customColor16"), QColor(0, 0, 255, 51));
    translated.insert(QStringLiteral("customColor2"), QStringLiteral("no color"));
    translated.insert(QStringLiteral("uTexture1"), QStringLiteral("/tmp/x.png"));

    const ShaderParamBlock block = decodeShaderParamBlock(translated);
    QCOMPARE(block.paramMask, (1u << 0) | (1u << 11) | (1u << 30));
    QCOMPARE(block.colorMask, std::uint16_t{(1u << 0) | (1u << 15)});
    QVERIFY(!block.isEmpty());
    QVERIFY(decodeShaderParamBlock(QVariantMap{}).isEmpty());

    // applyTo writes the given slots only. The other slots keep the value that the caller set.
    CustomShaderDrawData data;
    for (auto& vec : data.customParams) {
        vec = {9.0f, 9.0f, 9.0f, 9.0f};
    }
    for (auto& color : data.customColors) {
        color = {0.25f, 0.25f, 0.25f, 0.25f};
    }
    block.applyTo(data);
    QCOMPARE(data.customParams[0][0], 0.5f);
    QCOMPARE(data.customParams[0][1], 9.0f);
    QCOMPARE(data.customParams[1][1], 9.0f);
    QCOMPARE(data.customParams[2][3], 7.0f);
    QCOMPARE(data.customParams[7][2], 2.25f);
    QCOMPARE(data.customColors[0], (std::array<float, 4>{1.0f, 0.0f, 0.0f, 1.0f}));
    QCOMPARE(data.customColors[1], (std::array<float, 4>{0.25f, 0.25f, 0.25f, 0.25f}));
    QCOMPARE(data.customColors[15][2], 1.0f);
    QCOMPARE(data.customColors[15][3], 0.2f);
}

void Phase12SurfaceDecorationsTest::unchangedFrameResolvesNoDecorationChain()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480));
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    rig.comp.setDecorationStyle(style);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window winA;
    ShmClient::Window winB;
    QVERIFY(client.createWindow(rig.comp, winA, 200, 140, 0xFF102030u, "A"));
    QVERIFY(client.createWindow(rig.comp, winB, 200, 140, 0xFF302010u, "B"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(winA);
        client.destroyWindow(winB);
    });
    QCOMPARE(rig.comp.views().size(), std::size_t{2});
    const ViewId vidA = rig.comp.views().ids()[0];
    const ViewId vidB = rig.comp.views().ids()[1];
    rig.comp.setViewGeometry(vidA, RectI{40, 80, 200, 140});
    rig.comp.setViewGeometry(vidB, RectI{320, 80, 200, 140});
    rig.comp.setViewServerDecorations(vidA, true);
    rig.comp.setViewServerDecorations(vidB, true);
    rig.comp.focusView(vidA);

    // Bake every program, then let the frames settle.
    QVERIFY(rig.renderer.shaderBaker().waitForIdle());
    std::uint32_t timeMs = 16;
    const auto frame = [&](bool force = false) {
        timeMs += 16;
        (void)rig.renderer.renderFrame(rig.comp, timeMs, force);
    };
    frame(true);
    QVERIFY(rig.renderer.shaderBaker().waitForIdle());
    frame(true);
    frame();

    // Frames with no change, with and without a render: the controller resolves no chain.
    const std::uint64_t settled = rig.surfaceCtrl.chainResolveCount();
    QVERIFY(settled >= 2); // both views have a border and shadow chain
    for (int i = 0; i < 20; ++i) {
        frame(i % 5 == 0);
    }
    QVERIFY2(rig.surfaceCtrl.chainResolveCount() == settled,
             qPrintable(QStringLiteral("%1 chain resolves in 20 frames with no change")
                            .arg(rig.surfaceCtrl.chainResolveCount() - settled)));

    // A client commit with new content changes no chain input either.
    std::fill_n(static_cast<std::uint32_t*>(winA.shmMem), 200 * 140, 0xFF405060u);
    wl_surface_attach(winA.surface, winA.buffer, 0, 0);
    wl_surface_damage_buffer(winA.surface, 0, 0, 200, 140);
    wl_surface_commit(winA.surface);
    client.pump(rig.comp);
    frame();
    frame();
    QCOMPARE(rig.surfaceCtrl.chainResolveCount(), settled);

    // Each change of an input resolves the chain again, for the views that it touches.
    std::uint64_t count = settled;
    const auto expectResolves = [&](const char* what, std::uint64_t atLeast) {
        frame(true);
        frame();
        const std::uint64_t now = rig.surfaceCtrl.chainResolveCount();
        QVERIFY2(now >= count + atLeast,
                 qPrintable(QStringLiteral("no chain resolve after: %1").arg(QLatin1String(what))));
        count = now;
        // And the cache holds again afterwards.
        frame();
        frame();
        QVERIFY2(rig.surfaceCtrl.chainResolveCount() == count,
                 qPrintable(QStringLiteral("chain resolves did not settle after: %1").arg(QLatin1String(what))));
    };
    rig.comp.focusView(vidB);
    expectResolves("focus change", 2); // the active border color of both views
    QVERIFY(rig.comp.setViewUrgent(vidA, true));
    expectResolves("urgent", 1);
    QVERIFY(rig.comp.setViewMaximized(vidA, true));
    expectResolves("maximize", 1);
    QVERIFY(rig.comp.setViewMaximized(vidA, false));
    expectResolves("unmaximize", 1);
    rig.comp.setViewFloating(vidA, !rig.comp.views().hot(vidA)->floating);
    expectResolves("floating toggle", 1);
    style.borderWidth = style.borderWidth + 2;
    rig.comp.setDecorationStyle(style);
    expectResolves("decoration style", 2);
    DecorationPalette palette = rig.comp.decorationPalette();
    palette.accent = {16.0f / 255.0f, 224.0f / 255.0f, 64.0f / 255.0f, 1.0f};
    rig.comp.setDecorationPalette(palette);
    expectResolves("theme colors", 2);
    SurfaceDecorationController::ViewRuleOverrides overrides;
    overrides.borderVisible = false;
    rig.surfaceCtrl.setViewRuleOverrides(vidB, overrides);
    expectResolves("rule override", 1);
    rig.surfaceCtrl.clearViewRuleOverrides(vidB);
    expectResolves("rule override cleared", 1);
    QCOMPARE(rig.renderer.shaderBaker().invalidateAll() > 0, true);
    QVERIFY(rig.renderer.shaderBaker().waitForIdle());
    expectResolves("shader re-bake", 2);
    rig.comp.setViewServerDecorations(vidB, false);
    expectResolves("decorations off", 1);
}

void Phase12SurfaceDecorationsTest::bakeAllBundledSurfacePacksOffMainThread()
{
    TestRig rig;
    QVERIFY(rig.init(320, 240));

    const QStringList packIds = rig.surfaceCtrl.availablePackIds();
    QVERIFY2(packIds.size() >= 25,
             qPrintable(QStringLiteral("Expected >= 25 bundled surface packs, found %1").arg(packIds.size())));

    // Verify the 7-pass Dual Kawase packs declare multipass with 7 resolved buffer shaders.
    const QStringList kawasePacks{
        QStringLiteral("blur"),           QStringLiteral("frosted-glass"), QStringLiteral("glass"),
        QStringLiteral("phosphor-glass"), QStringLiteral("rain-glass"),    QStringLiteral("rippled-glass"),
    };
    for (const QString& kp : kawasePacks) {
        QVERIFY2(rig.surfaceCtrl.registry().hasEffect(kp), qPrintable(QStringLiteral("Missing pack %1").arg(kp)));
        const auto eff = rig.surfaceCtrl.registry().effect(kp);
        QVERIFY(eff.isMultipass);
        QVERIFY(eff.needsBackdrop);
        QCOMPARE(eff.bufferShaderPaths.size(), 7);
    }

    const int queued = rig.surfaceCtrl.requestBakeAllPacks();
    QCOMPARE(queued, packIds.size());

    QStringList failures;
    for (const QString& id : packIds) {
        if (!rig.waitForPackBaked(id, 30000)) {
            failures.append(id);
        }
    }
    QVERIFY2(failures.isEmpty(),
             qPrintable(QStringLiteral("Failed to bake surface packs: %1").arg(failures.join(QStringLiteral(", ")))));
    QCOMPARE(rig.renderer.shaderBaker().mainThreadBakeCount(), std::uint64_t{0});
}

void Phase12SurfaceDecorationsTest::designLanguageSsdTitlebarChromeAndInteractions()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480));

    // Verify formal Phosphor Window Chrome defaults (design-language#22) on DecorationStyle.
    DecorationStyle style = rig.comp.decorationStyle();
    QCOMPARE(style.titleBarHeight, 36);
    QCOMPARE(style.resolvedTitleBarHeight(), 36);
    QCOMPARE(style.borderWidth, 1);
    QCOMPARE(style.inactiveBorderWidth, 1);
    QCOMPARE(style.resolvedBorderWidth(/*tiled=*/false, /*active=*/true, /*maximized=*/false), 1);
    QCOMPARE(style.resolvedBorderWidth(/*tiled=*/true, /*active=*/true, /*maximized=*/false), 2);
    QCOMPARE(style.resolvedBorderWidth(/*tiled=*/true, /*active=*/false, /*maximized=*/false), 1);
    QCOMPARE(style.resolvedBorderWidth(/*tiled=*/false, /*active=*/true, /*maximized=*/true), 0);
    QCOMPARE(style.cornerRadii[0], std::uint16_t{14});
    QCOMPARE(style.resolvedCornerRadii(/*tiled=*/false, /*maximized=*/false)[0], std::uint16_t{14});
    QCOMPARE(style.resolvedCornerRadii(/*tiled=*/true, /*maximized=*/false)[0], std::uint16_t{10});
    QCOMPARE(style.resolvedCornerRadii(/*tiled=*/false, /*maximized=*/true)[0], std::uint16_t{0});
    QCOMPARE(style.focusFadeMs, std::uint32_t{160});
    QVERIFY(style.shadowEnabled);
    QVERIFY(style.resolvedShadowEnabled(/*tiled=*/false, /*maximized=*/false));
    QVERIFY(!style.resolvedShadowEnabled(/*tiled=*/true, /*maximized=*/false));
    QVERIFY(!style.resolvedShadowEnabled(/*tiled=*/false, /*maximized=*/true));

    style.compact = true;
    QCOMPARE(style.resolvedTitleBarHeight(), 30);
    style.compact = false;
    style.enabled = true;
    rig.comp.setDecorationStyle(style);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 300, 180, 0xFF102030u,
                                "Phosphor Surface Chrome Verification Title That Elides Cleanly"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{120, 100, 300, 180});
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.focusView(vid);

    // Attach a 16x16 solid bright magenta xdg_toplevel_icon_v1 buffer.
    QImage iconImg(16, 16, QImage::Format_ARGB32_Premultiplied);
    iconImg.fill(QColor(0xFF, 0x20, 0xE0, 0xFF));
    ToplevelIconBufferEntry iconBuf;
    iconBuf.width = 16;
    iconBuf.height = 16;
    iconBuf.stride = 16 * 4;
    iconBuf.shmFormat = WL_SHM_FORMAT_ARGB8888;
    iconBuf.scale = 1;
    iconBuf.pixels.resize(16u * 16u * 4u);
    for (int y = 0; y < 16; ++y) {
        std::memcpy(iconBuf.pixels.data() + static_cast<std::size_t>(y) * 64u, iconImg.constScanLine(y), 64u);
    }
    ToplevelIconData iconData;
    iconData.name = "phosphor-test-icon";
    iconData.buffers.push_back(std::move(iconBuf));
    const ViewHot* const initialVh = rig.comp.views().hot(vid);
    QVERIFY(initialVh != nullptr && initialVh->toplevel.isValid());
    rig.comp.setToplevelIcon(initialVh->toplevel, std::move(iconData));
    // The image has its own pixels, because the client can replace the icon while the image is in use.
    const QImage shownIcon = SsdChromeCache::windowIcon(rig.comp, vid, 1.0);
    QCOMPARE(shownIcon.size(), QSize(16, 16));
    QVERIFY(shownIcon.constBits()
            != rig.comp.xdgToplevels().cold(initialVh->toplevel)->icon.buffers.front().pixels.data());

    // Frame 1: rasterizes SSD titlebar once.
    QVERIFY(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true) >= 1u);
    QCOMPARE(rig.surfaceCtrl.chromeCache().titlebarRasterizeCount(), std::uint64_t{1});

    QImage frame1;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, frame1));
    QCOMPARE(frame1.size(), QSize(640, 480));

    // Verify magenta icon pixels appear inside the 36 px title bar (y in [64, 100), x around 120 + 12..28).
    int magentaIconPixels = 0;
    for (int y = 64; y < 100; ++y) {
        for (int x = 126; x < 154; ++x) {
            const QColor c = frame1.pixelColor(x, y);
            if (c.red() > 200 && c.blue() > 180 && c.green() < 80) {
                ++magentaIconPixels;
            }
        }
    }
    QVERIFY2(magentaIconPixels >= 100,
             qPrintable(QStringLiteral("Expected magenta icon pixels, got %1").arg(magentaIconPixels)));

    // Verify bright elided title text pixels appear to the right of the icon.
    int titleTextPixels = 0;
    for (int y = 66; y < 98; ++y) {
        for (int x = 154; x < 310; ++x) {
            const QColor c = frame1.pixelColor(x, y);
            if (c.red() > 100 && c.green() > 120 && c.blue() > 140) {
                ++titleTextPixels;
            }
        }
    }
    QVERIFY2(titleTextPixels >= 20,
             qPrintable(QStringLiteral("Expected title text pixels, got %1").arg(titleTextPixels)));

    // Idle frame: ZERO re-rasterizations when state is unchanged!
    (void)rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true);
    QCOMPARE(rig.surfaceCtrl.chromeCache().titlebarRasterizeCount(), std::uint64_t{1});

    // The title has the font of the shell.
    const auto titleBar = [&rig](std::uint32_t timeMs) {
        QImage frame;
        (void)rig.renderer.renderFrame(rig.comp, timeMs, /*forceRenderAll=*/true);
        return rig.renderer.captureOutput(rig.comp, rig.outId, frame) ? frame.copy(154, 66, 156, 32) : QImage();
    };
    const QImage ownFont = titleBar(33);
    rig.comp.setInterfaceFont("JetBrains Mono");
    const QImage shellFont = titleBar(34);
    QVERIFY(!shellFont.isNull());
    QVERIFY(shellFont != ownFont);
    rig.comp.setInterfaceFont({});
    QCOMPARE(titleBar(35), ownFont);

    // The title has the text size of the shell, also after new settings and colors. The bar keeps its height.
    const std::int32_t barHeight = rig.comp.decorationStyle().resolvedTitleBarHeight();
    const DecorationStyle configured = rig.comp.decorationStyle();
    rig.comp.setInterfaceTextScale(1.15f);
    const QImage larger = titleBar(36);
    const std::uint64_t rasters = rig.surfaceCtrl.chromeCache().titlebarRasterizeCount();
    QCOMPARE(titleBar(36), larger);
    rig.comp.setInterfaceTextScale(1.15f);
    QCOMPARE(titleBar(36), larger);
    QCOMPARE(rig.surfaceCtrl.chromeCache().titlebarRasterizeCount(), rasters);
    QVERIFY(!larger.isNull());
    QVERIFY(larger != ownFont);
    rig.comp.setDecorationStyle(configured);
    QCOMPARE(rig.comp.decorationStyle().textScale, 1.15f);
    QCOMPARE(titleBar(37), larger);
    DecorationPalette palette = rig.comp.decorationPalette();
    const DecorationPalette ownPalette = palette;
    palette.danger = {1.0f, 0.0f, 0.0f, 1.0f};
    rig.comp.setDecorationPalette(palette);
    QCOMPARE(rig.comp.decorationStyle().textScale, 1.15f);
    QCOMPARE(titleBar(38), larger);
    QCOMPARE(rig.comp.decorationStyle().resolvedTitleBarHeight(), barHeight);
    rig.comp.setDecorationPalette(ownPalette);
    rig.comp.setInterfaceTextScale(0.0f);
    QCOMPARE(rig.comp.decorationStyle().textScale, 1.0f);
    QCOMPARE(titleBar(39), ownFont);

    // Verify 160 ms focus fade launch on focus loss when animations are enabled.
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = true;
    rig.comp.setEffectsConfig(fx);
    rig.comp.focusView(ViewId{});
    const ViewHot* vh = rig.comp.views().hot(vid);
    QVERIFY(vh != nullptr);
    QVERIFY(vh->focusFadeActive);
    QCOMPARE(vh->focusFadeTarget, 0.0f);
    // Mid-fade (~80 ms): focusFade is strictly between 0 and 1.
    const std::uint64_t midNs = vh->focusFadeStartNs + 80'000'000ULL;
    (void)rig.comp.advanceEffects(midNs);
    QVERIFY(vh->focusFade > 0.1f && vh->focusFade < 0.9f);
    // Complete fade (>160 ms): settles at 0.0.
    (void)rig.comp.advanceEffects(vh->focusFadeStartNs + 200'000'000ULL);
    QVERIFY(!vh->focusFadeActive);
    QVERIFY(std::abs(vh->focusFade) < 1e-4f);

    // Refocus, settle focus fade, render baseline frame, then verify hover-triggered re-rasterization (+1 exact).
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    rig.comp.focusView(vid);
    QVERIFY(!vh->focusFadeActive);
    (void)rig.renderer.renderFrame(rig.comp, 45, /*forceRenderAll=*/true);
    const std::uint64_t beforeHover = rig.surfaceCtrl.chromeCache().titlebarRasterizeCount();

    const NodeHot* const rootNode = rig.comp.scene().hot(vh->viewRootNode);
    const NodeHot* const closeNode = rig.comp.scene().hot(vh->ssdBtnCloseNode);
    QVERIFY(rootNode != nullptr && closeNode != nullptr);
    const double closeCx = static_cast<double>(rootNode->localGeometry.x + closeNode->localGeometry.x)
        + closeNode->localGeometry.width * 0.5;
    const double closeCy = static_cast<double>(rootNode->localGeometry.y + closeNode->localGeometry.y)
        + closeNode->localGeometry.height * 0.5;

    // Hover over Close button -> sets hoveredSsdButton and re-rasterizes with hover pill.
    rig.comp.injectPointerMotionAbsolute(50, closeCx, closeCy);
    QCOMPARE(vh->hoveredSsdButton, SsdButton::Close);
    (void)rig.renderer.renderFrame(rig.comp, 50, /*forceRenderAll=*/true);
    QCOMPARE(rig.surfaceCtrl.chromeCache().titlebarRasterizeCount(), beforeHover + 1);

    // Press Close -> sets pressedSsdButton, does NOT send close yet; drag off and release -> cancels!
    rig.comp.injectPointerButton(60, 0x110 /* BTN_LEFT */, true);
    QCOMPARE(vh->pressedSsdButton, SsdButton::Close);
    client.pump(rig.comp);
    QCOMPARE(win.closeCount, 0);

    rig.comp.injectPointerMotionAbsolute(65, closeCx - 60.0, closeCy);
    rig.comp.injectPointerButton(70, 0x110 /* BTN_LEFT */, false);
    QCOMPARE(vh->pressedSsdButton, SsdButton::None);
    client.pump(rig.comp);
    QCOMPARE(win.closeCount, 0);

    // Press and release inside Close -> triggers close request!
    rig.comp.injectPointerMotionAbsolute(80, closeCx, closeCy);
    rig.comp.injectPointerButton(85, 0x110 /* BTN_LEFT */, true);
    rig.comp.injectPointerButton(90, 0x110 /* BTN_LEFT */, false);
    client.pump(rig.comp);
    QCOMPARE(win.closeCount, 1);
}

void Phase12SurfaceDecorationsTest::phosphorWindowChromeUrgentButtonsAndIntegratedTabs()
{
    TestRig rig;
    QVERIFY(rig.init(800, 520));

    const DecorationStyle defaultStyle = DecorationStyle::phosphorPreset();
    QCOMPARE(defaultStyle.resolvedTitleBarHeight(), 36);
    QCOMPARE(DecorationStyle::phosphorPreset(/*compactMode=*/true).resolvedTitleBarHeight(), 30);

    // 1. Quiet buttons at rest vs neutral hover on Minimize vs danger hover/press on Close only.
    {
        std::int32_t titleL = 0;
        std::int32_t titleR = 0;
        const SsdButtonLayout layout = computeSsdButtonLayout(360, 36, defaultStyle, titleL, titleR);
        QCOMPARE(layout.size(), std::size_t{3});
        QCOMPARE(layout[0].button, SsdButton::Minimize);
        QCOMPARE(layout[1].button, SsdButton::Maximize);
        QCOMPARE(layout[2].button, SsdButton::Close);
        QCOMPARE(layout[2].localRect.width, 28);
        QCOMPARE(layout[2].localRect.height, 28);
        QCOMPARE(layout[2].localRect.x + layout[2].localRect.width, 360 - 6);

        // Compact 30 px titlebar produces 24 px button targets.
        const DecorationStyle compactStyle = DecorationStyle::phosphorPreset(/*compactMode=*/true);
        const SsdButtonLayout compactLayout = computeSsdButtonLayout(360, 30, compactStyle, titleL, titleR);
        QCOMPARE(compactLayout.size(), std::size_t{3});
        QCOMPARE(compactLayout[2].localRect.width, 24);
        QCOMPARE(compactLayout[2].localRect.height, 24);

        const QImage restImg = SsdChromeCache::rasterizeTitlebar(360, 36, 1.0, QStringLiteral("Editor"), {}, 1.0f,
                                                                 SsdButton::None, SsdButton::None, true, defaultStyle);
        const QImage hoverMinImg = SsdChromeCache::rasterizeTitlebar(
            360, 36, 1.0, QStringLiteral("Editor"), {}, 1.0f, SsdButton::Minimize, SsdButton::None, true, defaultStyle);
        const QImage hoverCloseImg = SsdChromeCache::rasterizeTitlebar(
            360, 36, 1.0, QStringLiteral("Editor"), {}, 1.0f, SsdButton::Close, SsdButton::None, true, defaultStyle);
        const QImage pressCloseImg = SsdChromeCache::rasterizeTitlebar(
            360, 36, 1.0, QStringLiteral("Editor"), {}, 1.0f, SsdButton::Close, SsdButton::Close, true, defaultStyle);

        const RectI& minRect = layout[0].localRect;
        const RectI& closeRect = layout[2].localRect;
        // Sample inside the rounded 0.90-scaled button pill away from the centered 14 px glyph.
        const QColor restCloseCorner = restImg.pixelColor(closeRect.x + 6, closeRect.y + 6);
        const QColor hoverCloseCorner = hoverCloseImg.pixelColor(closeRect.x + 6, closeRect.y + 6);
        const QColor pressCloseCorner = pressCloseImg.pixelColor(closeRect.x + 6, closeRect.y + 6);
        const QColor hoverMinCorner = hoverMinImg.pixelColor(minRect.x + 6, minRect.y + 6);

        // Close is quiet at rest (no red disc), shows subtle danger tint on hover, solid danger on press.
        QVERIFY(restCloseCorner.red() < 40);
        QVERIFY(hoverCloseCorner.red() > restCloseCorner.red() + 25);
        QVERIFY(pressCloseCorner.red() > 210 && pressCloseCorner.green() < 90);
        // Minimize hover is neutral (no danger red spike).
        QVERIFY(hoverMinCorner.blue() >= hoverMinCorner.red());

        // Maximized titlebar switches Maximize glyph to Restore glyph inside the Maximize button rect.
        SsdTitlebarState maxState;
        maxState.maximized = true;
        maxState.topRadius = 0;
        const QImage maxImg =
            SsdChromeCache::rasterizeTitlebar(360, 36, 1.0, QStringLiteral("Editor"), {}, 1.0f, SsdButton::None,
                                              SsdButton::None, true, defaultStyle, nullptr, {}, &maxState);
        const RectI& maxRect = layout[1].localRect;
        QVERIFY(maxImg.copy(maxRect.x, maxRect.y, maxRect.width, maxRect.height)
                != restImg.copy(maxRect.x, maxRect.y, maxRect.width, maxRect.height));

        // Skipped SsdButton::None left button must not read right-side button rects into stripLeft.
        DecorationStyle skippedLeftStyle = defaultStyle;
        skippedLeftStyle.leftButtons = {SsdButton::None, SsdButton::None, SsdButton::None, SsdButton::None,
                                        SsdButton::None};
        skippedLeftStyle.leftButtonCount = 1;
        const SsdButtonLayout skippedBtns = computeSsdButtonLayout(360, 36, skippedLeftStyle, titleL, titleR);
        QCOMPARE(skippedBtns.leftSlotCount, std::uint8_t{0});
        QCOMPARE(skippedBtns.size(), std::size_t{3});
        const SsdTitlebarTabStripLayout skippedStrip =
            computeSsdTitlebarTabStripLayout(360, 36, 2, 0, skippedLeftStyle);
        QVERIFY(skippedStrip.stripRect.width > 180);
        QCOMPARE(skippedStrip.tabs.size(), std::size_t{2});

        // Narrow 2-tab strip (stripWidth < 2 * 24 + 4) overflows cleanly and keeps the active tab visible.
        DecorationStyle noBtnStyle = defaultStyle;
        noBtnStyle.rightButtonCount = 0;
        const SsdTitlebarTabStripLayout narrowTwoStrip = computeSsdTitlebarTabStripLayout(56, 36, 2, 1, noBtnStyle);
        QCOMPARE(narrowTwoStrip.tabs.size(), std::size_t{1});
        QCOMPARE(narrowTwoStrip.overflowCount, 1);
        QCOMPARE(narrowTwoStrip.tabs[0].tabIndex, std::size_t{1});
    }

    // 1b. The titles, the tabs and the chips follow the text size. The sizes are whole px, as in the design.
    {
        const auto styleAt = [&](float scale) {
            DecorationStyle style = defaultStyle;
            style.textScale = scale;
            return style;
        };
        const std::array<std::pair<float, std::array<int, 2>>, 3> sizes{
            {{0.9f, {11, 10}}, {1.0f, {12, 11}}, {1.15f, {14, 13}}}};
        for (const auto& [scale, px] : sizes) {
            QCOMPARE(styleAt(scale).textPx(12, 36), px[0]);
            QCOMPARE(styleAt(scale).textPx(11, 36), px[1]);
        }
        // Another shell can publish up to 300 percent. The text then stops at the size that its box holds.
        const std::array<std::pair<int, int>, 5> boxes{{{36, 21}, {30, 18}, {28, 16}, {24, 14}, {0, 12}}};
        for (const auto& [box, px] : boxes) {
            QCOMPARE(styleAt(3.0f).textPx(12, box), px);
        }

        // Each function draws one text in a picture whose box has this size across the text.
        const auto title = [&](float scale, const QString& text, int box) {
            return SsdChromeCache::rasterizeTitlebar(360, box, 1.0, text, {}, 1.0f, SsdButton::None, SsdButton::None,
                                                     true, styleAt(scale));
        };
        const auto tabAt = [&](std::size_t index, float scale, const QString& text, int box) {
            SsdTitlebarState state;
            state.tabs.resize(2);
            state.tabs[index].title = text;
            return SsdChromeCache::rasterizeTitlebar(360, box, 1.0, {}, {}, 1.0f, SsdButton::None, SsdButton::None,
                                                     true, styleAt(scale), nullptr, {}, &state);
        };
        const auto currentTab = [&](float scale, const QString& text, int box) {
            return tabAt(0, scale, text, box);
        };
        const auto otherTab = [&](float scale, const QString& text, int box) {
            return tabAt(1, scale, text, box);
        };
        const auto topChip = [&](float scale, const QString& text, int box) {
            const RectI rect{0, 0, 200, box};
            return SsdChromeCache::rasterizeTabChips(rect, {rect}, {text}, 0, {false}, 1.0,
                                                     TabIndicatorConfig{.edge = TabIndicatorEdge::Top}, styleAt(scale));
        };
        // Turned, so that a row is across the text here too.
        const auto leftChip = [&](float scale, const QString& text, int box) {
            const RectI rect{0, 0, box, 200};
            return SsdChromeCache::rasterizeTabChips(rect, {rect}, {text}, 0, {false}, 1.0,
                                                     TabIndicatorConfig{.edge = TabIndicatorEdge::Left}, styleAt(scale))
                .transformed(QTransform().rotate(90));
        };
        const auto textRows = [](auto draw, float scale, int box) {
            const QImage with = draw(scale, QStringLiteral("\u00C5\u00C7gjpqy|"), box);
            const QImage without = draw(scale, QString(), box);
            int rows = 0;
            for (int y = 0; y < with.height(); ++y) {
                rows += with.copy(0, y, with.width(), 1) != without.copy(0, y, without.width(), 1) ? 1 : 0;
            }
            return rows;
        };
        constexpr int kMuchSpace = 80;
        const auto check = [&](const char* name, auto draw, std::initializer_list<int> heights, int margin) {
            const int ownRows = textRows(draw, 1.0f, kMuchSpace);
            const int largeRows = textRows(draw, 1.15f, kMuchSpace);
            QVERIFY2(largeRows > ownRows, name);
            for (const int height : heights) {
                // At the largest text size of the shell, no text is cut: it has as many rows as with much more space.
                QVERIFY2(textRows(draw, 1.15f, height) == largeRows, name);
                // Without the limit, the text fills its box.
                const int limited = textRows(draw, 3.0f, height);
                QVERIFY2(limited >= largeRows && limited <= height - margin, name);
            }
        };
        constexpr int kBar = DecorationStyle::kDefaultTitleBarHeight;
        constexpr int kCompactBar = DecorationStyle::kCompactTitleBarHeight;
        constexpr int kChip = TabIndicatorConfig{}.chipThicknessPx;
        check("title", title, {kBar, kCompactBar}, 4);
        check("current tab", currentTab, {kBar, kCompactBar}, 10);
        check("other tab", otherTab, {kBar, kCompactBar}, 10);
        check("chip at the top", topChip, {kChip}, 4);
        check("chip at the left", leftChip, {kChip}, 4);

        // The count of the tabs that do not fit is the only text of these pictures. The first bar gives its chip less
        // width than the second. A count that is wider than its chip touches the first or the last column of the chip.
        const auto count = [&](int width, float scale) {
            SsdTitlebarState many;
            many.tabs.resize(30);
            return SsdChromeCache::rasterizeTitlebar(width, 36, 1.0, {}, {}, 1.0f, SsdButton::None, SsdButton::None,
                                                     true, styleAt(scale), nullptr, {}, &many);
        };
        std::array<int, 2> chipWidths{};
        for (std::size_t i = 0; i < chipWidths.size(); ++i) {
            const int width = i == 0 ? 160 : 200;
            const RectI chipRect = computeSsdTitlebarTabStripLayout(width, 36, 30, 0, styleAt(1.0f)).overflowChipRect;
            chipWidths[i] = chipRect.width;
            const QImage small = count(width, 0.5f);
            for (const float scale : {1.0f, 1.15f, 3.0f}) {
                const QImage picture = count(width, scale);
                QVERIFY(picture != small);
                for (const int x : {chipRect.x, chipRect.x + chipRect.width - 1}) {
                    QVERIFY2(picture.copy(x, 0, 1, 36) == small.copy(x, 0, 1, 36),
                             qPrintable(QStringLiteral("bar %1, scale %2, column %3").arg(width).arg(scale).arg(x)));
                }
            }
        }
        QVERIFY(chipWidths[0] < chipWidths[1]);
        QVERIFY(count(200, 1.0f) != count(200, 1.15f));
        QVERIFY(count(200, 1.15f) != count(200, 3.0f));
    }

    // 2. Urgent titlebar renders calm danger wash, danger hairline rim, and 6 px danger dot (no text badges).
    {
        SsdTitlebarState normalState;
        normalState.urgent = false;
        SsdTitlebarState urgentState;
        urgentState.urgent = true;

        const QImage normalImg =
            SsdChromeCache::rasterizeTitlebar(320, 36, 1.0, QStringLiteral("Build"), {}, 0.0f, SsdButton::None,
                                              SsdButton::None, true, defaultStyle, nullptr, {}, &normalState);
        const QImage urgentImg =
            SsdChromeCache::rasterizeTitlebar(320, 36, 1.0, QStringLiteral("Build"), {}, 0.0f, SsdButton::None,
                                              SsdButton::None, true, defaultStyle, nullptr, {}, &urgentState);

        // 6 px circular danger status dot centered at x = 12 + 3 = 15, y = 18.
        const QColor dotPx = urgentImg.pixelColor(15, 18);
        QVERIFY2(dotPx.red() > 210 && dotPx.green() < 90 && dotPx.blue() < 120,
                 qPrintable(QStringLiteral("Expected danger 6 px dot, got rgba(%1,%2,%3,%4)")
                                .arg(dotPx.red())
                                .arg(dotPx.green())
                                .arg(dotPx.blue())
                                .arg(dotPx.alpha())));
        // Top hairline rim shifts to danger tint.
        const QColor normalTop = normalImg.pixelColor(160, 0);
        const QColor urgentTop = urgentImg.pixelColor(160, 0);
        QVERIFY(urgentTop.red() > normalTop.red() + 60);
        // Background wash stays calm (subtle danger tint, not loud neon red).
        const QColor washPx = urgentImg.pixelColor(200, 18);
        QVERIFY(washPx.red() > normalImg.pixelColor(200, 18).red() + 10);
        QVERIFY(washPx.red() < 110);
    }

    // 3. Integrated tabbed SSD titlebar: rendering, exact hit-test alignment, tab switching, inline close, and drag.
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window w1, w2, w3;
    QVERIFY(client.createWindow(rig.comp, w1, 460, 240, 0xFF102030u, "Style.h"));
    QVERIFY(client.createWindow(rig.comp, w2, 460, 240, 0xFF182838u, "Theme.qml"));
    QVERIFY(client.createWindow(rig.comp, w3, 460, 240, 0xFF203040u, "Alert"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(w3);
        client.destroyWindow(w2);
        client.destroyWindow(w1);
    });

    const auto ids = rig.comp.views().ids();
    QCOMPARE(ids.size(), std::size_t{3});
    const ViewId v1 = ids[0];
    const ViewId v2 = ids[1];
    const ViewId v3 = ids[2];

    const RectI geom{140, 120, 460, 240};
    for (const ViewId vid : {v1, v2, v3}) {
        rig.comp.setViewGeometry(vid, geom);
        rig.comp.setViewServerDecorations(vid, true);
    }
    const TabGroupId gid = rig.comp.createTabGroup(v1);
    QVERIFY(gid.isValid());
    QVERIFY(rig.comp.addViewToTabGroup(gid, v2));
    QVERIFY(rig.comp.addViewToTabGroup(gid, v3));
    QVERIFY(rig.comp.activateTabInGroup(gid, v1));
    QVERIFY(rig.comp.setViewUrgent(v3, true));
    QVERIFY(rig.comp.hasIntegratedSsdTabStrip(v1));

    // Verify computeTabIndicatorLayout returns the integrated titlebar strip inside y=[84..120), NOT stacked below.
    RectI barRect;
    std::vector<RectI> segments;
    QVERIFY(rig.comp.computeTabIndicatorLayout(gid, barRect, segments));
    QCOMPARE(segments.size(), std::size_t{3});
    QVERIFY(barRect.y >= geom.y - 36 && barRect.bottom() <= geom.y);

    // Render and verify integrated tab strip rasterizes inside titlebar with zero duplicate tabChip textures.
    QVERIFY(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true) >= 1u);
    QCOMPARE(rig.surfaceCtrl.chromeCache().cachedTabChipCount(), std::size_t{0});
    QImage tabbedFrame;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, tabbedFrame));

    // Active tab 0 has a 2 px blue accent bottom indicator bar inside the titlebar.
    const QColor activeBarPx = tabbedFrame.pixelColor(segments[0].x + segments[0].width / 2, segments[0].bottom() - 1);
    QVERIFY2(activeBarPx.blue() > 160 && activeBarPx.red() < 120,
             qPrintable(QStringLiteral("Expected active tab accent bar, got rgba(%1,%2,%3,%4)")
                            .arg(activeBarPx.red())
                            .arg(activeBarPx.green())
                            .arg(activeBarPx.blue())
                            .arg(activeBarPx.alpha())));

    // Urgent tab 2 shows a 6 px danger dot at its leading edge inside the titlebar.
    const QColor urgentDotPx = tabbedFrame.pixelColor(segments[2].x + 11, segments[2].y + segments[2].height / 2);
    QVERIFY2(urgentDotPx.red() > 180 && urgentDotPx.green() < 100,
             qPrintable(QStringLiteral("Expected urgent tab dot, got rgba(%1,%2,%3,%4)")
                            .arg(urgentDotPx.red())
                            .arg(urgentDotPx.green())
                            .arg(urgentDotPx.blue())
                            .arg(urgentDotPx.alpha())));

    // Hovering inactive tab 1 inline close button reports hoveredTabIndex/hoveredTabClose immediately (no 1-event lag)
    // and triggers a single titlebar re-rasterization.
    {
        const SsdTitlebarTabStripLayout stripForV1 =
            computeSsdTitlebarTabStripLayout(geom.width, 36, 3, 0, rig.comp.decorationStyle());
        QCOMPARE(stripForV1.tabs.size(), std::size_t{3});
        QVERIFY(!stripForV1.tabs[1].closeButtonRect.isEmpty());
        const double hoverCloseX = static_cast<double>(geom.x + stripForV1.tabs[1].closeButtonRect.x
                                                       + stripForV1.tabs[1].closeButtonRect.width / 2);
        const double hoverCloseY = static_cast<double>(geom.y - 36 + stripForV1.tabs[1].closeButtonRect.y
                                                       + stripForV1.tabs[1].closeButtonRect.height / 2);
        const std::uint64_t beforeTabHover = rig.surfaceCtrl.chromeCache().titlebarRasterizeCount();
        rig.comp.injectPointerMotionAbsolute(35, hoverCloseX, hoverCloseY);
        const ViewHot* const vh1AfterHover = rig.comp.views().hot(v1);
        QVERIFY(vh1AfterHover != nullptr);
        QCOMPARE(vh1AfterHover->hoveredTabIndex, std::int16_t{1});
        QVERIFY(vh1AfterHover->hoveredTabClose);
        QVERIFY(rig.renderer.renderFrame(rig.comp, 36, /*forceRenderAll=*/true) >= 1u);
        QCOMPARE(rig.surfaceCtrl.chromeCache().titlebarRasterizeCount(), beforeTabHover + 1);
    }

    // Clicking tab 1 activates v2 without detaching.
    const double tab1X = static_cast<double>(segments[1].x + segments[1].width / 3);
    const double tab1Y = static_cast<double>(segments[1].y + segments[1].height / 2);
    rig.comp.injectPointerMotionAbsolute(40, tab1X, tab1Y);
    rig.comp.injectPointerButton(44, 0x110 /* BTN_LEFT */, true);
    rig.comp.injectPointerButton(48, 0x110 /* BTN_LEFT */, false);
    QCOMPARE(rig.comp.tabGroups().hot(gid)->activeView, v2);

    // Overlapping higher window B over lower tabbed window A: clicking & hovering B's titlebar must NOT click through
    // or misattribute A's tab strip onto B.
    ShmClient::Window wTop;
    QVERIFY(client.createWindow(rig.comp, wTop, 260, 160, 0xFF283848u, "TopWindow"));
    auto topGuard = qScopeGuard([&]() {
        client.destroyWindow(wTop);
    });
    const ViewId vTop = rig.comp.views().ids().back();
    QVERIFY(vTop != v1 && vTop != v2 && vTop != v3);
    // Position vTop so its SSD titlebar directly overlaps the lower tabbed window's tab 0 & tab 1 strip.
    rig.comp.setViewGeometry(vTop, RectI{geom.x, geom.y, 260, 160});
    rig.comp.setViewServerDecorations(vTop, true);
    rig.comp.raiseView(vTop);
    rig.comp.focusView(vTop);
    {
        const double overlapX = static_cast<double>(segments[0].x + segments[0].width / 2);
        const double overlapY = static_cast<double>(segments[0].y + segments[0].height / 2);
        TabGroupId occGid;
        ViewId occVid;
        int occIdx = -1;
        bool occClose = false;
        QVERIFY(!rig.comp.hitTestIntegratedTabStrip(overlapX, overlapY, occGid, occVid, occIdx, occClose));
        rig.comp.injectPointerMotionAbsolute(52, overlapX, overlapY);
        QCOMPARE(rig.comp.views().hot(vTop)->hoveredTabIndex, std::int16_t{-1});
        rig.comp.injectPointerButton(54, 0x110 /* BTN_LEFT */, true);
        // Must start moving vTop (NOT switching or tearing off lower group's tab 0).
        QCOMPARE(rig.comp.interactiveGrab().kind, InteractiveGrabKind::Move);
        QCOMPARE(rig.comp.interactiveGrab().view, vTop);
        QCOMPARE(rig.comp.tabGroups().hot(gid)->activeView, v2);
        rig.comp.injectPointerButton(56, 0x110 /* BTN_LEFT */, false);
    }

    // Move vTop aside so lower tabbed window is exposed again, keep vTop focused, and click active tab 1 of unfocused
    // group -> must raise and focus v2!
    rig.comp.setViewGeometry(vTop, RectI{520, 320, 220, 140});
    rig.comp.focusView(vTop);
    QCOMPARE(rig.comp.activeView(), vTop);
    rig.comp.injectPointerMotionAbsolute(57, tab1X, tab1Y);
    rig.comp.injectPointerButton(58, 0x110 /* BTN_LEFT */, true);
    rig.comp.injectPointerButton(59, 0x110 /* BTN_LEFT */, false);
    QCOMPARE(rig.comp.activeView(), v2);
    QCOMPARE(rig.comp.tabGroups().hot(gid)->activeView, v2);

    // Clicking inline close button on active tab 1 sends xdg_toplevel.close to w2!
    const SsdTitlebarTabStripLayout localStrip =
        computeSsdTitlebarTabStripLayout(geom.width, 36, 3, 1, rig.comp.decorationStyle());
    QCOMPARE(localStrip.tabs.size(), std::size_t{3});
    QVERIFY(!localStrip.tabs[1].closeButtonRect.isEmpty());
    const double tabCloseX = static_cast<double>(geom.x + localStrip.tabs[1].closeButtonRect.x
                                                 + localStrip.tabs[1].closeButtonRect.width / 2);
    const double tabCloseY = static_cast<double>(geom.y - 36 + localStrip.tabs[1].closeButtonRect.y
                                                 + localStrip.tabs[1].closeButtonRect.height / 2);
    TabGroupId hitGid;
    ViewId hitVid;
    int hitIdx = -1;
    bool hitOnClose = false;
    QVERIFY(rig.comp.hitTestIntegratedTabStrip(tabCloseX, tabCloseY, hitGid, hitVid, hitIdx, hitOnClose));
    QCOMPARE(hitVid, v2);
    QCOMPARE(hitIdx, 1);
    QVERIFY(hitOnClose);
    rig.comp.injectPointerMotionAbsolute(60, tabCloseX, tabCloseY);
    rig.comp.injectPointerButton(64, 0x110 /* BTN_LEFT */, true);
    rig.comp.injectPointerButton(68, 0x110 /* BTN_LEFT */, false);
    client.pump(rig.comp);
    QCOMPARE(w2.closeCount, 1);

    // Integrated-strip TabTearOff drag past threshold detaches v3 into Move with titlebar vertical offset.
    const double tab2X = static_cast<double>(segments[2].x + segments[2].width / 3);
    const double tab2Y = static_cast<double>(segments[2].y + segments[2].height / 2);
    rig.comp.injectPointerMotionAbsolute(70, tab2X, tab2Y);
    rig.comp.injectPointerButton(72, 0x110 /* BTN_LEFT */, true);
    QCOMPARE(rig.comp.interactiveGrab().kind, InteractiveGrabKind::TabTearOff);
    const double dragEndY = tab2Y + 40.0;
    rig.comp.injectPointerMotionAbsolute(74, tab2X + 10.0, dragEndY);
    QCOMPARE(rig.comp.interactiveGrab().kind, InteractiveGrabKind::Move);
    QCOMPARE(rig.comp.interactiveGrab().view, v3);
    QCOMPARE(rig.comp.views().hot(v3)->geometry.y, static_cast<std::int32_t>(std::lround(dragEndY)) + 18);
    rig.comp.injectPointerButton(76, 0x110 /* BTN_LEFT */, false);

    // Overflow layout: narrow titlebar with 8 tabs reserves a "+N" overflow chip and keeps active tab visible.
    const SsdTitlebarTabStripLayout overflowStrip = computeSsdTitlebarTabStripLayout(320, 36, 8, 7, defaultStyle);
    QVERIFY(overflowStrip.overflowCount > 0);
    QVERIFY(!overflowStrip.overflowChipRect.isEmpty());
    QCOMPARE(overflowStrip.tabs.back().tabIndex, std::size_t{7});
}

void Phase12SurfaceDecorationsTest::singlePackAndPaddedOuterCanvasAndFrozenCloseGhost()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("border")));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("glow")));

    // Configure ["border", "glow"] on window.tiled with 24 px bright cyan outer glow.
    PhosphorSurfaceShaders::DecorationProfile prof;
    prof.chain = QStringList{QStringLiteral("border"), QStringLiteral("glow")};
    QVariantMap glowParams;
    glowParams.insert(QStringLiteral("glowSize"), 24);
    glowParams.insert(QStringLiteral("glowStrength"), 1.8);
    glowParams.insert(QStringLiteral("glowColor"), QStringLiteral("#ff00ffff"));
    QVariantMap borderParams;
    borderParams.insert(QStringLiteral("borderWidth"), 4);
    borderParams.insert(QStringLiteral("activeColor"), QStringLiteral("#ff00ffff"));
    QVariantMap allParams;
    allParams.insert(QStringLiteral("border"), borderParams);
    allParams.insert(QStringLiteral("glow"), glowParams);
    prof.parameters = allParams;

    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window.tiled"), prof);
    rig.surfaceCtrl.setDecorationTree(tree);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 160, 0xFF0A1020u, "Glow Window"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 160});
    rig.comp.setViewServerDecorations(vid, false);
    rig.comp.focusView(vid);

    // Frame 1: renders base + border + glow offscreen and populates all-static composite cache.
    QVERIFY(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true) >= 1u);
    QVERIFY(rig.surfaceCtrl.augmentedChainCount() >= std::uint64_t{1});

    QImage img;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));

    // Verify outer glow halo renders OUTSIDE vh->geometry (x in [182, 198), y around 240) above background!
    const QColor bgRef = img.pixelColor(20, 20);
    int haloCyanPixels = 0;
    for (int x = 182; x < 199; ++x) {
        const QColor c = img.pixelColor(x, 240);
        if ((c.green() - bgRef.green() > 15) || (c.blue() - bgRef.blue() > 15)) {
            ++haloCyanPixels;
        }
    }
    QVERIFY2(haloCyanPixels >= 4,
             qPrintable(QStringLiteral("Expected outer glow halo pixels, got %1").arg(haloCyanPixels)));

    // Frame 2: hits all-static composite cache (zero surface shader re-runs).
    const std::uint64_t hitsBefore = rig.surfaceCtrl.staticCompositeCacheHits();
    QVERIFY(rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true) >= 1u);
    QVERIFY(rig.surfaceCtrl.staticCompositeCacheHits() > hitsBefore);

    // The crop of the window cuts its border and its glow too.
    RectI crop{260, 0, 380, 480};
    const auto endOfCrop = qScopeGuard([&] {
        rig.comp.setPlacementObserver(PlacementObserver{});
    });
    rig.comp.setPlacementObserver(PlacementObserver{
        .userData = &crop,
        .viewCrop =
            [](void* data, ViewId) {
                return *static_cast<const RectI*>(data);
            },
    });
    rig.comp.applyCommits();
    QVERIFY(rig.renderer.renderFrame(rig.comp, 48, /*forceRenderAll=*/true) >= 1u);
    QImage croppedImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, croppedImg));
    int leftOfCrop = 0;
    for (int y = 120; y < 360; ++y) {
        for (int x = 160; x < 260; ++x) {
            leftOfCrop += croppedImg.pixelColor(x, y) == bgRef ? 0 : 1;
        }
    }
    QCOMPARE(leftOfCrop, 0);
    QCOMPARE(croppedImg.copy(260, 0, 380, 480), img.copy(260, 0, 380, 480));

    // Enable animations and close the view: verify close ghost carries frozen padded decorated snapshot!
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = true;
    rig.comp.setEffectsConfig(fx);

    const GhostId ghostId = rig.comp.spawnCloseGhostIfEligible(vid);
    QVERIFY(ghostId.isValid());
    const GhostHot* const ghost = rig.comp.ghosts().hot(ghostId);
    QVERIFY(ghost != nullptr);
    QVERIFY(ghost->snapshotTextureId != 0);
    QCOMPARE(rig.comp.scene().cropOf(ghost->sceneNode), crop);
    rig.comp.setPlacementObserver(PlacementObserver{});
    // Padded canvas must be 24 px larger on each side than frameRect (width + 48, height + 48).
    QVERIFY2(ghost->canvasRect.width >= ghost->frameRect.width + 48,
             qPrintable(QStringLiteral("Ghost canvas width=%1 frame width=%2")
                            .arg(ghost->canvasRect.width)
                            .arg(ghost->frameRect.width)));
    QVERIFY2(ghost->canvasRect.height >= ghost->frameRect.height + 48,
             qPrintable(QStringLiteral("Ghost canvas height=%1 frame height=%2")
                            .arg(ghost->canvasRect.height)
                            .arg(ghost->frameRect.height)));
}

void Phase12SurfaceDecorationsTest::dualKawaseBackdropBlurTiledStaticAndFloatingLive()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("blur")));

    // Configure 7-pass Dual Kawase blur pack on both tiled and floating windows.
    PhosphorSurfaceShaders::DecorationProfile blurProf;
    blurProf.chain = QStringList{QStringLiteral("blur")};
    QVariantMap blurParams;
    blurParams.insert(QStringLiteral("blurRadius"), 32);
    blurParams.insert(QStringLiteral("contentOpacity"), 0.25);
    blurParams.insert(QStringLiteral("tintStrength"), 0.0);
    blurParams.insert(QStringLiteral("cornerRadius"), 0);
    QVariantMap allParams;
    allParams.insert(QStringLiteral("blur"), blurParams);
    blurProf.parameters = allParams;

    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window"), blurProf);
    rig.surfaceCtrl.setDecorationTree(tree);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    // 1. Tiled static backdrop: place a bright red background solid node on BACKGROUND layer behind a dark tiled
    // window.
    const NodeId bgLayer = rig.comp.layerRoot(0);
    const NodeId redBgNode = rig.comp.scene().createNode(NodeKind::Rect, bgLayer, "test-red-bg");
    QVERIFY(redBgNode.isValid());
    rig.comp.scene().setGeometry(redBgNode, RectI{0, 0, 640, 480});
    rig.comp.scene().setColor(redBgNode, {0.95f, 0.05f, 0.05f, 1.0f});
    rig.comp.scene().setOpaque(redBgNode, true);
    rig.comp.scene().setEnabled(redBgNode, true);
    rig.comp.markStaticBackdropDirty();

    ShmClient::Window tiledWin;
    QVERIFY(client.createWindow(rig.comp, tiledWin, 220, 160, 0xFF080808u, "Tiled Blur"));
    auto tiledGuard = qScopeGuard([&]() {
        client.destroyWindow(tiledWin);
    });
    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId tiledVid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(tiledVid, RectI{60, 120, 220, 160});
    rig.comp.setViewFloating(tiledVid, false);
    rig.comp.setViewServerDecorations(tiledVid, false);

    QVERIFY(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true) >= 1u);
    QVERIFY(rig.renderer.hasStaticBackdropTexture(rig.outId));

    QImage imgTiled;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, imgTiled));
    const QColor tiledCenter = imgTiled.pixelColor(170, 200);
    QVERIFY2(
        tiledCenter.red() > 110 && tiledCenter.red() > tiledCenter.green() + 60,
        qPrintable(QStringLiteral("Expected red blurred static backdrop through tiled window, got rgba(%1,%2,%3,%4)")
                       .arg(tiledCenter.red())
                       .arg(tiledCenter.green())
                       .arg(tiledCenter.blue())
                       .arg(tiledCenter.alpha())));

    // Regression: wallpaper change must invalidate both the static backdrop cache and the static SurfaceChain cache.
    rig.comp.scene().setColor(redBgNode, {0.05f, 0.10f, 0.95f, 1.0f});
    rig.comp.markStaticBackdropDirty();
    QVERIFY(rig.renderer.renderFrame(rig.comp, 24, /*forceRenderAll=*/true) >= 1u);
    QImage imgTiledBlue;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, imgTiledBlue));
    const QColor tiledCenterBlue = imgTiledBlue.pixelColor(170, 200);
    QVERIFY2(
        tiledCenterBlue.blue() > 110 && tiledCenterBlue.blue() > tiledCenterBlue.red() + 60,
        qPrintable(QStringLiteral("Expected blue blurred static backdrop after wallpaper update, got rgba(%1,%2,%3,%4)")
                       .arg(tiledCenterBlue.red())
                       .arg(tiledCenterBlue.green())
                       .arg(tiledCenterBlue.blue())
                       .arg(tiledCenterBlue.alpha())));

    // 2. Floating live backdrop: map a bright green undecorated tiled window underneath and overlap a floating blurred
    // window! Switch window.tiled to no chain so the green window renders solid green, while window.floating keeps
    // blur.
    PhosphorSurfaceShaders::DecorationProfile emptyProf;
    emptyProf.chain = QStringList{};
    tree.setOverride(QStringLiteral("window.tiled"), emptyProf);
    tree.setOverride(QStringLiteral("window.floating"), blurProf);
    rig.surfaceCtrl.setDecorationTree(tree);

    ShmClient::Window greenUnder;
    QVERIFY(client.createWindow(rig.comp, greenUnder, 260, 220, 0xFF00E820u, "Green Under"));
    auto greenGuard = qScopeGuard([&]() {
        client.destroyWindow(greenUnder);
    });
    ViewId greenVid;
    for (const ViewId id : rig.comp.views().ids()) {
        if (id != tiledVid) {
            greenVid = id;
            break;
        }
    }
    QVERIFY(greenVid.isValid());
    rig.comp.setViewGeometry(greenVid, RectI{300, 100, 260, 220});
    rig.comp.setViewFloating(greenVid, false);
    rig.comp.setViewServerDecorations(greenVid, false);

    ShmClient::Window floatWin;
    QVERIFY(client.createWindow(rig.comp, floatWin, 180, 140, 0xFF080808u, "Floating Blur"));
    auto floatGuard = qScopeGuard([&]() {
        client.destroyWindow(floatWin);
    });
    ViewId floatVid;
    for (const ViewId id : rig.comp.views().ids()) {
        if (id != tiledVid && id != greenVid) {
            floatVid = id;
            break;
        }
    }
    QVERIFY(floatVid.isValid());
    rig.comp.setViewGeometry(floatVid, RectI{340, 140, 180, 140});
    rig.comp.setViewFloating(floatVid, true);
    rig.comp.setViewServerDecorations(floatVid, false);
    rig.comp.focusView(floatVid);

    QVERIFY(rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true) >= 1u);
    QImage imgFloat;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, imgFloat));
    const QColor floatCenter = imgFloat.pixelColor(430, 210);
    QVERIFY2(
        floatCenter.green() > 110 && floatCenter.green() > floatCenter.red() + 50,
        qPrintable(QStringLiteral("Expected green live backdrop blurred through floating window, got rgba(%1,%2,%3,%4)")
                       .arg(floatCenter.red())
                       .arg(floatCenter.green())
                       .arg(floatCenter.blue())
                       .arg(floatCenter.alpha())));

    // The window below stays in the live backdrop while it wobbles.
    EffectsConfig wobbly = rig.comp.effectsConfig();
    const EffectsConfig still = wobbly;
    wobbly.animationsEnabled = true;
    wobbly.wobblyEnabled = true;
    rig.comp.setEffectsConfig(wobbly);
    rig.comp.injectPointerMotionAbsolute(10, 305.0, 310.0);
    QVERIFY(rig.comp.beginInteractiveMove(greenVid, 0x110 /* BTN_LEFT */));
    QVERIFY(rig.comp.activeWobblyForView(greenVid) != nullptr);
    // The mesh stays behind the pointer, and the geometry of the window is not below the floating window any more.
    rig.comp.injectPointerMotionAbsolute(20, 600.0, 310.0);
    QVERIFY(rig.comp.views().hot(greenVid)->geometry.x > 450);
    rig.comp.focusView(floatVid);
    rig.comp.raiseView(floatVid);
    QVERIFY(rig.renderer.renderFrame(rig.comp, 40, /*forceRenderAll=*/true) >= 1u);
    QVERIFY(rig.comp.activeWobblyForView(greenVid) != nullptr);
    QImage imgWobbly;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, imgWobbly));
    const QColor wobblyCenter = imgWobbly.pixelColor(430, 210);
    QVERIFY2(wobblyCenter.green() > 110 && wobblyCenter.green() > wobblyCenter.blue() + 50,
             qPrintable(wobblyCenter.name() + QStringLiteral(" and at rest ") + floatCenter.name()));
    // A window that wobbles somewhere else needs one layer for itself, and none for the backdrop.
    CommittedSurfaceHot& green = rig.comp.surfaces().hot(rig.comp.views().hot(greenVid)->surface)->committed;
    green.hasColorDescription = true; // The mesh shader converts no colors, so the window needs a layer.
    green.colorDescription = makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    rig.comp.injectPointerMotionAbsolute(30, 10.0, 470.0);
    const auto isNearFloat = [&] {
        return rig.comp.activeWobblyForView(greenVid)->boundingBox().outset(64).intersects(RectI{340, 140, 180, 140});
    };
    for (std::uint32_t frame = 48; frame < 2000 && isNearFloat(); frame += 8) {
        QTest::qWait(8);
        QVERIFY(rig.renderer.renderFrame(rig.comp, frame, /*forceRenderAll=*/true) >= 1u);
    }
    QVERIFY(!isNearFloat());
    const std::uint64_t layersBefore = rig.renderer.stats().crossfadeLayers;
    QVERIFY(rig.renderer.renderFrame(rig.comp, 2000, /*forceRenderAll=*/true) >= 1u);
    QCOMPARE(rig.renderer.stats().crossfadeLayers - layersBefore, std::uint64_t{1});
    green.hasColorDescription = false;
    green.colorDescription = {};
    rig.comp.endInteractiveGrab(false);
    rig.comp.setEffectsConfig(still);
    rig.comp.setViewGeometry(greenVid, RectI{300, 100, 260, 220});
    rig.comp.setViewFloating(greenVid, false);

    // 3. The live backdrop has nothing of the part that the crop of the window below cuts off, its glow included.
    QVERIFY(rig.waitForPackBaked(QStringLiteral("glow")));
    PhosphorSurfaceShaders::DecorationProfile glowProf;
    glowProf.chain = QStringList{QStringLiteral("glow")};
    tree.setOverride(QStringLiteral("window.tiled"), glowProf);
    rig.surfaceCtrl.setDecorationTree(tree);
    struct Crop
    {
        ViewId view;
        RectI area;
    } crop{greenVid, RectI{470, 0, 170, 480}};
    const auto endOfCrop = qScopeGuard([&] {
        rig.comp.setPlacementObserver(PlacementObserver{});
    });
    rig.comp.setPlacementObserver(PlacementObserver{
        .userData = &crop,
        .viewCrop =
            [](void* data, ViewId id) {
                const Crop& c = *static_cast<const Crop*>(data);
                return id == c.view ? c.area : RectI{};
            },
    });
    rig.comp.applyCommits();
    QVERIFY(rig.renderer.renderFrame(rig.comp, 48, /*forceRenderAll=*/true) >= 1u);
    QImage imgCropped;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, imgCropped));
    const QColor besideCrop = imgCropped.pixelColor(370, 210);
    QVERIFY2(besideCrop.blue() > besideCrop.green() + 60, qPrintable(besideCrop.name()));
}

void Phase12SurfaceDecorationsTest::multiPackChainAndLeadingStaticPrefixCacheAndPausedTime()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("blur")));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("border-phosphor")));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("glow")));

    // 3-pack chain: [blur (static), border-phosphor (animated), glow (static, outer pad)].
    // Leading static prefix = 1 (blur), remaining stages = [border-phosphor, glow].
    PhosphorSurfaceShaders::DecorationProfile chainProf;
    chainProf.chain = QStringList{QStringLiteral("blur"), QStringLiteral("border-phosphor"), QStringLiteral("glow")};
    QVariantMap glowParams;
    glowParams.insert(QStringLiteral("glowSize"), 20);
    glowParams.insert(QStringLiteral("glowStrength"), 1.5);
    glowParams.insert(QStringLiteral("glowColor"), QStringLiteral("#ff00ff88"));
    QVariantMap allParams;
    allParams.insert(QStringLiteral("glow"), glowParams);
    chainProf.parameters = allParams;

    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window.tiled"), chainProf);
    rig.surfaceCtrl.setDecorationTree(tree);

    SurfaceDecorationController::PerformancePolicy policy = rig.surfaceCtrl.performancePolicy();
    policy.pauseWhenOccluded = true;
    policy.pauseWhenIdle = true;
    policy.idleTimeoutMs = 200;
    rig.surfaceCtrl.setPerformancePolicy(policy);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 160, 0xFF101828u, "Multi-Pack Chain"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{180, 140, 220, 160});
    rig.comp.setViewServerDecorations(vid, false);
    rig.comp.focusView(vid);

    // Frame 1: renders full 3-pack chain and populates leading static prefix cache (stage 0: blur).
    rig.surfaceCtrl.notifyActivity(rig.comp.currentMonotonicNs());
    QVERIFY(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true) >= 1u);
    QVERIFY(rig.surfaceCtrl.augmentedChainCount() >= std::uint64_t{1});

    // Frame 2 (shortly after): hits leading static prefix cache while animated border-phosphor ticks iTime!
    QTest::qSleep(20);
    rig.surfaceCtrl.notifyActivity(rig.comp.currentMonotonicNs());
    const std::uint64_t prefixHitsBefore = rig.surfaceCtrl.staticPrefixCacheHits();
    QVERIFY(rig.renderer.renderFrame(rig.comp, 36, /*forceRenderAll=*/true) >= 1u);
    QVERIFY(rig.surfaceCtrl.staticPrefixCacheHits() > prefixHitsBefore);
    const double tActive = rig.surfaceCtrl.viewTimeSeconds(vid);
    QVERIFY(tActive > 0.0);
    QVERIFY(!rig.surfaceCtrl.isViewTimePaused(vid));

    // Pause-when-idle: wait > 220 ms without activity -> iTime pauses cleanly.
    QTest::qSleep(230);
    (void)rig.renderer.renderFrame(rig.comp, 270, /*forceRenderAll=*/false);
    QVERIFY(rig.surfaceCtrl.isViewTimePaused(vid));
    const double tPaused1 = rig.surfaceCtrl.viewTimeSeconds(vid);
    QTest::qSleep(30);
    (void)rig.renderer.renderFrame(rig.comp, 300, /*forceRenderAll=*/false);
    QCOMPARE(rig.surfaceCtrl.viewTimeSeconds(vid), tPaused1);

    // Resume activity -> iTime resumes without a jump across the 260 ms pause.
    rig.surfaceCtrl.notifyActivity(rig.comp.currentMonotonicNs());
    (void)rig.renderer.renderFrame(rig.comp, 316, /*forceRenderAll=*/true);
    QVERIFY(!rig.surfaceCtrl.isViewTimePaused(vid));
    const double tResumed = rig.surfaceCtrl.viewTimeSeconds(vid);
    QVERIFY2(tResumed >= tPaused1 && (tResumed - tPaused1) < 0.15,
             qPrintable(QStringLiteral("Expected smooth resume without pause jump: tPaused=%1 tResumed=%2")
                            .arg(tPaused1)
                            .arg(tResumed)));

    // Pause-when-occluded: switch to a second workspace so the view is off-workspace -> iTime pauses!
    const WorkspaceId ws2 = rig.comp.createWorkspace("ws2");
    QVERIFY(ws2.isValid());
    QVERIFY(rig.comp.activateWorkspace(ws2));
    rig.surfaceCtrl.notifyActivity(rig.comp.currentMonotonicNs());
    (void)rig.renderer.renderFrame(rig.comp, 332, /*forceRenderAll=*/true);
    QVERIFY(rig.surfaceCtrl.isViewTimePaused(vid));
}

/// The renderer can plan a frame two times. The clock of an animated pack goes on by one step only.
void Phase12SurfaceDecorationsTest::aSecondPlanOfAFrameShowsTheSameTime()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480));
    QVERIFY(rig.waitForPackBaked(QStringLiteral("border-phosphor")));
    PhosphorSurfaceShaders::DecorationProfile profile;
    profile.chain = QStringList{QStringLiteral("border-phosphor")};
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window.tiled"), profile);
    rig.surfaceCtrl.setDecorationTree(tree);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 160, 0xFF101828u, "Clock"));
    const auto clientGuard = qScopeGuard([&] {
        client.destroyWindow(win);
        client.disconnect();
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{180, 140, 220, 160});
    rig.comp.setViewServerDecorations(vid, false);
    rig.comp.focusView(vid);

    struct Plans
    {
        bool expands = false; ///< Makes the damage full, so the renderer plans the frame again.
        std::vector<std::pair<float, std::int32_t>> steps;
    } plans;
    const std::uint64_t stage = rig.renderer.addPassStage(
        PassStageKind::Custom,
        [](void* data, const Compositor&, FramePlan&, OutputFramePlan& plan) {
            Plans& self = *static_cast<Plans*>(data);
            if (!plan.customShaderDraws.empty()) {
                self.steps.emplace_back(plan.customShaderDraws.front().timeDelta, plan.customShaderDraws.front().frame);
            }
            if (self.expands) {
                plan.renderDamagePx.add(RectI{0, 0, plan.pixelWidth, plan.pixelHeight});
            }
        },
        &plans);
    // The real clock goes on between two plans.
    for (std::uint32_t frame = 0; frame < 8; ++frame) {
        plans.expands = frame == 7;
        plans.steps.clear();
        QTest::qSleep(16);
        rig.surfaceCtrl.notifyActivity(rig.comp.currentMonotonicNs());
        rig.comp.damageGlobalRect(RectI{180, 140, 220, 160});
        // The renderer puts a frame off while the GPU is busy.
        QVERIFY(QTest::qWaitFor([&] {
            return rig.renderer.renderFrame(rig.comp, frame * 16 + 1, /*forceRenderAll=*/false) >= 1u;
        }));
    }
    QVERIFY(rig.renderer.removePassStage(stage));
    QCOMPARE(plans.steps.size(), std::size_t{2});
    QVERIFY(plans.steps.front().first > 0.01f);
    QCOMPARE(plans.steps.back(), plans.steps.front());
}

void Phase12SurfaceDecorationsTest::aTiltedDecoratedWindowHidesAFartherOne_data()
{
    QTest::addColumn<QString>("pack");
    QTest::addColumn<bool>("isSolid");
    QTest::addColumn<bool>("isShaded"); // Only the title bar shows.
    QTest::newRow("static pack") << QStringLiteral("glow") << true << false;
    QTest::newRow("animated pack") << QStringLiteral("border-phosphor") << true << false;
    QTest::newRow("static pack on a shaded window") << QStringLiteral("glow") << true << true;
    QTest::newRow("animated pack on a shaded window") << QStringLiteral("border-phosphor") << true << true;
    QTest::newRow("static pack on a see-through window") << QStringLiteral("glow") << false << false;
    QTest::newRow("animated pack on a see-through window") << QStringLiteral("border-phosphor") << false << false;
}

/// The window below in the stack is nearer. A pack draws both windows.
void Phase12SurfaceDecorationsTest::aTiltedDecoratedWindowHidesAFartherOne()
{
    QFETCH(const QString, pack);
    QFETCH(const bool, isSolid);
    QFETCH(const bool, isShaded);
    TestRig rig;
    QVERIFY(rig.init(640, 480));
    QVERIFY(rig.waitForPackBaked(pack));
    PhosphorSurfaceShaders::DecorationProfile profile;
    profile.chain = QStringList{pack};
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window.tiled"), profile);
    rig.surfaceCtrl.setDecorationTree(tree);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    std::array<ShmClient::Window, 2> windows;
    auto windowGuard = qScopeGuard([&]() {
        for (ShmClient::Window& window : windows) {
            client.destroyWindow(window);
        }
        client.disconnect();
    });
    std::array<ViewId, 2> views;
    const std::array<RectI, 2> places{RectI{240, 180, 200, 160}, RectI{150, 120, 200, 160}};
    for (std::size_t w = 0; w < windows.size(); ++w) {
        QVERIFY(client.createWindow(rig.comp, windows[w], 200, 160, w == 0 ? 0xFF22BB44u : 0xFFCC3344u));
        if (isSolid || w == 1) {
            wl_region* const region = wl_compositor_create_region(client.compositor);
            wl_region_add(region, 0, 0, 200, 160);
            wl_surface_set_opaque_region(windows[w].surface, region);
            wl_region_destroy(region);
            wl_surface_commit(windows[w].surface);
            client.pump(rig.comp);
        }
        for (const ViewId id : rig.comp.views().ids()) {
            views[w] = w == 0 || id != views[0] ? id : views[w];
        }
        rig.comp.setViewServerDecorations(views[w], isShaded && w == 0);
        rig.comp.setViewGeometry(views[w], places[w]);
        if (isShaded && w == 0) {
            QVERIFY(rig.comp.setViewShaded(views[w], true));
        }
        Transform3DState tilt;
        tilt.view = views[w];
        tilt.active = true;
        tilt.rotateXDeg = 5.0f;
        tilt.translateZ = w == 1 ? -200.0f : 0.0f;
        rig.comp.setViewTransform3D(views[w], tilt);
    }
    // The second frame can use the picture that the first one saved.
    for (const std::uint32_t time : {16u, 32u}) {
        QVERIFY(rig.renderer.renderFrame(rig.comp, time, /*forceRenderAll=*/true) >= 1u);
        QVERIFY(rig.surfaceCtrl.augmentedChainCount() >= std::uint64_t{1});
        QImage image;
        QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, image));
        if (isShaded) {
            const int barY = places[0].y - rig.comp.decorationStyle().titleBarHeight / 2;
            for (int x = 260; x < 320; ++x) {
                const QColor bar = image.pixelColor(x, barY);
                QVERIFY2(bar.red() < bar.green() + 60, qPrintable(bar.name()));
            }
            continue;
        }
        const QColor overlap = image.pixelColor(300, 230);
        QVERIFY2((isSolid ? overlap.green() : overlap.red()) > 150, qPrintable(overlap.name()));
        QVERIFY2(image.pixelColor(210, 200).red() > 150, qPrintable(image.pixelColor(210, 200).name()));
    }
}

void Phase12SurfaceDecorationsTest::scrollTabIndicatorsBarAndChipsModesAndClickHitTest()
{
    TestRig rig;
    QVERIFY(rig.init(640, 480));

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window w1, w2, w3;
    QVERIFY(client.createWindow(rig.comp, w1, 240, 180, 0xFF102030u, "Alpha"));
    QVERIFY(client.createWindow(rig.comp, w2, 240, 180, 0xFF203040u, "Beta"));
    QVERIFY(client.createWindow(rig.comp, w3, 240, 180, 0xFF301020u, "Gamma"));
    auto cleanupWins = qScopeGuard([&]() {
        client.destroyWindow(w3);
        client.destroyWindow(w2);
        client.destroyWindow(w1);
    });

    const auto ids = rig.comp.views().ids();
    QCOMPARE(ids.size(), std::size_t{3});
    const ViewId v1 = ids[0];
    const ViewId v2 = ids[1];
    const ViewId v3 = ids[2];

    const RectI colRect{140, 100, 240, 180};
    for (const ViewId vid : {v1, v2, v3}) {
        rig.comp.setViewGeometry(vid, colRect);
        rig.comp.setViewServerDecorations(vid, false);
    }
    const TabGroupId gid = rig.comp.createTabGroup(v1);
    QVERIFY(gid.isValid());
    QVERIFY(rig.comp.addViewToTabGroup(gid, v2));
    QVERIFY(rig.comp.addViewToTabGroup(gid, v3));
    QVERIFY(rig.comp.activateTabInGroup(gid, v1));
    if (ViewHot* const vh3 = rig.comp.views().hot(v3)) {
        vh3->urgent = true;
    }
    rig.comp.notifyViewMetadataChanged(v3);

    // 1. Bar mode (4 px, Left edge): verify layout, accent active segment, danger urgent segment.
    TabIndicatorConfig barCfg;
    barCfg.enabled = true;
    barCfg.style = TabIndicatorStyle::Bar;
    barCfg.edge = TabIndicatorEdge::Left;
    barCfg.barThicknessPx = 4;
    rig.comp.setTabIndicatorConfig(barCfg);

    RectI barRect;
    std::vector<RectI> segments;
    QVERIFY(rig.comp.computeTabIndicatorLayout(gid, barRect, segments));
    QCOMPARE(barRect.width, 4);
    QCOMPARE(segments.size(), std::size_t{3});

    QVERIFY(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true) >= 1u);
    QImage barImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, barImg));
    // Active segment 0 should have strong blue accent (#3B82F6).
    const QColor seg0Col = barImg.pixelColor(segments[0].x + 2, segments[0].y + segments[0].height / 2);
    QVERIFY2(seg0Col.blue() > 200 && seg0Col.red() < 100,
             qPrintable(QStringLiteral("Expected accent blue in bar seg 0, got rgba(%1,%2,%3,%4)")
                            .arg(seg0Col.red())
                            .arg(seg0Col.green())
                            .arg(seg0Col.blue())
                            .arg(seg0Col.alpha())));
    // Urgent segment 2 should have strong red danger (#F43F5E).
    const QColor seg2Col = barImg.pixelColor(segments[2].x + 2, segments[2].y + segments[2].height / 2);
    QVERIFY2(seg2Col.red() > 200 && seg2Col.green() < 100,
             qPrintable(QStringLiteral("Expected danger red in bar seg 2, got rgba(%1,%2,%3,%4)")
                            .arg(seg2Col.red())
                            .arg(seg2Col.green())
                            .arg(seg2Col.blue())
                            .arg(seg2Col.alpha())));

    // The idle segment 1 has the solid color of the design on each wallpaper: the text at 35% over the desktop color.
    const QColor seg1Col = barImg.pixelColor(segments[1].x + 2, segments[1].y + segments[1].height / 2);
    const DecorationStyle& barStyle = rig.comp.decorationStyle();
    const std::array<int, 3> seg1Got{seg1Col.red(), seg1Col.green(), seg1Col.blue()};
    for (std::size_t c = 0; c < 3; ++c) {
        const float wanted = 255.0f * (0.35f * barStyle.textColor[c] + 0.65f * barStyle.desktopColor[c]);
        QVERIFY2(std::abs(static_cast<float>(seg1Got[c]) - wanted) <= 2.0f,
                 qPrintable(QStringLiteral("channel %1 is %2, not %3").arg(c).arg(seg1Got[c]).arg(wanted)));
    }

    // The corners take the radius of the config: the corner pixel is weaker with 2 px and has the full color with 0.
    const auto cornerBlue = [&](const QImage& img) {
        return img.pixelColor(segments[0].x, segments[0].y).blue();
    };
    QVERIFY2(cornerBlue(barImg) < seg0Col.blue() - 30, qPrintable(QString::number(cornerBlue(barImg))));
    barCfg.barRadiusPx = 0;
    rig.comp.setTabIndicatorConfig(barCfg);
    QVERIFY(rig.renderer.renderFrame(rig.comp, 24, /*forceRenderAll=*/true) >= 1u);
    QImage squareImg;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, squareImg));
    QVERIFY2(std::abs(cornerBlue(squareImg) - seg0Col.blue()) <= 2, qPrintable(QString::number(cornerBlue(squareImg))));

    // 2. Chips mode (28 px, Top edge): verify SsdChromeCache rasterization & idle caching.
    TabIndicatorConfig chipsCfg;
    chipsCfg.enabled = true;
    chipsCfg.style = TabIndicatorStyle::Chips;
    chipsCfg.edge = TabIndicatorEdge::Top;
    chipsCfg.chipThicknessPx = 28;
    rig.comp.setTabIndicatorConfig(chipsCfg);

    QVERIFY(rig.comp.computeTabIndicatorLayout(gid, barRect, segments));
    QCOMPARE(barRect.height, 28);
    QCOMPARE(segments.size(), std::size_t{3});

    QVERIFY(rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true) >= 1u);
    QCOMPARE(rig.surfaceCtrl.chromeCache().tabChipRasterizeCount(), std::uint64_t{1});

    // Idle frame: ZERO re-rasterizations!
    (void)rig.renderer.renderFrame(rig.comp, 48, /*forceRenderAll=*/true);
    QCOMPARE(rig.surfaceCtrl.chromeCache().tabChipRasterizeCount(), std::uint64_t{1});

    // 3. Click hit-testing: clicking segment 1 ("Beta") switches the tab group's active view to v2!
    const double clickX = static_cast<double>(segments[1].x) + segments[1].width * 0.5;
    const double clickY = static_cast<double>(segments[1].y) + segments[1].height * 0.5;
    rig.comp.injectPointerMotionAbsolute(60, clickX, clickY);
    rig.comp.injectPointerButton(64, 0x110 /* BTN_LEFT */, true);
    rig.comp.injectPointerButton(68, 0x110 /* BTN_LEFT */, false);

    const TabGroupHot* const gh = rig.comp.tabGroups().hot(gid);
    QVERIFY(gh != nullptr);
    QCOMPARE(gh->activeView, v2);
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    Phase12SurfaceDecorationsTest tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase12_surface_decorations.moc"
