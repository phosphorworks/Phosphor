// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/DecorationStyle.h>
#include <core/Effects.h>
#include <core/FramePlan.h>
#include <gpu/GpuDevice.h>
#include <gpu/RenderTargetPool.h>
#include <gpu/Renderer.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <QByteArray>
#include <QColor>
#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

struct ScopedEnvVar
{
    QByteArray name;
    QByteArray prevValue;
    bool wasSet = false;

    explicit ScopedEnvVar(const char* key, const QByteArray& newValue, bool unset = false)
        : name(key)
        , wasSet(qEnvironmentVariableIsSet(key))
    {
        if (wasSet) {
            prevValue = qgetenv(key);
        }
        if (unset) {
            qunsetenv(key);
        } else {
            qputenv(key, newValue);
        }
    }

    ~ScopedEnvVar()
    {
        if (wasSet) {
            qputenv(name.constData(), prevValue);
        } else {
            qunsetenv(name.constData());
        }
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

struct ScopedTestEnv
{
    QTemporaryDir dir;
    std::unique_ptr<ScopedEnvVar> runtimeDir;
    std::unique_ptr<ScopedEnvVar> homeDir;
    std::unique_ptr<ScopedEnvVar> configHome;
    std::unique_ptr<ScopedEnvVar> platformTheme;
    std::unique_ptr<ScopedEnvVar> dbusAddr;
    std::unique_ptr<ScopedEnvVar> waylandDisplay;

    ScopedTestEnv()
    {
        if (dir.isValid()) {
            const QByteArray root = dir.path().toUtf8();
            QDir(dir.path()).mkpath(QStringLiteral("home"));
            QDir(dir.path()).mkpath(QStringLiteral("config"));
            runtimeDir = std::make_unique<ScopedEnvVar>("XDG_RUNTIME_DIR", root);
            homeDir = std::make_unique<ScopedEnvVar>("HOME", root + "/home");
            configHome = std::make_unique<ScopedEnvVar>("XDG_CONFIG_HOME", root + "/config");
            platformTheme = std::make_unique<ScopedEnvVar>("QT_QPA_PLATFORMTHEME", QByteArray(), /*unset=*/true);
            dbusAddr = std::make_unique<ScopedEnvVar>("DBUS_SESSION_BUS_ADDRESS", QByteArray(), /*unset=*/true);
            waylandDisplay = std::make_unique<ScopedEnvVar>("WAYLAND_DISPLAY", QByteArray(), /*unset=*/true);
        }
    }
};

OutputSpec makeOutputSpec(const char* name, std::int32_t w, std::int32_t h, double scale, std::int32_t x)
{
    OutputSpec spec;
    spec.name = name;
    spec.width = w;
    spec.height = h;
    spec.refreshMilliHz = 60000;
    spec.scale = scale;
    spec.x = x;
    spec.y = 0;
    return spec;
}

struct SyntheticView
{
    ViewId view;
    SurfaceId surface;
    NodeId viewRoot;
};

/// Create a minimal mapped view and primary surface in @p comp without needing a Wayland socket.
SyntheticView createSyntheticMappedView(Compositor& comp, const RectI& geom, bool enableSsd)
{
    SyntheticView out;
    out.surface = comp.createSurface(nullptr);
    SurfaceHot* const sh = comp.surfaces().hot(out.surface);
    if (sh) {
        sh->committed.mapped = true;
        sh->committed.surfaceWidth = geom.width;
        sh->committed.surfaceHeight = geom.height;
        sh->committed.bufferWidth = geom.width;
        sh->committed.bufferHeight = geom.height;
        sh->committed.isSinglePixel = true;
        sh->committed.singlePixelRgba = {0.2f, 0.5f, 0.9f, 1.0f};
    }

    out.view = comp.views().emplace(ViewHot{}, ViewCold{});
    ViewHot* const vh = comp.views().hot(out.view);
    if (vh) {
        vh->surface = out.surface;
        vh->mapped = true;
        vh->geometry = geom;
        vh->workspace = comp.activeWorkspace();
        vh->serverDecorations = enableSsd;
        vh->viewRootNode = comp.scene().createNode(NodeKind::ViewRoot, comp.scene().root(), "synth-view-root");
        comp.scene().setView(vh->viewRootNode, out.view);
        comp.scene().setGeometry(vh->viewRootNode, geom);
        comp.scene().setEnabled(vh->viewRootNode, true);
        out.viewRoot = vh->viewRootNode;

        if (sh) {
            sh->xwaylandView = out.view;
            comp.scene().reparent(sh->containerNode, vh->viewRootNode);
            comp.scene().setView(sh->containerNode, out.view);
            comp.scene().setGeometry(sh->containerNode, RectI{0, 0, geom.width, geom.height});
            comp.scene().setEnabled(sh->containerNode, true);
            comp.scene().setView(sh->contentNode, out.view);
            comp.scene().setGeometry(sh->contentNode, RectI{0, 0, geom.width, geom.height});
            comp.scene().setEnabled(sh->contentNode, true);
        }
        if (enableSsd) {
            vh->ssdTitleBarNode = comp.scene().createNode(NodeKind::Rect, vh->viewRootNode, "synth-ssd-tb");
            comp.scene().setView(vh->ssdTitleBarNode, out.view);
            comp.scene().setGeometry(vh->ssdTitleBarNode, RectI{0, -42, geom.width, 42});
            comp.scene().setEnabled(vh->ssdTitleBarNode, true);
            vh->ssdBounds = RectI{geom.x, geom.y - 42, geom.width, geom.height + 42};
        }
    }
    return out;
}

} // namespace

class TestPhase14RenderGraph : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void orderedViewTransformerStack();
    void transform3DRayToPlaneRoundTripAndBackfaceCull();
    void wobblyInverseEvaluateRoundTripAndNanGuard();
    void chainedInverseHitTestingInCompositor();
    void zeroCopyTransformerFastPath();
    void framePlanDependencyGraphTopologicalSortAndCycleDetection();
    void mixedDpiPerNodeOutputOffscreenCacheAndOutOfOrderGpuExecution();
    void renderTargetPoolExpiresIdleTargetsByTime();
    void crossfadesMixInAnOffscreenPassToo_data();
    void crossfadesMixInAnOffscreenPassToo();
    void anOffscreenPassDrawsAWobblyMesh_data();
    void anOffscreenPassDrawsAWobblyMesh();
};

void TestPhase14RenderGraph::orderedViewTransformerStack()
{
    auto backend =
        std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec("HEADLESS-1", 800, 600, 1.0, 0)});
    Compositor comp;
    QVERIFY(comp.init(std::move(backend)));

    EffectsConfig cfg = comp.effectsConfig();
    cfg.animationsEnabled = true;
    cfg.wobblyEnabled = true;
    cfg.blurEnabled = true;
    comp.setEffectsConfig(cfg);

    const SyntheticView sv = createSyntheticMappedView(comp, RectI{100, 100, 300, 200}, false);
    QVERIFY(sv.view.isValid());
    QVERIFY(!comp.hasActiveViewTransformers(sv.view));

    // Attach transformers in scrambled order: Wobbly (500), Custom (200), Transform3D (2), Transform2D (1).
    comp.setHeldMoveAnimationEnabled(true);
    comp.beginHeldMove(sv.view, 150.0, 150.0);
    const std::uint64_t customId =
        comp.addCustomViewTransformer(sv.view, kTransformerZOrderCustomShader, 0xCAFEu, true);
    QVERIFY(customId != 0);

    Transform3DState tr3d;
    tr3d.rotateYDeg = 20.0f;
    tr3d.active = true;
    comp.setViewTransform3D(sv.view, tr3d);

    comp.startViewTransform2D(sv.view, 0.8f, 0.8f, 0.5f, 250);

    // Attach an active Blur node and sync.
    if (SurfaceHot* const sh = comp.surfaces().hot(sv.surface)) {
        sh->committed.hasBlurRegion = true;
    }
    comp.syncSurfaceBackgroundBlur(sv.surface);

    std::vector<ViewTransformerEntry> stack;
    comp.viewTransformersFor(sv.view, stack);
    QCOMPARE(stack.size(), std::size_t{5});
    QCOMPARE(stack[0].kind, TransformerKind::Transform2D);
    QCOMPARE(stack[0].zOrder, kTransformerZOrder2D);
    QCOMPARE(stack[1].kind, TransformerKind::Transform3D);
    QCOMPARE(stack[1].zOrder, kTransformerZOrder3D);
    QCOMPARE(stack[2].kind, TransformerKind::CustomShader);
    QCOMPARE(stack[2].zOrder, kTransformerZOrderCustomShader);
    QCOMPARE(stack[2].customTag, std::uint64_t{0xCAFEu});
    QCOMPARE(stack[3].kind, TransformerKind::Wobbly);
    QCOMPARE(stack[3].zOrder, kTransformerZOrderWobbly);
    QCOMPARE(stack[4].kind, TransformerKind::Blur);
    QCOMPARE(stack[4].zOrder, kTransformerZOrderBlur);

    // Removing the custom transformer leaves built-ins intact and sorted.
    QVERIFY(comp.removeCustomViewTransformer(sv.view, customId));
    QVERIFY(!comp.removeCustomViewTransformer(sv.view, customId));
    comp.viewTransformersFor(sv.view, stack);
    QCOMPARE(stack.size(), std::size_t{4});

    // Clearing Transform3D removes only Transform3D.
    comp.clearViewTransform3D(sv.view);
    QCOMPARE(comp.activeTransform3DForView(sv.view), nullptr);
    comp.viewTransformersFor(sv.view, stack);
    QCOMPARE(stack.size(), std::size_t{3});

    // clearViewEffects removes all remaining transformers and disables the view's blur node.
    comp.clearViewEffects(sv.view);
    QVERIFY(!comp.hasActiveViewTransformers(sv.view));
    if (const ViewHot* const vh = comp.views().hot(sv.view); vh && vh->blurNode.isValid()) {
        const NodeHot* const bh = comp.scene().hot(vh->blurNode);
        QVERIFY(!bh || !hasNodeFlag(bh->flags, NodeFlags::Enabled));
    }
    comp.shutdown();
}

void TestPhase14RenderGraph::transform3DRayToPlaneRoundTripAndBackfaceCull()
{
    const RectI viewRect{100, 150, 400, 300};

    Transform3DState tr;
    tr.translateX = 25.0f;
    tr.translateY = -15.0f;
    tr.translateZ = -80.0f;
    tr.scaleX = 0.85f;
    tr.scaleY = 1.10f;
    tr.rotateXDeg = 18.0f;
    tr.rotateYDeg = -28.0f;
    tr.rotateZDeg = 12.0f;
    tr.cameraDistancePx = 1000.0f;
    tr.backfaceCull = true;
    tr.active = true;

    const std::array<std::array<double, 2>, 5> testPts{{
        {100.0, 150.0},
        {500.0, 150.0},
        {500.0, 450.0},
        {100.0, 450.0},
        {273.5, 312.25},
    }};
    for (const auto& pt : testPts) {
        double projX = 0.0;
        double projY = 0.0;
        QVERIFY(tr.projectPoint(viewRect, pt[0], pt[1], projX, projY));
        double invX = 0.0;
        double invY = 0.0;
        QVERIFY(tr.unprojectPoint(viewRect, projX, projY, invX, invY));
        QVERIFY2(std::abs(invX - pt[0]) < 1e-4,
                 qPrintable(QStringLiteral("X mismatch: %1 vs %2").arg(invX).arg(pt[0])));
        QVERIFY2(std::abs(invY - pt[1]) < 1e-4,
                 qPrintable(QStringLiteral("Y mismatch: %1 vs %2").arg(invY).arg(pt[1])));
    }

    // Back-face culling rejects rotations beyond 90 degrees when enabled and allows them when disabled.
    Transform3DState flipped = tr;
    flipped.rotateYDeg = 150.0f;
    double outX = 0.0;
    double outY = 0.0;
    QVERIFY(!flipped.unprojectPoint(viewRect, 300.0, 300.0, outX, outY));
    flipped.backfaceCull = false;
    QVERIFY(flipped.unprojectPoint(viewRect, 300.0, 300.0, outX, outY));

    // Orthographic mode (cameraDistancePx == 0) round-trips accurately.
    Transform3DState ortho = tr;
    ortho.cameraDistancePx = 0.0f;
    double projX = 0.0;
    double projY = 0.0;
    QVERIFY(ortho.projectPoint(viewRect, 220.0, 260.0, projX, projY));
    QVERIFY(ortho.unprojectPoint(viewRect, projX, projY, outX, outY));
    QVERIFY(std::abs(outX - 220.0) < 1e-4);
    QVERIFY(std::abs(outY - 260.0) < 1e-4);

    // Projected bounds around an explicit pivot enclose a child rect (such as a titlebar above viewRect).
    const RectI titlebarRect{100, 108, 400, 42};
    const RectI tbBounds = tr.projectedBounds(viewRect, titlebarRect);
    QVERIFY(!tbBounds.isEmpty());
    double tbX = 0.0;
    double tbY = 0.0;
    QVERIFY(tr.projectPoint(viewRect, 100.0, 108.0, tbX, tbY));
    QVERIFY(tbX >= static_cast<double>(tbBounds.x) && tbX <= static_cast<double>(tbBounds.right64()));
    QVERIFY(tbY >= static_cast<double>(tbBounds.y) && tbY <= static_cast<double>(tbBounds.bottom64()));
}

void TestPhase14RenderGraph::wobblyInverseEvaluateRoundTripAndNanGuard()
{
    const RectI geom{200, 120, 320, 240};
    WobblyMesh mesh;
    mesh.init(ViewId::pack(0, 1), geom, 0.15f, 0.80f);
    mesh.beginGrab(geom, 240.0, 150.0, 1'000'000ULL);
    // Pull target geometry right and down so the 4x4 spring lattice curves.
    const RectI moved{260, 170, 320, 240};
    mesh.updateTarget(moved);
    QVERIFY(mesh.step(17'000'000ULL));
    QVERIFY(mesh.step(33'000'000ULL));

    // Evaluate interior (u, v) samples forward and verify inverseEvaluate recovers targetGeometry coords.
    const std::array<std::array<float, 2>, 4> uvSamples{{
        {0.25f, 0.25f},
        {0.50f, 0.50f},
        {0.75f, 0.35f},
        {0.30f, 0.80f},
    }};
    for (const auto& uv : uvSamples) {
        float wx = 0.0f;
        float wy = 0.0f;
        mesh.evaluateBicubic(uv[0], uv[1], wx, wy);
        double invX = 0.0;
        double invY = 0.0;
        QVERIFY(mesh.inverseEvaluate(static_cast<double>(wx), static_cast<double>(wy), invX, invY));
        const double expectedX = static_cast<double>(moved.x) + static_cast<double>(uv[0]) * moved.width;
        const double expectedY = static_cast<double>(moved.y) + static_cast<double>(uv[1]) * moved.height;
        QVERIFY2(std::abs(invX - expectedX) < 0.75,
                 qPrintable(QStringLiteral("Wobbly invX mismatch: %1 vs %2").arg(invX).arg(expectedX)));
        QVERIFY2(std::abs(invY - expectedY) < 0.75,
                 qPrintable(QStringLiteral("Wobbly invY mismatch: %1 vs %2").arg(invY).arg(expectedY)));
    }

    // inverseEvaluate rejects points outside the deformed mesh.
    double missX = 0.0;
    double missY = 0.0;
    QVERIFY(!mesh.inverseEvaluate(10.0, 10.0, missX, missY));

    // inverseEvaluate rejects meshes with non-finite control points instead of failing open.
    mesh.posX[5] = std::numeric_limits<float>::quiet_NaN();
    QVERIFY(!mesh.inverseEvaluate(350.0, 250.0, missX, missY));
}

void TestPhase14RenderGraph::chainedInverseHitTestingInCompositor()
{
    auto backend =
        std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec("HEADLESS-1", 1280, 720, 1.0, 0)});
    Compositor comp;
    QVERIFY(comp.init(std::move(backend)));

    EffectsConfig cfg = comp.effectsConfig();
    cfg.animationsEnabled = true;
    cfg.wobblyEnabled = true;
    comp.setEffectsConfig(cfg);

    const RectI geom{200, 100, 400, 300};
    const SyntheticView sv = createSyntheticMappedView(comp, geom, false);
    QVERIFY(sv.view.isValid());

    // Stack Transform2D (scale 0.5x around center (400, 250)) and Transform3D (yaw -25 deg, translateX +40).
    comp.startViewTransform2D(sv.view, 0.5f, 0.5f, 1.0f, 500);
    Transform3DState tr3d;
    tr3d.translateX = 40.0f;
    tr3d.rotateYDeg = -25.0f;
    tr3d.cameraDistancePx = 1200.0f;
    tr3d.active = true;
    comp.setViewTransform3D(sv.view, tr3d);

    // Forward-transform surface-local (100, 75) to global (300, 175), then Transform2D, then Transform3D.
    const double cx = 200.0 + 200.0;
    const double cy = 100.0 + 150.0;
    const double after2dX = cx + (300.0 - cx) * 0.5; // 350.0
    const double after2dY = cy + (175.0 - cy) * 0.5; // 212.5
    double screenX = 0.0;
    double screenY = 0.0;
    QVERIFY(tr3d.projectPoint(geom, after2dX, after2dY, screenX, screenY));

    double localX = -1.0;
    double localY = -1.0;
    ViewId hitView;
    const SurfaceId hitSurf = comp.surfaceAt(screenX, screenY, localX, localY, &hitView);
    QCOMPARE(hitSurf, sv.surface);
    QCOMPARE(hitView, sv.view);
    QVERIFY2(std::abs(localX - 100.0) < 0.05, qPrintable(QStringLiteral("localX=%1").arg(localX)));
    QVERIFY2(std::abs(localY - 75.0) < 0.05, qPrintable(QStringLiteral("localY=%1").arg(localY)));

    // An untransformed corner (205, 105) lies outside the scaled and shifted view and misses.
    const SurfaceId missSurf = comp.surfaceAt(205.0, 105.0, localX, localY, &hitView);
    QVERIFY(!missSurf.isValid());

    // Back-face culled 3D view misses at its center.
    tr3d.rotateYDeg = 160.0f;
    comp.setViewTransform3D(sv.view, tr3d);
    QVERIFY(!comp.surfaceAt(440.0, 250.0, localX, localY, &hitView).isValid());

    // Clear 3D/2D transforms, attach a Wobbly mesh, and verify non-primary subsurface outside vh->geometry
    // still hits cleanly because Wobbly applies only to the primary client surface.
    comp.clearViewEffects(sv.view);
    comp.setHeldMoveAnimationEnabled(true);
    comp.beginHeldMove(sv.view, 300.0, 200.0);
    const SurfaceId childSurf = comp.createSurface(nullptr);
    if (SurfaceHot* const csh = comp.surfaces().hot(childSurf)) {
        csh->committed.mapped = true;
        csh->committed.surfaceWidth = 100;
        csh->committed.surfaceHeight = 30;
        comp.scene().reparent(csh->containerNode, sv.viewRoot);
        comp.scene().setView(csh->containerNode, sv.view);
        comp.scene().setGeometry(csh->containerNode, RectI{0, -30, 100, 30});
        comp.scene().setEnabled(csh->containerNode, true);
        comp.scene().setView(csh->contentNode, sv.view);
        comp.scene().setGeometry(csh->contentNode, RectI{0, 0, 100, 30});
        comp.scene().setEnabled(csh->contentNode, true);
    }
    const SurfaceId subHit = comp.surfaceAt(220.0, 85.0, localX, localY, &hitView);
    QCOMPARE(subHit, childSurf);

    // A wobbling window is drawn on its mesh without its Transform3D, so the hit test ignores that transform too.
    QVERIFY(comp.activeWobblyForView(sv.view) != nullptr);
    Transform3DState tr3dWithWobbly;
    tr3dWithWobbly.translateX = 100.0f;
    tr3dWithWobbly.cameraDistancePx = 1200.0f;
    tr3dWithWobbly.active = true;
    comp.setViewTransform3D(sv.view, tr3dWithWobbly);

    // (550, 250) lies inside the mesh at rest [200..600], which shows the local point (350, 150) there.
    const SurfaceId combinedHit = comp.surfaceAt(550.0, 250.0, localX, localY, &hitView);
    QCOMPARE(combinedHit, sv.surface);
    QCOMPARE(hitView, sv.view);
    QVERIFY2(std::abs(localX - 350.0) < 0.5, qPrintable(QStringLiteral("combined localX=%1").arg(localX)));
    QVERIFY2(std::abs(localY - 150.0) < 0.5, qPrintable(QStringLiteral("combined localY=%1").arg(localY)));

    // (650, 250) is outside the mesh [200..600], so it misses, although the transform alone would shift the window
    // there.
    QVERIFY(!comp.surfaceAt(650.0, 250.0, localX, localY, &hitView).isValid());

    // The back of a tilted window takes no input, but the mesh shows no tilt.
    tr3dWithWobbly.translateX = 0.0f;
    tr3dWithWobbly.rotateYDeg = 160.0f;
    comp.setViewTransform3D(sv.view, tr3dWithWobbly);
    QCOMPARE(comp.surfaceAt(550.0, 250.0, localX, localY, &hitView), sv.surface);
    QVERIFY(std::abs(localX - 350.0) < 0.5);

    comp.shutdown();
}

void TestPhase14RenderGraph::zeroCopyTransformerFastPath()
{
    auto backend =
        std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec("HEADLESS-1", 800, 600, 1.0, 0)});
    Compositor comp;
    QVERIFY(comp.init(std::move(backend)));

    const SyntheticView plain = createSyntheticMappedView(comp, RectI{50, 50, 200, 150}, false);
    QVERIFY(comp.canUseZeroCopyTransformerFastPath(plain.view));

    // A built-in Transform3D keeps the zero-copy fast path on a plain single surface.
    Transform3DState tr3d;
    tr3d.rotateYDeg = 15.0f;
    tr3d.active = true;
    comp.setViewTransform3D(plain.view, tr3d);
    QVERIFY(comp.canUseZeroCopyTransformerFastPath(plain.view));

    // Attaching an offscreen-requiring CustomShader disables the zero-copy fast path.
    const std::uint64_t cid = comp.addCustomViewTransformer(plain.view, kTransformerZOrderCustomShader, 42u, true);
    QVERIFY(!comp.canUseZeroCopyTransformerFastPath(plain.view));
    QVERIFY(comp.removeCustomViewTransformer(plain.view, cid));
    QVERIFY(comp.canUseZeroCopyTransformerFastPath(plain.view));

    // Adding a mapped child subsurface disables the zero-copy fast path.
    const SurfaceId subSurf = comp.createSurface(nullptr);
    if (SurfaceHot* const subSh = comp.surfaces().hot(subSurf)) {
        subSh->committed.mapped = true;
    }
    const NodeId subNode = comp.scene().createNode(NodeKind::Surface, plain.viewRoot, "subsurface");
    comp.scene().setSurface(subNode, subSurf);
    comp.scene().setView(subNode, plain.view);
    QVERIFY(!comp.canUseZeroCopyTransformerFastPath(plain.view));
    comp.scene().destroyNode(subNode);
    QVERIFY(comp.canUseZeroCopyTransformerFastPath(plain.view));

    // A view with enabled SSD chrome cannot use the plain single-surface fast path.
    const SyntheticView decorated = createSyntheticMappedView(comp, RectI{300, 50, 200, 150}, true);
    QVERIFY(!comp.canUseZeroCopyTransformerFastPath(decorated.view));

    comp.shutdown();
}

void TestPhase14RenderGraph::framePlanDependencyGraphTopologicalSortAndCycleDetection()
{
    FrameArena arena;
    FramePlan plan(arena.resource());

    // Emit 4 passes out of order:
    // target 40 (Animation) reads target 30, target 30 (SurfaceDecoration) reads target 10,
    // target 20 (BackdropBlur) explicitly depends on target 10, and target 10 (Capture) has no dependencies.
    auto& p40 = plan.offscreenPasses.emplace_back(arena.resource());
    p40.targetId = 40;
    p40.stageKind = PassStageKind::Animation;
    CustomShaderDrawData cs40;
    cs40.sourceOffscreenTargetId = 30;
    p40.customShaderDraws.push_back(cs40);

    auto& p30 = plan.offscreenPasses.emplace_back(arena.resource());
    p30.targetId = 30;
    p30.stageKind = PassStageKind::SurfaceDecoration;
    QuadDrawItem d30;
    d30.op = DrawOpKind::OffscreenTexture;
    d30.offscreenTargetId = 10;
    p30.draws.push_back(d30);

    auto& p20 = plan.offscreenPasses.emplace_back(arena.resource());
    p20.targetId = 20;
    p20.stageKind = PassStageKind::BackdropBlur;
    QVERIFY(p20.addDependency(10));
    QVERIFY(p20.addDependency(10)); // Deduplicates cleanly.
    QCOMPARE(p20.dependsOnCount, std::uint8_t{1});

    auto& p10 = plan.offscreenPasses.emplace_back(arena.resource());
    p10.targetId = 10;
    p10.stageKind = PassStageKind::Capture;

    QVERIFY(resolveFramePlanPasses(plan, arena));
    QCOMPARE(plan.offscreenPasses.size(), std::size_t{4});
    QCOMPARE(plan.offscreenPasses[0].targetId, std::uint32_t{10});
    QCOMPARE(plan.offscreenPasses[1].targetId, std::uint32_t{30});
    QCOMPARE(plan.offscreenPasses[2].targetId, std::uint32_t{40});
    QCOMPARE(plan.offscreenPasses[3].targetId, std::uint32_t{20});

    // A two-pass mutual dependency cycle fails cleanly.
    FramePlan cyclic(arena.resource());
    auto& c1 = cyclic.offscreenPasses.emplace_back(arena.resource());
    c1.targetId = 1;
    QVERIFY(c1.addDependency(2));
    auto& c2 = cyclic.offscreenPasses.emplace_back(arena.resource());
    c2.targetId = 2;
    QVERIFY(c2.addDependency(1));
    std::pmr::vector<std::size_t> order(arena.resource());
    QVERIFY(!resolveFramePlanPassOrder(cyclic, arena, order));
    QVERIFY(order.empty());

    // A self-cycle on a single pass fails cleanly.
    FramePlan selfCyclic(arena.resource());
    auto& s1 = selfCyclic.offscreenPasses.emplace_back(arena.resource());
    s1.targetId = 7;
    QVERIFY(s1.addDependency(7));
    QVERIFY(!resolveFramePlanPassOrder(selfCyclic, arena, order));
    QVERIFY(order.empty());

    // Duplicate non-zero producer target IDs fail cleanly instead of aliasing targets.
    FramePlan duplicateTarget(arena.resource());
    auto& dupA = duplicateTarget.offscreenPasses.emplace_back(arena.resource());
    dupA.targetId = 9;
    auto& dupB = duplicateTarget.offscreenPasses.emplace_back(arena.resource());
    dupB.targetId = 9;
    QVERIFY(!resolveFramePlanPassOrder(duplicateTarget, arena, order));
    QVERIFY(order.empty());
}

void TestPhase14RenderGraph::renderTargetPoolExpiresIdleTargetsByTime()
{
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan GPU device unavailable: %1").arg(gpu.lastError())));
    }
    auto gpuGuard = qScopeGuard([&]() {
        gpu.shutdown();
    });
    QRhi* const rhi = gpu.rhi();
    QVERIFY(rhi);

    RenderTargetPool pool;
    // Frame 1 at 1000 ms uses a blur target. Frame 2 at 1016 ms uses another target and not the first.
    pool.setNowMs(1000);
    QVERIFY(pool.acquire(rhi, QSize(64, 64), QRhiTexture::RGBA8, /*frameSerial=*/1));
    pool.endFrame(1);
    pool.setNowMs(1016);
    QVERIFY(pool.acquire(rhi, QSize(32, 32), QRhiTexture::RGBA8, /*frameSerial=*/2));
    pool.endFrame(2);
    QCOMPARE(pool.size(), std::size_t{2});
    QCOMPARE(pool.estimatedBytes(), std::uint64_t{64 * 64 * 4 + 32 * 32 * 4});

    // The one output rendered its last scene frame with serial 2.
    const OutputId outA = OutputId::pack(1, 1);
    const OutputId outB = OutputId::pack(2, 1);
    std::vector<RenderTargetPool::OutputSceneFrame> scene{{outA, 2}};

    // The scene goes still: no frame renders, so endFrame() and its count of 60 frames never run.
    // A tick soon after keeps both targets.
    QCOMPARE(pool.expireIdle(/*nowMs=*/1500, /*maxIdleMs=*/2000, /*frameSerial=*/2, scene), std::size_t{0});
    QCOMPARE(pool.size(), std::size_t{2});

    // A capture moves the frame serial of the renderer to 3. The target of the last scene frame is
    // still current, so the trim measures against the scene frame and not against the serial.
    // A later tick retires the target that the last scene frame did not use, and only that one.
    QCOMPARE(pool.expireIdle(/*nowMs=*/4000, /*maxIdleMs=*/2000, /*frameSerial=*/3, scene), std::size_t{1});
    QCOMPARE(pool.size(), std::size_t{1});
    QCOMPARE(pool.estimatedBytes(), std::uint64_t{32 * 32 * 4});
    QCOMPARE(pool.expireIdle(/*nowMs=*/60000, /*maxIdleMs=*/2000, /*frameSerial=*/3, scene), std::size_t{0});

    // Two outputs. Output B rendered frame 2 and then went still, and output A rendered up to
    // frame 9. The unkeyed target of frame 2 can be the one B samples next, so it stays.
    scene = {{outA, 9}, {outB, 2}};
    QCOMPARE(pool.expireIdle(/*nowMs=*/60000, /*maxIdleMs=*/2000, /*frameSerial=*/9, scene), std::size_t{0});
    // An unkeyed target of a frame between the two scene frames (5) has no user left, and neither
    // has the target of a capture after them (10). A still output must not keep them for ever.
    pool.setNowMs(1016);
    QVERIFY(pool.acquire(rhi, QSize(24, 24), QRhiTexture::RGBA8, /*frameSerial=*/5));
    QVERIFY(pool.acquire(rhi, QSize(48, 48), QRhiTexture::RGBA8, /*frameSerial=*/10));
    pool.endFrame(10);
    QCOMPARE(pool.size(), std::size_t{3});
    QCOMPARE(pool.expireIdle(/*nowMs=*/60000, /*maxIdleMs=*/2000, /*frameSerial=*/10, scene), std::size_t{2});
    QCOMPARE(pool.size(), std::size_t{1});
    // A keyed target answers to its own output: the one of A was last used in frame 5, before
    // the last scene frame of A, and the one of B in frame 2, which is the last scene frame of B.
    const NodeId node = NodeId::pack(7, 1);
    pool.setNowMs(1016);
    QVERIFY(pool.acquireKeyed(rhi, OffscreenCacheKey{node, outA}, QSize(8, 8), QRhiTexture::RGBA8, 5));
    QVERIFY(pool.acquireKeyed(rhi, OffscreenCacheKey{node, outB}, QSize(8, 8), QRhiTexture::RGBA8, 2));
    pool.endFrame(5);
    QCOMPARE(pool.size(), std::size_t{3});
    QCOMPARE(pool.expireIdle(/*nowMs=*/60000, /*maxIdleMs=*/2000, /*frameSerial=*/9, scene), std::size_t{1});
    QVERIFY(!pool.hasKeyedTarget(OffscreenCacheKey{node, outA}));
    QVERIFY(pool.hasKeyedTarget(OffscreenCacheKey{node, outB}));
    // A capture of output A (serial 12) used the cache of another node after the last scene frame
    // of A (9). The next scene frame of A takes that target back, so it stays.
    const NodeId captured = NodeId::pack(8, 1);
    QVERIFY(pool.acquireKeyed(rhi, OffscreenCacheKey{captured, outA}, QSize(8, 8), QRhiTexture::RGBA8, 12));
    pool.endFrame(12);
    QCOMPARE(pool.expireIdle(/*nowMs=*/60000, /*maxIdleMs=*/2000, /*frameSerial=*/12, scene), std::size_t{0});
    QVERIFY(pool.hasKeyedTarget(OffscreenCacheKey{captured, outA}));
    // Output A renders scene frame 13 without that node: now the target is behind, and it goes.
    scene = {{outA, 13}, {outB, 2}};
    QCOMPARE(pool.expireIdle(/*nowMs=*/60000, /*maxIdleMs=*/2000, /*frameSerial=*/13, scene), std::size_t{1});
    QVERIFY(!pool.hasKeyedTarget(OffscreenCacheKey{captured, outA}));
    // Output B goes away: its keyed target and the old unkeyed target have no user left.
    scene = {{outA, 9}};
    QCOMPARE(pool.expireIdle(/*nowMs=*/60000, /*maxIdleMs=*/2000, /*frameSerial=*/9, scene), std::size_t{2});
    QCOMPARE(pool.size(), std::size_t{0});

    // The clock wraps after 49 days. The difference still counts.
    pool.setNowMs(0xFFFFFF00u);
    QVERIFY(pool.acquire(rhi, QSize(16, 16), QRhiTexture::RGBA8, /*frameSerial=*/3));
    pool.endFrame(3);
    pool.setNowMs(0xFFFFFF10u);
    QVERIFY(pool.acquire(rhi, QSize(32, 32), QRhiTexture::RGBA8, /*frameSerial=*/4));
    pool.endFrame(4);
    scene = {{outA, 4}};
    QCOMPARE(pool.expireIdle(/*nowMs=*/0x00000100u, /*maxIdleMs=*/2000, /*frameSerial=*/4, scene), std::size_t{0});
    QCOMPARE(pool.expireIdle(/*nowMs=*/0x00001000u, /*maxIdleMs=*/2000, /*frameSerial=*/4, scene), std::size_t{1});
    QCOMPARE(pool.size(), std::size_t{1});

    pool.clear();
}

/// A pack with a live backdrop copies the draws below its window into a pass of its own, also those of a morph.
void TestPhase14RenderGraph::crossfadesMixInAnOffscreenPassToo_data()
{
    QTest::addColumn<RectI>("upper");
    QTest::addColumn<std::uint64_t>("layers");
    QTest::newRow("one layer has room for all") << RectI{16, 16, 32, 32} << std::uint64_t{1};
    QTest::newRow("the last one needs its own layer") << RectI{8, 8, 48, 48} << std::uint64_t{2};
}

void TestPhase14RenderGraph::crossfadesMixInAnOffscreenPassToo()
{
    QFETCH(RectI, upper);
    QFETCH(std::uint64_t, layers);
    Compositor comp;
    QVERIFY(comp.init(
        std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec("HEADLESS-1", 64, 64, 1.0, 0)})));
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan GPU device unavailable: %1").arg(gpu.lastError())));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    const auto detachGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        gpu.shutdown();
        comp.shutdown();
    });
    const OutputId out = comp.outputs().ids().front();
    renderer.onOutputAdded(out, 64, 64);
    comp.frameArena().reset();
    FramePlan plan(comp.frameArena().resource());
    auto& pass = plan.offscreenPasses.emplace_back(comp.frameArena().resource());
    pass.targetId = 1;
    pass.pixelWidth = 64;
    pass.pixelHeight = 64;
    pass.clearColor = {0.0f, 0.0f, 1.0f, 1.0f};
    // Two crossfades side by side, and one over both.
    const std::array<RectI, 3> rects{RectI{0, 0, 32, 32}, RectI{32, 0, 32, 32}, upper};
    for (std::size_t i = 0; i < rects.size(); ++i) {
        for (const CrossfadePart part : {CrossfadePart::New, CrossfadePart::Old}) {
            QuadDrawItem item;
            item.op = DrawOpKind::SolidRect;
            item.dstPixels = rects[i];
            item.colorRgba = {0.5f, 0.0f, 0.0f, 0.5f};
            item.opacity = part == CrossfadePart::Old ? 0.6f : 1.0f;
            item.crossfadeView = ViewId::pack(static_cast<std::uint32_t>(i), 1);
            item.crossfadePart = part;
            item.crossfadeProgress = 0.4f;
            pass.draws.push_back(item);
        }
    }
    auto& output = plan.outputPasses.emplace_back(comp.frameArena().resource());
    output.output = out;
    output.pixelWidth = 64;
    output.pixelHeight = 64;
    output.renderDamagePx.add(RectI{0, 0, 64, 64});
    QuadDrawItem blit;
    blit.op = DrawOpKind::OffscreenTexture;
    blit.offscreenTargetId = 1;
    blit.dstPixels = RectI{0, 0, 64, 64};
    blit.opaque = true;
    output.draws.push_back(blit);
    const std::uint64_t layersBefore = renderer.stats().crossfadeLayers;
    QVERIFY(renderer.executeFramePlan(comp, plan, 16'666'667ULL));
    QCOMPARE(renderer.stats().crossfadeLayers - layersBefore, layers);
    QImage image;
    QVERIFY(renderer.captureOutput(comp, out, image));
    const auto isNear = [&](int x, int y, int red, int blue) {
        const QRgb shown = image.pixel(x, y);
        return std::abs(qRed(shown) - red) <= 1 && qGreen(shown) == 0 && std::abs(qBlue(shown) - blue) <= 1;
    };
    QVERIFY2(isNear(4, 4, 128, 127), qPrintable(image.pixelColor(4, 4).name()));
    QVERIFY2(isNear(60, 4, 128, 127), qPrintable(image.pixelColor(60, 4).name()));
    QVERIFY2(isNear(20, 20, 191, 64), qPrintable(image.pixelColor(20, 20).name()));
    QVERIFY2(isNear(24, 44, 128, 127), qPrintable(image.pixelColor(24, 44).name()));
    QVERIFY2(isNear(4, 60, 0, 255), qPrintable(image.pixelColor(4, 60).name()));
}

void TestPhase14RenderGraph::anOffscreenPassDrawsAWobblyMesh_data()
{
    QTest::addColumn<bool>("isOldPicture"); // The new picture of the morph is not in the pass.
    QTest::newRow("one draw") << false;
    QTest::newRow("the old picture alone") << true;
}

void TestPhase14RenderGraph::anOffscreenPassDrawsAWobblyMesh()
{
    QFETCH(bool, isOldPicture);
    Compositor comp;
    QVERIFY(comp.init(
        std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec("HEADLESS-1", 64, 64, 1.0, 0)})));
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan GPU device unavailable: %1").arg(gpu.lastError())));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    const auto detachGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        gpu.shutdown();
        comp.shutdown();
    });
    const OutputId out = comp.outputs().ids().front();
    renderer.onOutputAdded(out, 64, 64);
    comp.frameArena().reset();
    FramePlan plan(comp.frameArena().resource());
    auto& pass = plan.offscreenPasses.emplace_back(comp.frameArena().resource());
    pass.targetId = 1;
    pass.pixelWidth = 64;
    pass.pixelHeight = 64;
    // Any texture that is one color. The first pass makes it.
    pass.clearColor = {1.0f, 0.0f, 0.0f, 1.0f};
    const std::unique_ptr<QRhiTexture> red(gpu.rhi()->newTexture(QRhiTexture::RGBA8, QSize(64, 64)));
    QVERIFY(red->create());
    const std::uint64_t redId = renderer.registerExternalTexture(red.get(), /*yInverted=*/false);
    pass.copyToExternalTextureId = redId;
    auto& warped = plan.offscreenPasses.emplace_back(comp.frameArena().resource());
    warped.targetId = 2;
    warped.pixelWidth = 64;
    warped.pixelHeight = 64;
    warped.clearColor = {0.0f, 0.0f, 1.0f, 1.0f};
    QVERIFY(warped.addDependency(1));
    WobblyMeshPixels mesh;
    for (std::size_t point = 0; point < 16; ++point) {
        mesh.posX[point] = 16.0f + 32.0f * static_cast<float>(point % 4) / 3.0f;
        mesh.posY[point] = 16.0f + 32.0f * static_cast<float>(point / 4) / 3.0f;
    }
    warped.wobblyMeshes.push_back(mesh);
    QuadDrawItem item;
    item.op = DrawOpKind::WobblySurface;
    item.externalTextureId = redId;
    item.wobblyMeshIndex = 0;
    item.dstPixels = RectI{14, 14, 36, 36};
    if (isOldPicture) {
        item.op = DrawOpKind::ExternalTexture;
        item.dstPixels = RectI{0, 0, 10, 10};
        item.crossfadeView = ViewId::pack(1, 1);
        item.crossfadePart = CrossfadePart::Old;
        warped.wobblyMeshes.back().surfaceRect = item.dstPixels;
    }
    warped.draws.push_back(item);
    auto& output = plan.outputPasses.emplace_back(comp.frameArena().resource());
    output.output = out;
    output.pixelWidth = 64;
    output.pixelHeight = 64;
    output.renderDamagePx.add(RectI{0, 0, 64, 64});
    QuadDrawItem blit;
    blit.op = DrawOpKind::OffscreenTexture;
    blit.offscreenTargetId = 2;
    blit.dstPixels = RectI{0, 0, 64, 64};
    blit.opaque = true;
    output.draws.push_back(blit);
    QVERIFY(renderer.executeFramePlan(comp, plan, 16'666'667ULL));
    QImage image;
    QVERIFY(renderer.captureOutput(comp, out, image));
    QCOMPARE(image.pixel(32, 32), qRgb(255, 0, 0));
    QCOMPARE(image.pixel(20, 44), qRgb(255, 0, 0));
    QCOMPARE(image.pixel(8, 32), qRgb(0, 0, 255));
    QCOMPARE(image.pixel(32, 56), qRgb(0, 0, 255));
    renderer.unregisterExternalTexture(redId);
}

void TestPhase14RenderGraph::mixedDpiPerNodeOutputOffscreenCacheAndOutOfOrderGpuExecution()
{
    auto backend = std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{
        makeOutputSpec("HEADLESS-1X", 64, 64, 1.0, 0),
        makeOutputSpec("HEADLESS-2X", 128, 128, 2.0, 64),
    });
    Compositor comp;
    QVERIFY(comp.init(std::move(backend)));

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP(qPrintable(QStringLiteral("Vulkan GPU device unavailable: %1").arg(gpu.lastError())));
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto detachGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        renderer.shutdown();
        gpu.shutdown();
        comp.shutdown();
    });

    const auto& outputIds = comp.outputs().ids();
    QCOMPARE(outputIds.size(), std::size_t{2});
    const OutputId out1x = outputIds[0];
    const OutputId out2x = outputIds[1];
    renderer.onOutputAdded(out1x, 64, 64);
    renderer.onOutputAdded(out2x, 128, 128);

    const NodeId sharedNode = comp.scene().createNode(NodeKind::ViewRoot, comp.scene().root(), "shared-mixed-dpi");

    // Run 3 frames with sharedNode cached on both 1x (64x64) and 2x (128x128) outputs.
    // Emit pass B before its producer pass A so execution depends on topological sorting.
    std::uint64_t allocsAfterFrame1 = 0;
    for (int frame = 0; frame < 3; ++frame) {
        comp.frameArena().reset();
        FramePlan plan(comp.frameArena().resource());

        // Consumer pass B added before producer pass A.
        auto& passB = plan.offscreenPasses.emplace_back(comp.frameArena().resource());
        passB.output = out1x;
        passB.cacheNode = sharedNode;
        passB.targetId = 2;
        passB.stageKind = PassStageKind::SurfaceDecoration;
        passB.pixelWidth = 64;
        passB.pixelHeight = 64;
        passB.scale = 1.0;
        QuadDrawItem sampleA;
        sampleA.op = DrawOpKind::OffscreenTexture;
        sampleA.offscreenTargetId = 1;
        sampleA.dstPixels = RectI{0, 0, 64, 64};
        sampleA.opaque = true;
        passB.draws.push_back(sampleA);

        // Producer pass A fills bright red (added after pass B).
        auto& passA = plan.offscreenPasses.emplace_back(comp.frameArena().resource());
        passA.output = out1x;
        passA.targetId = 1;
        passA.stageKind = PassStageKind::Capture;
        passA.pixelWidth = 64;
        passA.pixelHeight = 64;
        passA.scale = 1.0;
        QuadDrawItem fillRed;
        fillRed.op = DrawOpKind::SolidRect;
        fillRed.dstPixels = RectI{0, 0, 64, 64};
        fillRed.colorRgba = {1.0f, 0.0f, 0.0f, 1.0f};
        fillRed.opaque = true;
        passA.draws.push_back(fillRed);

        // Second output's 2x keyed offscreen cache for the same scene node.
        auto& pass2x = plan.offscreenPasses.emplace_back(comp.frameArena().resource());
        pass2x.output = out2x;
        pass2x.cacheNode = sharedNode;
        pass2x.targetId = 3;
        pass2x.stageKind = PassStageKind::SurfaceDecoration;
        pass2x.pixelWidth = 128;
        pass2x.pixelHeight = 128;
        pass2x.scale = 2.0;
        QuadDrawItem fillBlue;
        fillBlue.op = DrawOpKind::SolidRect;
        fillBlue.dstPixels = RectI{0, 0, 128, 128};
        fillBlue.colorRgba = {0.0f, 0.0f, 1.0f, 1.0f};
        fillBlue.opaque = true;
        pass2x.draws.push_back(fillBlue);

        // Output pass for out1x samples pass B (target 2).
        auto& outPass1x = plan.outputPasses.emplace_back(comp.frameArena().resource());
        outPass1x.output = out1x;
        outPass1x.pixelWidth = 64;
        outPass1x.pixelHeight = 64;
        outPass1x.scale = 1.0;
        outPass1x.renderDamagePx.add(RectI{0, 0, 64, 64});
        QuadDrawItem blitB;
        blitB.op = DrawOpKind::OffscreenTexture;
        blitB.offscreenTargetId = 2;
        blitB.dstPixels = RectI{0, 0, 64, 64};
        blitB.opaque = true;
        outPass1x.draws.push_back(blitB);

        // Output pass for out2x samples pass 2x (target 3).
        auto& outPass2x = plan.outputPasses.emplace_back(comp.frameArena().resource());
        outPass2x.output = out2x;
        outPass2x.pixelWidth = 128;
        outPass2x.pixelHeight = 128;
        outPass2x.scale = 2.0;
        outPass2x.renderDamagePx.add(RectI{0, 0, 128, 128});
        QuadDrawItem blit2x;
        blit2x.op = DrawOpKind::OffscreenTexture;
        blit2x.offscreenTargetId = 3;
        blit2x.dstPixels = RectI{0, 0, 128, 128};
        blit2x.opaque = true;
        outPass2x.draws.push_back(blit2x);

        QVERIFY(renderer.executeFramePlan(comp, plan, static_cast<std::uint64_t>(frame + 1) * 16'666'667ULL));

        // Verify both (sharedNode, out1x) and (sharedNode, out2x) remain resident keyed targets.
        QCOMPARE(renderer.renderTargetPool().keyedCount(), std::size_t{2});
        QVERIFY(renderer.renderTargetPool().hasKeyedTarget(OffscreenCacheKey{sharedNode, out1x}));
        QVERIFY(renderer.renderTargetPool().hasKeyedTarget(OffscreenCacheKey{sharedNode, out2x}));

        if (frame == 0) {
            allocsAfterFrame1 = renderer.renderTargetPool().allocationCount();
            QVERIFY(allocsAfterFrame1 >= 3);
        } else {
            // Zero mixed-DPI reallocation thrash across steady-state frames.
            QCOMPARE(renderer.renderTargetPool().allocationCount(), allocsAfterFrame1);
        }
    }

    // Verify pass A -> pass B -> out1x produced solid red pixels before the resize pass overwrites out1x.
    QImage cap1x;
    QVERIFY(renderer.captureOutput(comp, out1x, cap1x));
    QCOMPARE(cap1x.size(), QSize(64, 64));
    const QColor px1x = cap1x.pixelColor(32, 32);
    QVERIFY2(px1x.red() >= 220 && px1x.green() <= 20 && px1x.blue() <= 20,
             qPrintable(QStringLiteral("Expected red from A->B chain, got rgba(%1,%2,%3,%4)")
                            .arg(px1x.red())
                            .arg(px1x.green())
                            .arg(px1x.blue())
                            .arg(px1x.alpha())));

    // Verify out2x produced solid blue pixels at 2x resolution.
    QImage cap2x;
    QVERIFY(renderer.captureOutput(comp, out2x, cap2x));
    QCOMPARE(cap2x.size(), QSize(128, 128));
    const QColor px2x = cap2x.pixelColor(64, 64);
    QVERIFY2(px2x.blue() >= 220 && px2x.red() <= 20 && px2x.green() <= 20,
             qPrintable(QStringLiteral("Expected blue on 2x output, got rgba(%1,%2,%3,%4)")
                            .arg(px2x.red())
                            .arg(px2x.green())
                            .arg(px2x.blue())
                            .arg(px2x.alpha())));

    // Resize the keyed target on out1x to a distinct green fill and verify DeferredDestroyQueue retirement
    // produces solid green with zero Vulkan validation errors.
    {
        comp.frameArena().reset();
        FramePlan resizePlan(comp.frameArena().resource());
        auto& passResized = resizePlan.offscreenPasses.emplace_back(comp.frameArena().resource());
        passResized.output = out1x;
        passResized.cacheNode = sharedNode;
        passResized.targetId = 10;
        passResized.pixelWidth = 48;
        passResized.pixelHeight = 48;
        passResized.scale = 1.0;
        QuadDrawItem fillGreen;
        fillGreen.op = DrawOpKind::SolidRect;
        fillGreen.dstPixels = RectI{0, 0, 48, 48};
        fillGreen.colorRgba = {0.0f, 1.0f, 0.0f, 1.0f};
        fillGreen.opaque = true;
        passResized.draws.push_back(fillGreen);

        auto& outPass = resizePlan.outputPasses.emplace_back(comp.frameArena().resource());
        outPass.output = out1x;
        outPass.pixelWidth = 64;
        outPass.pixelHeight = 64;
        outPass.scale = 1.0;
        outPass.renderDamagePx.add(RectI{0, 0, 64, 64});
        QuadDrawItem blit;
        blit.op = DrawOpKind::OffscreenTexture;
        blit.offscreenTargetId = 10;
        blit.dstPixels = RectI{0, 0, 64, 64};
        blit.opaque = true;
        outPass.draws.push_back(blit);

        QVERIFY(renderer.executeFramePlan(comp, resizePlan, 4ULL * 16'666'667ULL));
        QCOMPARE(renderer.renderTargetPool().keyedCount(), std::size_t{2});

        QImage capResized;
        QVERIFY(renderer.captureOutput(comp, out1x, capResized));
        QCOMPARE(capResized.size(), QSize(64, 64));
        const QColor pxResized = capResized.pixelColor(32, 32);
        QVERIFY2(pxResized.green() >= 220 && pxResized.red() <= 20 && pxResized.blue() <= 20,
                 qPrintable(QStringLiteral("Expected green after keyed target resize, got rgba(%1,%2,%3,%4)")
                                .arg(pxResized.red())
                                .arg(pxResized.green())
                                .arg(pxResized.blue())
                                .arg(pxResized.alpha())));
    }

    // Verify addPassStage and removePassStage execute registered stages in PassStageKind order.
    std::vector<int> callOrder;
    const auto cbLog = [](void* ud, const Compositor&, FramePlan&, OutputFramePlan&) {
        auto* pair = static_cast<std::pair<std::vector<int>*, int>*>(ud);
        pair->first->push_back(pair->second);
    };
    std::pair<std::vector<int>*, int> ctxLate{&callOrder, 2};
    std::pair<std::vector<int>*, int> ctxEarly{&callOrder, 1};
    const std::uint64_t lateId = renderer.addPassStage(PassStageKind::Workspace3D, cbLog, &ctxLate);
    const std::uint64_t earlyId = renderer.addPassStage(PassStageKind::Animation, cbLog, &ctxEarly);
    QVERIFY(lateId != 0 && earlyId != 0);

    comp.damageAllOutputs();
    renderer.renderFrame(comp, 100, true);
    QVERIFY(callOrder.size() >= 2);
    QCOMPARE(callOrder[0], 1);
    QCOMPARE(callOrder[1], 2);

    QVERIFY(renderer.removePassStage(lateId));
    QVERIFY(renderer.removePassStage(earlyId));
    QVERIFY(!renderer.removePassStage(lateId));

    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
}

int main(int argc, char** argv)
{
    ScopedTestEnv env;
    if (!env.dir.isValid()) {
        return 1;
    }
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase14RenderGraph tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase14_render_graph.moc"
