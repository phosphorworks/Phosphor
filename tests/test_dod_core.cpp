// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/IBackend.h>
#include <core/FrameArena.h>
#include <core/FrameScheduler.h>
#include <core/FrameTimer.h>
#include <core/Handle.h>
#include <core/RectRegion.h>
#include <core/Scene.h>
#include <core/SlotMap.h>
#include <core/VulkanValidationPolicy.h>

#include <QTest>

#include <poll.h>

#include <cstddef>
#include <limits>
#include <memory_resource>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace Phosphor;

namespace {

struct CountingMemoryResource final : public std::pmr::memory_resource
{
    int upstreamAllocations = 0;

protected:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        ++upstreamAllocations;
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
};

} // namespace

class TestDodCore : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void frameClockTicksOnTheVblankGridWithoutDrift()
    {
        OutputFrameScheduler sched;
        sched.configure(OutputId::pack(1, 1), 60000);
        QCOMPARE(sched.refreshPeriodNs, std::uint64_t{16'666'666});
        const std::uint64_t period = sched.refreshPeriodNs;

        // One second of ticks from an arbitrary start: 60 ticks, each one period after the last.
        // A 16 ms interval timer gives 62.5 ticks in the same second.
        const std::uint64_t start = 176'651'000'123'456ULL;
        std::uint64_t now = start;
        std::uint64_t ticks = 0;
        std::uint64_t prev = 0;
        while (true) {
            // Each wake-up is a little late, as a real timer is. The lateness must not accumulate.
            const std::uint64_t tick = sched.nextTickNs(now);
            if (tick > start + 1'000'000'000ULL) {
                break;
            }
            QVERIFY(tick > now);
            QCOMPARE(tick % period, std::uint64_t{0});
            if (prev != 0) {
                QCOMPARE(tick - prev, period);
            }
            prev = tick;
            now = tick + 300'000 + (ticks % 7) * 100'000;
            ++ticks;
        }
        QCOMPARE(ticks, std::uint64_t{60});

        // A wake-up that is later than one period skips the vblanks that it missed.
        const std::uint64_t late = prev + 3 * period + 5;
        QCOMPARE(sched.nextTickNs(late), prev + 4 * period);
        QCOMPARE(sched.vblankAtOrBefore(late), prev + 3 * period);
        QCOMPARE(sched.vblankAtOrBefore(prev), prev);
        QCOMPARE(sched.vblankAfter(prev), prev + period);
    }

    void frameClockOtherRefreshRatesAndKmsPhase()
    {
        OutputFrameScheduler sched;
        sched.configure(OutputId::pack(1, 1), 144000);
        const std::uint64_t period = sched.refreshPeriodNs;
        QCOMPARE(period, std::uint64_t{6'944'444});
        QCOMPARE(sched.nextTickNs(10 * period + 1), 11 * period);

        // KMS: the grid follows the last page flip, and the tick is half a period before each vblank.
        sched.pacing = FramePacing::PageFlip;
        const std::uint64_t flip = 5'000'000'123ULL;
        sched.onVblank(flip);
        QCOMPARE(sched.vblankAfter(flip), flip + period);
        QCOMPARE(sched.vblankAfter(flip + period - 1), flip + period);
        QCOMPARE(sched.nextTickNs(flip), flip + period / 2);
        QCOMPARE(sched.nextTickNs(flip + period / 2), flip + period + period / 2);
        sched.onVblank(0); // an event without a hardware time keeps the grid
        QCOMPARE(sched.vblankAnchorNs, flip);

        // Content that is applied now reaches the screen at the next vblank, or at once with adaptive sync.
        QCOMPARE(sched.predictedPresentNs(flip + 1000), flip + period);
        QCOMPARE(sched.predictedPresentNs(flip + 1000, /*adaptiveSync=*/true), flip + 1000);
        // After a long idle time the phase of the grid is unknown: the answer is the current time.
        const std::uint64_t stale = flip + 2 * OutputFrameScheduler::kVblankAnchorFreshNs;
        QCOMPARE(sched.predictedPresentNs(stale), stale);
        sched.beginTick(flip + 1000);
        QCOMPARE(sched.tickPresentNs, std::uint64_t{0}); // the kernel reports the present time of a KMS frame
        QCOMPARE(sched.framePresentTimeNs(flip + 1000), flip + 1000);
        sched.endTick();
    }

    void frameClockServesEachOutputAtItsOwnTicks()
    {
        // Two virtual outputs, 60 Hz and 30 Hz. The clock ticks at 60 Hz, and the 30 Hz output is due
        // at each second tick only.
        OutputFrameScheduler fast;
        OutputFrameScheduler slow;
        fast.configure(OutputId::pack(1, 1), 60000);
        slow.configure(OutputId::pack(2, 1), 30000);
        const std::uint64_t period = fast.refreshPeriodNs;
        QCOMPARE(slow.refreshPeriodNs, 2 * period + 1); // 33'333'333 ns
        const std::uint64_t base = 3000 * slow.refreshPeriodNs;
        int fastFrames = 0;
        int slowFrames = 0;
        std::uint64_t now = base + 1;
        for (int i = 0; i < 60; ++i) {
            now = std::min(fast.nextTickNs(now), slow.nextTickNs(now)) + 200'000;
            fast.beginTick(now);
            slow.beginTick(now);
            QVERIFY(fast.isDueThisTick() || slow.isDueThisTick());
            QCOMPARE(fast.isSkippedThisTick(), !fast.isDueThisTick());
            if (fast.isDueThisTick()) {
                fast.onFramePresented(fast.framePresentTimeNs(now));
                ++fastFrames;
            }
            if (slow.isDueThisTick()) {
                slow.onFramePresented(slow.framePresentTimeNs(now));
                ++slowFrames;
            }
            fast.endTick();
            slow.endTick();
        }
        QVERIFY2(slowFrames * 2 <= fastFrames + 2 && slowFrames * 2 >= fastFrames - 2,
                 qPrintable(QStringLiteral("fast %1 slow %2").arg(fastFrames).arg(slowFrames)));
        QVERIFY(fastFrames >= 38);

        // KMS: two outputs with the same rate and different flip times. A tick of one output is not
        // a tick of the other, and a page flip wake-up (no tick) is due for both.
        OutputFrameScheduler a;
        OutputFrameScheduler b;
        a.configure(OutputId::pack(1, 1), 60000);
        b.configure(OutputId::pack(2, 1), 60000);
        a.pacing = FramePacing::PageFlip;
        b.pacing = FramePacing::PageFlip;
        a.onVblank(base + 1'000'000);
        b.onVblank(base + 7'000'000);
        QVERIFY(a.isDueThisTick() && b.isDueThisTick());
        std::uint64_t t = base + 8'000'000;
        a.beginTick(t);
        b.beginTick(t);
        a.endTick();
        b.endTick();
        const std::uint64_t tickA = a.nextTickNs(t);
        const std::uint64_t tickB = b.nextTickNs(t);
        QCOMPARE(tickA, base + 1'000'000 + period / 2);
        QCOMPARE(tickB, base + 7'000'000 + period / 2);
        t = tickA + 100'000;
        a.beginTick(t);
        b.beginTick(t);
        QVERIFY(a.isDueThisTick());
        QVERIFY2(b.isSkippedThisTick(), "an output rendered at the tick of another output");
        a.endTick();
        b.endTick();
        t = tickB + 100'000;
        a.beginTick(t);
        b.beginTick(t);
        QVERIFY(a.isSkippedThisTick());
        QVERIFY(b.isDueThisTick());
        a.endTick();
        b.endTick();
        // A wake-up after the tick times of both outputs serves both.
        t = tickB + period + 100'000;
        a.beginTick(t);
        b.beginTick(t);
        QVERIFY(a.isDueThisTick() && b.isDueThisTick());
        a.endTick();
        b.endTick();

        // A late tick of a virtual output: the vblank passed, so content for a later target is not ready.
        OutputFrameScheduler v;
        v.configure(OutputId::pack(3, 1), 60000);
        v.beginTick(base);
        v.endTick();
        const std::uint64_t vb = v.vblankAfter(base);
        QCOMPARE(v.predictedPresentNs(vb - 1000), vb - 1000);
        QCOMPARE(v.predictedPresentNs(vb + 700'000), vb);
    }

    void frameClockVirtualVblankPresentTimeAndRefreshCounter()
    {
        OutputFrameScheduler sched;
        sched.configure(OutputId::pack(1, 1), 60000);
        const std::uint64_t period = sched.refreshPeriodNs;
        const std::uint64_t t0 = 1000 * period;

        // Outside a tick, a frame presents at the time of its render.
        QCOMPARE(sched.framePresentTimeNs(t0 + 123), t0 + 123);
        QCOMPARE(sched.predictedPresentNs(t0 + 123), t0 + 123);
        QVERIFY(sched.isDueThisTick());

        // Inside a tick, the frame presents at the vblank of the tick, however late the wake-up was.
        sched.beginTick(t0 + 700'000);
        QCOMPARE(sched.framePresentTimeNs(t0 + 900'000), t0);
        QCOMPARE(sched.predictedPresentNs(t0 + 900'000), t0);
        QVERIFY(sched.isDueThisTick());
        sched.onFramePresented(sched.framePresentTimeNs(t0 + 900'000));
        QCOMPARE(sched.msc, std::uint64_t{1});
        QVERIFY2(!sched.isDueThisTick(), "one vblank must show one frame only");
        sched.endTick();

        // The counter counts refreshes: a frame two refreshes later is two higher, not one.
        sched.beginTick(t0 + 2 * period + 400'000);
        QVERIFY(sched.isDueThisTick());
        sched.onFramePresented(sched.framePresentTimeNs(t0 + 2 * period + 400'000));
        sched.endTick();
        QCOMPARE(sched.lastFrameTimeNs, t0 + 2 * period);
        QCOMPARE(sched.msc, std::uint64_t{3});
        sched.beginTick(t0 + 5 * period);
        sched.onFramePresented(sched.framePresentTimeNs(t0 + 5 * period));
        sched.endTick();
        QCOMPARE(sched.msc, std::uint64_t{6});

        // It never repeats or goes back, also for a forced frame inside the same refresh.
        sched.onFramePresented(t0 + 5 * period + 2'000'000);
        QCOMPARE(sched.msc, std::uint64_t{7});
        sched.onFramePresented(t0 + 5 * period + 2'000'000);
        QCOMPARE(sched.msc, std::uint64_t{8});
        // Time jitter of a host-paced output rounds to the nearest refresh.
        sched.onFramePresented(t0 + 6 * period + 2'000'000 + 900'000);
        QCOMPARE(sched.msc, std::uint64_t{9});
    }

    void frameTimerFiresAtAbsoluteDeadlines()
    {
        FrameTimer timer;
        QVERIFY(timer.isValid());
        QCOMPARE(timer.drain(), std::uint64_t{0});
        const auto nowNs = []() {
            timespec ts{};
            ::clock_gettime(CLOCK_MONOTONIC, &ts);
            return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
        };
        // Deadlines with sub-millisecond parts. No tick fires before its deadline.
        const std::uint64_t start = nowNs();
        const std::uint64_t step = 2'500'000ULL;
        for (std::uint64_t i = 1; i <= 20; ++i) {
            const std::uint64_t deadline = start + i * step;
            QVERIFY(timer.armAt(deadline));
            QCOMPARE(timer.deadlineNs(), deadline);
            pollfd pfd{timer.fd(), POLLIN, 0};
            QCOMPARE(::poll(&pfd, 1, 1000), 1);
            QVERIFY2(nowNs() >= deadline, "the timer fired before its deadline");
            QCOMPARE(timer.drain(), std::uint64_t{1});
            QCOMPARE(timer.deadlineNs(), std::uint64_t{0});
        }
        QVERIFY(nowNs() - start >= 20 * step);

        // A deadline in the past fires at once, and a disarmed timer does not fire.
        QVERIFY(timer.armAt(start));
        pollfd pfd{timer.fd(), POLLIN, 0};
        QCOMPARE(::poll(&pfd, 1, 1000), 1);
        QCOMPARE(timer.drain(), std::uint64_t{1});
        QVERIFY(timer.armAt(nowNs() + 5'000'000ULL));
        timer.disarm();
        QCOMPARE(::poll(&pfd, 1, 30), 0);
    }

    void vulkanValidationHasItsOwnSwitch()
    {
        // Off by default: test mode and the build type do not turn it on.
        QVERIFY(!resolveVulkanValidation(false, ""));
        QVERIFY(!resolveVulkanValidation(false, "0"));
        QVERIFY(!resolveVulkanValidation(false, "garbage"));
        QVERIFY(resolveVulkanValidation(true, ""));
        QVERIFY(resolveVulkanValidation(true, "0"));
        QVERIFY(resolveVulkanValidation(false, "1"));
        QVERIFY(resolveVulkanValidation(false, "true"));
        QVERIFY(resolveVulkanValidation(false, "on"));
    }

    void generationalSlotMapInvalidatesStaleHandles()
    {
        // A packed handle with generation 0 must be considered invalid.
        const SurfaceId zeroGen = SurfaceId::pack(1, 0);
        QVERIFY(!zeroGen.isValid());
        QVERIFY(!SurfaceId{}.isValid());

        struct Hot
        {
            int x = 0;
        };
        struct Cold
        {
            std::string label;
        };

        SlotMap<SurfaceId, Hot, Cold> map;
        // A lookup in a const map gives no write access to the entry.
        static_assert(std::is_same_v<decltype(map.hot({})), Hot*>);
        static_assert(std::is_same_v<decltype(map.cold({})), Cold*>);
        static_assert(std::is_same_v<decltype(std::as_const(map).hot({})), const Hot*>);
        static_assert(std::is_same_v<decltype(std::as_const(map).cold({})), const Cold*>);
        const SurfaceId a = map.emplace(Hot{10}, Cold{"a"});
        const SurfaceId b = map.emplace(Hot{20}, Cold{"b"});
        const SurfaceId c = map.emplace(Hot{30}, Cold{"c"});

        QVERIFY(a.isValid());
        QCOMPARE(a.generation(), 1u);
        QCOMPARE(map.size(), std::size_t{3});
        QCOMPARE(map.hot(b)->x, 20);
        QCOMPARE(map.cold(b)->label, std::string("b"));

        // Erase middle element (swap-remove) and verify remaining handles still resolve.
        QVERIFY(map.erase(b));
        QVERIFY(!map.alive(b));
        QCOMPARE(map.hot(b), nullptr);
        QCOMPARE(map.cold(b), nullptr);
        QCOMPARE(map.size(), std::size_t{2});
        QCOMPARE(map.hot(a)->x, 10);
        QCOMPARE(map.hot(c)->x, 30);

        // Reusing the freed slot bumps the generation so stale handle b never aliases d.
        const SurfaceId d = map.emplace(Hot{40}, Cold{"d"});
        QCOMPARE(d.index(), b.index());
        QCOMPARE(d.generation(), b.generation() + 1u);
        QVERIFY(d != b);
        QVERIFY(!map.alive(b));
        QVERIFY(map.alive(d));
        QCOMPARE(map.hot(d)->x, 40);
    }

    void rectRegionOperationsOverflowAndCaps()
    {
        RectRegion region;
        QVERIFY(region.isEmpty());

        region.add(RectI{0, 0, 100, 100});
        region.add(RectI{20, 20, 30, 30}); // contained -> ignored
        QCOMPARE(region.size(), std::size_t{1});
        QVERIFY(region.contains(50, 50));

        // Self-unite must be a safe no-op.
        region.unite(region);
        QCOMPARE(region.size(), std::size_t{1});

        region.subtract(RectI{25, 25, 50, 50});
        QVERIFY(!region.contains(50, 50));
        QVERIFY(region.contains(10, 10));
        QVERIFY(region.contains(90, 90));
        QCOMPARE(region.extents(), (RectI{0, 0, 100, 100}));

        // Exceeding the add max-rect cap collapses to extents.
        RectRegion capped;
        for (std::int32_t i = 0; i < 21; ++i) {
            capped.add(RectI{i * 10, 0, 5, 5}, 20);
        }
        QCOMPARE(capped.size(), std::size_t{1});
        QCOMPARE(capped.extents(), (RectI{0, 0, 205, 5}));

        // Repeatedly punching holes must stay bounded by HardMaxSubtractRects.
        RectRegion swissCheese;
        swissCheese.add(RectI{0, 0, 1000, 1000});
        for (std::int32_t y = 10; y < 900; y += 20) {
            for (std::int32_t x = 10; x < 900; x += 20) {
                swissCheese.subtract(RectI{x, y, 5, 5});
            }
        }
        QVERIFY(swissCheese.size() <= RectRegion::HardMaxSubtractRects);

        // Large coordinates near INT32_MAX must not cause signed overflow.
        constexpr std::int32_t kNearMax = std::numeric_limits<std::int32_t>::max() - 5;
        const RectI large{kNearMax, kNearMax, 100, 100};
        QCOMPARE(large.right(), std::numeric_limits<std::int32_t>::max());
        QCOMPARE(large.bottom(), std::numeric_limits<std::int32_t>::max());
        QVERIFY(large.contains(kNearMax, kNearMax));
        const RectI overlap = large.intersected(RectI{kNearMax - 10, kNearMax - 10, 20, 20});
        QCOMPARE(overlap, (RectI{kNearMax, kNearMax, 10, 10}));
    }

    void sceneIndexTreeFrameArenaAndClear()
    {
        Scene scene;
        const NodeId layer = scene.createNode(NodeKind::Layer, scene.root(), "windows");
        scene.setPosition(layer, 100, 50);

        const NodeId v1 = scene.createNode(NodeKind::ViewRoot, layer, "v1");
        scene.setPosition(v1, 10, 20);
        const NodeId s1 = scene.createNode(NodeKind::Surface, v1, "s1");
        scene.setGeometry(s1, RectI{0, 0, 400, 300});

        const NodeId v2 = scene.createNode(NodeKind::ViewRoot, layer, "v2");
        scene.setPosition(v2, 30, 40);
        const NodeId s2 = scene.createNode(NodeKind::Surface, v2, "s2");
        scene.setGeometry(s2, RectI{0, 0, 500, 400});

        QCOMPARE(scene.globalGeometry(s1), (RectI{110, 70, 400, 300}));
        QCOMPARE(scene.globalGeometry(s2), (RectI{130, 90, 500, 400}));

        // Exercise FrameArena directly across multiple reset cycles.
        FrameArena frameArena(64 * 1024);
        {
            auto drawList = frameArena.makeVector<DrawListEntry>(16);
            scene.flattenAll(drawList);
            QCOMPARE(drawList.size(), std::size_t{2});
            QCOMPARE(drawList[0].node, s1);
            QCOMPARE(drawList[0].globalGeometry, (RectI{110, 70, 400, 300}));
            QCOMPARE(drawList[1].node, s2);
            QCOMPARE(drawList[1].globalGeometry, (RectI{130, 90, 500, 400}));
        }
        frameArena.reset();

        // Also verify zero upstream heap allocations via CountingMemoryResource.
        std::vector<std::byte> slab(64 * 1024);
        CountingMemoryResource upstream;
        std::pmr::monotonic_buffer_resource arena(slab.data(), slab.size(), &upstream);

        QVERIFY(scene.raiseToTop(v1));
        {
            std::pmr::vector<DrawListEntry> drawList(&arena);
            drawList.reserve(16);
            scene.flattenAll(drawList);
            QCOMPARE(drawList.size(), std::size_t{2});
            QCOMPARE(drawList[0].node, s2);
            QCOMPARE(drawList[1].node, s1);
        }
        QCOMPARE(upstream.upstreamAllocations, 0);

        // Destroying v1 destroys its child s1 as well.
        QVERIFY(scene.destroyNode(v1));
        QVERIFY(!scene.isAlive(v1));
        QVERIFY(!scene.isAlive(s1));
        QVERIFY(scene.isAlive(s2));

        // Scene::clear() resets to a fresh root node.
        scene.clear();
        QVERIFY(scene.isAlive(scene.root()));
        QCOMPARE(scene.nodeCount(), std::size_t{1});
        QVERIFY(!scene.isAlive(s2));
    }

    void outputSpecParsing()
    {
        const auto a = parseOutputSpec("1920x1080");
        QVERIFY(a.has_value());
        QCOMPARE(a->width, 1920);
        QCOMPARE(a->height, 1080);
        QCOMPARE(a->scale, 1.0);
        QCOMPARE(a->x, 0);
        QCOMPARE(a->y, 0);

        const auto b = parseOutputSpec("2560x1440@2+1920,0");
        QVERIFY(b.has_value());
        QCOMPARE(b->width, 2560);
        QCOMPARE(b->height, 1440);
        QCOMPARE(b->scale, 2.0);
        QCOMPARE(b->x, 1920);
        QCOMPARE(b->y, 0);

        const auto c = parseOutputSpec("1920x1080@1.5+-1920,-100");
        QVERIFY(c.has_value());
        QCOMPARE(c->scale, 1.5);
        QCOMPARE(c->x, -1920);
        QCOMPARE(c->y, -100);

        QVERIFY(!parseOutputSpec("").has_value());
        QVERIFY(!parseOutputSpec("0x1080").has_value());
        QVERIFY(!parseOutputSpec("1920x-10").has_value());
        QVERIFY(!parseOutputSpec("1920x1080@0").has_value());
        QVERIFY(!parseOutputSpec("1920x1080@-2").has_value());
        QVERIFY(!parseOutputSpec("1920x1080@0.05").has_value());
        QVERIFY(!parseOutputSpec("1920x1080@32").has_value());
        QVERIFY(!parseOutputSpec("1920x1080@nan").has_value());
        QVERIFY(!parseOutputSpec("1920x1080@inf").has_value());
        QVERIFY(!parseOutputSpec("1920x1080@1e2").has_value());
        QVERIFY(!parseOutputSpec("1920x1080+10").has_value());
        QVERIFY(!parseOutputSpec("invalid").has_value());
    }
};

QTEST_GUILESS_MAIN(TestDodCore)
#include "test_dod_core.moc"
