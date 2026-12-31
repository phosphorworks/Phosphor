// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/DamageRing.h>
#include <core/FramePlan.h>
#include <core/Visibility.h>

#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QTest>

#include <cmath>
#include <cstdlib>
#include <memory>
#include <new>
#include <sys/stat.h>
#include <vector>

#if defined(__SANITIZE_ADDRESS__)
#define PHOSPHOR_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PHOSPHOR_HAS_ASAN 1
#endif
#endif

#ifndef PHOSPHOR_HAS_ASAN
namespace {
thread_local bool g_countAllocations = false;
thread_local std::size_t g_allocCount = 0;
} // namespace

// The replaced operators are not inline: an inlined pair lets the compiler see free() on a pointer
// from operator new and report -Wmismatched-new-delete in an optimized build.
[[gnu::noinline]] void* operator new(std::size_t size)
{
    if (g_countAllocations) {
        ++g_allocCount;
    }
    void* p = std::malloc(size == 0 ? 1 : size);
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

[[gnu::noinline]] void operator delete(void* p) noexcept
{
    std::free(p);
}

[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}

[[gnu::noinline]] void* operator new(std::size_t size, std::align_val_t al)
{
    if (g_countAllocations) {
        ++g_allocCount;
    }
    const std::size_t alignment = static_cast<std::size_t>(al);
    const std::size_t rounded = ((size + alignment - 1) / alignment) * alignment;
    void* p = std::aligned_alloc(alignment, rounded == 0 ? alignment : rounded);
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

[[gnu::noinline]] void operator delete(void* p, std::align_val_t) noexcept
{
    std::free(p);
}

[[gnu::noinline]] void operator delete(void* p, std::size_t, std::align_val_t) noexcept
{
    std::free(p);
}
#endif

using namespace Phosphor;

namespace {

class ScopedRuntimeDir
{
public:
    ScopedRuntimeDir()
        : m_dir(QStringLiteral("/tmp/phosphor-core-XXXXXX"))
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

private:
    QTemporaryDir m_dir;
    QByteArray m_prev;
    bool m_hadPrev = false;
};

} // namespace

class TestPhase2Core : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    void damageRingTripleBufferAndOutOfOrder();
    void damageRingCapCollapseAndDisjointInvariant();
    void damageListCoversRectInPieces();
    void visibilityOcclusionAndCornerSubtraction();
    void occlusionUnderApproximationWith25PerimeterWindows();
    void backgroundClearCullingAndFractionalContraction();
    void primaryOutputOverlapThreshold();
    void newXdgToplevelUsesActiveOutput();
    void steadyStateZeroAllocations200Windows();
    void benchmark200And1000Windows3Outputs();

private:
    std::unique_ptr<ScopedRuntimeDir> m_runtimeDir;
};

void TestPhase2Core::initTestCase()
{
    m_runtimeDir = std::make_unique<ScopedRuntimeDir>();
    QVERIFY(m_runtimeDir->isValid());
}

void TestPhase2Core::cleanupTestCase()
{
    m_runtimeDir.reset();
}

void TestPhase2Core::damageRingTripleBufferAndOutOfOrder()
{
    OutputDamageRing ring;
    ring.setBounds(RectI{0, 0, 1920, 1080});

    OutputDamageRing::DamageList dmg;
    ring.acquireBufferDamage(1, dmg);
    QCOMPARE(dmg.size(), std::size_t{1});
    QCOMPARE(dmg[0], (RectI{0, 0, 1920, 1080}));
    ring.commitFrame(1);

    const RectI rectA{10, 20, 100, 50};
    ring.addDamage(rectA);
    ring.acquireBufferDamage(2, dmg);
    QCOMPARE(dmg.size(), std::size_t{1});
    QCOMPARE(dmg[0], (RectI{0, 0, 1920, 1080}));
    ring.commitFrame(2);

    const RectI rectB{400, 300, 80, 60};
    ring.addDamage(rectB);
    ring.acquireBufferDamage(1, dmg);
    QCOMPARE(dmg.size(), std::size_t{2});
    QCOMPARE(dmg[0], rectA);
    QCOMPARE(dmg[1], rectB);
    ring.commitFrame(1);

    // Out-of-order return: key 2 returns again on frame 4 with rect C -> needs rectB + rectC (NOT rectA).
    // FixedRectList sorts by (y, x), so rectC (y=100) precedes rectB (y=300).
    const RectI rectC{900, 100, 40, 40};
    ring.addDamage(rectC);
    ring.acquireBufferDamage(2, dmg);
    QCOMPARE(dmg.size(), std::size_t{2});
    QCOMPARE(dmg[0], rectC);
    QCOMPARE(dmg[1], rectB);
    ring.commitFrame(2);

    ring.invalidateBuffer(1);
    ring.acquireBufferDamage(1, dmg);
    QCOMPARE(dmg.size(), std::size_t{1});
    QCOMPARE(dmg[0], (RectI{0, 0, 1920, 1080}));
}

void TestPhase2Core::damageRingCapCollapseAndDisjointInvariant()
{
    OutputDamageRing::DamageList list;
    for (int i = 0; i <= 20; ++i) {
        list.add(RectI{i * 30, i * 20, 10, 10});
    }
    // Exceeding 20 disjoint rects collapses to one bounding rect (workspace#32 sec 2).
    QCOMPARE(list.size(), std::size_t{1});
    QCOMPARE(list[0], (RectI{0, 0, 20 * 30 + 10, 20 * 20 + 10}));

    for (int i = 21; i < 25; ++i) {
        list.add(RectI{i * 30, i * 20, 10, 10});
    }
    QVERIFY(list.size() <= OutputDamageRing::MaxDamageRects);
    QCOMPARE(list.extents(), (RectI{0, 0, 24 * 30 + 10, 24 * 20 + 10}));

    // Pairwise-disjoint invariant: adding partially overlapping rects decomposes
    // them so no two stored rects overlap and total area equals exact union area.
    OutputDamageRing::DamageList overlapping;
    overlapping.add(RectI{0, 0, 100, 100});
    overlapping.add(RectI{50, 50, 100, 100});
    overlapping.add(RectI{25, 0, 100, 150});
    for (std::size_t i = 0; i < overlapping.size(); ++i) {
        for (std::size_t j = i + 1; j < overlapping.size(); ++j) {
            QVERIFY2(!overlapping[i].intersects(overlapping[j]), "FixedRectList rects must be pairwise disjoint");
        }
    }
    // Exact union area of {0..100,0..100} U {50..150,50..150} U {25..125,0..150}:
    // y in [0,50): x in [0,125) -> 125*50 = 6250
    // y in [50,100): x in [0,150) -> 150*50 = 7500
    // y in [100,150): x in [25,150) -> 125*50 = 6250
    // Total = 20000.
    QCOMPARE(overlapping.totalArea(), std::int64_t{20000});
}

void TestPhase2Core::damageListCoversRectInPieces()
{
    // Add a small rect, then the whole output. The list keeps disjoint pieces that cover the output together.
    const RectI output{0, 0, 640, 480};
    OutputDamageRing::DamageList pieces;
    pieces.add(RectI{250, 220, 10, 10});
    pieces.add(output);
    QVERIFY(pieces.size() > 1);
    QVERIFY(!pieces.containsRect(output));
    QVERIFY(pieces.coversRect(output));
    QVERIFY(pieces.coversRect(RectI{100, 100, 300, 200}));

    // Two halves cover the output. A gap of one column breaks the cover.
    OutputDamageRing::DamageList halves;
    halves.add(RectI{0, 0, 640, 240});
    halves.add(RectI{0, 240, 640, 240});
    QCOMPARE(halves.size(), std::size_t{2});
    QVERIFY(!halves.containsRect(output));
    QVERIFY(halves.coversRect(output));
    OutputDamageRing::DamageList gap;
    gap.add(RectI{0, 0, 320, 480});
    gap.add(RectI{321, 0, 319, 480});
    QVERIFY(!gap.coversRect(output));
    QVERIFY(gap.coversRect(RectI{0, 0, 320, 480}));

    // Rects outside the target do not count toward it, and an empty target or list covers nothing.
    OutputDamageRing::DamageList outside;
    outside.add(RectI{0, 0, 640, 240});
    outside.add(RectI{700, 240, 640, 240});
    QVERIFY(!outside.coversRect(output));
    QVERIFY(!outside.coversRect(RectI{}));
    QVERIFY(!OutputDamageRing::DamageList{}.coversRect(output));

    // A frame plan is fully damaged when its pieces cover the output.
    OutputFramePlan plan(std::pmr::get_default_resource());
    plan.pixelWidth = 640;
    plan.pixelHeight = 480;
    plan.renderDamagePx = pieces;
    QVERIFY(plan.hasFullDamage());
    plan.renderDamagePx = gap;
    QVERIFY(!plan.hasFullDamage());
}

void TestPhase2Core::visibilityOcclusionAndCornerSubtraction()
{
    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 1000, 800, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });
    QVERIFY(outId.isValid());

    const NodeId bottom = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(bottom, RectI{100, 100, 200, 200});
    comp.scene().setOpaque(bottom, true);

    const NodeId top = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(top, RectI{50, 50, 300, 300});
    comp.scene().setOpaque(top, true);

    OutputDamageRing::DamageList damage;
    damage.add(RectI{0, 0, 1000, 800});

    OutputFramePlan plan(comp.frameArena().resource());
    buildOutputFramePlan(comp, outId, damage, SoftwareCursorState{}, DebugRenderMode::None, {0.0f, 0.0f, 0.0f, 1.0f},
                         comp.frameArena(), plan);

    QCOMPARE(plan.draws.size(), std::size_t{1});
    QCOMPARE(plan.draws[0].node, top);
    QVERIFY(plan.draws[0].opaque);

    comp.scene().setGeometry(bottom, RectI{50, 50, 20, 20});
    comp.scene().setCornerRadii(top, {30, 30, 30, 30});

    comp.frameArena().reset();
    OutputFramePlan planCorners(comp.frameArena().resource());
    buildOutputFramePlan(comp, outId, damage, SoftwareCursorState{}, DebugRenderMode::None, {0.0f, 0.0f, 0.0f, 1.0f},
                         comp.frameArena(), planCorners);

    QCOMPARE(planCorners.draws.size(), std::size_t{2});
    QCOMPARE(planCorners.draws[0].node, bottom);
    QCOMPARE(planCorners.draws[1].node, top);
    QVERIFY(!planCorners.draws[1].opaque);

    comp.shutdown();
}

void TestPhase2Core::occlusionUnderApproximationWith25PerimeterWindows()
{
    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 1000, 1000, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });
    QVERIFY(outId.isValid());

    // Center window stacked below 40 disjoint opaque perimeter windows around the edges.
    // Occlusion must under-approximate on capacity overflow and never falsely cull center!
    const NodeId center = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(center, RectI{400, 400, 200, 200});
    comp.scene().setOpaque(center, true);

    for (int i = 0; i < 10; ++i) {
        const NodeId topEdge = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
        comp.scene().setGeometry(topEdge, RectI{i * 95 + 5, 10, 40, 40});
        comp.scene().setOpaque(topEdge, true);

        const NodeId bottomEdge = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
        comp.scene().setGeometry(bottomEdge, RectI{i * 95 + 5, 940, 40, 40});
        comp.scene().setOpaque(bottomEdge, true);

        const NodeId leftEdge = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
        comp.scene().setGeometry(leftEdge, RectI{10, i * 85 + 80, 40, 40});
        comp.scene().setOpaque(leftEdge, true);

        const NodeId rightEdge = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
        comp.scene().setGeometry(rightEdge, RectI{940, i * 85 + 80, 40, 40});
        comp.scene().setOpaque(rightEdge, true);
    }

    OutputDamageRing::DamageList damage;
    damage.add(RectI{0, 0, 1000, 1000});

    OutputFramePlan plan(comp.frameArena().resource());
    buildOutputFramePlan(comp, outId, damage, SoftwareCursorState{}, DebugRenderMode::None, {0.0f, 0.0f, 0.0f, 1.0f},
                         comp.frameArena(), plan);

    bool centerPresent = false;
    for (const QuadDrawItem& item : plan.draws) {
        if (item.node == center) {
            centerPresent = true;
            break;
        }
    }
    QVERIFY2(centerPresent, "Center window must remain visible despite 40 disjoint perimeter occluders");
    QCOMPARE(plan.draws.size(), std::size_t{41});

    comp.shutdown();
}

void TestPhase2Core::backgroundClearCullingAndFractionalContraction()
{
    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 1000, 800, 60000, 0, 0, 1.0});
    specs.push_back(OutputSpec{"HEADLESS-2", 1500, 1200, 60000, 1000, 0, 1.5});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId intOut;
    OutputId fracOut;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold& oc) {
        if (oc.name == "HEADLESS-1") {
            intOut = id;
        } else if (oc.name == "HEADLESS-2") {
            fracOut = id;
        }
    });
    QVERIFY(intOut.isValid());
    QVERIFY(fracOut.isValid());

    const NodeId wallInt = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(wallInt, RectI{0, 0, 1000, 800});
    comp.scene().setOpaque(wallInt, true);

    OutputDamageRing::DamageList dmgInt;
    dmgInt.add(RectI{0, 0, 1000, 800});
    OutputFramePlan planInt(comp.frameArena().resource());
    buildOutputFramePlan(comp, intOut, dmgInt, SoftwareCursorState{}, DebugRenderMode::None, {0.1f, 0.2f, 0.3f, 1.0f},
                         comp.frameArena(), planInt);
    QVERIFY(!planInt.needsBackgroundClear);
    QVERIFY(planInt.clearDamagePx.isEmpty());

    const NodeId wallFrac = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(wallFrac, RectI{1000, 0, 1000, 800});
    comp.scene().setOpaque(wallFrac, true);

    OutputDamageRing::DamageList dmgFrac;
    dmgFrac.add(RectI{1000, 0, 1000, 800});
    comp.frameArena().reset();
    OutputFramePlan planFrac(comp.frameArena().resource());
    buildOutputFramePlan(comp, fracOut, dmgFrac, SoftwareCursorState{}, DebugRenderMode::None, {0.1f, 0.2f, 0.3f, 1.0f},
                         comp.frameArena(), planFrac);
    QVERIFY(planFrac.needsBackgroundClear);

    OutputDamageRing::DamageList dmgFracInner;
    dmgFracInner.add(RectI{1100, 100, 200, 200});
    comp.frameArena().reset();
    OutputFramePlan planFracInner(comp.frameArena().resource());
    buildOutputFramePlan(comp, fracOut, dmgFracInner, SoftwareCursorState{}, DebugRenderMode::None,
                         {0.1f, 0.2f, 0.3f, 1.0f}, comp.frameArena(), planFracInner);
    QVERIFY(!planFracInner.needsBackgroundClear);

    comp.shutdown();
}

void TestPhase2Core::primaryOutputOverlapThreshold()
{
    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"LEFT", 1000, 1000, 60000, 0, 0, 1.0});
    specs.push_back(OutputSpec{"RIGHT", 1000, 1000, 60000, 1000, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId leftOut;
    OutputId rightOut;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold& oc) {
        if (oc.name == "LEFT") {
            leftOut = id;
        } else {
            rightOut = id;
        }
    });
    QVERIFY(leftOut.isValid());
    QVERIFY(rightOut.isValid());

    // Create a mapped surface spanning 95% on LEFT and a 5% sliver on RIGHT (<= 10% threshold):
    // primaryOutput must be LEFT and only LEFT is active until overlap exceeds 10%.
    const SurfaceId surf = comp.createSurface(nullptr);
    SurfaceHot* sh = comp.surfaces().hot(surf);
    QVERIFY(sh != nullptr);
    sh->committed.mapped = true;
    sh->committed.surfaceWidth = 200;
    sh->committed.surfaceHeight = 100;
    comp.scene().reparent(sh->containerNode, comp.scene().root());
    comp.scene().setEnabled(sh->containerNode, true);
    comp.scene().setEnabled(sh->contentNode, true);
    comp.scene().setGeometry(sh->containerNode, RectI{810, 100, 200, 100});
    comp.scene().setGeometry(sh->contentNode, RectI{0, 0, 200, 100});

    const std::uint64_t leftBit = std::uint64_t{1} << comp.outputs().hot(leftOut)->bitIndex;
    const std::uint64_t rightBit = std::uint64_t{1} << comp.outputs().hot(rightOut)->bitIndex;

    comp.runVisibilityAndDamage();
    QCOMPARE(sh->committed.primaryOutput, leftOut);
    QVERIFY(sh->committed.visible);
    QCOMPARE(sh->committed.activeOutputsMask, leftBit);

    comp.scene().setGeometry(sh->containerNode, RectI{850, 100, 200, 100});
    comp.runVisibilityAndDamage();
    QCOMPARE(sh->committed.primaryOutput, leftOut);
    QCOMPARE(sh->committed.activeOutputsMask, leftBit | rightBit);

    comp.scene().setGeometry(sh->containerNode, RectI{990, 100, 200, 100});
    comp.runVisibilityAndDamage();
    QCOMPARE(sh->committed.primaryOutput, rightOut);
    QCOMPARE(sh->committed.activeOutputsMask, rightBit);

    comp.shutdown();
}

void TestPhase2Core::newXdgToplevelUsesActiveOutput()
{
    OutputSpec left;
    left.name = "HEADLESS-1";
    left.x = 0;
    left.y = 0;
    left.width = 1920;
    left.height = 1080;

    OutputSpec middle;
    middle.name = "HEADLESS-2";
    middle.x = 1920;
    middle.y = 0;
    middle.width = 1280;
    middle.height = 720;

    OutputSpec right;
    right.name = "HEADLESS-3";
    right.x = 3200;
    right.y = 0;
    right.width = 1280;
    right.height = 720;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{left, middle, right})));
    const auto outputIds = comp.outputs().ids();
    QCOMPARE(outputIds.size(), std::size_t{3});
    const OutputId first = outputIds[0];
    const OutputId second = outputIds[1];
    const OutputId third = outputIds[2];

    // Switch to per-output workspaces so we verify workspace assignment matches the chosen output too.
    WorkspaceConfig wsCfg = comp.workspaceConfig();
    wsCfg.mode = WorkspaceSwitchMode::PerOutput;
    comp.setWorkspaceConfig(wsCfg);
    const WorkspaceId firstWs = comp.activeWorkspaceForOutput(first);
    const WorkspaceId secondWs = comp.activeWorkspaceForOutput(second);
    const WorkspaceId thirdWs = comp.activeWorkspaceForOutput(third);
    QVERIFY(firstWs.isValid());
    QVERIFY(secondWs.isValid());
    QVERIFY(thirdWs.isValid());
    QVERIFY(firstWs != secondWs && secondWs != thirdWs && firstWs != thirdWs);

    const auto pointAt = [&comp](OutputId oid) {
        const RectI area = comp.outputs().hot(oid)->logicalGeometry;
        comp.putPointerAt(area.x + area.width / 2.0, area.y + area.height / 2.0);
    };
    const auto createToplevelView = [&comp]() -> ViewId {
        const SurfaceId surf = comp.createSurface(nullptr);
        if (!surf.isValid()) {
            return {};
        }
        const XdgSurfaceId xdg = comp.createXdgSurface(surf, nullptr);
        const XdgToplevelId tl = comp.createXdgToplevel(xdg, nullptr);
        const XdgToplevelHot* const tlHot = comp.xdgToplevels().hot(tl);
        return tlHot ? tlHot->view : ViewId{};
    };

    // With no active window and the pointer on output 2, a new XDG toplevel opens on output 2.
    QVERIFY(!comp.activeView().isValid());
    pointAt(second);
    QCOMPARE(comp.activeOutput(), second);

    const ViewId onSecond = createToplevelView();
    QVERIFY(onSecond.isValid());
    QCOMPARE(comp.views().hot(onSecond)->output, second);
    QCOMPARE(comp.views().hot(onSecond)->workspace, secondWs);

    // XWayland views with empty or off-screen geometry fall back to activeOutput().
    const ViewId xwEmpty = comp.createXwaylandView(SurfaceId{}, RectI{}, "X11", "org.test.x11", ViewSizeHints{});
    QVERIFY(xwEmpty.isValid());
    QCOMPARE(comp.views().hot(xwEmpty)->output, second);
    QCOMPARE(comp.views().hot(xwEmpty)->workspace, secondWs);

    const ViewId xwOffscreen =
        comp.createXwaylandView(SurfaceId{}, RectI{-5000, -5000, 400, 300}, "X11", "org.test.x11", ViewSizeHints{});
    QVERIFY(xwOffscreen.isValid());
    QCOMPARE(comp.views().hot(xwOffscreen)->output, second);
    QCOMPARE(comp.views().hot(xwOffscreen)->workspace, secondWs);

    // An XWayland view whose geometry intersects an enabled output stays on that output over activeOutput().
    const ViewId xwOnFirst =
        comp.createXwaylandView(SurfaceId{}, RectI{100, 100, 600, 400}, "X11", "org.test.x11", ViewSizeHints{});
    QVERIFY(xwOnFirst.isValid());
    QCOMPARE(comp.views().hot(xwOnFirst)->output, first);
    QCOMPARE(comp.views().hot(xwOnFirst)->workspace, firstWs);

    // Once a window on output 2 is active, its output wins over a pointer moved to output 1.
    if (ViewHot* const vh = comp.views().hot(onSecond)) {
        vh->mapped = true;
    }
    comp.focusView(onSecond);
    QCOMPARE(comp.activeView(), onSecond);
    pointAt(first);
    QCOMPARE(comp.activeOutput(), second);

    const ViewId besideActive = createToplevelView();
    QVERIFY(besideActive.isValid());
    QCOMPARE(comp.views().hot(besideActive)->output, second);
    QCOMPARE(comp.views().hot(besideActive)->workspace, secondWs);

    // When the active view's output is disabled and the pointer is on output 3,
    // activeOutput() falls back to pointerOutput() (output 3), not the first enabled output.
    // An XWayland view overlapping the disabled output also falls back to activeOutput().
    comp.setOutputEnabled(second, false);
    pointAt(third);
    QCOMPARE(comp.activeOutput(), third);

    const ViewId onThirdAfterDisable = createToplevelView();
    QVERIFY(onThirdAfterDisable.isValid());
    QCOMPARE(comp.views().hot(onThirdAfterDisable)->output, third);
    QCOMPARE(comp.views().hot(onThirdAfterDisable)->workspace, thirdWs);

    const ViewId xwOnDisabled =
        comp.createXwaylandView(SurfaceId{}, RectI{2000, 100, 400, 300}, "X11", "org.test.x11", ViewSizeHints{});
    QVERIFY(xwOnDisabled.isValid());
    QCOMPARE(comp.views().hot(xwOnDisabled)->output, third);
    QCOMPARE(comp.views().hot(xwOnDisabled)->workspace, thirdWs);

    // Clearing focus lets the pointer on output 1 select output 1 for the next new toplevel.
    comp.focusView(ViewId{});
    pointAt(first);
    QVERIFY(!comp.activeView().isValid());
    QCOMPARE(comp.activeOutput(), first);

    const ViewId onFirst = createToplevelView();
    QVERIFY(onFirst.isValid());
    QCOMPARE(comp.views().hot(onFirst)->output, first);
    QCOMPARE(comp.views().hot(onFirst)->workspace, firstWs);

    comp.shutdown();
}

void TestPhase2Core::steadyStateZeroAllocations200Windows()
{
    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"OUT-0", 1920, 1080, 60000, 0, 0, 1.0});
    specs.push_back(OutputSpec{"OUT-1", 1920, 1080, 60000, 1920, 0, 1.0});
    specs.push_back(OutputSpec{"OUT-2", 1920, 1080, 60000, 3840, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    std::vector<OutputId> outputIds;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outputIds.push_back(id);
    });
    QCOMPARE(outputIds.size(), std::size_t{3});

    for (int i = 0; i < 200; ++i) {
        const NodeId n = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
        const int outIdx = i % 3;
        const int x = outIdx * 1920 + ((i * 53) % 1600);
        const int y = (i * 37) % 800;
        comp.scene().setGeometry(n, RectI{x, y, 280, 220});
        comp.scene().setOpaque(n, (i % 4) != 0);
    }

    for (std::uint64_t f = 1; f <= 3; ++f) {
        comp.applyCommits();
        comp.runVisibilityAndDamage();
        for (OutputId outId : outputIds) {
            OutputFramePlan plan(comp.frameArena().resource());
            comp.buildOutputPlan(outId, f, plan);
            comp.commitOutputFrame(outId, f, f * 16'000'000ULL);
        }
        comp.finishFrame(static_cast<std::uint32_t>(f * 16));
    }

#ifndef PHOSPHOR_HAS_ASAN
    g_allocCount = 0;
    g_countAllocations = true;
#endif
    for (int f = 0; f < 10; ++f) {
        const std::uint64_t bufKey = static_cast<std::uint64_t>((f % 3) + 1);
        comp.damageGlobalRect(RectI{100 + f * 4, 100, 64, 64});
        comp.damageGlobalRect(RectI{2020 + f * 4, 100, 64, 64});
        comp.damageGlobalRect(RectI{3940 + f * 4, 100, 64, 64});

        comp.applyCommits();
        comp.runVisibilityAndDamage();
        for (OutputId outId : outputIds) {
            OutputFramePlan plan(comp.frameArena().resource());
            comp.buildOutputPlan(outId, bufKey, plan);
            comp.commitOutputFrame(outId, bufKey, static_cast<std::uint64_t>(f + 4) * 16'000'000ULL);
        }
        comp.finishFrame(static_cast<std::uint32_t>((f + 4) * 16));
    }
#ifndef PHOSPHOR_HAS_ASAN
    g_countAllocations = false;
    QCOMPARE(g_allocCount, std::size_t{0});
#endif

    comp.shutdown();
}

void TestPhase2Core::benchmark200And1000Windows3Outputs()
{
    struct BenchBreakdown
    {
        double applyCommitsUs = 0.0;
        double advanceEffectsUs = 0.0;
        double visibilityUs = 0.0;
        double buildPlanUs = 0.0;
        double commitOutputUs = 0.0;
        double finishFrameUs = 0.0;
        double totalUs = 0.0;
        bool ok = false;
    };

    auto runBench = [](int windowCount) -> BenchBreakdown {
        BenchBreakdown out;
        Compositor comp;
        std::vector<OutputSpec> specs;
        specs.push_back(OutputSpec{"OUT-0", 1920, 1080, 60000, 0, 0, 1.0});
        specs.push_back(OutputSpec{"OUT-1", 1920, 1080, 60000, 1920, 0, 1.0});
        specs.push_back(OutputSpec{"OUT-2", 1920, 1080, 60000, 3840, 0, 1.0});
        if (!comp.init(std::make_unique<HeadlessBackend>(std::move(specs)))) {
            return out;
        }
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = true;
        fx.blurEnabled = true;
        fx.blurRadiusPx = 12;
        fx.blurStrength = 1.0f;
        comp.setEffectsConfig(fx);

        std::vector<OutputId> outputIds;
        comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
            outputIds.push_back(id);
        });

        BlurParams blurCfg;
        blurCfg.strength = 1.0f;
        blurCfg.radiusPx = 12;

        // Build a nested window hierarchy with blur and shadow transformers on every 10th window.
        for (int i = 0; i < windowCount; ++i) {
            const NodeId container = comp.scene().createNode(NodeKind::ViewRoot, comp.windowsLayerRoot());
            const int outIdx = i % 3;
            const int x = outIdx * 1920 + ((i * 53) % 1600);
            const int y = (i * 37) % 800;
            comp.scene().setGeometry(container, RectI{x, y, 280, 220});

            if ((i % 10) == 0) {
                const NodeId blur = comp.scene().createNode(NodeKind::Blur, container);
                comp.scene().setGeometry(blur, RectI{0, 0, 280, 220});
                comp.scene().setBlurParams(blur, blurCfg);

                const NodeId shadow = comp.scene().createNode(NodeKind::Rect, container);
                comp.scene().setGeometry(shadow, RectI{-12, -12, 304, 244});
                comp.scene().setOpaque(shadow, false);
                comp.scene().setShadowSoftness(shadow, 12.0f);
            }

            const NodeId body = comp.scene().createNode(NodeKind::Rect, container);
            comp.scene().setGeometry(body, RectI{0, 0, 280, 220});
            comp.scene().setOpaque(body, (i % 4) != 0 && (i % 10) != 0);
        }

        // Warm up all 3 swapchain keys so timing measures steady-state partial frames.
        for (std::uint64_t w = 1; w <= 3; ++w) {
            comp.applyCommits();
            (void)comp.advanceEffects(w * 16'000'000ULL);
            comp.runVisibilityAndDamage();
            for (OutputId outId : outputIds) {
                OutputFramePlan plan(comp.frameArena().resource());
                comp.buildOutputPlan(outId, w, plan);
                comp.commitOutputFrame(outId, w, w * 16'000'000ULL);
            }
            comp.finishFrame(static_cast<std::uint32_t>(w * 16));
        }

        constexpr int kIterations = 50;
        qint64 applyNs = 0;
        qint64 effectsNs = 0;
        qint64 visNs = 0;
        qint64 planNs = 0;
        qint64 commitNs = 0;
        qint64 finishNs = 0;

        QElapsedTimer stageTimer;
        QElapsedTimer totalTimer;
        totalTimer.start();
        for (int f = 0; f < kIterations; ++f) {
            const std::uint64_t bufKey = static_cast<std::uint64_t>((f % 3) + 1);
            const std::uint64_t nowNs = static_cast<std::uint64_t>(f + 4) * 16'000'000ULL;
            comp.damageGlobalRect(RectI{100 + f, 100, 128, 128});
            comp.damageGlobalRect(RectI{2020 + f, 100, 128, 128});
            comp.damageGlobalRect(RectI{3940 + f, 100, 128, 128});

            stageTimer.restart();
            comp.applyCommits();
            applyNs += stageTimer.nsecsElapsed();

            stageTimer.restart();
            (void)comp.advanceEffects(nowNs);
            effectsNs += stageTimer.nsecsElapsed();

            stageTimer.restart();
            comp.runVisibilityAndDamage();
            visNs += stageTimer.nsecsElapsed();

            for (OutputId outId : outputIds) {
                stageTimer.restart();
                OutputFramePlan plan(comp.frameArena().resource());
                comp.buildOutputPlan(outId, bufKey, plan);
                planNs += stageTimer.nsecsElapsed();

                stageTimer.restart();
                comp.commitOutputFrame(outId, bufKey, nowNs);
                commitNs += stageTimer.nsecsElapsed();
            }

            stageTimer.restart();
            comp.finishFrame(static_cast<std::uint32_t>((f + 4) * 16));
            finishNs += stageTimer.nsecsElapsed();
        }
        const qint64 totalNs = totalTimer.nsecsElapsed();
        comp.shutdown();

        const double denom = static_cast<double>(kIterations) * 1000.0;
        out.applyCommitsUs = static_cast<double>(applyNs) / denom;
        out.advanceEffectsUs = static_cast<double>(effectsNs) / denom;
        out.visibilityUs = static_cast<double>(visNs) / denom;
        out.buildPlanUs = static_cast<double>(planNs) / denom;
        out.commitOutputUs = static_cast<double>(commitNs) / denom;
        out.finishFrameUs = static_cast<double>(finishNs) / denom;
        out.totalUs = static_cast<double>(totalNs) / denom;
        out.ok = true;
        return out;
    };

    const BenchBreakdown b200 = runBench(200);
    const BenchBreakdown b1000 = runBench(1000);
    QVERIFY(b200.ok);
    QVERIFY(b1000.ok);
    QVERIFY(b200.totalUs > 0.0);
    QVERIFY(b1000.totalUs > 0.0);

    qInfo(
        "Phase 2 DOD benchmark (3 outputs, nested transformers) 200w: total=%.1f us/f "
        "[commits=%.1f effects=%.1f vis=%.1f plan=%.1f commitOut=%.1f finish=%.1f]",
        b200.totalUs, b200.applyCommitsUs, b200.advanceEffectsUs, b200.visibilityUs, b200.buildPlanUs,
        b200.commitOutputUs, b200.finishFrameUs);
    qInfo(
        "Phase 2 DOD benchmark (3 outputs, nested transformers) 1000w: total=%.1f us/f "
        "[commits=%.1f effects=%.1f vis=%.1f plan=%.1f commitOut=%.1f finish=%.1f]",
        b1000.totalUs, b1000.applyCommitsUs, b1000.advanceEffectsUs, b1000.visibilityUs, b1000.buildPlanUs,
        b1000.commitOutputUs, b1000.finishFrameUs);

    // Optional strict regression gate against recorded baselines (default 10 percent threshold).
    double maxRegressionPct = 10.0;
    if (const QByteArray pctEnv = qgetenv("PHOSPHOR_BENCH_MAX_REGRESSION_PCT"); !pctEnv.isEmpty()) {
        bool parsed = false;
        const double v = pctEnv.toDouble(&parsed);
        QVERIFY2(parsed && std::isfinite(v) && v >= 0.0,
                 qPrintable(QStringLiteral("Invalid PHOSPHOR_BENCH_MAX_REGRESSION_PCT value")));
        maxRegressionPct = v;
    }
    const double regFactor = 1.0 + (maxRegressionPct / 100.0);

    auto checkBaseline = [&](const char* envName, const char* label, double measuredUs) -> QString {
        const QByteArray raw = qgetenv(envName);
        if (raw.isEmpty()) {
            return {};
        }
        bool parsed = false;
        const double baselineUs = raw.toDouble(&parsed);
        if (!parsed || !std::isfinite(baselineUs) || baselineUs <= 0.0) {
            return QStringLiteral("Invalid %1 value").arg(QLatin1String(envName));
        }
        const double limitUs = baselineUs * regFactor;
        if (measuredUs > limitUs) {
            return QStringLiteral("%1 regressed beyond %2% gate: %3 us/f > %4 us/f (baseline %5 us/f)")
                .arg(QLatin1String(label))
                .arg(maxRegressionPct, 0, 'f', 1)
                .arg(measuredUs, 0, 'f', 1)
                .arg(limitUs, 0, 'f', 1)
                .arg(baselineUs, 0, 'f', 1);
        }
        return {};
    };
    const QString err200 = checkBaseline("PHOSPHOR_BENCH_BASELINE_200_US", "200-window benchmark", b200.totalUs);
    QVERIFY2(err200.isEmpty(), qPrintable(err200));
    const QString err1000 = checkBaseline("PHOSPHOR_BENCH_BASELINE_1000_US", "1000-window benchmark", b1000.totalUs);
    QVERIFY2(err1000.isEmpty(), qPrintable(err1000));

    // Always guard against algorithmic blowups even on shared CI runners.
#ifdef NDEBUG
    constexpr double kCeiling200Us = 10'000.0;
    constexpr double kCeiling1000Us = 40'000.0;
#else
    constexpr double kCeiling200Us = 25'000.0;
    constexpr double kCeiling1000Us = 100'000.0;
#endif
    QVERIFY2(b200.totalUs < kCeiling200Us,
             qPrintable(QStringLiteral("200-window frame planning exceeded ceiling: %1 us/f").arg(b200.totalUs)));
    QVERIFY2(b1000.totalUs < kCeiling1000Us,
             qPrintable(QStringLiteral("1000-window frame planning exceeded ceiling: %1 us/f").arg(b1000.totalUs)));
}

QTEST_MAIN(TestPhase2Core)
#include "test_phase2_core.moc"
