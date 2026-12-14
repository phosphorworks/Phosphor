// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/IBackend.h>
#include <core/FrameArena.h>
#include <core/Handle.h>
#include <core/RectRegion.h>
#include <core/Scene.h>
#include <core/SlotMap.h>

#include <QTest>

#include <cstddef>
#include <limits>
#include <memory_resource>
#include <string>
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
