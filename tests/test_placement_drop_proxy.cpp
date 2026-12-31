// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <placement/PhosphorHost.h>
#include <placement/PlacementController.h>

#include <PhosphorEngineRuntime/LayoutService.h>
#include <PhosphorEngineRuntime/ScrollingService.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/TilingService.h>
#include <PhosphorEngineRuntime/WindowTracker.h>
#include <PhosphorIpc/IpcClient.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorPlacementIpc/PlacementIpcHost.h>

#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <array>
#include <cstring>
#include <linux/input-event-codes.h>
#include <memory>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace Phosphor;
using PhosphorIpc::IpcClient;
using PhosphorIpc::IpcReply;

namespace {

struct ScopedTestEnv
{
    struct SavedVar
    {
        QByteArray name;
        QByteArray value;
        bool wasSet = false;
    };

    QTemporaryDir dir;
    std::vector<SavedVar> saved;
    bool algorithmsStaged = false;

    void setVar(const char* name, const QByteArray& value)
    {
        SavedVar sv;
        sv.name = name;
        sv.wasSet = qEnvironmentVariableIsSet(name);
        if (sv.wasSet) {
            sv.value = qgetenv(name);
        }
        saved.push_back(std::move(sv));
        qputenv(name, value);
    }

    ScopedTestEnv()
    {
        dir.setAutoRemove(true);
        if (dir.isValid()) {
            const QString base = dir.path();
            const QString runtime = base + QStringLiteral("/runtime");
            const QString home = base + QStringLiteral("/home");
            const QString config = base + QStringLiteral("/config");
            const QString cache = base + QStringLiteral("/cache");
            const QString data = base + QStringLiteral("/data");
            const QString sysData = base + QStringLiteral("/sys-data");
            const QString algoDir = sysData + QStringLiteral("/phosphor-works/algorithms");
            const QString state = base + QStringLiteral("/state");
            QDir().mkpath(runtime);
            QDir().mkpath(home);
            QDir().mkpath(config);
            QDir().mkpath(cache);
            QDir().mkpath(data);
            QDir().mkpath(algoDir);
            QDir().mkpath(state);
            ::chmod(runtime.toUtf8().constData(), 0700);
            if (QDir(QStringLiteral("/usr/share/vulkan")).exists()) {
                (void)QFile::link(QStringLiteral("/usr/share/vulkan"), sysData + QStringLiteral("/vulkan"));
            }
#ifndef PHOSPHOR_ENGINE_DATA_DIR
#error "PHOSPHOR_ENGINE_DATA_DIR must be defined"
#endif
            const bool copiedBsp = QFile::copy(QStringLiteral(PHOSPHOR_ENGINE_DATA_DIR "/algorithms/bsp.luau"),
                                               algoDir + QStringLiteral("/bsp.luau"));
            const bool copiedMaster =
                QFile::copy(QStringLiteral(PHOSPHOR_ENGINE_DATA_DIR "/algorithms/master-stack.luau"),
                            algoDir + QStringLiteral("/master-stack.luau"));
            algorithmsStaged = copiedBsp && copiedMaster;
            setVar("XDG_RUNTIME_DIR", runtime.toUtf8());
            setVar("HOME", home.toUtf8());
            setVar("XDG_CONFIG_HOME", config.toUtf8());
            setVar("XDG_CACHE_HOME", cache.toUtf8());
            setVar("XDG_DATA_HOME", data.toUtf8());
            setVar("XDG_DATA_DIRS", sysData.toUtf8());
            setVar("XDG_STATE_HOME", state.toUtf8());
        }
    }

    ~ScopedTestEnv()
    {
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
            if (it->wasSet) {
                qputenv(it->name.constData(), it->value);
            } else {
                qunsetenv(it->name.constData());
            }
        }
    }
};

struct TestShmBuffer
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h)
    {
        destroy();
        const std::size_t size = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        const int fd = ::memfd_create("phosphor-drop-proxy-shm", MFD_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            ::close(fd);
            return false;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        ::close(fd);
        if (!pool) {
            return false;
        }
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
        return buffer != nullptr;
    }

    void destroy()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
        }
    }

    ~TestShmBuffer()
    {
        destroy();
    }
};

struct TestClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;

    bool connect(const std::string& socketName, Compositor& comp)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static const wl_registry_listener kRegListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version) {
                    auto* self = static_cast<TestClient*>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        self->compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 4u)));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        self->wmBase = static_cast<xdg_wm_base*>(
                            wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 5u)));
                        static const xdg_wm_base_listener kWmListener = {
                            .ping =
                                [](void*, xdg_wm_base* base, std::uint32_t serial) {
                                    xdg_wm_base_pong(base, serial);
                                },
                        };
                        xdg_wm_base_add_listener(self->wmBase, &kWmListener, self);
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegListener, this);
        pump(comp);
        return compositor && shm && wmBase;
    }

    void pump(Compositor& comp, int rounds = 6)
    {
        if (!display) {
            return;
        }
        for (int i = 0; i < rounds; ++i) {
            wl_display_flush(display);
            comp.display().dispatchPending(0);
            comp.display().flushClients();
            QCoreApplication::processEvents();
            wl_display_dispatch_pending(display);
            if (wl_display_prepare_read(display) == 0) {
                pollfd pfd{.fd = wl_display_get_fd(display), .events = POLLIN, .revents = 0};
                if (::poll(&pfd, 1, 2) > 0) {
                    wl_display_read_events(display);
                } else {
                    wl_display_cancel_read(display);
                }
            }
            wl_display_dispatch_pending(display);
            QCoreApplication::processEvents();
        }
    }

    ~TestClient()
    {
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
        }
        if (shm) {
            wl_shm_destroy(shm);
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
        }
        if (registry) {
            wl_registry_destroy(registry);
        }
        if (display) {
            wl_display_disconnect(display);
        }
    }
};

struct TestToplevel
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    TestShmBuffer buf;
    std::uint32_t lastConfigure = 0;

    bool create(TestClient& client, Compositor& comp, const char* appId, const char* title, int w, int h)
    {
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        toplevel = xdg_surface_get_toplevel(xdgSurface);
        static const xdg_surface_listener kSurfListener = {
            .configure =
                [](void* data, xdg_surface* xs, std::uint32_t serial) {
                    auto* self = static_cast<TestToplevel*>(data);
                    self->lastConfigure = serial;
                    xdg_surface_ack_configure(xs, serial);
                },
        };
        static const xdg_toplevel_listener kTopListener = {
            .configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
            .close = [](void*, xdg_toplevel*) { },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_surface_add_listener(xdgSurface, &kSurfListener, this);
        xdg_toplevel_add_listener(toplevel, &kTopListener, this);
        xdg_toplevel_set_app_id(toplevel, appId);
        xdg_toplevel_set_title(toplevel, title);
        wl_surface_commit(surface);
        client.pump(comp);

        if (!buf.create(client.shm, w, h)) {
            return false;
        }
        wl_surface_attach(surface, buf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        client.pump(comp, 10);
        return true;
    }

    void destroy()
    {
        buf.destroy();
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
            toplevel = nullptr;
        }
        if (xdgSurface) {
            xdg_surface_destroy(xdgSurface);
            xdgSurface = nullptr;
        }
        if (surface) {
            wl_surface_destroy(surface);
            surface = nullptr;
        }
    }

    ~TestToplevel()
    {
        destroy();
    }
};

QJsonObject makeProxy(const QRect& rect, const QVector<QPair<QString, QRect>>& cells)
{
    QJsonObject root;
    root.insert(QStringLiteral("rect"), QJsonArray{rect.x(), rect.y(), rect.width(), rect.height()});
    QJsonArray arr;
    for (const auto& [id, r] : cells) {
        arr.append(QJsonObject{{QStringLiteral("id"), id},
                               {QStringLiteral("rect"), QJsonArray{r.x(), r.y(), r.width(), r.height()}}});
    }
    root.insert(QStringLiteral("cells"), arr);
    return root;
}

/// The placement socket of a controller. The program also checks the calls of a locked session.
struct PlacementSocket
{
    PlacementController& placement;
    QTemporaryDir dir;
    PhosphorIpc::IpcRouter router;

    explicit PlacementSocket(PlacementController& controller)
        : placement(controller)
    {
    }

    ~PlacementSocket()
    {
        if (auto* const host = placement.ipcHost()) {
            host->unregister();
        }
    }

    bool start()
    {
        return dir.isValid() && placement.ipcHost() && placement.ipcHost()->registerOn(router) && router.start(path());
    }

    [[nodiscard]] QString path() const
    {
        return dir.filePath(QStringLiteral("placement.sock"));
    }
};

IpcReply callPlacement(IpcClient& client, const QString& target, const QString& function, const QJsonArray& args)
{
    // The callback owns the answer, because it can come after the time limit.
    const auto answer = std::make_shared<std::optional<IpcReply>>();
    client.call(target, function, args, [answer](const IpcReply& reply) {
        *answer = reply;
    });
    if (!QTest::qWaitFor([&answer] {
            return answer->has_value();
        })) {
        IpcReply none;
        none.errorCode = QStringLiteral("NO_ANSWER");
        return none;
    }
    return **answer;
}

IpcReply setDropProxy(IpcClient& client, const QString& screen, const QJsonObject& proxy)
{
    return callPlacement(client, QStringLiteral("placement"), QStringLiteral("setDropProxy"), {screen, proxy});
}

IpcReply clearDropProxy(IpcClient& client, const QString& screen)
{
    return callPlacement(client, QStringLiteral("placement"), QStringLiteral("clearDropProxy"), {screen});
}

void pumpEvents(int ms = 30)
{
    QTest::qWait(ms);
    QCoreApplication::processEvents();
}

} // namespace

class TestPlacementDropProxy : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void dropProxyOwnershipDisconnectAndValidation()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        QVERIFY(env.algorithmsStaged);

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("phosphor-test-drop-proxy-owner");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        PlacementSocket socket(placement);
        QVERIFY(socket.start());

        IpcClient foreign;
        QVERIFY(foreign.connectToServer(socket.path()));
        const QString screen = QStringLiteral("OUT-1");
        const QJsonObject validProxy =
            makeProxy(QRect(0, 0, 100, 40), {{QStringLiteral("cell-1"), QRect(0, 0, 50, 40)}});
        {
            IpcClient shell;
            QVERIFY(shell.connectToServer(socket.path()));

            // A payload that is no proxy is refused and claims nothing.
            QCOMPARE(setDropProxy(shell, screen, makeProxy(QRect(), {})).errorCode, QStringLiteral("INVALID_ARG"));
            QVERIFY(!setDropProxy(foreign, screen, validProxy).isError());
            QVERIFY(!clearDropProxy(foreign, screen).isError());

            QVERIFY(!setDropProxy(shell, screen, validProxy).isError());

            // Another client can neither replace nor remove the proxy of the shell.
            QCOMPARE(setDropProxy(foreign, screen, validProxy).errorCode, QStringLiteral("ACCESS_DENIED"));
            QCOMPARE(clearDropProxy(foreign, screen).errorCode, QStringLiteral("ACCESS_DENIED"));
        }

        // The proxy goes with the connection of the shell, so another client can have the monitor.
        QTRY_VERIFY(!setDropProxy(foreign, screen, validProxy).isError());
        QVERIFY(!clearDropProxy(foreign, screen).isError());
    }

    void snappingTilingScrollingDropProxyAndShiftTab()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        QVERIFY(env.algorithmsStaged);

        Compositor comp;
        std::vector<OutputSpec> specs{
            OutputSpec{.name = "OUT-1",
                       .width = 1200,
                       .height = 800,
                       .x = 0,
                       .y = 0,
                       .scale = 1.0,
                       .hasExplicitPosition = true},
            OutputSpec{.name = "OUT-2",
                       .width = 1200,
                       .height = 800,
                       .x = 1200,
                       .y = 0,
                       .scale = 1.0,
                       .hasExplicitPosition = true},
        };
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        comp.setClockOverrideNs(20'000'000'000ULL);

        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("phosphor-test-drop-proxy-modes");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        PlacementSocket socket(placement);
        QVERIFY(socket.start());
        IpcClient shell;
        QVERIFY(shell.connectToServer(socket.path()));

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        rt->settings()->setDragActivationTriggers({});

        const QString out1Id = QStringLiteral("OUT-1");

        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));

        // ── 1. Snapping mode drop proxy ─────────────────────────────────────
        const QString snapLayoutId =
            rt->layoutService()->createLayout(QStringLiteral("DropProxyTwoCol"), QStringLiteral("columns"));
        QVERIFY(!snapLayoutId.isEmpty());
        rt->layoutService()->setAssignmentEntry(out1Id, 1, QString(), 0, snapLayoutId, QString());
        rt->layoutService()->applyAssignmentChanges();
        client.pump(comp);

        const QJsonArray snapZones = QJsonDocument::fromJson(rt->layoutService()->getLayout(snapLayoutId).toUtf8())
                                         .object()
                                         .value(QStringLiteral("zones"))
                                         .toArray();
        QVERIFY(snapZones.size() >= 2);
        const QString zone1 = snapZones.at(0).toObject().value(QStringLiteral("id")).toString();
        const QString zone2 = snapZones.at(1).toObject().value(QStringLiteral("id")).toString();
        QVERIFY(!zone1.isEmpty() && !zone2.isEmpty());

        TestToplevel snapWin;
        QVERIFY(snapWin.create(client, comp, "app.snap", "SnapWin", 400, 300));
        QVERIFY(!comp.stackingOrder().empty());
        const ViewId snapView = comp.stackingOrder().back();
        const QString snapCanonicalId = placement.canonicalIdForView(snapView);
        QVERIFY(!snapCanonicalId.isEmpty());

        const QJsonObject snapProxy =
            makeProxy(QRect(0, 0, 100, 40), {{zone1, QRect(0, 0, 45, 40)}, {zone2, QRect(55, 0, 45, 40)}});
        QVERIFY(!setDropProxy(shell, out1Id, snapProxy).isError());

        auto runDrag = [&](ViewId vid, const QString& dragId, const QPointF& targetPos, bool holdShift, bool cancel) {
            if (holdShift) {
                comp.injectKey(100, KEY_LEFTSHIFT, true);
            }
            comp.injectPointerMotionAbsolute(101, 200.0, 200.0);
            comp.injectPointerButton(102, BTN_LEFT, true);
            placement.onDragStarted(PhosphorHost::toWindowId(vid), dragId, QRectF(100, 100, 400, 300));
            pumpEvents(20);
            comp.injectPointerMotionAbsolute(103, targetPos.x(), targetPos.y());
            placement.onDragMoved(dragId, targetPos);
            pumpEvents(20);
            comp.injectPointerButton(104, BTN_LEFT, false);
            placement.onDragStopped(PhosphorHost::toWindowId(vid), dragId, cancel);
            if (holdShift) {
                comp.injectKey(105, KEY_LEFTSHIFT, false);
            }
            client.pump(comp, 10);
            pumpEvents(30);
        };

        // Drop over zone2 proxy cell snaps the real view into zone2 (middle column of 1200px output).
        runDrag(snapView, snapCanonicalId, QPointF(75.0, 20.0), false, false);
        QTRY_COMPARE(rt->windowTracker()->getZoneForWindow(snapCanonicalId), zone2);
        QTRY_VERIFY(comp.views().hot(snapView)->geometry.x >= 350
                    || comp.views().hot(snapView)->pendingGeometry.x >= 350);

        // Unregistering withdraws the drop proxy.
        QVERIFY(!clearDropProxy(shell, out1Id).isError());
        snapWin.destroy();
        client.pump(comp, 8);

        // ── 2. Tiling mode drop proxy ───────────────────────────────────────
        rt->layoutService()->setAssignmentEntry(out1Id, 1, QString(), 1, QString(), QStringLiteral("master-stack"));
        rt->layoutService()->applyAssignmentChanges();
        client.pump(comp, 8);

        TestToplevel tileWinA;
        TestToplevel tileWinB;
        QVERIFY(tileWinA.create(client, comp, "app.tileA", "TileA", 400, 300));
        QVERIFY(tileWinB.create(client, comp, "app.tileB", "TileB", 400, 300));
        client.pump(comp, 8);

        auto tileOrder = [&]() {
            QStringList ids;
            const QJsonArray arr =
                QJsonDocument::fromJson(rt->tilingService()->currentTilesJson(out1Id).toUtf8()).array();
            for (const QJsonValue& v : arr) {
                ids.append(v.toObject().value(QStringLiteral("windowId")).toString());
            }
            return ids;
        };
        QTRY_COMPARE(tileOrder().size(), 2);
        const QStringList initialTiles = tileOrder();
        const QString tileFirst = initialTiles.at(0);
        const QString tileSecond = initialTiles.at(1);
        const ViewId tileFirstView = placement.resolveViewByWindowId(tileFirst);
        QVERIFY(tileFirstView.isValid());

        const QJsonObject tileProxy =
            makeProxy(QRect(0, 0, 100, 40), {{tileFirst, QRect(0, 0, 45, 40)}, {tileSecond, QRect(55, 0, 45, 40)}});
        QVERIFY(!setDropProxy(shell, out1Id, tileProxy).isError());

        // Canceled drag over proxy cell restores original tile order.
        runDrag(tileFirstView, tileFirst, QPointF(75.0, 20.0), false, true);
        QCOMPARE(tileOrder(), initialTiles);

        // Drop onto second tile's proxy cell reorders the tiles.
        runDrag(tileFirstView, tileFirst, QPointF(75.0, 20.0), false, false);
        QTRY_COMPARE(tileOrder(), (QStringList{tileSecond, tileFirst}));

        // Multi-output isolation: dropping at (1275, 20) on OUT-2 does not hit OUT-1's proxy.
        const ViewId tileSecondView = placement.resolveViewByWindowId(tileSecond);
        QVERIFY(tileSecondView.isValid());
        runDrag(tileSecondView, tileSecond, QPointF(1275.0, 20.0), false, true);
        QCOMPARE(tileOrder(), (QStringList{tileSecond, tileFirst}));

        QVERIFY(!clearDropProxy(shell, out1Id).isError());
        tileWinB.destroy();
        tileWinA.destroy();
        client.pump(comp, 8);

        // Return the pointer from OUT-2 back onto OUT-1 so the new scrolling windows open on OUT-1.
        comp.injectPointerMotionAbsolute(106, 200.0, 200.0);

        // ── 3. Scrolling mode drop proxy + Shift-drop tab creation ──────────
        rt->layoutService()->setAssignmentEntry(out1Id, 1, QString(), 2, QString(), QString());
        rt->layoutService()->applyAssignmentChanges();
        client.pump(comp, 8);

        TestToplevel scrollWin1;
        TestToplevel scrollWin2;
        TestToplevel scrollWin3;
        QVERIFY(scrollWin1.create(client, comp, "app.scroll1", "Scroll1", 400, 300));
        QVERIFY(scrollWin2.create(client, comp, "app.scroll2", "Scroll2", 400, 300));
        QVERIFY(scrollWin3.create(client, comp, "app.scroll3", "Scroll3", 400, 300));
        client.pump(comp, 10);

        auto readColumns = [&]() {
            const QString json = rt->scrollingService()->stripModelJson(out1Id);
            return QJsonDocument::fromJson(json.toUtf8()).object().value(QStringLiteral("columns")).toArray();
        };
        auto columnWindowIds = [](const QJsonObject& col) {
            QStringList ids;
            for (const QJsonValue& tv : col.value(QStringLiteral("tiles")).toArray()) {
                ids.append(tv.toObject().value(QStringLiteral("windowId")).toString());
            }
            return ids;
        };

        QTRY_COMPARE(readColumns().size(), 3);
        const QJsonArray initCols = readColumns();
        const QStringList col0Ids = columnWindowIds(initCols.at(0).toObject());
        const QStringList col1Ids = columnWindowIds(initCols.at(1).toObject());
        const QStringList col2Ids = columnWindowIds(initCols.at(2).toObject());
        QCOMPARE(col0Ids.size(), 1);
        QCOMPARE(col1Ids.size(), 1);
        QCOMPARE(col2Ids.size(), 1);
        const QString s1 = col0Ids.constFirst();
        const QString s2 = col1Ids.constFirst();
        const QString s3 = col2Ids.constFirst();
        const ViewId viewS1 = placement.resolveViewByWindowId(s1);
        QVERIFY(viewS1.isValid());

        // Plain drop (no Shift) of s1 onto s3's proxy cell reorders without tabbing.
        const QJsonObject scrollProxy1 = makeProxy(
            QRect(0, 0, 100, 40), {{s1, QRect(0, 0, 30, 40)}, {s2, QRect(35, 0, 30, 40)}, {s3, QRect(70, 0, 30, 40)}});
        QVERIFY(!setDropProxy(shell, out1Id, scrollProxy1).isError());

        runDrag(viewS1, s1, QPointF(85.0, 20.0), false, false);
        const QJsonArray afterReorder = readColumns();
        QCOMPARE(afterReorder.size(), 3);
        QCOMPARE(columnWindowIds(afterReorder.at(0).toObject()), QStringList{s2});
        QCOMPARE(columnWindowIds(afterReorder.at(1).toObject()), QStringList{s3});
        QCOMPARE(columnWindowIds(afterReorder.at(2).toObject()), QStringList{s1});
        QCOMPARE(afterReorder.at(2).toObject().value(QStringLiteral("display")).toInt(), 0);

        // Shift-drop (real KEY_LEFTSHIFT held in Compositor) of s1 onto s2 creates a tabbed column.
        const QJsonObject scrollProxy2 = makeProxy(
            QRect(0, 0, 100, 40), {{s2, QRect(0, 0, 30, 40)}, {s3, QRect(35, 0, 30, 40)}, {s1, QRect(70, 0, 30, 40)}});
        QVERIFY(!setDropProxy(shell, out1Id, scrollProxy2).isError());

        runDrag(viewS1, s1, QPointF(15.0, 20.0), true, false);
        const QJsonArray afterShiftTab = readColumns();
        QCOMPARE(afterShiftTab.size(), 2);
        QCOMPARE(afterShiftTab.at(0).toObject().value(QStringLiteral("display")).toInt(), 1);
        const QStringList tabbedIds = columnWindowIds(afterShiftTab.at(0).toObject());
        QCOMPARE(tabbedIds.size(), 2);
        QVERIFY(tabbedIds.contains(s2));
        QVERIFY(tabbedIds.contains(s1));

        // strip.moveToTab puts s3 into column 0. It refuses a column that s3 is in and one that is not there.
        const auto moveToTab = [&shell](const QString& windowId, int column) {
            return callPlacement(shell, QStringLiteral("strip"), QStringLiteral("moveToTab"), {windowId, column});
        };
        const IpcReply tabbed = moveToTab(s3, 0);
        QVERIFY2(!tabbed.isError(), qPrintable(tabbed.errorMessage));
        const QJsonArray afterMoveToTab = readColumns();
        QCOMPARE(afterMoveToTab.size(), 1);
        QCOMPARE(afterMoveToTab.at(0).toObject().value(QStringLiteral("display")).toInt(), 1);
        QCOMPARE(columnWindowIds(afterMoveToTab.at(0).toObject()).size(), 3);
        QCOMPARE(moveToTab(s3, 0).errorDetail.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("not_changed"));
        QCOMPARE(moveToTab(s3, 9).errorCode, QStringLiteral("NO_COLUMN"));
        QCOMPARE(readColumns(), afterMoveToTab);

        // Shift-drop onto own column cell refuses self-tabbing (does not duplicate or keep s1 tabbed into itself).
        const QJsonObject scrollProxy3 = makeProxy(QRect(0, 0, 100, 40), {{s1, QRect(0, 0, 100, 40)}});
        QVERIFY(!setDropProxy(shell, out1Id, scrollProxy3).isError());
        runDrag(viewS1, s1, QPointF(50.0, 20.0), true, false);
        const QJsonArray afterSelfTab = readColumns();
        QCOMPARE(afterSelfTab.size(), 1);
        QVERIFY(!columnWindowIds(afterSelfTab.at(0).toObject()).contains(s1));

        scrollWin3.destroy();
        scrollWin2.destroy();
        scrollWin1.destroy();
        client.pump(comp, 8);
    }

    void aTileStaysUnderThePointerInThePicture_data()
    {
        QTest::addColumn<bool>("goesBack");
        QTest::newRow("on another tile") << false;
        QTest::newRow("on its own tile, after another one") << true;
    }
    /// The bar draws the tiles again while the user holds a window over its picture, because the others make room. The
    /// window gets the tile below the pointer, also when the pointer moves on in it.
    void aTileStaysUnderThePointerInThePicture()
    {
        QFETCH(const bool, goesBack);
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        QVERIFY(env.algorithmsStaged);
        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1",
                                                 .width = 1200,
                                                 .height = 800,
                                                 .x = 0,
                                                 .y = 0,
                                                 .scale = 1.0,
                                                 .hasExplicitPosition = true}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        comp.setClockOverrideNs(20'000'000'000ULL);
        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("phosphor-test-drop-proxy-picture");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        PlacementSocket socket(placement);
        QVERIFY(socket.start());
        IpcClient shell;
        QVERIFY(shell.connectToServer(socket.path()));
        auto* const rt = placement.runtime();
        QVERIFY(rt != nullptr);
        rt->settings()->setDragActivationTriggers({});
        const QString screen = QStringLiteral("OUT-1");
        TestClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        rt->layoutService()->setAssignmentEntry(screen, 1, QString(), 1, QString(), QStringLiteral("master-stack"));
        rt->layoutService()->applyAssignmentChanges();
        client.pump(comp, 8);
        std::array<TestToplevel, 3> windows;
        for (std::size_t i = 0; i < windows.size(); ++i) {
            const std::string name = "tile" + std::to_string(i);
            QVERIFY(windows[i].create(client, comp, name.c_str(), name.c_str(), 400, 300));
        }
        client.pump(comp, 8);

        // The bar: the tiles of the host at a tenth of their size.
        const auto cells = [&shell, &screen] {
            QList<std::pair<QString, QRect>> result;
            const QJsonArray tiles =
                callPlacement(shell, QStringLiteral("placement"), QStringLiteral("tiles"), {screen}).result.toArray();
            for (const QJsonValue& value : tiles) {
                const QJsonObject tile = value.toObject();
                const QJsonObject at = tile.value(QStringLiteral("geometry")).toObject();
                if (!tile.value(QStringLiteral("floating")).toBool()) {
                    result.append(
                        {tile.value(QStringLiteral("windowId")).toString(),
                         QRect(at.value(QStringLiteral("x")).toInt() / 10, at.value(QStringLiteral("y")).toInt() / 10,
                               at.value(QStringLiteral("width")).toInt() / 10,
                               at.value(QStringLiteral("height")).toInt() / 10)});
                }
            }
            return result;
        };
        const auto cellOf = [&cells](const QString& window) {
            for (const auto& [id, rect] : cells()) {
                if (id == window) {
                    return rect;
                }
            }
            return QRect();
        };
        const auto draw = [&] {
            return !setDropProxy(shell, screen, makeProxy(QRect(0, 0, 120, 80), cells())).isError();
        };
        QTRY_COMPARE(cells().size(), 3);
        const auto before = cells();
        const QString held = before.at(0).first;
        const QString other = before.at(1).first;
        const QPoint own = before.at(0).second.center();
        const QPoint second = before.at(1).second.center();
        const ViewId view = placement.resolveViewByWindowId(held);
        QVERIFY(view.isValid());
        QVERIFY(draw());

        std::uint32_t time = 101;
        const auto moveTo = [&](const QPoint& to) {
            comp.injectPointerMotionAbsolute(time++, to.x(), to.y());
            placement.onDragMoved(held, to);
            client.pump(comp, 4);
            pumpEvents();
            return draw();
        };
        comp.injectPointerMotionAbsolute(time++, 200.0, 200.0);
        comp.injectPointerButton(time++, BTN_LEFT, true);
        placement.onDragStarted(PhosphorHost::toWindowId(view), held, QRectF(100, 100, 400, 300));
        pumpEvents();
        QVERIFY(moveTo(second));
        QCOMPARE(cellOf(held), before.at(1).second);
        QVERIFY(moveTo(second + QPoint(1, 0)));
        if (goesBack) {
            QVERIFY(moveTo(own));
            QCOMPARE(cellOf(held), before.at(0).second);
            QVERIFY(moveTo(own + QPoint(1, 0)));
        }
        comp.injectPointerButton(time++, BTN_LEFT, false);
        placement.onDragStopped(PhosphorHost::toWindowId(view), held, false);
        client.pump(comp, 10);
        pumpEvents();
        QTRY_COMPARE(cells().size(), 3);
        QCOMPARE(cellOf(held), before.at(goesBack ? 0 : 1).second);
        QCOMPARE(cellOf(other), before.at(goesBack ? 1 : 0).second);
        QVERIFY(!rt->windowTracker()->isWindowFloating(held));
        client.pump(comp, 8);
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPlacementDropProxy tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_placement_drop_proxy.moc"
