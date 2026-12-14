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

void* operator new(std::size_t size)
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

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}

void* operator new(std::size_t size, std::align_val_t al)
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

void operator delete(void* p, std::align_val_t) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t, std::align_val_t) noexcept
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
    void visibilityOcclusionAndCornerSubtraction();
    void occlusionUnderApproximationWith25PerimeterWindows();
    void backgroundClearCullingAndFractionalContraction();
    void primaryOutputOverlapThreshold();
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
    auto runBench = [](int windowCount) -> double {
        Compositor comp;
        std::vector<OutputSpec> specs;
        specs.push_back(OutputSpec{"OUT-0", 1920, 1080, 60000, 0, 0, 1.0});
        specs.push_back(OutputSpec{"OUT-1", 1920, 1080, 60000, 1920, 0, 1.0});
        specs.push_back(OutputSpec{"OUT-2", 1920, 1080, 60000, 3840, 0, 1.0});
        if (!comp.init(std::make_unique<HeadlessBackend>(std::move(specs)))) {
            return -1.0;
        }
        std::vector<OutputId> outputIds;
        comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
            outputIds.push_back(id);
        });

        for (int i = 0; i < windowCount; ++i) {
            const NodeId n = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
            const int outIdx = i % 3;
            const int x = outIdx * 1920 + ((i * 53) % 1600);
            const int y = (i * 37) % 800;
            comp.scene().setGeometry(n, RectI{x, y, 280, 220});
            comp.scene().setOpaque(n, (i % 4) != 0);
        }

        // Warm up all 3 swapchain keys so timing measures steady-state partial frames.
        for (std::uint64_t w = 1; w <= 3; ++w) {
            comp.applyCommits();
            comp.runVisibilityAndDamage();
            for (OutputId outId : outputIds) {
                OutputFramePlan plan(comp.frameArena().resource());
                comp.buildOutputPlan(outId, w, plan);
                comp.commitOutputFrame(outId, w, w * 16'000'000ULL);
            }
            comp.finishFrame(static_cast<std::uint32_t>(w * 16));
        }

        constexpr int kIterations = 50;
        QElapsedTimer timer;
        timer.start();
        for (int f = 0; f < kIterations; ++f) {
            const std::uint64_t bufKey = static_cast<std::uint64_t>((f % 3) + 1);
            comp.damageGlobalRect(RectI{100 + f, 100, 128, 128});
            comp.damageGlobalRect(RectI{2020 + f, 100, 128, 128});
            comp.damageGlobalRect(RectI{3940 + f, 100, 128, 128});

            comp.applyCommits();
            comp.runVisibilityAndDamage();
            for (OutputId outId : outputIds) {
                OutputFramePlan plan(comp.frameArena().resource());
                comp.buildOutputPlan(outId, bufKey, plan);
                comp.commitOutputFrame(outId, bufKey, static_cast<std::uint64_t>(f + 4) * 16'000'000ULL);
            }
            comp.finishFrame(static_cast<std::uint32_t>((f + 4) * 16));
        }
        const qint64 elapsedNs = timer.nsecsElapsed();
        comp.shutdown();
        return static_cast<double>(elapsedNs) / (static_cast<double>(kIterations) * 1000.0);
    };

    const double us200 = runBench(200);
    const double us1000 = runBench(1000);
    qInfo("Phase 2 DOD frame planning benchmark (3 outputs): 200 windows = %.1f us/frame, 1000 windows = %.1f us/frame",
          us200, us1000);
    QVERIFY(us200 > 0.0);
    QVERIFY(us1000 > 0.0);
}

QTEST_MAIN(TestPhase2Core)
#include "test_phase2_core.moc"
