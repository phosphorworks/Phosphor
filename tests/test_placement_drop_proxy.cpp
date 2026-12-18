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
#include <PhosphorProtocol/ServiceConstants.h>

#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusReply>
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

#include <cstring>
#include <linux/input-event-codes.h>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace Phosphor;
namespace Service = PhosphorProtocol::Service;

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

QString makeProxyJson(const QRect& rect, const QVector<QPair<QString, QRect>>& cells)
{
    QJsonObject root;
    root.insert(QStringLiteral("rect"), QJsonArray{rect.x(), rect.y(), rect.width(), rect.height()});
    QJsonArray arr;
    for (const auto& [id, r] : cells) {
        arr.append(QJsonObject{{QStringLiteral("id"), id},
                               {QStringLiteral("rect"), QJsonArray{r.x(), r.y(), r.width(), r.height()}}});
    }
    root.insert(QStringLiteral("cells"), arr);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
}

QDBusMessage callPlacement(QDBusConnection& conn, const QString& iface, const QString& method, const QVariantList& args)
{
    QDBusMessage msg = QDBusMessage::createMethodCall(Service::Name, Service::ObjectPath, iface, method);
    msg.setArguments(args);
    QDBusPendingCall pending = conn.asyncCall(msg, 3000);
    const bool finished = QTest::qWaitFor(
        [&pending]() {
            return pending.isFinished();
        },
        3000);
    Q_UNUSED(finished)
    return pending.reply();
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
    void dbusDropProxyOwnershipDisconnectAndValidation()
    {
        const QDBusConnection sessionBus = QDBusConnection::sessionBus();
        if (!sessionBus.isConnected()) {
            QSKIP("Isolated test D-Bus session bus is not connected");
        }
        if (sessionBus.interface()->isServiceRegistered(Service::Name)) {
            QSKIP("Never replace an already-running placement service on the session bus");
        }

        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        QVERIFY(env.algorithmsStaged);

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 1200, .height = 800, .scale = 1.0}};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

        PlacementControllerOptions opts;
        opts.registerOnSessionBus = true;
        opts.appDirectoryName = QStringLiteral("phosphor-test-drop-proxy-dbus");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        QVERIFY(placement.dbusHost() != nullptr);
        QTRY_VERIFY(sessionBus.interface()->isServiceRegistered(Service::Name));

        QDBusConnection foreignConn =
            QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("drop-proxy-foreign"));
        const auto closeForeign = qScopeGuard([]() {
            QDBusConnection::disconnectFromBus(QStringLiteral("drop-proxy-foreign"));
        });
        QVERIFY(foreignConn.isConnected());

        const QString validProxy =
            makeProxyJson(QRect(0, 0, 100, 40), {{QStringLiteral("cell-1"), QRect(0, 0, 50, 40)}});

        const QString shellConnName = QStringLiteral("drop-proxy-shell");
        {
            const auto closeShell = qScopeGuard([&shellConnName]() {
                QDBusConnection::disconnectFromBus(shellConnName);
            });
            QDBusConnection shellConn = QDBusConnection::connectToBus(QDBusConnection::SessionBus, shellConnName);
            QVERIFY(shellConn.isConnected());

            // Invalid payloads are rejected silently without claiming ownership.
            const QDBusMessage badJson =
                callPlacement(shellConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                              {QStringLiteral("OUT-1"), QStringLiteral("{broken")});
            QCOMPARE(badJson.type(), QDBusMessage::ReplyMessage);
            const QDBusMessage badRect =
                callPlacement(shellConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                              {QStringLiteral("OUT-1"), QStringLiteral(R"({"rect":[0,0,0,0],"cells":[]})")});
            QCOMPARE(badRect.type(), QDBusMessage::ReplyMessage);

            // Shell peer registers a valid drop proxy for OUT-1.
            const QDBusMessage okReg =
                callPlacement(shellConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                              {QStringLiteral("OUT-1"), validProxy});
            QCOMPARE(okReg.type(), QDBusMessage::ReplyMessage);

            // A foreign peer cannot overwrite or unregister the shell peer's proxy.
            const QDBusMessage foreignReg =
                callPlacement(foreignConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                              {QStringLiteral("OUT-1"), validProxy});
            QCOMPARE(foreignReg.type(), QDBusMessage::ErrorMessage);
            QCOMPARE(foreignReg.errorName(), QDBusError::errorString(QDBusError::AccessDenied));

            const QDBusMessage foreignUnreg =
                callPlacement(foreignConn, QString(Service::Interface::WindowDrag),
                              QStringLiteral("unregisterDropProxy"), {QStringLiteral("OUT-1")});
            QCOMPARE(foreignUnreg.type(), QDBusMessage::ErrorMessage);
            QCOMPARE(foreignUnreg.errorName(), QDBusError::errorString(QDBusError::AccessDenied));
        }

        // Disconnecting the shell peer retires its drop proxy automatically so another peer can register.
        QTRY_VERIFY([&]() {
            const QDBusMessage takeOver =
                callPlacement(foreignConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                              {QStringLiteral("OUT-1"), validProxy});
            return takeOver.type() == QDBusMessage::ReplyMessage;
        }());

        const QDBusMessage cleanUnreg = callPlacement(foreignConn, QString(Service::Interface::WindowDrag),
                                                      QStringLiteral("unregisterDropProxy"), {QStringLiteral("OUT-1")});
        QCOMPARE(cleanUnreg.type(), QDBusMessage::ReplyMessage);
    }

    void snappingTilingScrollingDropProxyAndShiftTab()
    {
        const QDBusConnection sessionBus = QDBusConnection::sessionBus();
        if (!sessionBus.isConnected()) {
            QSKIP("Isolated test D-Bus session bus is not connected");
        }
        if (sessionBus.interface()->isServiceRegistered(Service::Name)) {
            QSKIP("Never replace an already-running placement service on the session bus");
        }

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
        opts.registerOnSessionBus = true;
        opts.appDirectoryName = QStringLiteral("phosphor-test-drop-proxy-modes");
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto stopGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        QTRY_VERIFY(sessionBus.interface()->isServiceRegistered(Service::Name));

        QDBusConnection shellConn =
            QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("drop-proxy-modes-shell"));
        const auto closeShell = qScopeGuard([]() {
            QDBusConnection::disconnectFromBus(QStringLiteral("drop-proxy-modes-shell"));
        });
        QVERIFY(shellConn.isConnected());

        auto* rt = placement.runtime();
        QVERIFY(rt != nullptr);
        rt->settings()->setDragActivationTriggers({});

        const QString out1Id = QStringLiteral("OUT-1");
        const QString out2Id = QStringLiteral("OUT-2");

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

        const QString snapProxyJson =
            makeProxyJson(QRect(0, 0, 100, 40), {{zone1, QRect(0, 0, 45, 40)}, {zone2, QRect(55, 0, 45, 40)}});
        QCOMPARE(callPlacement(shellConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                               {out1Id, snapProxyJson})
                     .type(),
                 QDBusMessage::ReplyMessage);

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
        QCOMPARE(callPlacement(shellConn, QString(Service::Interface::WindowDrag),
                               QStringLiteral("unregisterDropProxy"), {out1Id})
                     .type(),
                 QDBusMessage::ReplyMessage);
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

        const QString tileProxyJson =
            makeProxyJson(QRect(0, 0, 100, 40), {{tileFirst, QRect(0, 0, 45, 40)}, {tileSecond, QRect(55, 0, 45, 40)}});
        QCOMPARE(callPlacement(shellConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                               {out1Id, tileProxyJson})
                     .type(),
                 QDBusMessage::ReplyMessage);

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

        QCOMPARE(callPlacement(shellConn, QString(Service::Interface::WindowDrag),
                               QStringLiteral("unregisterDropProxy"), {out1Id})
                     .type(),
                 QDBusMessage::ReplyMessage);
        tileWinB.destroy();
        tileWinA.destroy();
        client.pump(comp, 8);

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
        const QString scrollProxy1 = makeProxyJson(
            QRect(0, 0, 100, 40), {{s1, QRect(0, 0, 30, 40)}, {s2, QRect(35, 0, 30, 40)}, {s3, QRect(70, 0, 30, 40)}});
        QCOMPARE(callPlacement(shellConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                               {out1Id, scrollProxy1})
                     .type(),
                 QDBusMessage::ReplyMessage);

        runDrag(viewS1, s1, QPointF(85.0, 20.0), false, false);
        const QJsonArray afterReorder = readColumns();
        QCOMPARE(afterReorder.size(), 3);
        QCOMPARE(columnWindowIds(afterReorder.at(0).toObject()), QStringList{s2});
        QCOMPARE(columnWindowIds(afterReorder.at(1).toObject()), QStringList{s3});
        QCOMPARE(columnWindowIds(afterReorder.at(2).toObject()), QStringList{s1});
        QCOMPARE(afterReorder.at(2).toObject().value(QStringLiteral("display")).toInt(), 0);

        // Shift-drop (real KEY_LEFTSHIFT held in Compositor) of s1 onto s2 creates a tabbed column.
        const QString scrollProxy2 = makeProxyJson(
            QRect(0, 0, 100, 40), {{s2, QRect(0, 0, 30, 40)}, {s3, QRect(35, 0, 30, 40)}, {s1, QRect(70, 0, 30, 40)}});
        QCOMPARE(callPlacement(shellConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                               {out1Id, scrollProxy2})
                     .type(),
                 QDBusMessage::ReplyMessage);

        runDrag(viewS1, s1, QPointF(15.0, 20.0), true, false);
        const QJsonArray afterShiftTab = readColumns();
        QCOMPARE(afterShiftTab.size(), 2);
        QCOMPARE(afterShiftTab.at(0).toObject().value(QStringLiteral("display")).toInt(), 1);
        const QStringList tabbedIds = columnWindowIds(afterShiftTab.at(0).toObject());
        QCOMPARE(tabbedIds.size(), 2);
        QVERIFY(tabbedIds.contains(s2));
        QVERIFY(tabbedIds.contains(s1));

        // Direct D-Bus Scrolling.moveWindowToColumnAsTab joins s3 into column 0 and rejects invalid targets.
        const QDBusReply<bool> tabOk(callPlacement(shellConn, QString(Service::Interface::Scrolling),
                                                   QStringLiteral("moveWindowToColumnAsTab"), {out1Id, s3, 0}));
        QVERIFY(tabOk.isValid());
        QVERIFY(tabOk.value());
        const QJsonArray afterDbusTab = readColumns();
        QCOMPARE(afterDbusTab.size(), 1);
        QCOMPARE(afterDbusTab.at(0).toObject().value(QStringLiteral("display")).toInt(), 1);
        QCOMPARE(columnWindowIds(afterDbusTab.at(0).toObject()).size(), 3);

        const QDBusReply<bool> sameCol(callPlacement(shellConn, QString(Service::Interface::Scrolling),
                                                     QStringLiteral("moveWindowToColumnAsTab"), {out1Id, s3, 0}));
        QVERIFY(sameCol.isValid());
        QVERIFY(!sameCol.value());

        const QDBusReply<bool> oobCol(callPlacement(shellConn, QString(Service::Interface::Scrolling),
                                                    QStringLiteral("moveWindowToColumnAsTab"), {out1Id, s3, 9}));
        QVERIFY(oobCol.isValid());
        QVERIFY(!oobCol.value());

        const QDBusReply<bool> wrongScreen(callPlacement(shellConn, QString(Service::Interface::Scrolling),
                                                         QStringLiteral("moveWindowToColumnAsTab"), {out2Id, s3, 0}));
        QVERIFY(wrongScreen.isValid());
        QVERIFY(!wrongScreen.value());

        // Shift-drop onto own column cell refuses self-tabbing (does not duplicate or keep s1 tabbed into itself).
        const QString scrollProxy3 = makeProxyJson(QRect(0, 0, 100, 40), {{s1, QRect(0, 0, 100, 40)}});
        QCOMPARE(callPlacement(shellConn, QString(Service::Interface::WindowDrag), QStringLiteral("registerDropProxy"),
                               {out1Id, scrollProxy3})
                     .type(),
                 QDBusMessage::ReplyMessage);
        runDrag(viewS1, s1, QPointF(50.0, 20.0), true, false);
        const QJsonArray afterSelfTab = readColumns();
        QCOMPARE(afterSelfTab.size(), 1);
        QVERIFY(!columnWindowIds(afterSelfTab.at(0).toObject()).contains(s1));

        scrollWin3.destroy();
        scrollWin2.destroy();
        scrollWin1.destroy();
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
