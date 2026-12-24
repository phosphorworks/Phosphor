// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/DecorationStyle.h>
#include <core/Effects.h>
#include <core/FramePlan.h>
#include <gpu/AnimationPackController.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <gpu/SurfaceDecorationController.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <PhosphorSurface/DecorationProfile.h>
#include <PhosphorSurface/DecorationProfileTree.h>

#include <QColor>
#include <QFile>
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
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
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
    char tmpl[] = "/tmp/phosphor-p14-lift-XXXXXX";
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
                      const char* title = "Lift Test", std::uint32_t format = WL_SHM_FORMAT_ARGB8888)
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
        out.buffer = wl_shm_pool_create_buffer(out.pool, 0, w, h, stride, format);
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

struct LiftRig
{
    GpuDevice gpu;
    Compositor comp;
    Renderer renderer;
    MotionRuntime motion;
    SurfaceDecorationController surfaceCtrl;
    AnimationPackController animCtrl;
    OutputId outId;
    bool gpuReady = false;
    bool compReady = false;
    bool rendererReady = false;
    bool rendererAttached = false;
    bool motionAttached = false;
    bool surfaceAttached = false;
    bool animAttached = false;

    bool initGpu()
    {
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            return false;
        }
        gpuReady = true;
        return true;
    }

    bool initCompositorAndRenderer(std::int32_t w = 640, std::int32_t h = 480)
    {
        if (!gpuReady) {
            return false;
        }
        std::vector<OutputSpec> specs{makeOutputSpec(w, h)};
        if (!comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p14-lift")) {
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
        surfaceCtrl.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR));
        surfaceCtrl.attach(comp, renderer);
        surfaceAttached = true;
        animCtrl.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR));
        animCtrl.attach(comp, renderer, motion);
        animAttached = true;
        return true;
    }

    bool waitForProgramReady(std::uint64_t progId, int timeoutMs = 8000)
    {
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

    bool waitForSurfacePack(const QString& packId, bool waitShared = false)
    {
        const std::uint64_t progId = surfaceCtrl.requestBakePack(packId);
        if (!waitForProgramReady(progId)) {
            return false;
        }
        if (waitShared) {
            const std::uint64_t sharedId = surfaceCtrl.requestBakeSharedBackdropPack(packId);
            if (!waitForProgramReady(sharedId)) {
                return false;
            }
        }
        return true;
    }

    bool waitForAnimationPack(const QString& packId)
    {
        return waitForProgramReady(animCtrl.requestBakePack(packId));
    }

    ~LiftRig()
    {
        if (animAttached) {
            animCtrl.detach();
        }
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

} // namespace

class TestPhase14ShaderLifting : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void tier0ZeroCopyPreservesScanoutAndCornerRadii();
    void tier1MainPassLiftedNonDistortingPacksZeroOffscreen();
    void tier1SharedDualKawaseBackdropGlassAndFloatingTier2();
    void tier2OffscreenChainAndAnimationClassification();
    void builtInSsdBorderAndShadowUnificationThroughTier1();
    void borderOfAnUnfocusedWindowLiesOnItsSurface_data();
    void borderOfAnUnfocusedWindowLiesOnItsSurface();
    void borderFillsItsPixelsOnAStraightEdge();
    void ruleKeepsTheDecorationOfTheStyle_data();
    void ruleKeepsTheDecorationOfTheStyle();
    void blurStaysBelowAWideBorder();
    void cornersShrinkWithTheWindow();
    void borderTouchesTheWindowAtEachScale_data();
    void borderTouchesTheWindowAtEachScale();
    void cachedWindowFollowsThePixelsOfItsPlace();
    void blurOfAPartFollowsTheCurveOfTheWindow_data();
    void blurOfAPartFollowsTheCurveOfTheWindow();
    void blurGoesBelowAnOpaqueBorder();
    void borderPackOfAThemeKeepsItsSize();
    void borderHasTheSizeOfARule_data();
    void borderHasTheSizeOfARule();
    void sizeOfARuleKeepsThePlaceOfTheBorder();
    void windowBehindShowsThroughAWideBorder();
    void sizeOfARuleFollowsTheChainOfTheView();
    void builtInSsdBorderSurvivesFullDamageInPieces();
    void defaultOpenCloseAnimationPackAndReducedMotionPlainFade();
};

void TestPhase14ShaderLifting::tier0ZeroCopyPreservesScanoutAndCornerRadii()
{
    LiftRig rig;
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
    QVERIFY(client.createWindow(rig.comp, win, 640, 480, 0xFF183048u, "Tier 0 Plain"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{0, 0, 640, 480});
    rig.comp.setViewServerDecorations(vid, false);
    const SurfaceHot* const sh = rig.comp.surfaces().hot(rig.comp.views().hot(vid)->surface);
    QVERIFY(sh != nullptr);
    rig.comp.scene().setCornerRadii(sh->contentNode, {12, 12, 12, 12});

    // Augment a FramePlan directly and verify Tier 0 emits zero offscreen passes and zero custom shaders.
    rig.comp.frameArena().reset();
    FramePlan plan(rig.comp.frameArena().resource());
    auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
    OutputDamageRing::DamageList fullDmg;
    fullDmg.add(RectI{0, 0, 640, 480});
    buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                         rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
    outPass.directScanoutEligible = true;
    outPass.directScanout.status = DirectScanoutStatus::Candidate;
    outPass.overlayPlane.eligible = true;

    rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);
    QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::ZeroCopy);
    QVERIFY(rig.surfaceCtrl.tier0ViewCount() >= std::uint64_t{1});
    QVERIFY(plan.offscreenPasses.empty());
    QVERIFY(outPass.customShaderDraws.empty());
    QVERIFY(outPass.directScanoutEligible);
    QVERIFY(outPass.overlayPlane.eligible);
    QVERIFY(!outPass.draws.empty());
    QCOMPARE(outPass.draws.back().cornerRadiiPx, (std::array<std::uint16_t, 4>{12, 12, 12, 12}));
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::tier1MainPassLiftedNonDistortingPacksZeroOffscreen()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));

    const QStringList tier1Packs = {
        QStringLiteral("border"), QStringLiteral("border-rgb"),   QStringLiteral("shadow"),
        QStringLiteral("glow"),   QStringLiteral("opacity-tint"),
    };
    for (const QString& packId : tier1Packs) {
        QVERIFY(SurfaceDecorationController::isMainPassLiftablePackId(packId));
        QVERIFY2(rig.waitForSurfacePack(packId), qPrintable(QStringLiteral("Failed to bake ") + packId));
    }

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 240, 180, 0xFF102030u, "Tier 1 Window"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{200, 150, 240, 180});
    rig.comp.setViewServerDecorations(vid, false);
    rig.comp.focusView(vid);
    rig.comp.setBackgroundColor({0.05f, 0.05f, 0.05f, 1.0f});

    for (const QString& packId : tier1Packs) {
        PhosphorSurfaceShaders::DecorationProfile prof;
        prof.chain = QStringList{packId};
        if (packId == QLatin1StringView("border")) {
            QVariantMap bp;
            bp.insert(QStringLiteral("borderWidth"), 4);
            bp.insert(QStringLiteral("activeColor"), QStringLiteral("#ff00ff00"));
            bp.insert(QStringLiteral("useThemeNeutral"), false);
            bp.insert(QStringLiteral("useSystemAccent"), false);
            prof.parameters = QVariantMap{{packId, bp}};
            rig.comp.setBackgroundColor({0.05f, 0.05f, 0.05f, 1.0f});
        } else if (packId == QLatin1StringView("border-rgb")) {
            QVariantMap bp;
            bp.insert(QStringLiteral("borderWidth"), 6);
            prof.parameters = QVariantMap{{packId, bp}};
            rig.comp.setBackgroundColor({0.05f, 0.05f, 0.05f, 1.0f});
        } else if (packId == QLatin1StringView("shadow")) {
            QVariantMap sp;
            sp.insert(QStringLiteral("shadowSize"), 24);
            sp.insert(QStringLiteral("shadowStrength"), 1.0);
            sp.insert(QStringLiteral("shadowColor"), QStringLiteral("#ff000000"));
            sp.insert(QStringLiteral("offsetX"), 0);
            sp.insert(QStringLiteral("offsetY"), 6);
            sp.insert(QStringLiteral("useThemeTint"), false);
            prof.parameters = QVariantMap{{packId, sp}};
            rig.comp.setBackgroundColor({1.0f, 1.0f, 1.0f, 1.0f});
        } else if (packId == QLatin1StringView("glow")) {
            QVariantMap gp;
            gp.insert(QStringLiteral("glowSize"), 24);
            gp.insert(QStringLiteral("glowStrength"), 1.0);
            gp.insert(QStringLiteral("glowColor"), QStringLiteral("#ff00ff00"));
            gp.insert(QStringLiteral("useThemeAccent"), false);
            prof.parameters = QVariantMap{{packId, gp}};
            rig.comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});
        } else if (packId == QLatin1StringView("opacity-tint")) {
            QVariantMap tp;
            tp.insert(QStringLiteral("opacity"), 1.0);
            tp.insert(QStringLiteral("tintStrength"), 0.8);
            tp.insert(QStringLiteral("tintColor"), QStringLiteral("#ffff2020"));
            prof.parameters = QVariantMap{{packId, tp}};
            rig.comp.setBackgroundColor({0.05f, 0.05f, 0.05f, 1.0f});
        }
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        tree.setOverride(QStringLiteral("window.tiled"), prof);
        rig.surfaceCtrl.setDecorationTree(tree);

        // Verify direct FramePlan augmentation emits ZERO offscreen passes for every Tier 1 pack.
        rig.comp.frameArena().reset();
        FramePlan plan(rig.comp.frameArena().resource());
        auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
        rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);

        QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::MainPass);
        QCOMPARE(outPass.customShaderDraws.size(), std::size_t{1});
        QVERIFY2(plan.offscreenPasses.empty(),
                 qPrintable(QStringLiteral("Expected 0 offscreen passes for Tier 1 pack ") + packId));

        QVERIFY(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true) >= 1u);
        QImage cap;
        QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, cap));
        if (packId == QLatin1StringView("border")) {
            // Border edge inside [200..204, 240] must show bright green.
            const QColor edgePx = cap.pixelColor(202, 240);
            QVERIFY2(edgePx.green() > 180 && edgePx.red() < 60,
                     qPrintable(QStringLiteral("Expected green Tier 1 border, got rgba(%1,%2,%3,%4)")
                                    .arg(edgePx.red())
                                    .arg(edgePx.green())
                                    .arg(edgePx.blue())
                                    .arg(edgePx.alpha())));
        } else if (packId == QLatin1StringView("border-rgb")) {
            // Animated RGB border edge must differ strongly from the dark interior (0x10, 0x20, 0x30).
            const QColor edgePx = cap.pixelColor(203, 240);
            const int peakChannel = std::max({edgePx.red(), edgePx.green(), edgePx.blue()});
            QVERIFY2(peakChannel > 120,
                     qPrintable(QStringLiteral("Expected bright Tier 1 border-rgb edge, got rgba(%1,%2,%3,%4)")
                                    .arg(edgePx.red())
                                    .arg(edgePx.green())
                                    .arg(edgePx.blue())
                                    .arg(edgePx.alpha())));
        } else if (packId == QLatin1StringView("shadow")) {
            // Drop shadow below the bottom edge (x=320, y=338) must darken the white background.
            const QColor shadowPx = cap.pixelColor(320, 338);
            const QColor farWhite = cap.pixelColor(20, 20);
            QVERIFY2(shadowPx.red() < 220 && farWhite.red() >= 250,
                     qPrintable(QStringLiteral("Expected Tier 1 shadow darkening, got shadow=%1 bg=%2")
                                    .arg(shadowPx.red())
                                    .arg(farWhite.red())));
        } else if (packId == QLatin1StringView("glow")) {
            // Green glow halo outside the left edge (x=194, y=240) must brighten the black background.
            const QColor glowPx = cap.pixelColor(194, 240);
            QVERIFY2(glowPx.green() > 40 && glowPx.green() > glowPx.red() + 20,
                     qPrintable(QStringLiteral("Expected green Tier 1 glow halo, got rgba(%1,%2,%3,%4)")
                                    .arg(glowPx.red())
                                    .arg(glowPx.green())
                                    .arg(glowPx.blue())
                                    .arg(glowPx.alpha())));
        } else if (packId == QLatin1StringView("opacity-tint")) {
            // Tinted window interior must shift strongly red.
            const QColor midPx = cap.pixelColor(320, 240);
            QVERIFY2(midPx.red() > 160 && midPx.red() > midPx.blue() + 80,
                     qPrintable(QStringLiteral("Expected red Tier 1 opacity-tint, got rgba(%1,%2,%3,%4)")
                                    .arg(midPx.red())
                                    .arg(midPx.green())
                                    .arg(midPx.blue())
                                    .arg(midPx.alpha())));
        }
    }

    // Semi-transparent view with shadow underlay must fall back to Tier 2 so the halo does not bleed through.
    {
        PhosphorSurfaceShaders::DecorationProfile shadowProf;
        shadowProf.chain = QStringList{QStringLiteral("shadow")};
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        tree.setOverride(QStringLiteral("window.tiled"), shadowProf);
        rig.surfaceCtrl.setDecorationTree(tree);
        rig.comp.setViewOpacity(vid, 0.5f);

        rig.comp.frameArena().reset();
        FramePlan plan(rig.comp.frameArena().resource());
        auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
        rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);
        QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::OffscreenChain);
        QVERIFY(!plan.offscreenPasses.empty());
    }

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::tier1SharedDualKawaseBackdropGlassAndFloatingTier2()
{
    // Verify shared backdrop remap gating rejects commented includes and bare iChannel references.
    QVERIFY(!AsyncShaderBaker::canRemapSharedBlurredBackdrop(
        QStringLiteral("// #include <surface_multipass.glsl>\nvec4 c = surfaceBlurTexel(uv);\n")));
    QVERIFY(!AsyncShaderBaker::canRemapSharedBlurredBackdrop(QStringLiteral(
        "#include <surface_multipass.glsl>\nvec4 c = texture(iChannel0, uv) + surfaceBlurTexel(uv);\n")));
    QVERIFY(AsyncShaderBaker::canRemapSharedBlurredBackdrop(
        QStringLiteral("#include <surface_multipass.glsl>\nvec4 c = surfaceBlurTexel(uv);\n")));

    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));

    QVERIFY(rig.waitForSurfacePack(QStringLiteral("glass"), /*waitShared=*/true));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("blur"), /*waitShared=*/true));

    // Place a bright red solid node on the BACKGROUND layer for the shared Dual-Kawase blur target.
    const NodeId bgLayer = rig.comp.layerRoot(0);
    const NodeId redBgNode = rig.comp.scene().createNode(NodeKind::Rect, bgLayer, "tier1-glass-bg");
    QVERIFY(redBgNode.isValid());
    rig.comp.scene().setGeometry(redBgNode, RectI{0, 0, 640, 480});
    rig.comp.scene().setColor(redBgNode, {0.95f, 0.05f, 0.05f, 1.0f});
    rig.comp.scene().setOpaque(redBgNode, true);
    rig.comp.scene().setEnabled(redBgNode, true);
    rig.comp.markStaticBackdropDirty();

    PhosphorSurfaceShaders::DecorationProfile glassProf;
    glassProf.chain = QStringList{QStringLiteral("glass")};
    QVariantMap gp;
    gp.insert(QStringLiteral("blurRadius"), 24);
    gp.insert(QStringLiteral("contentOpacity"), 0.2);
    gp.insert(QStringLiteral("tintStrength"), 0.0);
    gp.insert(QStringLiteral("cornerRadius"), 0);
    glassProf.parameters = QVariantMap{{QStringLiteral("glass"), gp}};

    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window"), glassProf);
    rig.surfaceCtrl.setDecorationTree(tree);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 160, 0xFF080808u, "Shared Glass"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{120, 140, 220, 160});
    rig.comp.setViewFloating(vid, false);
    rig.comp.setViewServerDecorations(vid, false);

    // 1. Tiled glass lifts to Tier 1 with shared Dual-Kawase blur target and zero offscreen passes.
    {
        rig.comp.frameArena().reset();
        FramePlan plan(rig.comp.frameArena().resource());
        auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
        rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);

        QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::MainPass);
        QVERIFY(plan.offscreenPasses.empty());
        QVERIFY(outPass.hasStaticBlur);
        QCOMPARE(outPass.maxStaticBlurRadiusPx, std::uint16_t{24});
        QVERIFY(rig.surfaceCtrl.tier1SharedBackdropViewCount() >= std::uint64_t{1});
        QVERIFY(!outPass.customShaderDraws.empty());
        QVERIFY(outPass.customShaderDraws.back().useSharedBlurredBackdrop);
        QCOMPARE(outPass.customShaderDraws.back().bufferCount, std::uint8_t{0});
    }

    QVERIFY(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true) >= 1u);
    QImage img;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
    const QColor centerPx = img.pixelColor(230, 220);
    QVERIFY2(centerPx.red() > 110 && centerPx.red() > centerPx.green() + 60,
             qPrintable(QStringLiteral("Expected red shared Dual-Kawase glass backdrop, got rgba(%1,%2,%3,%4)")
                            .arg(centerPx.red())
                            .arg(centerPx.green())
                            .arg(centerPx.blue())
                            .arg(centerPx.alpha())));

    // 2. Floating glass promotes to Tier 2 offscreen live backdrop capture.
    rig.comp.setViewFloating(vid, true);
    {
        rig.comp.frameArena().reset();
        FramePlan plan(rig.comp.frameArena().resource());
        auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
        rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);

        QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::OffscreenChain);
        QVERIFY(!plan.offscreenPasses.empty());
    }

    // 3. HiDPI scaling multiplies metadata default blurRadius (16 for glass) by output scale.
    {
        PhosphorSurfaceShaders::DecorationProfile defaultGlassProf;
        defaultGlassProf.chain = QStringList{QStringLiteral("glass")};
        PhosphorSurfaceShaders::DecorationProfileTree defaultTree;
        defaultTree.setOverride(QStringLiteral("window"), defaultGlassProf);
        rig.surfaceCtrl.setDecorationTree(defaultTree);
        rig.comp.setViewFloating(vid, false);
        QVERIFY(rig.comp.setOutputScale(rig.outId, 2.0));
        rig.comp.setViewGeometry(vid, RectI{20, 20, 220, 160});

        rig.comp.frameArena().reset();
        FramePlan plan(rig.comp.frameArena().resource());
        auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 320, 240});
        buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
        rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);

        QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::MainPass);
        QCOMPARE(outPass.maxStaticBlurRadiusPx, std::uint16_t{32});
    }

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::tier2OffscreenChainAndAnimationClassification()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));

    // 1. Animation pack lift-tier classification.
    for (const QString& distortingId :
         {QStringLiteral("genie"), QStringLiteral("broken-glass"), QStringLiteral("incinerate")}) {
        QVERIFY(rig.animCtrl.registry().hasEffect(distortingId));
        QCOMPARE(AnimationPackController::classifyAnimationLiftTier(rig.animCtrl.registry().effect(distortingId)),
                 ShaderLiftTier::OffscreenChain);
    }
    QVERIFY(rig.animCtrl.registry().hasEffect(QStringLiteral("fade")));
    QCOMPARE(AnimationPackController::classifyAnimationLiftTier(rig.animCtrl.registry().effect(QStringLiteral("fade"))),
             ShaderLiftTier::MainPass);

    // 2. Multi-pack surface chain promotes to Tier 2 offscreen chain with explicit pass dependencies.
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("glow")));

    PhosphorSurfaceShaders::DecorationProfile chainProf;
    chainProf.chain = QStringList{QStringLiteral("border"), QStringLiteral("glow")};
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window.tiled"), chainProf);
    rig.surfaceCtrl.setDecorationTree(tree);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 160, 0xFF102030u, "Tier 2 Multi-Pack"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{160, 140, 220, 160});
    rig.comp.setViewServerDecorations(vid, false);

    rig.comp.frameArena().reset();
    FramePlan plan(rig.comp.frameArena().resource());
    auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
    OutputDamageRing::DamageList fullDmg;
    fullDmg.add(RectI{0, 0, 640, 480});
    buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                         rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
    rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);

    QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::OffscreenChain);
    QVERIFY(rig.surfaceCtrl.tier2OffscreenViewCount() >= std::uint64_t{1});
    QVERIFY(plan.offscreenPasses.size() >= 2u);
    QCOMPARE(plan.offscreenPasses[0].stageKind, PassStageKind::SurfaceDecoration);
    QVERIFY(plan.offscreenPasses[0].cacheNode.isValid());
    QVERIFY(plan.offscreenPasses[1].dependsOnCount >= 1u);
    QCOMPARE(plan.offscreenPasses[1].dependsOnTargets[0], plan.offscreenPasses[0].targetId);
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::builtInSsdBorderAndShadowUnificationThroughTier1()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));

    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("shadow")));

    // Bright white background so dark drop shadow and bright cyan border are unmistakable.
    rig.comp.setBackgroundColor({1.0f, 1.0f, 1.0f, 1.0f});

    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.borderWidth = 4;
    style.inactiveBorderWidth = 2;
    style.activeBorderColor = {0.0f, 1.0f, 1.0f, 1.0f};
    style.cornerRadii = {8, 8, 8, 8};
    style.shadowEnabled = true;
    style.shadowRadius = 24;
    style.shadowOffsetX = 0;
    style.shadowOffsetY = 6;
    style.shadowColor = {0.0f, 0.0f, 0.0f, 0.9f};
    rig.comp.setDecorationStyle(style);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFF182430u, "Unified SSD"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.focusView(vid);

    // Built-in SSD border and shadow unify through Tier 1 with zero offscreen passes.
    {
        rig.comp.frameArena().reset();
        FramePlan plan(rig.comp.frameArena().resource());
        auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
        rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);

        QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::MainPass);
        QVERIFY(plan.offscreenPasses.empty());
        QCOMPARE(outPass.customShaderDraws.size(), std::size_t{2});
    }

    QImage img;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));

    // Left outer border pixel at x=198, y=230 must show bright cyan from the Tier 1 border pack.
    const QColor borderPx = img.pixelColor(198, 230);
    QVERIFY2(borderPx.green() > 180 && borderPx.blue() > 180 && borderPx.red() < 60,
             qPrintable(QStringLiteral("Expected cyan Tier 1 SSD border, got rgba(%1,%2,%3,%4)")
                            .arg(borderPx.red())
                            .arg(borderPx.green())
                            .arg(borderPx.blue())
                            .arg(borderPx.alpha())));

    // Shadow below the bottom border (x=310, y=312) must darken the white background.
    const QColor shadowPx = img.pixelColor(310, 312);
    const QColor farWhite = img.pixelColor(20, 20);
    QVERIFY2(shadowPx.red() < 220 && farWhite.red() >= 250,
             qPrintable(QStringLiteral("Expected Tier 1 SSD shadow darkening, got shadow=%1 bg=%2")
                            .arg(shadowPx.red())
                            .arg(farWhite.red())));

    // An explicit empty chain inherited from "window" must suppress built-in SSD pack synthesis.
    {
        PhosphorSurfaceShaders::DecorationProfile emptyProf;
        emptyProf.chain = QStringList{};
        PhosphorSurfaceShaders::DecorationProfileTree emptyTree;
        emptyTree.setOverride(QStringLiteral("window"), emptyProf);
        rig.surfaceCtrl.setDecorationTree(emptyTree);

        rig.comp.frameArena().reset();
        FramePlan plan(rig.comp.frameArena().resource());
        auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(rig.comp, rig.outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
        rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);

        QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::ZeroCopy);
        QVERIFY(outPass.customShaderDraws.empty());
    }

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::borderOfAnUnfocusedWindowLiesOnItsSurface_data()
{
    QTest::addColumn<bool>("dark");
    QTest::addColumn<QColor>("userColor");
    QTest::addColumn<QString>("ruleActive");
    QTest::addColumn<QString>("ruleInactive");
    QTest::addColumn<bool>("ruleShowsBorder");
    QTest::addColumn<bool>("urgent");
    QTest::addColumn<QColor>("onBlack");
    QTest::addColumn<QColor>("onWhite");
    const QColor none;
    const QString no;
    // The line of the theme over the surface of the theme, and the same color on each wallpaper.
    const QColor darkLine(27, 36, 55);
    const QColor lightLine(217, 221, 226);
    QTest::newRow("dark theme") << true << none << no << no << false << false << darkLine << darkLine;
    QTest::newRow("light theme") << false << none << no << no << false << false << lightLine << lightLine;
    // A color that the user or a rule chose keeps its own alpha.
    const QString half = QStringLiteral("#80ff0000");
    const QColor halfOnBlack(128, 0, 0);
    const QColor halfOnWhite(255, 127, 127);
    QTest::newRow("color of the user") << false << QColor(half) << no << no << false << false << halfOnBlack
                                       << halfOnWhite;
    QTest::newRow("color of a rule") << false << none << no << half << false << false << halfOnBlack << halfOnWhite;
    QTest::newRow("color of a rule that shows the border")
        << false << none << no << half << true << false << halfOnBlack << halfOnWhite;
    QTest::newRow("a rule with only the active color sets both")
        << false << none << half << no << false << false << halfOnBlack << halfOnWhite;
    // The accent of a rule is the one of the live theme.
    const QString accent = QStringLiteral("accent");
    const QColor lightAccent(37, 99, 235);
    QTest::newRow("accent in a rule") << false << none << accent << no << false << false << lightAccent << lightAccent;
    QTest::newRow("accent in a rule that shows the border")
        << false << none << accent << no << true << false << lightAccent << lightAccent;
    const QColor danger(244, 63, 94);
    QTest::newRow("an urgent window with a rule") << false << none << half << half << false << true << danger << danger;
}

void TestPhase14ShaderLifting::borderOfAnUnfocusedWindowLiesOnItsSurface()
{
    QFETCH(const bool, dark);
    QFETCH(const QColor, userColor);
    QFETCH(const QString, ruleActive);
    QFETCH(const QString, ruleInactive);
    QFETCH(const bool, ruleShowsBorder);
    QFETCH(const bool, urgent);
    QFETCH(const QColor, onBlack);
    QFETCH(const QColor, onWhite);

    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);

    const auto rgba = [](const QColor& color) {
        return std::array<float, 4>{color.redF(), color.greenF(), color.blueF(), color.alphaF()};
    };
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    // Wide enough for a pixel that the soft edges of the border do not reach.
    style.borderWidth = 8; // an urgent window has this one
    style.inactiveBorderWidth = 8;
    style.shadowEnabled = false;
    if (userColor.isValid()) {
        style.inactiveBorderColor = rgba(userColor);
    }
    rig.comp.setDecorationStyle(style);
    if (!dark) {
        DecorationPalette light;
        light.surface = rgba(QColor(QStringLiteral("#F8FAFC")));
        light.accent = rgba(QColor(QStringLiteral("#2563EB")));
        light.line = rgba(QColor(QStringLiteral("#210B1730")));
        rig.comp.setDecorationPalette(light);
    }

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFF182430u, "Unfocused"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    rig.comp.setViewServerDecorations(vid, true);
    if (!ruleActive.isEmpty() || !ruleInactive.isEmpty()) {
        SurfaceDecorationController::ViewRuleOverrides rule;
        if (ruleShowsBorder) {
            rule.borderVisible = true;
            rule.borderWidth = 8;
        }
        if (!ruleActive.isEmpty()) {
            rule.borderColorActive = ruleActive;
        }
        if (!ruleInactive.isEmpty()) {
            rule.borderColorInactive = ruleInactive;
        }
        rig.surfaceCtrl.setViewRuleOverrides(vid, rule);
    }
    rig.comp.focusView(ViewId{});
    if (urgent) {
        QVERIFY(rig.comp.setViewUrgent(vid, true));
    }
    QVERIFY(!rig.comp.activeView().isValid());

    for (const bool white : {false, true}) {
        const float ground = white ? 1.0f : 0.0f;
        rig.comp.setBackgroundColor({ground, ground, ground, 1.0f});
        // A capture reads the last frame, and that frame has the old background.
        QCOMPARE(rig.renderer.renderFrame(rig.comp, white ? 32 : 16, /*forceRenderAll=*/true), std::uint32_t{1});
        QImage img;
        QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
        const QColor seen = img.pixelColor(196, 230);
        const QColor expected = white ? onWhite : onBlack;
        QVERIFY2(std::abs(seen.red() - expected.red()) <= 2 && std::abs(seen.green() - expected.green()) <= 2
                     && std::abs(seen.blue() - expected.blue()) <= 2,
                 qPrintable(QStringLiteral("%1 on %2, expected %3")
                                .arg(seen.name(), white ? QStringLiteral("white") : QStringLiteral("black"),
                                     expected.name())));
    }
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::borderFillsItsPixelsOnAStraightEdge()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.borderWidth = 2;
    style.activeBorderColor = {1.0f, 0.0f, 0.0f, 1.0f};
    style.inactiveBorderWidth = 1;
    style.shadowEnabled = false;
    rig.comp.setDecorationStyle(style);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFF182430u, "Edge"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    rig.comp.setViewServerDecorations(vid, true);

    std::uint32_t frame = 0;
    for (const bool focused : {false, true}) {
        rig.comp.focusView(focused ? vid : ViewId{});
        const QColor line = focused ? QColor(255, 0, 0) : QColor(27, 36, 55);
        const int width = focused ? 2 : 1;
        for (const bool white : {false, true}) {
            const float ground = white ? 1.0f : 0.0f;
            rig.comp.setBackgroundColor({ground, ground, ground, 1.0f});
            frame += 16;
            QCOMPARE(rig.renderer.renderFrame(rig.comp, frame, /*forceRenderAll=*/true), std::uint32_t{1});
            QImage img;
            QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
            const auto check = [&](int x, const QColor& expected) {
                const QColor seen = img.pixelColor(x, 230);
                QVERIFY2(std::abs(seen.red() - expected.red()) <= 1 && std::abs(seen.green() - expected.green()) <= 1
                             && std::abs(seen.blue() - expected.blue()) <= 1,
                         qPrintable(QStringLiteral("%1 at %2, expected %3, focused %4, white %5")
                                        .arg(seen.name())
                                        .arg(x)
                                        .arg(expected.name())
                                        .arg(focused)
                                        .arg(white)));
            };
            // The wallpaper, each pixel of the border, and the window.
            check(199 - width, white ? QColor(255, 255, 255) : QColor(0, 0, 0));
            for (int x = 200 - width; x < 200; ++x) {
                check(x, line);
            }
            check(200, QColor(0x18, 0x24, 0x30));
        }
    }
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::borderTouchesTheWindowAtEachScale_data()
{
    QTest::addColumn<double>("scale");
    QTest::addColumn<int>("ruleWidth");
    QTest::addColumn<bool>("translucent");
    QTest::addColumn<bool>("chain");
    for (const double scale : {1.0, 1.25, 1.5}) {
        const int percent = static_cast<int>(scale * 100.0);
        QTest::addRow("style at %d", percent) << scale << 0 << false << false;
        QTest::addRow("style in a chain at %d", percent) << scale << 0 << false << true;
        QTest::addRow("rule at %d", percent) << scale << 5 << false << false;
        QTest::addRow("translucent rule at %d", percent) << scale << 5 << true << false;
    }
}

/// The border has whole pixels, and no wallpaper shows between it and the window, also not in the round corners.
void TestPhase14ShaderLifting::borderTouchesTheWindowAtEachScale()
{
    QFETCH(double, scale);
    QFETCH(int, ruleWidth);
    QFETCH(bool, translucent);
    QFETCH(bool, chain);
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.comp.setOutputScale(rig.outId, scale));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.cornerRadii = {10, 10, 10, 10};
    style.borderWidth = 2;
    style.activeBorderColor = {1.0f, 0.0f, 0.0f, 1.0f};
    style.inactiveBorderWidth = 1;
    style.inactiveBorderColor = {1.0f, 0.0f, 0.0f, 1.0f};
    style.shadowEnabled = false;
    rig.comp.setDecorationStyle(style);
    rig.comp.setBackgroundColor({0.0f, 1.0f, 0.0f, 1.0f});

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFF000060u, "Gap"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, true);
    SurfaceDecorationController::ViewRuleOverrides rule;
    if (chain) {
        rule.opacityTintVisible = true;
        rule.tintColor = QStringLiteral("#ff000060");
        rule.tintStrength = 0.01;
        QVERIFY(rig.waitForSurfacePack(QStringLiteral("opacity-tint")));
        rig.surfaceCtrl.setViewRuleOverrides(vid, rule);
    }
    if (ruleWidth > 0) {
        rule.borderWidth = ruleWidth;
        const QString color = translucent ? QStringLiteral("#80ff0000") : QStringLiteral("#ffff0000");
        rule.borderColorActive = color;
        rule.borderColorInactive = color;
        rig.surfaceCtrl.setViewRuleOverrides(vid, rule);
    }

    std::uint32_t frame = 0;
    for (const bool focused : {false, true}) {
        rig.comp.focusView(focused ? vid : ViewId{});
        // The border of a rule uses all the room that the style has outside the window.
        const int outside = focused || ruleWidth > 0 ? 2 : 1;
        const int outsidePx = static_cast<int>(std::lround(outside * scale));
        const int overPx = ruleWidth > 0 ? static_cast<int>(std::lround((ruleWidth - outside) * scale)) : 0;
        // Each place of the window inside a pixel.
        for (int step = 0; step < 4; ++step) {
            const RectI geometry{100 + step, 90 + step, 220, 140};
            rig.comp.setViewGeometry(vid, geometry);
            QImage img;
            // The second frame can come from the cached composite.
            for (int pass = 0; pass < 2; ++pass) {
                frame += 16;
                QCOMPARE(rig.renderer.renderFrame(rig.comp, frame, /*forceRenderAll=*/true), std::uint32_t{1});
            }
            QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
            const int left = static_cast<int>(std::lround(geometry.x * scale));
            const int right = static_cast<int>(std::lround((geometry.x + geometry.width) * scale));
            const int bottom = static_cast<int>(std::lround((geometry.y + geometry.height) * scale));
            const int midX = (left + right) / 2;
            const int midY = static_cast<int>(std::lround((geometry.y + 80) * scale));
            const auto name = [&](const QPoint& at) {
                return QStringLiteral("%1 at %2,%3, focused %4, step %5")
                    .arg(img.pixelColor(at).name())
                    .arg(at.x())
                    .arg(at.y())
                    .arg(focused)
                    .arg(step);
            };
            const int tintPx = chain ? 3 : 0; // The tint of 1% lies over the band too.
            // From outside to inside: the wallpaper, the band, and the window.
            const auto edge = [&](const QPoint& first, const QPoint& in) {
                const QColor before = img.pixelColor(first - in);
                if (before != QColor(0, 255, 0)) {
                    return name(first - in);
                }
                for (int i = 0; i < outsidePx + overPx; ++i) {
                    const QColor band = img.pixelColor(first + i * in);
                    const bool ok = translucent
                        ? std::abs(band.red() - 128) <= 2 && std::abs(band.green() - 127) <= 2
                        : band.red() >= 255 - tintPx && band.green() == 0 && band.blue() <= tintPx;
                    if (!ok) {
                        return name(first + i * in);
                    }
                }
                const QPoint window = first + (outsidePx + overPx) * in;
                return img.pixelColor(window) == QColor(0, 0, 0x60) ? QString() : name(window);
            };
            QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid),
                     chain || translucent ? ShaderLiftTier::OffscreenChain : ShaderLiftTier::MainPass);
            QCOMPARE(edge({left - outsidePx, midY}, {1, 0}), QString());
            QCOMPARE(edge({right + outsidePx - 1, midY}, {-1, 0}), QString());
            QCOMPARE(edge({midX, bottom + outsidePx - 1}, {0, -1}), QString());
            if (translucent) {
                continue;
            }
            // In the bottom corners, the wallpaper ends at the band and does not come back. The story draws its border
            // over the body of the window. Two soft edges on each other can leave 3% here. In a chain, the pack also
            // fades the window below the soft edge of its band, and that leaves a quarter.
            const int allowed = chain ? 66 : 8;
            for (int y = bottom - 24; y < bottom + outsidePx; ++y) {
                for (const bool fromLeft : {true, false}) {
                    int last = 255;
                    for (int i = 0; i < 24; ++i) {
                        const QPoint at(fromLeft ? left - outsidePx + i : right + outsidePx - 1 - i, y);
                        const int green = img.pixelColor(at).green();
                        QVERIFY2(green <= last + allowed, qPrintable(name(at)));
                        last = std::min(last, green);
                    }
                }
            }
        }
    }
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

/// At a fractional scale, the title bar can have another height in pixels after a move. The cached picture of the
/// window is then not the right one.
void TestPhase14ShaderLifting::cachedWindowFollowsThePixelsOfItsPlace()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.comp.setOutputScale(rig.outId, 1.25));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("opacity-tint")));
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 30;
    // This width is a whole number of pixels, so only the place inside a pixel changes with a move.
    style.borderWidth = 4;
    style.shadowEnabled = false;
    rig.comp.setDecorationStyle(style);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 142, 0xFFF0F0F0u, "Phase"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.focusView(vid);
    SurfaceDecorationController::ViewRuleOverrides tint;
    tint.opacityTintVisible = true;
    tint.tintColor = QStringLiteral("#ff402040");
    tint.tintStrength = 0.01;
    rig.surfaceCtrl.setViewRuleOverrides(vid, tint);

    // The frame is 215 px high at each place. The title bar has 38 px at the first place and 37 px at the second one.
    // The last two have the same place in a pixel, but a half above the output rounds to the other side.
    std::uint32_t timeMs = 0;
    for (const int y : {90, 92, 18, -6}) {
        rig.comp.setViewGeometry(vid, RectI{100, y, 220, 142});
        const std::uint64_t hits = rig.surfaceCtrl.staticCompositeCacheHits();
        for (int frame = 0; frame < 2; ++frame) {
            timeMs += 16;
            QCOMPARE(rig.renderer.renderFrame(rig.comp, timeMs, /*forceRenderAll=*/true), std::uint32_t{1});
            // Each move here gives other pixels, so only the second frame takes the picture of an earlier one.
            QCOMPARE(rig.surfaceCtrl.staticCompositeCacheHits() > hits, frame > 0);
        }
        QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::OffscreenChain);
        QImage img;
        QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
        // The content ends the window at the bottom. The title bar above it is dark.
        const int top = static_cast<int>(std::lround(y * 1.25));
        if (top > 0) {
            QVERIFY2(img.pixelColor(262, top).green() > 200, qPrintable(QStringLiteral("content at %1").arg(y)));
            QVERIFY2(img.pixelColor(262, top - 1).green() < 100, qPrintable(QStringLiteral("title bar at %1").arg(y)));
        }
        const int bottom = static_cast<int>(std::lround((y + 142) * 1.25));
        QVERIFY(img.pixelColor(262, bottom - 1).green() > 200);
        QVERIFY(img.pixelColor(262, bottom).green() < 200);
    }
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::blurOfAPartFollowsTheCurveOfTheWindow_data()
{
    QTest::addColumn<QString>("kind");
    QTest::newRow("style") << QStringLiteral("style");
    QTest::newRow("tint") << QStringLiteral("tint");
    QTest::newRow("border of a rule") << QStringLiteral("border");
}

/// The client can blur a part of its window only. The blur has the round corners of the window and no others.
void TestPhase14ShaderLifting::blurOfAPartFollowsTheCurveOfTheWindow()
{
    QFETCH(QString, kind);
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("opacity-tint")));
    rig.comp.setBackgroundColor({1.0f, 1.0f, 1.0f, 1.0f});
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.cornerRadii = {20, 20, 20, 20};
    style.borderWidth = 0;
    style.inactiveBorderWidth = 0;
    style.shadowEnabled = false;
    rig.comp.setDecorationStyle(style);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0x80402040u, "Part"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, kind != QLatin1String("border"));
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    rig.comp.focusView(vid);
    SurfaceDecorationController::ViewRuleOverrides rule;
    if (kind == QLatin1String("tint")) {
        rule.opacityTintVisible = true;
        rule.tintColor = QStringLiteral("#ff402040");
        rule.tintStrength = 0.01;
    } else if (kind == QLatin1String("border")) {
        // The outer radius is 20 px.
        rule.borderVisible = true;
        rule.borderWidth = 2;
        rule.borderRadius = 18;
        rule.borderColorActive = QStringLiteral("#80ff0000");
        rule.borderColorInactive = QStringLiteral("#80ff0000");
    }
    rig.surfaceCtrl.setViewRuleOverrides(vid, rule);
    const ViewHot* const vh = rig.comp.views().hot(vid);
    Scene& scene = rig.comp.scene();
    const NodeId blur = scene.createNode(NodeKind::Blur, vh->viewRootNode, "view-blur");
    rig.comp.views().hot(vid)->blurNode = blur;
    scene.setView(blur, vid);
    scene.setSurface(blur, vh->surface);
    // The blur is dark, and all else behind the window is white. The scene permits no lower brightness.
    BlurParams params;
    params.strength = 1.0f;
    params.radiusPx = 4;
    params.brightness = 0.2f;
    scene.setBlurParams(blur, params);
    scene.placeBefore(blur, rig.comp.surfaces().hot(vh->surface)->containerNode);

    std::uint32_t timeMs = 0;
    const auto draw = [&](const RectI& part, QImage& out) {
        scene.setGeometry(blur, part);
        rig.comp.syncViewDecorations(vid);
        for (int frame = 0; frame < 2; ++frame) {
            timeMs += 16;
            (void)rig.renderer.renderFrame(rig.comp, timeMs, /*forceRenderAll=*/true);
        }
        return (rig.surfaceCtrl.lastLiftTierForView(vid) != ShaderLiftTier::OffscreenChain)
            == (kind == QLatin1String("style"))
            && rig.renderer.captureOutput(rig.comp, rig.outId, out);
    };
    const auto at = [](const QImage& img, int x, int y) {
        return img.pixelColor(200 + x, 160 + y);
    };
    QImage img;
    // The corner of this part is inside the curve, so the part stays square.
    QVERIFY(draw(RectI{8, 40, 204, 92}, img));
    for (const int x : {8, 211}) {
        QVERIFY2(at(img, x, 131).green() < 65, qPrintable(at(img, x, 131).name()));
        QVERIFY2(at(img, x, 41).green() < 65, qPrintable(at(img, x, 41).name()));
    }
    QVERIFY2(at(img, 100, 133).green() > 100, qPrintable(at(img, 100, 133).name()));
    // A narrow part takes the whole curve of the window.
    QVERIFY(draw(RectI{5, 40, 10, 100}, img));
    QVERIFY2(at(img, 5, 139).green() > 250, qPrintable(at(img, 5, 139).name()));
    QVERIFY2(at(img, 5, 137).green() > 250, qPrintable(at(img, 5, 137).name()));
    QVERIFY2(at(img, 12, 125).green() < 65, qPrintable(at(img, 12, 125).name()));
    // An edge of the window with a wide part.
    QVERIFY(draw(RectI{0, 40, 30, 100}, img));
    QVERIFY2(at(img, 2, 137).green() > 250, qPrintable(at(img, 2, 137).name()));
    QVERIFY2(at(img, 25, 135).green() < 65, qPrintable(at(img, 25, 135).name()));
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

/// The window goes a little below an opaque border, and its blur must go as far. If not, the sharp wallpaper shows at
/// the inner edge of the border.
void TestPhase14ShaderLifting::blurGoesBelowAnOpaqueBorder()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    rig.comp.setBackgroundColor({1.0f, 1.0f, 1.0f, 1.0f});
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.cornerRadii = {20, 20, 20, 20};
    style.borderWidth = 3;
    style.inactiveBorderWidth = 3;
    style.activeBorderColor = {1.0f, 0.0f, 0.0f, 1.0f};
    style.inactiveBorderColor = {1.0f, 0.0f, 0.0f, 1.0f};
    style.shadowEnabled = false;
    rig.comp.setDecorationStyle(style);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0x80402040u, "Blur"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    rig.comp.focusView(vid);
    const ViewHot* const vh = rig.comp.views().hot(vid);
    Scene& scene = rig.comp.scene();
    const NodeId blur = scene.createNode(NodeKind::Blur, vh->viewRootNode, "view-blur");
    rig.comp.views().hot(vid)->blurNode = blur;
    scene.setView(blur, vid);
    scene.setSurface(blur, vh->surface);
    BlurParams params;
    params.strength = 1.0f;
    params.radiusPx = 4;
    params.brightness = 0.2f;
    scene.setBlurParams(blur, params);
    scene.placeBefore(blur, rig.comp.surfaces().hot(vh->surface)->containerNode);
    scene.setGeometry(blur, RectI{0, 0, 220, 140});
    rig.comp.syncViewDecorations(vid);
    for (std::uint32_t frame = 1; frame <= 2; ++frame) {
        (void)rig.renderer.renderFrame(rig.comp, frame * 16, /*forceRenderAll=*/true);
    }
    QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::MainPass);
    QImage img;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
    const QColor inside = img.pixelColor(300, 280);
    QVERIFY2(inside.green() > 40 && inside.green() < 65, qPrintable(inside.name()));
    // The red part of a pixel tells how much of it the border covers. The rest must be the blurred window.
    for (int y = 281; y < 299; ++y) {
        bool isBorder = false;
        for (int x = 260; x > 190 && !isBorder; --x) {
            const QColor color = img.pixelColor(x, y);
            const double border = (color.red() - inside.red()) / (255.0 - inside.red());
            isBorder = border > 0.97;
            QVERIFY2(color.green() <= inside.green() * (1.0 - border) + 6.0,
                     qPrintable(QStringLiteral("%1 at %2,%3").arg(color.name()).arg(x).arg(y)));
        }
        QVERIFY(isBorder);
    }
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

/// A theme can bring the pack `border`. The size of the border then comes from the pack, not from the style.
void TestPhase14ShaderLifting::borderPackOfAThemeKeepsItsSize()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    QTemporaryDir theme;
    QVERIFY(theme.isValid());
    QFile manifest(theme.filePath(QStringLiteral("manifest.json")));
    QVERIFY(manifest.open(QIODevice::WriteOnly));
    manifest.write(R"json({"id":"plain","name":"Plain","surfaceShaderPack":"border"})json");
    manifest.close();
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.shadowEnabled = false;
    style.decorationTheme = theme.path().toStdString();
    rig.comp.setDecorationStyle(style);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFF000060u, "Theme"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.setViewGeometry(vid, RectI{100, 90, 220, 140});
    rig.comp.focusView(vid);
    for (std::uint32_t frame = 1; frame <= 2; ++frame) {
        QCOMPARE(rig.renderer.renderFrame(rig.comp, frame * 16, /*forceRenderAll=*/true), std::uint32_t{1});
    }
    QImage img;
    QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
    // The pack has a default width of 2 px, inside the window.
    const QColor content(0, 0, 0x60);
    const auto distance = [&](int x) {
        const QColor at = img.pixelColor(x, 170);
        return std::abs(at.red() - content.red()) + std::abs(at.green() - content.green())
            + std::abs(at.blue() - content.blue());
    };
    QVERIFY(distance(100) > 60);
    QVERIFY2(distance(101) * 2 > distance(100), qPrintable(img.pixelColor(101, 170).name()));
    QCOMPARE(img.pixelColor(104, 170), content);
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::borderHasTheSizeOfARule_data()
{
    QTest::addColumn<int>("width");
    QTest::addColumn<int>("radius");
    QTest::addColumn<QString>("color");
    QTest::addColumn<bool>("hidden");
    QTest::addColumn<QPoint>("at");
    QTest::addColumn<QColor>("seen");
    // The frame is 200,128 to 420,300. The border of the style is 2 px wide outside it, with a radius of 8.
    const QString green = QStringLiteral("#ff00ff00");
    const QString halfRed = QStringLiteral("#80ff0000");
    const QColor band(0, 255, 0);
    const QColor window(200, 40, 200);
    const QColor ground(0, 0, 0);
    const auto row = [](const char* name, int width, int radius, const QString& color, bool hidden, QPoint at,
                        const QColor& seen) {
        QTest::newRow(name) << width << radius << color << hidden << at << seen;
    };
    row("a wide border covers the edge of the window", 10, -1, green, false, {204, 230}, band);
    row("a wide border covers the title bar", 10, -1, green, false, {310, 132}, band);
    row("a wide border ends in the window", 10, -1, green, false, {211, 230}, window);
    row("a wide border does not leave its place", 10, -1, green, false, {196, 230}, ground);
    row("a wide border that lets light through shows no window", 10, -1, halfRed, false, {204, 230}, QColor(128, 0, 0));
    row("no border", 0, -1, green, false, {199, 230}, ground);
    row("the window stays without a border", 0, -1, green, false, {202, 230}, window);
    row("no border in a rule that hides it", 10, -1, green, true, {204, 230}, window);
    row("round corners", -1, 30, green, false, {204, 296}, ground);
    row("round corners without a border", 0, 30, green, false, {204, 296}, ground);
    row("round corners in a rule that hides the border", -1, 30, green, true, {204, 296}, ground);
    row("square corners", -1, 0, green, false, {201, 298}, window);
    row("the band follows the round corners", 10, 30, green, false, {213, 286}, band);
    // The radius is larger than half of the title bar, so the corner goes on in the content.
    row("the title bar has round corners", -1, 30, green, false, {206, 134}, ground);
    row("the title bar has round corners without a border", 0, 30, green, false, {206, 134}, ground);
    row("the title bar has round corners with a hidden border", -1, 30, green, true, {206, 134}, ground);
    row("the corner goes on below the title bar", 0, 50, green, false, {200, 161}, ground);
    row("the title bar does not leave a wide round border", 10, 30, green, false, {201, 129}, ground);
    row("the window does not leave a wide round border", 10, 30, green, false, {201, 299}, ground);
}

void TestPhase14ShaderLifting::borderHasTheSizeOfARule()
{
    QFETCH(const int, width);
    QFETCH(const int, radius);
    QFETCH(const QString, color);
    QFETCH(const bool, hidden);
    QFETCH(const QPoint, at);
    QFETCH(const QColor, seen);

    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    rig.comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});

    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.borderWidth = 2;
    style.inactiveBorderWidth = 2;
    style.cornerRadii = {8, 8, 8, 8};
    style.shadowEnabled = false;
    rig.comp.setDecorationStyle(style);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFFC828C8u, "Border size"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    rig.comp.focusView(vid);

    std::uint32_t timeMs = 0;
    const auto picture = [&]() {
        timeMs += 16;
        QImage img;
        // A capture reads the last frame.
        if (rig.renderer.renderFrame(rig.comp, timeMs, /*forceRenderAll=*/true) != 1u
            || !rig.renderer.captureOutput(rig.comp, rig.outId, img)) {
            return QImage();
        }
        return img;
    };
    const QImage before = picture();
    QVERIFY(!before.isNull());
    const RectI geometry = rig.comp.views().hot(vid)->geometry;
    const ExclusiveInsets insets = rig.comp.viewDecorationInsets(vid);

    SurfaceDecorationController::ViewRuleOverrides rule;
    if (width >= 0) {
        rule.borderWidth = width;
    }
    if (radius >= 0) {
        rule.borderRadius = radius;
    }
    if (hidden) {
        rule.borderVisible = false;
    }
    rule.borderColorActive = color;
    rig.surfaceCtrl.setViewRuleOverrides(vid, rule);
    const QImage with = picture();
    QVERIFY(!with.isNull());
    const QColor pixel = with.pixelColor(at);
    QVERIFY2(std::abs(pixel.red() - seen.red()) <= 2 && std::abs(pixel.green() - seen.green()) <= 2
                 && std::abs(pixel.blue() - seen.blue()) <= 2,
             qPrintable(QStringLiteral("%1, expected %2").arg(pixel.name(), seen.name())));
    // The rule does not change the size of the window.
    QVERIFY(rig.comp.views().hot(vid)->geometry == geometry);
    QVERIFY(rig.comp.viewDecorationInsets(vid) == insets);

    // Without the rule, the window has the border of the style again.
    rig.surfaceCtrl.clearViewRuleOverrides(vid);
    QCOMPARE(picture(), before);
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::sizeOfARuleKeepsThePlaceOfTheBorder()
{
    // A rule that only shows the border does not move one that the style has.
    DecorationStyle uneven;
    uneven.borderWidth = 2;
    uneven.inactiveBorderWidth = 8;
    const WindowBorderRule shown{.shown = true};
    for (const bool active : {false, true}) {
        const WindowBorder with = uneven.resolvedBorder(shown, false, active, false);
        const WindowBorder without = uneven.resolvedBorder({}, false, active, false);
        QCOMPARE(with.width, without.width);
        QCOMPARE(with.outside, without.outside);
        QVERIFY(with.frameRadii == without.frameRadii);
    }
    // Without a border in the style, there is no place outside, and the new one covers the edge of the window.
    uneven.borderWidth = 0;
    uneven.inactiveBorderWidth = 0;
    const WindowBorder added = uneven.resolvedBorder(shown, false, true, false);
    QCOMPARE(added.width, 1);
    QCOMPARE(added.outside, 0);

    using Radii = std::array<std::uint16_t, 4>;
    DecorationStyle style;
    // Without a rule, the border is the one of the style in each state.
    for (const bool tiled : {false, true}) {
        for (const bool active : {false, true}) {
            for (const bool maximized : {false, true}) {
                const WindowBorder border = style.resolvedBorder({}, tiled, active, maximized);
                QCOMPARE(border.width, style.resolvedBorderWidth(tiled, active, maximized));
                QCOMPARE(border.outside, border.width);
                QVERIFY(border.radii == style.resolvedCornerRadii(tiled, maximized));
                QVERIFY(border.frameRadii == border.radii);
            }
        }
    }
    // The place outside a tiled window is 2 px, with the focus and without it.
    const WindowBorderRule wide{.width = 6, .radius = 12};
    for (const bool active : {false, true}) {
        const WindowBorder border = style.resolvedBorder(wide, /*tiled=*/true, active, /*maximized=*/false);
        QCOMPARE(border.width, 6);
        QCOMPARE(border.outside, 2);
        QVERIFY((border.radii == Radii{12, 12, 12, 12}));
        QVERIFY((border.frameRadii == Radii{16, 16, 16, 16}));
    }
    // The outer edge of the band has a radius of 64 px at most, as the shadow below it.
    const WindowBorder largest = style.resolvedBorder({.width = 20, .radius = 50}, false, true, false);
    QCOMPARE(largest.radii[0] + largest.width, 64);
    // Square corners stay square, and a maximized window has no border.
    const WindowBorder square = style.resolvedBorder({.width = 6, .radius = 0}, false, true, false);
    QVERIFY((square.frameRadii == Radii{0, 0, 0, 0}));
    const WindowBorder maximized = style.resolvedBorder(wide, false, true, /*maximized=*/true);
    QCOMPARE(maximized.width, 0);
    QVERIFY((maximized.frameRadii == Radii{0, 0, 0, 0}));
}

void TestPhase14ShaderLifting::windowBehindShowsThroughAWideBorder()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    rig.comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.borderWidth = 2;
    style.inactiveBorderWidth = 2;
    style.shadowEnabled = false;
    rig.comp.setDecorationStyle(style);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    // Opaque buffers, so the front window hides what is behind it. The window behind is within its frame.
    ShmClient::Window back;
    ShmClient::Window front;
    auto windowGuard = qScopeGuard([&]() {
        client.destroyWindow(front);
        client.destroyWindow(back);
    });
    QVERIFY(client.createWindow(rig.comp, back, 60, 40, 0xFFFFFFFFu, "Behind", WL_SHM_FORMAT_XRGB8888));
    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId backId = rig.comp.views().ids().front();
    QVERIFY(client.createWindow(rig.comp, front, 220, 140, 0xFFC828C8u, "Front", WL_SHM_FORMAT_XRGB8888));
    ViewId frontId;
    for (const ViewId id : rig.comp.views().ids()) {
        if (id != backId) {
            frontId = id;
        }
    }
    QVERIFY(frontId.isValid());
    rig.comp.setViewServerDecorations(backId, false);
    rig.comp.setViewGeometry(backId, RectI{202, 210, 60, 40});
    rig.comp.setViewServerDecorations(frontId, true);
    rig.comp.setViewGeometry(frontId, RectI{200, 160, 220, 140});
    rig.comp.focusView(frontId);

    SurfaceDecorationController::ViewRuleOverrides rule;
    rule.borderWidth = 10;
    rule.borderColorActive = QStringLiteral("#80ff0000");
    rig.surfaceCtrl.setViewRuleOverrides(frontId, rule);

    const auto isColor = [](const QColor& seen, const QColor& expected) {
        return std::abs(seen.red() - expected.red()) <= 2 && std::abs(seen.green() - expected.green()) <= 2
            && std::abs(seen.blue() - expected.blue()) <= 2;
    };
    // More frames must not add more color to the border.
    for (std::uint32_t frame = 1; frame <= 6; ++frame) {
        QCOMPARE(rig.renderer.renderFrame(rig.comp, frame * 16, /*forceRenderAll=*/true), std::uint32_t{1});
        QImage img;
        QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
        const QColor overWindow = img.pixelColor(205, 230);
        QVERIFY2(isColor(overWindow, QColor(255, 127, 127)), qPrintable(overWindow.name()));
        const QColor overGround = img.pixelColor(204, 190);
        QVERIFY2(isColor(overGround, QColor(128, 0, 0)), qPrintable(overGround.name()));
    }
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::ruleKeepsTheDecorationOfTheStyle_data()
{
    QTest::addColumn<int>("styleWidth");
    QTest::addColumn<bool>("showsBorder");
    QTest::addColumn<bool>("showsTint");
    QTest::addColumn<int>("ruleWidth");
    QTest::newRow("a rule that shows the border") << 4 << true << false << -1;
    QTest::newRow("a rule that shows a border that the style does not have") << 0 << true << false << -1;
    QTest::newRow("a rule that shows a wide border") << 4 << true << false << 12;
    QTest::newRow("a rule that shows a tint") << 4 << false << true << -1;
    QTest::newRow("a rule that shows a tint without a border") << 0 << false << true << -1;
    QTest::newRow("a rule that shows a tint and has a wide border") << 4 << false << true << 12;
    QTest::newRow("a rule that shows a tint and a border") << 4 << true << true << -1;
}

/// A rule that shows the border or a tint adds to the decoration of the style. The window keeps its shadow.
void TestPhase14ShaderLifting::ruleKeepsTheDecorationOfTheStyle()
{
    QFETCH(const int, styleWidth);
    QFETCH(const bool, showsBorder);
    QFETCH(const bool, showsTint);
    QFETCH(const int, ruleWidth);

    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    for (const char* const pack : {"border", "shadow", "opacity-tint"}) {
        QVERIFY(rig.waitForSurfacePack(QString::fromLatin1(pack)));
    }
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    rig.comp.setBackgroundColor({1.0f, 1.0f, 1.0f, 1.0f});
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.borderWidth = styleWidth;
    style.inactiveBorderWidth = styleWidth;
    style.activeBorderColor = {0.0f, 1.0f, 0.0f, 1.0f};
    style.cornerRadii = {8, 8, 8, 8};
    style.shadowEnabled = true;
    style.shadowRadius = 24;
    style.shadowOffsetX = 0;
    style.shadowOffsetY = 6;
    style.shadowColor = {0.0f, 0.0f, 0.0f, 0.9f};
    rig.comp.setDecorationStyle(style);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFFC828C8u, "Rule"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    rig.comp.focusView(vid);

    std::uint32_t timeMs = 0;
    const auto picture = [&]() {
        timeMs += 16;
        QImage img;
        if (rig.renderer.renderFrame(rig.comp, timeMs, /*forceRenderAll=*/true) != 1u
            || !rig.renderer.captureOutput(rig.comp, rig.outId, img)) {
            return QImage();
        }
        return img;
    };
    const QImage before = picture();
    QVERIFY(!before.isNull());
    SurfaceDecorationController::ViewRuleOverrides rule;
    if (showsBorder) {
        rule.borderVisible = true;
    }
    if (showsTint) {
        rule.opacityTintVisible = true;
        rule.tintColor = QStringLiteral("#ff0000ff");
        rule.tintStrength = 0.5;
    }
    if (ruleWidth >= 0) {
        rule.borderWidth = ruleWidth;
    }
    rig.surfaceCtrl.setViewRuleOverrides(vid, rule);
    const QImage with = picture();
    QVERIFY(!with.isNull());

    const auto isNear = [](const QColor& a, const QColor& b) {
        return std::abs(a.red() - b.red()) <= 3 && std::abs(a.green() - b.green()) <= 3
            && std::abs(a.blue() - b.blue()) <= 3;
    };
    // The shadow is there, and the rule does not change it.
    const QPoint inShadow(310, 312);
    QVERIFY(before.pixelColor(inShadow).red() < 220);
    const bool newBorder = styleWidth == 0 && showsBorder;
    if (!newBorder) {
        QVERIFY2(isNear(with.pixelColor(inShadow), before.pixelColor(inShadow)),
                 qPrintable(with.pixelColor(inShadow).name()));
    } else {
        QVERIFY(with.pixelColor(inShadow).red() < 220);
    }
    const QColor green(0, 255, 0);
    const auto isBand = [&](const QPoint& at) {
        const QColor c = with.pixelColor(at);
        return c.green() > 200 && c.red() < 60;
    };
    if (styleWidth > 0 && !showsTint) {
        QVERIFY2(isNear(with.pixelColor(198, 230), green), qPrintable(with.pixelColor(198, 230).name()));
    }
    if (newBorder) {
        // The style has no place for a border, so the band covers the edge of the window.
        const QColor edge = with.pixelColor(200, 230);
        QVERIFY2(edge.green() > 150 && edge.red() < 100, qPrintable(edge.name()));
    }
    if (ruleWidth > 0 && !showsTint) {
        QVERIFY2(isBand(QPoint(204, 230)), qPrintable(with.pixelColor(204, 230).name()));
    }
    const QColor window = with.pixelColor(310, 230);
    if (showsTint) {
        QVERIFY2(isNear(window, QColor(100, 20, 228)), qPrintable(window.name()));
        // The tint lies over the border too.
        const QPoint band(ruleWidth > 0 ? 204 : 198, 230);
        if (styleWidth > 0) {
            QVERIFY2(isNear(with.pixelColor(band), QColor(0, 128, 128)), qPrintable(with.pixelColor(band).name()));
        }
    } else {
        QVERIFY2(isNear(window, QColor(200, 40, 200)), qPrintable(window.name()));
    }
    rig.surfaceCtrl.clearViewRuleOverrides(vid);
    QCOMPARE(picture(), before);
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::blurStaysBelowAWideBorder()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("opacity-tint")));
    rig.comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = false;
    rig.comp.setEffectsConfig(fx);
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.shadowEnabled = false;
    rig.comp.setDecorationStyle(style);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0x80402040u, "Blur"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    rig.comp.focusView(vid);
    // This is the node that a blur region of the client makes.
    const ViewHot* const vh = rig.comp.views().hot(vid);
    Scene& scene = rig.comp.scene();
    const NodeId blur = scene.createNode(NodeKind::Blur, vh->viewRootNode, "view-blur");
    scene.setView(blur, vid);
    scene.setSurface(blur, vh->surface);
    scene.setGeometry(blur, RectI{0, 0, 220, 140});
    BlurParams params;
    params.strength = 1.0f;
    params.radiusPx = 8;
    scene.setBlurParams(blur, params);
    scene.placeBefore(blur, rig.comp.surfaces().hot(vh->surface)->containerNode);

    // A sharp edge behind the window. The left side is black.
    const NodeId white = scene.createNode(NodeKind::Rect, rig.comp.layerRoot(0), "white");
    scene.setGeometry(white, RectI{310, 0, 330, 480});
    scene.setColor(white, {1.0f, 1.0f, 1.0f, 1.0f});
    scene.setOpaque(white, true);

    SurfaceDecorationController::ViewRuleOverrides wide;
    wide.borderWidth = 10;
    wide.borderColorActive = QStringLiteral("#80ff0000");
    // The compositor does not decorate this window, so the tint is alone in the chain.
    SurfaceDecorationController::ViewRuleOverrides tint;
    tint.opacityTintVisible = true;
    tint.tintColor = QStringLiteral("#ff402040");
    tint.tintStrength = 0.01;
    struct Case
    {
        const SurfaceDecorationController::ViewRuleOverrides* rule;
        bool decorated;
        ShaderLiftTier tier;
    };
    const std::array<Case, 3> cases{{
        {nullptr, true, ShaderLiftTier::MainPass},
        {&wide, true, ShaderLiftTier::OffscreenChain},
        {&tint, false, ShaderLiftTier::OffscreenChain},
    }};
    std::uint32_t timeMs = 0;
    for (const Case& now : cases) {
        rig.comp.setViewServerDecorations(vid, now.decorated);
        rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
        if (now.rule) {
            rig.surfaceCtrl.setViewRuleOverrides(vid, *now.rule);
        }
        const std::uint64_t hits = rig.surfaceCtrl.staticCompositeCacheHits();
        for (int frame = 0; frame < 4; ++frame) {
            timeMs += 16;
            const std::uint64_t blurs = rig.renderer.stats().liveBlurDraws;
            QCOMPARE(rig.renderer.renderFrame(rig.comp, timeMs, /*forceRenderAll=*/true), std::uint32_t{1});
            QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), now.tier);
            QVERIFY(rig.renderer.stats().liveBlurDraws > blurs);
            QImage img;
            QVERIFY(rig.renderer.captureOutput(rig.comp, rig.outId, img));
            // The blur brings light to the black side, and the window (64, 32, 64) lies over it.
            const QColor content = img.pixelColor(306, 230);
            QVERIFY2(content.green() > 45 && content.green() < 150, qPrintable(content.name()));
            QVERIFY2(std::abs(content.red() - content.green() - 32) <= 4, qPrintable(content.name()));
            if (now.rule == &wide) {
                const QColor band = img.pixelColor(306, 295);
                QVERIFY2(band.green() > 12 && band.green() < 120, qPrintable(band.name()));
                QVERIFY2(std::abs(band.red() - band.green() - 128) <= 4, qPrintable(band.name()));
            }
        }
        if (now.tier == ShaderLiftTier::OffscreenChain) {
            // The blur is there also when the frame takes the composite of an earlier one.
            QVERIFY(rig.surfaceCtrl.staticCompositeCacheHits() > hits);
        }
    }

    // A border that the window did not have cuts the corners, so no blur shows outside them. On the right the
    // desktop is white, and the edge of the white moves to the corner, so a blur there is gray.
    scene.setGeometry(white, RectI{419, 0, 221, 480});
    const auto capture = [&](const SurfaceDecorationController::ViewRuleOverrides& rule, QImage& out) {
        rig.surfaceCtrl.setViewRuleOverrides(vid, rule);
        timeMs += 16;
        (void)rig.renderer.renderFrame(rig.comp, timeMs, /*forceRenderAll=*/true);
        return rig.surfaceCtrl.lastLiftTierForView(vid) == ShaderLiftTier::OffscreenChain
            && rig.renderer.captureOutput(rig.comp, rig.outId, out);
    };
    SurfaceDecorationController::ViewRuleOverrides cut;
    cut.borderVisible = true;
    cut.borderWidth = 4;
    cut.borderRadius = 20;
    cut.borderColorActive = QStringLiteral("#80ff0000");
    cut.borderColorInactive = QStringLiteral("#80ff0000");
    QImage cutImg;
    QVERIFY(capture(cut, cutImg));
    for (const int y : {161, 298}) {
        const QColor corner = cutImg.pixelColor(418, y);
        QVERIFY2(corner.green() <= 2, qPrintable(corner.name()));
    }
    // The blur is still inside: the middle of the right edge gets light.
    QVERIFY(cutImg.pixelColor(412, 230).green() > 45);

    // At a fractional scale, the frame and the blur round to different pixels: 102 * 1.25 is 127.5.
    QVERIFY(rig.comp.setOutputScale(rig.outId, 1.25));
    rig.comp.setViewGeometry(vid, RectI{102, 102, 220, 140});
    scene.setGeometry(white, RectI{0, 0, 101, 384});
    QVERIFY(capture(cut, cutImg));
    QVERIFY2(cutImg.pixelColor(129, 129).green() <= 2, qPrintable(cutImg.pixelColor(129, 129).name()));
    // Just inside the border, 8 px from the white. At the scale of 1 the distance is 7 px.
    QVERIFY2(cutImg.pixelColor(134, 215).green() > 45, qPrintable(cutImg.pixelColor(134, 215).name()));
    QVERIFY(rig.comp.setOutputScale(rig.outId, 1.0));

    // The outer radius of 54 px is larger than the title bar, so the pack also cuts the top of the content.
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    scene.setGeometry(white, RectI{420, 0, 220, 480});
    SurfaceDecorationController::ViewRuleOverrides large;
    large.borderVisible = true;
    large.borderWidth = 4;
    large.borderRadius = 50;
    large.borderColorActive = QStringLiteral("#80ff0000");
    large.borderColorInactive = QStringLiteral("#80ff0000");
    QVERIFY(capture(large, cutImg));
    QVERIFY2(cutImg.pixelColor(418, 161).green() <= 2, qPrintable(cutImg.pixelColor(418, 161).name()));

    // The pack that belongs to a theme is in the chain of the style. It has a radius of its own. The bottom corners are
    // square when one pack in the chain has them square, so the style has a very small radius there.
    style.cornerRadii = {0, 0, 1, 1};
    style.activeBorderColor = {0.0f, 0.0f, 0.0f, 1.0f};
    QTemporaryDir theme;
    QVERIFY(theme.isValid());
    QFile manifest(theme.filePath(QStringLiteral("manifest.json")));
    QVERIFY(manifest.open(QIODevice::WriteOnly));
    manifest.write(R"json({"id":"gradient","name":"Gradient","surfaceShaderPack":"border-gradient"})json");
    manifest.close();
    const std::string noTheme = std::exchange(style.decorationTheme, theme.path().toStdString());
    rig.comp.setDecorationStyle(style);
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border-gradient")));
    QVERIFY(capture({}, cutImg));
    QVERIFY2(cutImg.pixelColor(419, 299).green() <= 2, qPrintable(cutImg.pixelColor(419, 299).name()));
    QVERIFY2(cutImg.pixelColor(415, 230).green() > 45, qPrintable(cutImg.pixelColor(415, 230).name()));
    style.decorationTheme = noTheme;
    rig.comp.setDecorationStyle(style);
    rig.comp.setViewServerDecorations(vid, false);
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});

    // A pack that fades the window away takes the blur with it.
    SurfaceDecorationController::ViewRuleOverrides gone;
    gone.hasChainOverride = true;
    gone.chainOverride = {QStringLiteral("opacity-tint")};
    gone.chainParams.insert(QStringLiteral("opacity-tint"),
                            QVariantMap{{QStringLiteral("opacity"), 0.0}, {QStringLiteral("tintStrength"), 0.2}});
    QImage goneImg;
    QVERIFY(capture(gone, goneImg));
    QVERIFY2(goneImg.pixelColor(412, 230).green() <= 2, qPrintable(goneImg.pixelColor(412, 230).name()));
    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::cornersShrinkWithTheWindow()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.windowAnimMs = 240;
    rig.comp.setEffectsConfig(fx);
    std::uint64_t simNs = 10'000'000'000ULL;
    const auto advance = [&](std::uint64_t ms) {
        simNs += ms * 1'000'000ULL;
        rig.comp.setClockOverrideNs(simNs);
        rig.comp.advanceEffects(simNs);
    };
    rig.comp.setClockOverrideNs(simNs);
    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.cornerRadii = {20, 20, 20, 20};
    rig.comp.setDecorationStyle(style);
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFFC828C8u, "Corners"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    QVERIFY(rig.comp.setViewIconGeometry(vid, RectI{300, 460, 40, 20}));
    advance(1000);
    QVERIFY(rig.comp.setViewMinimized(vid, true));
    advance(1000);
    QVERIFY(rig.comp.setViewMinimized(vid, false));
    advance(60);
    const Transform2DState* const tr = rig.comp.activeTransform2DForView(vid);
    QVERIFY(tr);
    QVERIFY(tr->curScaleY < 0.9f);

    rig.comp.frameArena().reset();
    FramePlan plan(rig.comp.frameArena().resource());
    auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
    OutputDamageRing::DamageList whole;
    whole.add(RectI{0, 0, 640, 480});
    buildOutputFramePlan(rig.comp, rig.outId, whole, SoftwareCursorState{}, DebugRenderMode::None,
                         rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
    const auto drawOf = [&](NodeId node) -> const QuadDrawItem* {
        for (const QuadDrawItem& item : outPass.draws) {
            if (item.node == node) {
                return &item;
            }
        }
        return nullptr;
    };
    const auto radius = static_cast<int>(std::lround(20.0 * std::min(tr->curScaleX, tr->curScaleY)));
    const QuadDrawItem* const content =
        drawOf(rig.comp.surfaces().hot(rig.comp.views().hot(vid)->surface)->contentNode);
    QVERIFY(content);
    QCOMPARE(content->cornerReachPx, static_cast<int>(std::lround(-32.0 * tr->curScaleY)));
    QCOMPARE(int(content->cornerRadiiPx[2]), radius);
}

void TestPhase14ShaderLifting::sizeOfARuleFollowsTheChainOfTheView()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("glow")));
    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFFC828C8u, "Chain"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.setViewFloating(vid, false);

    // Only a floating window has a pack of its own.
    PhosphorSurfaceShaders::DecorationProfile glow;
    glow.chain = QStringList{QStringLiteral("glow")};
    PhosphorSurfaceShaders::DecorationProfileTree tree;
    tree.setOverride(QStringLiteral("window.floating"), glow);
    rig.surfaceCtrl.setDecorationTree(tree);
    SurfaceDecorationController::ViewRuleOverrides rule;
    rule.borderWidth = 6;
    rule.borderRadius = 20;
    rig.surfaceCtrl.setViewRuleOverrides(vid, rule);
    const WindowBorderRule size{.width = 6, .radius = 20};
    QVERIFY(rig.comp.views().hot(vid)->borderRule == size);

    std::uint32_t timeMs = 0;
    for (const bool floating : {true, false}) {
        rig.comp.setViewFloating(vid, floating);
        timeMs += 16;
        rig.renderer.renderFrame(rig.comp, timeMs, /*forceRenderAll=*/true);
        QVERIFY(rig.comp.views().hot(vid)->borderRule == (floating ? WindowBorderRule{} : size));
    }
    // The compositor keeps no size when the controller goes.
    rig.surfaceCtrl.detach();
    QVERIFY(rig.comp.views().hot(vid)->borderRule == WindowBorderRule{});
}

void TestPhase14ShaderLifting::builtInSsdBorderSurvivesFullDamageInPieces()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));
    QVERIFY(rig.waitForSurfacePack(QStringLiteral("border")));

    DecorationStyle style = rig.comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 32;
    style.borderWidth = 4;
    style.inactiveBorderWidth = 2;
    style.activeBorderColor = {0.0f, 1.0f, 1.0f, 1.0f};
    style.shadowEnabled = false;
    rig.comp.setDecorationStyle(style);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 220, 140, 0xFF182430u, "Pieces"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });
    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{200, 160, 220, 140});
    rig.comp.setViewServerDecorations(vid, true);
    rig.comp.focusView(vid);

    // Add a small damage rect inside the window, then the whole output. The list keeps disjoint pieces,
    // so the whole output is damaged in more than one rect. The border must still be drawn.
    {
        rig.comp.frameArena().reset();
        FramePlan plan(rig.comp.frameArena().resource());
        auto& outPass = plan.outputPasses.emplace_back(rig.comp.frameArena().resource());
        OutputDamageRing::DamageList pieces;
        pieces.add(RectI{250, 220, 10, 10});
        pieces.add(RectI{0, 0, 640, 480});
        QVERIFY(pieces.size() > 1);
        buildOutputFramePlan(rig.comp, rig.outId, pieces, SoftwareCursorState{}, DebugRenderMode::None,
                             rig.comp.backgroundColor(), rig.comp.frameArena(), outPass);
        QVERIFY(outPass.renderDamagePx.size() > 1);
        rig.surfaceCtrl.augmentFramePlan(rig.comp, plan, outPass);

        QCOMPARE(rig.surfaceCtrl.lastLiftTierForView(vid), ShaderLiftTier::MainPass);
        QCOMPARE(outPass.customShaderDraws.size(), std::size_t{1});
    }

    // A frame with partial damage asks for a full redraw, and the redraw must decorate the view. Full frames
    // first give every swapchain buffer a damage history. Then each frame damages one small rect, as a blinking
    // text cursor does, so each buffer reads its damage from the ring and every frame must decorate the view.
    for (std::uint32_t i = 0; i < 4; ++i) {
        QCOMPARE(rig.renderer.renderFrame(rig.comp, 16 * (i + 1), /*forceRenderAll=*/true), std::uint32_t{1});
    }
    for (std::uint32_t i = 0; i < 6; ++i) {
        // A frame that is not forced waits while the GPU has frames in flight. A slow software GPU must finish them.
        QTRY_VERIFY_WITH_TIMEOUT(rig.gpu.canStartNextFrame(), 10000);
        const std::uint64_t mainPassBefore = rig.surfaceCtrl.tier1MainPassViewCount();
        rig.comp.damageGlobalRect(RectI{250, 220, 10, 10});
        QCOMPARE(rig.renderer.renderFrame(rig.comp, 80 + 16 * i, /*forceRenderAll=*/false), std::uint32_t{1});
        QCOMPARE(rig.surfaceCtrl.tier1MainPassViewCount(), mainPassBefore + 1);
    }

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase14ShaderLifting::defaultOpenCloseAnimationPackAndReducedMotionPlainFade()
{
    LiftRig rig;
    if (!rig.initGpu()) {
        QSKIP("Vulkan unavailable");
    }
    QVERIFY(rig.initCompositorAndRenderer(640, 480));

    QVERIFY(rig.waitForAnimationPack(AnimationPackController::defaultOpenClosePackId()));

    EffectsConfig fx = rig.comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.windowAnimMs = 240;
    rig.comp.setEffectsConfig(fx);

    std::uint64_t simNs = 10'000'000'000ULL;
    rig.comp.setClockOverrideNs(simNs);

    ShmClient client;
    QVERIFY(client.connectTo(rig.comp));
    auto clientGuard = qScopeGuard([&]() {
        client.disconnect();
    });

    // 1. Default WindowOpen uses the default "fade" animation pack with plain 1.0x core Transform2D fallback.
    ShmClient::Window win;
    QVERIFY(client.createWindow(rig.comp, win, 200, 150, 0xFF2080E0u, "Default Open/Close"));
    auto winGuard = qScopeGuard([&]() {
        client.destroyWindow(win);
    });

    QCOMPARE(rig.comp.views().size(), std::size_t{1});
    const ViewId vid = rig.comp.views().ids().front();
    rig.comp.setViewGeometry(vid, RectI{200, 150, 200, 150});
    rig.comp.setViewServerDecorations(vid, false);

    const Transform2DState* const openTr = rig.comp.activeTransform2DForView(vid);
    QVERIFY(openTr != nullptr);
    QCOMPARE(openTr->kind, TransformAnimationKind::Open);
    QCOMPARE(openTr->fromScaleX, 1.0f);
    QCOMPARE(openTr->fromScaleY, 1.0f);

    simNs += 80'000'000ULL;
    rig.comp.setClockOverrideNs(simNs);
    rig.comp.advanceEffects(simNs);
    const std::uint64_t drawsBeforeOpen = rig.animCtrl.augmentedDrawCount();
    QVERIFY(rig.renderer.renderFrame(rig.comp, 16, /*forceRenderAll=*/true) >= 1u);
    QVERIFY(rig.animCtrl.augmentedDrawCount() > drawsBeforeOpen);

    // 2. Default WindowClose ghost uses the default "fade" animation pack with plain 1.0x core scale fallback.
    simNs += 300'000'000ULL;
    rig.comp.setClockOverrideNs(simNs);
    rig.comp.advanceEffects(simNs);
    const GhostId closeGhost = rig.comp.spawnCloseGhostIfEligible(vid);
    QVERIFY(closeGhost.isValid());
    const GhostHot* const gh = rig.comp.ghosts().hot(closeGhost);
    QVERIFY(gh != nullptr);
    QCOMPARE(gh->toScaleX, 1.0f);
    QCOMPARE(gh->toScaleY, 1.0f);

    simNs += 60'000'000ULL;
    rig.comp.setClockOverrideNs(simNs);
    rig.comp.advanceEffects(simNs);
    const std::uint64_t drawsBeforeClose = rig.animCtrl.augmentedDrawCount();
    QVERIFY(rig.renderer.renderFrame(rig.comp, 32, /*forceRenderAll=*/true) >= 1u);
    QVERIFY(rig.animCtrl.augmentedDrawCount() > drawsBeforeClose);

    // Finish the close ghost before testing reduced motion.
    simNs += 400'000'000ULL;
    rig.comp.setClockOverrideNs(simNs);
    rig.comp.advanceEffects(simNs);

    // 3. Under reducedMotion, AnimationPackController skips shader packs and keeps the plain opacity fade fallback.
    rig.comp.setReducedMotion(true);
    ShmClient::Window rmWin;
    QVERIFY(client.createWindow(rig.comp, rmWin, 200, 150, 0xFF20C060u, "Reduced Motion"));
    auto rmGuard = qScopeGuard([&]() {
        client.destroyWindow(rmWin);
    });
    ViewId rmVid;
    for (const ViewId id : rig.comp.views().ids()) {
        if (id != vid) {
            rmVid = id;
            break;
        }
    }
    QVERIFY(rmVid.isValid());
    rig.comp.setViewGeometry(rmVid, RectI{80, 80, 200, 150});
    rig.comp.setViewServerDecorations(rmVid, false);

    const Transform2DState* const rmOpenTr = rig.comp.activeTransform2DForView(rmVid);
    QVERIFY(rmOpenTr != nullptr);
    QCOMPARE(rmOpenTr->fromScaleX, 1.0f);
    QCOMPARE(rmOpenTr->fromScaleY, 1.0f);
    QCOMPARE(rmOpenTr->fromOpacity, 0.0f);

    simNs += 40'000'000ULL;
    rig.comp.setClockOverrideNs(simNs);
    rig.comp.advanceEffects(simNs);
    QVERIFY(rig.comp.activeTransform2DForView(rmVid) != nullptr);
    const std::uint64_t drawsBeforeRm = rig.animCtrl.augmentedDrawCount();
    QVERIFY(rig.renderer.renderFrame(rig.comp, 48, /*forceRenderAll=*/true) >= 1u);
    QCOMPARE(rig.animCtrl.augmentedDrawCount(), drawsBeforeRm);

    QCOMPARE(rig.gpu.validationErrorCount(), std::uint64_t{0});
}

int main(int argc, char** argv)
{
    ScopedTestEnv env;
    qputenv("QT_QPA_PLATFORM", "phosphor");
    QGuiApplication app(argc, argv);
    TestPhase14ShaderLifting tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase14_shader_lifting.moc"
