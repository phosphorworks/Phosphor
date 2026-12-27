// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionLockClients.h"

using namespace Phosphor;
using namespace Phosphor::LockTest;

/// The picture of a drag keeps the distance from the pointer that its client gave it, so that the user holds the
/// thing where the press was. A client gives it with wl_surface.attach, and from version 5 on with wl_surface.offset.
class TestDragIcon : public QObject
{
    Q_OBJECT

    /// wl_compositor of @p client in version 5, where wl_surface.offset exists.
    static wl_compositor* compositorOfVersion5(Client& client, Compositor& comp)
    {
        wl_compositor* found = nullptr;
        static const wl_registry_listener kListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version) {
                    if (std::string_view(iface) == wl_compositor_interface.name && version >= 5) {
                        *static_cast<wl_compositor**>(data) =
                            static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 5));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry* const registry = wl_display_get_registry(client.display);
        wl_registry_add_listener(registry, &kListener, &found);
        client.pump(comp);
        wl_registry_destroy(registry);
        return found;
    }

private Q_SLOTS:
    void testThePictureKeepsItsOffset_data()
    {
        QTest::addColumn<bool>("request"); // wl_surface.offset, and not the numbers of attach
        QTest::addColumn<double>("scale");
        QTest::newRow("attach") << false << 1.0;
        QTest::newRow("offset") << true << 1.0;
        QTest::newRow("attach, output scale 2") << false << 2.0;
        QTest::newRow("offset, output scale 2") << true << 2.0;
    }

    void testThePictureKeepsItsOffset()
    {
        QFETCH(const bool, request);
        QFETCH(const double, scale);
        Session s;
        std::vector<OutputSpec> outputs = Session::outputSpecs(1);
        outputs.front().width *= static_cast<std::int32_t>(scale);
        outputs.front().height *= static_cast<std::int32_t>(scale);
        outputs.front().scale = scale;
        outputs.front().hasExplicitScale = true;
        QVERIFY(s.init(std::make_unique<HeadlessBackend>(outputs)));
        Client& client = s.oldClient;
        wl_compositor* const compositor = compositorOfVersion5(client, s.comp);
        QVERIFY(compositor);
        wl_surface* const icon = wl_compositor_create_surface(request ? compositor : client.compositor);
        const int bufferScale = static_cast<int>(scale);
        wl_buffer* const buffer = client.createBuffer(80 * bufferScale, 30 * bufferScale);
        const auto cleanup = qScopeGuard([&] {
            wl_surface_destroy(icon);
            wl_buffer_destroy(buffer);
            wl_compositor_destroy(compositor);
        });
        const auto show = [&](int x, int y) {
            wl_surface_attach(icon, buffer, request ? 0 : x, request ? 0 : y);
            if (request) {
                wl_surface_offset(icon, x, y);
            }
            wl_surface_set_buffer_scale(icon, bufferScale);
            wl_surface_damage_buffer(icon, 0, 0, 80 * bufferScale, 30 * bufferScale);
            wl_surface_commit(icon);
            s.pump();
            s.comp.applyCommits();
        };
        const auto place = [&] {
            const SurfaceHot* const hot = s.comp.surfaces().hot(s.comp.dataDevice().dragIconSurface());
            return hot ? s.comp.scene().globalGeometry(hot->contentNode) : RectI{};
        };
        const auto start = [&](std::uint32_t time) {
            s.comp.injectPointerMotionAbsolute(time, 200.0, 200.0);
            s.comp.injectPointerButton(time + 1, BTN_LEFT, true);
            s.pump();
            wl_data_device_start_drag(client.dataDevice, nullptr, s.oldWindow->surface, icon, client.lastButtonSerial);
            s.pump();
        };

        start(1);
        QVERIFY(s.comp.dataDevice().isDragActive());
        show(-20, -10);
        QCOMPARE(place(), (RectI{180, 190, 80, 30}));
        s.comp.injectPointerMotionAbsolute(3, 240.5, 230.0);
        QCOMPARE(place(), (RectI{220, 220, 80, 30}));

        // A commit in the drag moves it from where it is, with no motion of the pointer.
        show(5, -3);
        QCOMPARE(place(), (RectI{225, 217, 80, 30}));
        // A new picture with no offset stays.
        show(0, 0);
        QCOMPARE(place(), (RectI{225, 217, 80, 30}));
        s.comp.injectPointerMotionAbsolute(4, 260.0, 240.0);
        QCOMPARE(place(), (RectI{245, 227, 80, 30}));
        s.comp.injectPointerButton(5, BTN_LEFT, false);
        QVERIFY(!s.comp.dataDevice().isDragActive());

        // The next drag starts at the pointer again, also with the same surface.
        start(6);
        QVERIFY(s.comp.dataDevice().isDragActive());
        show(0, 0);
        QCOMPARE(place(), (RectI{200, 200, 80, 30}));
        // No number of a client is too large to add.
        for (int i = 0; i < 3; ++i) {
            show(INT32_MIN, INT32_MAX);
        }
        QVERIFY(place().x < -1'000'000);
        QVERIFY(place().y > 1'000'000);
        s.comp.injectPointerButton(8, BTN_LEFT, false);
    }

    /// The start puts the picture at the pointer, so only an offset that the client commits after it counts. That
    /// stays so when a commit from before the start waits, for example for its fence.
    void testOnlyAnOffsetAfterTheStartCounts_data()
    {
        QTest::addColumn<bool>("waits");
        QTest::newRow("applied before the start") << false;
        QTest::newRow("applied after the start") << true;
    }

    void testOnlyAnOffsetAfterTheStartCounts()
    {
        QFETCH(const bool, waits);
        Session s;
        QVERIFY(s.init());
        Client& client = s.oldClient;
        wl_compositor* const compositor = compositorOfVersion5(client, s.comp);
        QVERIFY(compositor);
        wl_surface* const icon = wl_compositor_create_surface(compositor);
        wl_buffer* const buffer = client.createBuffer(80, 30);
        const auto cleanup = qScopeGuard([&] {
            wl_surface_destroy(icon);
            wl_buffer_destroy(buffer);
            wl_compositor_destroy(compositor);
        });
        const auto start = [&](std::uint32_t time) {
            s.comp.injectPointerMotionAbsolute(time, 200.0, 200.0);
            s.comp.injectPointerButton(time + 1, BTN_LEFT, true);
            s.pump();
            wl_data_device_start_drag(client.dataDevice, nullptr, s.oldWindow->surface, icon, client.lastButtonSerial);
            s.pump();
            return s.comp.dataDevice().dragIconSurface();
        };
        CommitId gate;
        if (waits) {
            // A drag before this one tells the surface, and its queue then waits.
            gate = s.comp.commitQueues().enqueue(start(1), SurfaceStateSnapshot{}, 1);
            QVERIFY(gate.isValid());
            s.comp.injectPointerButton(3, BTN_LEFT, false);
            QVERIFY(!s.comp.dataDevice().isDragActive());
        }
        wl_surface_attach(icon, buffer, 0, 0);
        wl_surface_offset(icon, -20, -10);
        wl_surface_commit(icon);
        s.pump();
        s.comp.applyCommits();

        const SurfaceId id = start(4);
        QVERIFY(id.isValid());
        if (waits) {
            QVERIFY(s.comp.commitQueues().unlock(gate));
            s.comp.applyCommits();
        }
        // The picture shows with no other commit.
        const SurfaceHot* const hot = s.comp.surfaces().hot(id);
        QVERIFY(hot);
        QVERIFY(hasNodeFlag(s.comp.scene().hot(hot->containerNode)->flags, NodeFlags::Enabled));
        QVERIFY(hasNodeFlag(s.comp.scene().hot(hot->contentNode)->flags, NodeFlags::Enabled));
        QCOMPARE(s.comp.scene().globalGeometry(hot->contentNode), (RectI{200, 200, 80, 30}));

        // An offset needs no new buffer.
        wl_surface_offset(icon, -20, -10);
        wl_surface_commit(icon);
        s.pump();
        s.comp.applyCommits();
        QCOMPARE(s.comp.scene().globalGeometry(hot->contentNode), (RectI{180, 190, 80, 30}));
        s.comp.injectPointerButton(6, BTN_LEFT, false);
    }

    /// A drop goes to the window below the picture, also where the picture has a surface in it.
    void testThePictureIsNoPlaceForTheDrop()
    {
        Session s;
        QVERIFY(s.init());
        Client& client = s.oldClient;
        wl_subcompositor* subcompositor = nullptr;
        static const wl_registry_listener kListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t) {
                    if (std::string_view(iface) == wl_subcompositor_interface.name) {
                        *static_cast<wl_subcompositor**>(data) =
                            static_cast<wl_subcompositor*>(wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry* const registry = wl_display_get_registry(client.display);
        wl_registry_add_listener(registry, &kListener, &subcompositor);
        client.pump(s.comp);
        QVERIFY(subcompositor);
        wl_surface* const icon = wl_compositor_create_surface(client.compositor);
        wl_surface* const inner = wl_compositor_create_surface(client.compositor);
        wl_subsurface* const sub = wl_subcompositor_get_subsurface(subcompositor, inner, icon);
        wl_buffer* const buffer = client.createBuffer(80, 30);
        const auto cleanup = qScopeGuard([&] {
            wl_subsurface_destroy(sub);
            wl_surface_destroy(inner);
            wl_surface_destroy(icon);
            wl_buffer_destroy(buffer);
            wl_subcompositor_destroy(subcompositor);
            wl_registry_destroy(registry);
        });
        const auto below = [&] {
            double x = 0.0;
            double y = 0.0;
            return s.comp.surfaceAt(200.0, 200.0, x, y);
        };
        const SurfaceId window = below();
        QVERIFY(window.isValid());

        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        s.comp.injectPointerButton(2, BTN_LEFT, true);
        s.pump();
        wl_data_device_start_drag(client.dataDevice, nullptr, s.oldWindow->surface, icon, client.lastButtonSerial);
        wl_surface_attach(inner, buffer, 0, 0);
        wl_surface_commit(inner);
        wl_surface_attach(icon, buffer, -20, -10);
        wl_surface_commit(icon);
        s.pump();
        s.comp.applyCommits();
        const SurfaceHot* const hot = s.comp.surfaces().hot(s.comp.dataDevice().dragIconSurface());
        QVERIFY(hot);
        QCOMPARE(s.comp.scene().globalGeometry(hot->contentNode), (RectI{180, 190, 80, 30}));
        QCOMPARE(below(), window);
        s.comp.injectPointerButton(3, BTN_LEFT, false);
    }
};

QTEST_GUILESS_MAIN(TestDragIcon)
#include "test_drag_icon.moc"
