// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/Effects.h>
#include <core/FramePlan.h>
#include <core/Trace.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "TestAllocCounter.h"

#include <QGuiApplication>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtPlugin>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

using SteadyClock = std::chrono::steady_clock;

double nsToUs(std::int64_t ns) noexcept
{
    return static_cast<double>(ns) / 1000.0;
}

struct PassStats
{
    double meanUs = 0.0;
    double p95Us = 0.0;
    double maxUs = 0.0;
};

PassStats summarizeSamples(std::vector<double>& samplesUs)
{
    PassStats s;
    if (samplesUs.empty()) {
        return s;
    }
    double sum = 0.0;
    for (double v : samplesUs) {
        sum += v;
    }
    std::sort(samplesUs.begin(), samplesUs.end());
    s.meanUs = sum / static_cast<double>(samplesUs.size());
    const std::size_t p95Idx =
        std::min(samplesUs.size() - 1, static_cast<std::size_t>(std::ceil(samplesUs.size() * 0.95)) - 1);
    s.p95Us = samplesUs[p95Idx];
    s.maxUs = samplesUs.back();
    return s;
}

struct BenchResult
{
    int windowCount = 0;
    int frameCount = 0;
    bool ok = false;
    bool allocCountMeasured = false;
    std::size_t steadyStateHeapAllocs = 0;
    std::size_t frameArenaPeakBytes = 0;
    std::size_t scratchArenaPeakBytes = 0;
    std::size_t arenaSpills = 0;
    PassStats applyCommits;
    PassStats advanceEffects;
    PassStats visibility;
    PassStats framePlan;
    PassStats commitOutput;
    PassStats finishFrame;
    PassStats totalFrame;
};

BenchResult runCpuFrameBench(int windowCount, int frameCount)
{
    BenchResult res;
    res.windowCount = windowCount;
    res.frameCount = frameCount;

    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"OUT-0", 1920, 1080, 60000, 0, 0, 1.0});
    specs.push_back(OutputSpec{"OUT-1", 1920, 1080, 60000, 1920, 0, 1.0});
    specs.push_back(OutputSpec{"OUT-2", 1920, 1080, 60000, 3840, 0, 1.0});
    if (!comp.init(std::make_unique<HeadlessBackend>(std::move(specs)))) {
        return res;
    }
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

    BlurParams blurCfg;
    blurCfg.strength = 1.0f;
    blurCfg.radiusPx = 12;

    // Build a realistic multi-output scene with nested blur and shadow nodes.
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

    // Warm up all 3 swapchain keys so timing and allocation checks measure steady state.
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

    // Pre-allocate timing sample arrays before enabling steady-state allocation counting.
    std::vector<double> applySamples(static_cast<std::size_t>(frameCount), 0.0);
    std::vector<double> effectsSamples(static_cast<std::size_t>(frameCount), 0.0);
    std::vector<double> visSamples(static_cast<std::size_t>(frameCount), 0.0);
    std::vector<double> planSamples(static_cast<std::size_t>(frameCount), 0.0);
    std::vector<double> commitSamples(static_cast<std::size_t>(frameCount), 0.0);
    std::vector<double> finishSamples(static_cast<std::size_t>(frameCount), 0.0);
    std::vector<double> totalSamples(static_cast<std::size_t>(frameCount), 0.0);

    comp.frameArena().resetPeakStats();
    comp.scratchArena().resetPeakStats();

#if defined(PHOSPHOR_COUNT_GLOBAL_NEW)
    res.allocCountMeasured = true;
    PhosphorTest::g_allocCount = 0;
    PhosphorTest::g_countAllocations = true;
    auto allocGuard = qScopeGuard([&]() {
        PhosphorTest::g_countAllocations = false;
    });
#endif

    for (int f = 0; f < frameCount; ++f) {
        const std::uint64_t bufKey = static_cast<std::uint64_t>((f % 3) + 1);
        const std::uint64_t nowNs = static_cast<std::uint64_t>(f + 4) * 16'000'000ULL;
        const auto frameStart = SteadyClock::now();

        comp.damageGlobalRect(RectI{100 + (f % 200), 100, 128, 128});
        comp.damageGlobalRect(RectI{2020 + (f % 200), 100, 128, 128});
        comp.damageGlobalRect(RectI{3940 + (f % 200), 100, 128, 128});

        auto t0 = SteadyClock::now();
        comp.applyCommits();
        auto t1 = SteadyClock::now();
        applySamples[static_cast<std::size_t>(f)] =
            nsToUs(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

        t0 = SteadyClock::now();
        (void)comp.advanceEffects(nowNs);
        t1 = SteadyClock::now();
        effectsSamples[static_cast<std::size_t>(f)] =
            nsToUs(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

        t0 = SteadyClock::now();
        comp.runVisibilityAndDamage();
        t1 = SteadyClock::now();
        visSamples[static_cast<std::size_t>(f)] =
            nsToUs(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

        std::int64_t planNs = 0;
        std::int64_t commitNs = 0;
        for (OutputId outId : outputIds) {
            t0 = SteadyClock::now();
            OutputFramePlan plan(comp.frameArena().resource());
            comp.buildOutputPlan(outId, bufKey, plan);
            t1 = SteadyClock::now();
            planNs += std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();

            t0 = SteadyClock::now();
            comp.commitOutputFrame(outId, bufKey, nowNs);
            t1 = SteadyClock::now();
            commitNs += std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        }
        planSamples[static_cast<std::size_t>(f)] = nsToUs(planNs);
        commitSamples[static_cast<std::size_t>(f)] = nsToUs(commitNs);

        t0 = SteadyClock::now();
        comp.finishFrame(static_cast<std::uint32_t>((f + 4) * 16));
        t1 = SteadyClock::now();
        finishSamples[static_cast<std::size_t>(f)] =
            nsToUs(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

        const auto frameEnd = SteadyClock::now();
        totalSamples[static_cast<std::size_t>(f)] =
            nsToUs(std::chrono::duration_cast<std::chrono::nanoseconds>(frameEnd - frameStart).count());
        PHOSPHOR_FRAME_MARK;
    }

#if defined(PHOSPHOR_COUNT_GLOBAL_NEW)
    PhosphorTest::g_countAllocations = false;
    res.steadyStateHeapAllocs = PhosphorTest::g_allocCount;
#endif
    res.frameArenaPeakBytes = comp.frameArena().peakBytes();
    res.scratchArenaPeakBytes = comp.scratchArena().peakBytes();
    res.arenaSpills = comp.frameArena().spillCount() + comp.scratchArena().spillCount();

    res.applyCommits = summarizeSamples(applySamples);
    res.advanceEffects = summarizeSamples(effectsSamples);
    res.visibility = summarizeSamples(visSamples);
    res.framePlan = summarizeSamples(planSamples);
    res.commitOutput = summarizeSamples(commitSamples);
    res.finishFrame = summarizeSamples(finishSamples);
    res.totalFrame = summarizeSamples(totalSamples);
    res.ok = true;
    return res;
}

bool runHeadlessVulkanGpuFrames(int argc, char** argv, int frameCount, bool preferSoftware)
{
    qunsetenv("QT_QPA_PLATFORMTHEME");
    qunsetenv("QSG_RHI_BACKEND");
    qunsetenv("DBUS_SESSION_BUS_ADDRESS");
    qputenv("QT_QPA_PLATFORM", "phosphor");
    QGuiApplication app(argc, argv);

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/false, preferSoftware)) {
        std::cerr << "Vulkan init failed: " << gpu.lastError().toStdString() << "\n";
        return false;
    }

    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1280;
    spec.height = 720;
    spec.refreshMilliHz = 60000;
    spec.scale = 1.0;

    Compositor comp;
    if (!comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-bench-vk")) {
        std::cerr << "Compositor init failed\n";
        gpu.shutdown();
        return false;
    }
    const OutputId outId = comp.outputs().ids().front();

    Renderer renderer;
    if (!renderer.init(&gpu)) {
        std::cerr << "Renderer init failed\n";
        comp.shutdown();
        gpu.shutdown();
        return false;
    }
    renderer.attachCompositor(comp);
    renderer.onOutputAdded(outId, spec.width, spec.height);

    MotionRuntime motion;
    motion.attachCompositor(comp);

    auto cleanup = qScopeGuard([&]() {
        motion.detachCompositor(comp);
        renderer.detachCompositor(comp);
        renderer.shutdown();
        comp.shutdown();
        gpu.shutdown();
    });

    comp.setBackgroundColor({0.05f, 0.06f, 0.10f, 1.0f});
    std::vector<WorkspaceId> workspaces = comp.workspaces().ids();
    while (workspaces.size() < 4) {
        workspaces.push_back(comp.createWorkspace());
    }

    // Populate 40 layered rectangles across workspaces so offscreen cube and main passes do real GPU work.
    for (int i = 0; i < 40; ++i) {
        const NodeId rect = comp.scene().createNode(NodeKind::Rect, comp.windowsLayerRoot());
        const int x = 40 + (i % 8) * 145;
        const int y = 40 + (i / 8) * 125;
        comp.scene().setGeometry(rect, RectI{x, y, 130, 108});
        comp.scene().setColor(rect, {0.2f + 0.015f * static_cast<float>(i), 0.35f, 0.75f, 0.92f});
        comp.scene().setCornerRadii(rect, {10, 10, 10, 10});
    }

    comp.setWorkspaceCube(true);
    comp.beginWorkspaceCubeDrag(640.0, 360.0);

    std::vector<double> gpuFrameSamples(static_cast<std::size_t>(frameCount), 0.0);
    for (int f = 0; f < frameCount; ++f) {
        const double yawDeg = (static_cast<double>(f) / std::max(1, frameCount - 1)) * 180.0;
        comp.updateWorkspaceCubeDrag(640.0 - yawDeg / 0.35, 360.0 + 10.0 / 0.35);
        const auto t0 = SteadyClock::now();
        (void)renderer.renderFrame(comp, static_cast<std::uint32_t>((f + 1) * 16), /*forceRenderAll=*/true);
        const auto t1 = SteadyClock::now();
        gpuFrameSamples[static_cast<std::size_t>(f)] =
            nsToUs(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }
    comp.endWorkspaceCubeDrag();
    comp.setWorkspaceCube(false);

    if (gpu.rhi()) {
        gpu.rhi()->finish();
    }

    const PassStats stats = summarizeSamples(gpuFrameSamples);
    std::printf(
        "vulkan_gpu_bench frames=%d gpu_trace=%s gpu_zones=%llu device=\"%s\" mean_us=%.1f p95_us=%.1f max_us=%.1f\n",
        frameCount, renderer.isGpuTraceActive() ? "on" : "off",
        static_cast<unsigned long long>(renderer.gpuTraceEmittedZoneCount()),
        gpu.capabilities().deviceName.toStdString().c_str(), stats.meanUs, stats.p95Us, stats.maxUs);
    return true;
}

void printTextResult(const BenchResult& r)
{
    std::printf("windows=%d frames=%d heap_allocs=%zu (%s) arena_peak=%zu B scratch_peak=%zu B spills=%zu\n",
                r.windowCount, r.frameCount, r.steadyStateHeapAllocs,
                r.allocCountMeasured ? "measured" : "skipped-asan-or-tracy", r.frameArenaPeakBytes,
                r.scratchArenaPeakBytes, r.arenaSpills);
    std::printf("  applyCommits   mean=%.2f us  p95=%.2f us  max=%.2f us\n", r.applyCommits.meanUs,
                r.applyCommits.p95Us, r.applyCommits.maxUs);
    std::printf("  advanceEffects mean=%.2f us  p95=%.2f us  max=%.2f us\n", r.advanceEffects.meanUs,
                r.advanceEffects.p95Us, r.advanceEffects.maxUs);
    std::printf("  visibility     mean=%.2f us  p95=%.2f us  max=%.2f us\n", r.visibility.meanUs, r.visibility.p95Us,
                r.visibility.maxUs);
    std::printf("  framePlan      mean=%.2f us  p95=%.2f us  max=%.2f us\n", r.framePlan.meanUs, r.framePlan.p95Us,
                r.framePlan.maxUs);
    std::printf("  commitOutput   mean=%.2f us  p95=%.2f us  max=%.2f us\n", r.commitOutput.meanUs,
                r.commitOutput.p95Us, r.commitOutput.maxUs);
    std::printf("  finishFrame    mean=%.2f us  p95=%.2f us  max=%.2f us\n", r.finishFrame.meanUs, r.finishFrame.p95Us,
                r.finishFrame.maxUs);
    std::printf("  total          mean=%.2f us  p95=%.2f us  max=%.2f us\n", r.totalFrame.meanUs, r.totalFrame.p95Us,
                r.totalFrame.maxUs);
}

void printJsonResults(const std::vector<BenchResult>& results)
{
    std::printf("{\"tracy\":%s,\"benchmarks\":[",
#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
                "true"
#else
                "false"
#endif
    );
    for (std::size_t i = 0; i < results.size(); ++i) {
        const BenchResult& r = results[i];
        if (i > 0) {
            std::printf(",");
        }
        std::printf(
            "{\"windows\":%d,\"frames\":%d,\"heapAllocs\":%zu,\"allocCountMeasured\":%s,"
            "\"frameArenaPeakBytes\":%zu,\"scratchArenaPeakBytes\":%zu,\"arenaSpills\":%zu,"
            "\"applyCommitsUs\":%.2f,\"advanceEffectsUs\":%.2f,\"visibilityUs\":%.2f,"
            "\"framePlanUs\":%.2f,\"commitOutputUs\":%.2f,\"finishFrameUs\":%.2f,"
            "\"totalMeanUs\":%.2f,\"totalP95Us\":%.2f,\"totalMaxUs\":%.2f}",
            r.windowCount, r.frameCount, r.steadyStateHeapAllocs, r.allocCountMeasured ? "true" : "false",
            r.frameArenaPeakBytes, r.scratchArenaPeakBytes, r.arenaSpills, r.applyCommits.meanUs,
            r.advanceEffects.meanUs, r.visibility.meanUs, r.framePlan.meanUs, r.commitOutput.meanUs,
            r.finishFrame.meanUs, r.totalFrame.meanUs, r.totalFrame.p95Us, r.totalFrame.maxUs);
    }
    std::printf("]}\n");
}

} // namespace

int main(int argc, char** argv)
{
    int singleWindowCount = 0;
    int frameCount = 100;
    bool verifyZeroAlloc = false;
    bool jsonOutput = false;
    bool runVulkan = false;
    bool softwareVulkan = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--windows" && i + 1 < argc) {
            singleWindowCount = std::atoi(argv[++i]);
        } else if (arg == "--frames" && i + 1 < argc) {
            frameCount = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--verify-zero-alloc") {
            verifyZeroAlloc = true;
        } else if (arg == "--json") {
            jsonOutput = true;
        } else if (arg == "--vulkan") {
            runVulkan = true;
        } else if (arg == "--software-vulkan") {
            softwareVulkan = true;
        } else if (arg == "--help" || arg == "-h") {
            std::printf(
                "Usage: phosphor_bench_frame [--windows N] [--frames N] [--verify-zero-alloc] [--json] "
                "[--vulkan] [--software-vulkan]\n");
            return 0;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            return 2;
        }
    }

    QTemporaryDir runtimeDir;
    if (runtimeDir.isValid()) {
        qputenv("XDG_RUNTIME_DIR", runtimeDir.path().toUtf8());
    }

    if (runVulkan) {
        return runHeadlessVulkanGpuFrames(argc, argv, frameCount, softwareVulkan) ? 0 : 1;
    }

    std::vector<int> counts;
    if (singleWindowCount > 0) {
        counts.push_back(singleWindowCount);
    } else {
        counts.push_back(200);
        counts.push_back(1000);
    }

    std::vector<BenchResult> results;
    results.reserve(counts.size());
    bool allOk = true;
    for (int n : counts) {
        BenchResult r = runCpuFrameBench(n, frameCount);
        if (!r.ok) {
            allOk = false;
        }
        if (verifyZeroAlloc) {
            if (r.allocCountMeasured && r.steadyStateHeapAllocs != 0) {
                std::cerr << "FAIL: expected 0 steady-state heap allocations for " << n << " windows, got "
                          << r.steadyStateHeapAllocs << "\n";
                allOk = false;
            }
            if (r.arenaSpills != 0) {
                std::cerr << "FAIL: expected 0 steady-state arena spills for " << n << " windows, got " << r.arenaSpills
                          << "\n";
                allOk = false;
            }
        }
        results.push_back(r);
    }

    if (jsonOutput) {
        printJsonResults(results);
    } else {
        for (const BenchResult& r : results) {
            printTextResult(r);
        }
    }

    return allOk ? 0 : 1;
}
