// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/Effects.h>
#include <core/FrameArena.h>
#include <core/FramePlan.h>
#include <core/Trace.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "TestAllocCounter.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <cstdint>
#include <memory>
#include <memory_resource>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

class CountingUpstreamResource final : public std::pmr::memory_resource
{
public:
    std::size_t allocations() const noexcept
    {
        return m_allocs;
    }

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        ++m_allocs;
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }

    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
    {
        std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }

    std::size_t m_allocs = 0;
};

void runZeroAllocSceneCheck(int windowCount)
{
    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"OUT-0", 1920, 1080, 60000, 0, 0, 1.0});
    specs.push_back(OutputSpec{"OUT-1", 1920, 1080, 60000, 1920, 0, 1.0});
    specs.push_back(OutputSpec{"OUT-2", 1920, 1080, 60000, 3840, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });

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
    QCOMPARE(outputIds.size(), std::size_t{3});

    BlurParams blurCfg;
    blurCfg.strength = 1.0f;
    blurCfg.radiusPx = 12;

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

    // Warm up all 3 swapchain keys.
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

    // Verify dedicated FrameArena never spills to upstream across steady-state frames even at 1000 windows.
    CountingUpstreamResource countingUpstream;
    FrameArena isolatedArena(FrameArena::DefaultSlabBytes, &countingUpstream);

    bool allPassOrdersOk = true;
    bool allPlansHadDraws = true;
    bool allIsoPlansHadDraws = true;

    {
#if defined(PHOSPHOR_COUNT_GLOBAL_NEW)
        PhosphorTest::g_allocCount = 0;
        PhosphorTest::g_countAllocations = true;
        auto allocGuard = qScopeGuard([&]() {
            PhosphorTest::g_countAllocations = false;
        });
#endif
        for (int f = 0; f < 25; ++f) {
            const std::uint64_t bufKey = static_cast<std::uint64_t>((f % 3) + 1);
            const std::uint64_t nowNs = static_cast<std::uint64_t>(f + 4) * 16'000'000ULL;
            comp.damageGlobalRect(RectI{100 + f * 4, 100, 96, 96});
            comp.damageGlobalRect(RectI{2020 + f * 4, 100, 96, 96});
            comp.damageGlobalRect(RectI{3940 + f * 4, 100, 96, 96});

            comp.applyCommits();
            (void)comp.advanceEffects(nowNs);
            comp.runVisibilityAndDamage();

            FramePlan framePlan(isolatedArena.resource());
            // Populate two dependent offscreen passes (consumer listed first) to exercise topological sorting.
            OffscreenPassPlan consumer(isolatedArena.resource());
            consumer.targetId = 2;
            consumer.output = outputIds.front();
            consumer.addDependency(1);
            OffscreenPassPlan producer(isolatedArena.resource());
            producer.targetId = 1;
            producer.output = outputIds.front();
            framePlan.offscreenPasses.push_back(std::move(consumer));
            framePlan.offscreenPasses.push_back(std::move(producer));

            for (OutputId outId : outputIds) {
                OutputFramePlan plan(comp.frameArena().resource());
                comp.buildOutputPlan(outId, bufKey, plan);
                if (plan.draws.empty()) {
                    allPlansHadDraws = false;
                }
                comp.commitOutputFrame(outId, bufKey, nowNs);

                OutputDamageRing::DamageList dmg;
                if (const OutputHot* const oh = comp.outputs().hot(outId)) {
                    dmg.add(oh->logicalGeometry);
                }
                OutputFramePlan isoPlan(isolatedArena.resource());
                buildOutputFramePlan(comp, outId, dmg, comp.softwareCursor(), DebugRenderMode::None,
                                     comp.backgroundColor(), isolatedArena, isoPlan);
                if (isoPlan.draws.empty()) {
                    allIsoPlansHadDraws = false;
                }
            }
            auto passOrder = isolatedArena.makeVector<std::size_t>(framePlan.offscreenPasses.size());
            if (!resolveFramePlanPassOrder(framePlan, isolatedArena, passOrder) || passOrder.size() != 2
                || passOrder[0] != 1 || passOrder[1] != 0) {
                allPassOrdersOk = false;
            }
            isolatedArena.reset();
            comp.finishFrame(static_cast<std::uint32_t>((f + 4) * 16));
            PHOSPHOR_FRAME_MARK;
        }
    }

    QVERIFY(allPassOrdersOk);
    QVERIFY(allPlansHadDraws);
    QVERIFY(allIsoPlansHadDraws);
#if defined(PHOSPHOR_COUNT_GLOBAL_NEW)
    QCOMPARE(PhosphorTest::g_allocCount, std::size_t{0});
#endif
    QCOMPARE(countingUpstream.allocations(), std::size_t{0});
}

} // namespace

class TestPhase14TracyBench : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_runtimeDir.isValid());
        qputenv("XDG_RUNTIME_DIR", m_runtimeDir.path().toUtf8());
    }

    void zeroAllocSteadyState200Windows()
    {
        runZeroAllocSceneCheck(200);
    }

    void zeroAllocSteadyState1000Windows()
    {
        runZeroAllocSceneCheck(1000);
    }

    void vulkanGpuTraceLifecycleZeroValidationErrors()
    {
        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP("Vulkan unavailable");
        }

        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 640;
        spec.height = 480;
        spec.refreshMilliHz = 60000;
        spec.scale = 1.0;

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p14-tracy"));
        const OutputId outId = comp.outputs().ids().front();

        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        renderer.onOutputAdded(outId, 640, 480);

        MotionRuntime motion;
        motion.attachCompositor(comp);

        bool rendererTornDown = false;
        auto cleanup = qScopeGuard([&]() {
            if (!rendererTornDown) {
                motion.detachCompositor(comp);
                renderer.detachCompositor(comp);
                renderer.shutdown();
            }
            comp.shutdown();
            gpu.shutdown();
        });

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
        QVERIFY(renderer.isGpuTraceActive());
#else
        QVERIFY(!renderer.isGpuTraceActive());
#endif

        // Exercise 2D main pass, 3D workspace cube offscreen+main+depth-blit passes, and clean teardown.
        const NodeId rect = comp.scene().createNode(NodeKind::Rect, comp.windowsLayerRoot());
        comp.scene().setGeometry(rect, RectI{40, 40, 240, 180});
        comp.scene().setColor(rect, {0.2f, 0.6f, 0.9f, 1.0f});

        QCOMPARE(renderer.renderFrame(comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});

        while (comp.workspaces().size() < 4) {
            QVERIFY(comp.createWorkspace().isValid());
        }
        comp.setWorkspaceCube(true);
        comp.beginWorkspaceCubeDrag(320.0, 240.0);
        comp.updateWorkspaceCubeDrag(220.0, 230.0);
        QCOMPARE(renderer.renderFrame(comp, 32, /*forceRenderAll=*/true), std::uint32_t{1});
        comp.endWorkspaceCubeDrag();
        comp.setWorkspaceCube(false);
        QCOMPARE(renderer.renderFrame(comp, 48, /*forceRenderAll=*/true), std::uint32_t{1});

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE) && !defined(TRACY_ON_DEMAND)
        QVERIFY(renderer.gpuTraceEmittedZoneCount() > 0);
#endif

        // Tear down Renderer (including TracyVkDestroy) before asserting zero Vulkan validation errors.
        motion.detachCompositor(comp);
        renderer.detachCompositor(comp);
        renderer.shutdown();
        rendererTornDown = true;

        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    void standaloneBenchmarkBinaryPassesZeroAllocGate()
    {
        QProcess proc;
        proc.start(QStringLiteral(PHOSPHOR_BENCH_FRAME_PATH),
                   {QStringLiteral("--frames"), QStringLiteral("20"), QStringLiteral("--verify-zero-alloc"),
                    QStringLiteral("--json")});
        QVERIFY2(proc.waitForStarted(5000), qPrintable(proc.errorString()));
        QVERIFY2(proc.waitForFinished(60000), "phosphor_bench_frame timed out");
        const QByteArray stdOut = proc.readAllStandardOutput();
        const QByteArray stdErr = proc.readAllStandardError();
        QVERIFY2(proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0,
                 qPrintable(QStringLiteral("exit=%1 stdout=%2 stderr=%3")
                                .arg(proc.exitCode())
                                .arg(QString::fromUtf8(stdOut), QString::fromUtf8(stdErr))));

        QJsonParseError parseErr{};
        const QJsonDocument doc = QJsonDocument::fromJson(stdOut, &parseErr);
        QVERIFY2(parseErr.error == QJsonParseError::NoError && doc.isObject(), qPrintable(parseErr.errorString()));
        const QJsonArray benches = doc.object().value(QLatin1String("benchmarks")).toArray();
        QCOMPARE(benches.size(), 2);

        bool saw200 = false;
        bool saw1000 = false;
        for (const QJsonValue& val : benches) {
            const QJsonObject obj = val.toObject();
            const int wins = obj.value(QLatin1String("windows")).toInt();
            if (wins == 200) {
                saw200 = true;
            } else if (wins == 1000) {
                saw1000 = true;
            }
            QCOMPARE(obj.value(QLatin1String("heapAllocs")).toInteger(-1), qint64{0});
            QVERIFY(obj.value(QLatin1String("totalMeanUs")).toDouble() > 0.0);
        }
        QVERIFY(saw200);
        QVERIFY(saw1000);
    }

private:
    QTemporaryDir m_runtimeDir;
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "phosphor");
    QGuiApplication app(argc, argv);
    TestPhase14TracyBench tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase14_tracy_bench.moc"
