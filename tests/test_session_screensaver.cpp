// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <session/SessionManager.h>
#include <session/TestSessionBus.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QEventLoop>
#include <QList>
#include <QMap>
#include <QObject>
#include <QScopeGuard>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QVariant>
#include <QXmlStreamReader>

#include <sys/stat.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

using namespace Phosphor;

namespace {

const QString kService = QStringLiteral("org.freedesktop.ScreenSaver");
const QString kInterface = QStringLiteral("org.freedesktop.ScreenSaver");
const QString kPrimaryPath = QStringLiteral("/org/freedesktop/ScreenSaver");
const QString kAliasPath = QStringLiteral("/ScreenSaver");

QDBusMessage callAsync(QDBusConnection& conn, const QString& path, const QString& interface, const QString& method,
                       const QVariantList& args = {})
{
    QDBusMessage msg = QDBusMessage::createMethodCall(kService, path, interface, method);
    if (!args.isEmpty()) {
        msg.setArguments(args);
    }
    QDBusPendingCall pending = conn.asyncCall(msg, 5000);
    QDBusPendingCallWatcher watcher(pending);
    QEventLoop loop;
    QObject::connect(&watcher, &QDBusPendingCallWatcher::finished, &loop, &QEventLoop::quit);
    if (!watcher.isFinished()) {
        loop.exec();
    }
    return pending.reply();
}

struct ParsedMember
{
    QStringList inTypes;
    QStringList outTypes;
};

struct ParsedInterface
{
    bool found = false;
    QMap<QString, ParsedMember> methods;
    QMap<QString, QStringList> signalsMap;
};

ParsedInterface parseScreenSaverIntrospection(const QString& xml)
{
    ParsedInterface result;
    QXmlStreamReader reader(xml);
    bool inTargetInterface = false;
    QString currentMethod;
    QString currentSignal;

    while (!reader.atEnd()) {
        const auto token = reader.readNext();
        if (token == QXmlStreamReader::StartElement) {
            const QStringView name = reader.name();
            if (name == QLatin1String("interface")) {
                inTargetInterface = (reader.attributes().value(QLatin1String("name")) == kInterface);
                if (inTargetInterface) {
                    result.found = true;
                }
            } else if (inTargetInterface && name == QLatin1String("method")) {
                currentMethod = reader.attributes().value(QLatin1String("name")).toString();
                result.methods.insert(currentMethod, ParsedMember{});
            } else if (inTargetInterface && name == QLatin1String("signal")) {
                currentSignal = reader.attributes().value(QLatin1String("name")).toString();
                result.signalsMap.insert(currentSignal, QStringList{});
            } else if (inTargetInterface && name == QLatin1String("arg")) {
                const QString type = reader.attributes().value(QLatin1String("type")).toString();
                const QString dir = reader.attributes().value(QLatin1String("direction")).toString();
                if (!currentMethod.isEmpty()) {
                    if (dir == QLatin1String("out")) {
                        result.methods[currentMethod].outTypes.append(type);
                    } else {
                        result.methods[currentMethod].inTypes.append(type);
                    }
                } else if (!currentSignal.isEmpty()) {
                    result.signalsMap[currentSignal].append(type);
                }
            }
        } else if (token == QXmlStreamReader::EndElement) {
            const QStringView name = reader.name();
            if (name == QLatin1String("interface")) {
                inTargetInterface = false;
            } else if (name == QLatin1String("method")) {
                currentMethod.clear();
            } else if (name == QLatin1String("signal")) {
                currentSignal.clear();
            }
        }
    }
    return result;
}

OutputSpec makeOutputSpec(std::int32_t w, std::int32_t h)
{
    OutputSpec os;
    os.width = w;
    os.height = h;
    os.scale = 1.0;
    return os;
}

class SignalRecorder : public QObject
{
    Q_OBJECT

public:
    explicit SignalRecorder(QObject* parent = nullptr)
        : QObject(parent)
    {
    }

    QList<bool> values;

public Q_SLOTS:
    void onActiveChanged(bool active)
    {
        values.append(active);
    }
};

} // namespace

class TestSessionScreenSaver : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        const QString address = qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS");
        const bool markedPrivate = qEnvironmentVariable("PHOSPHOR_TEST_PRIVATE_BUS") == QLatin1String("1");
        const bool verifiedPrivate =
            classifyTestSessionBus(address, userSessionBusPaths(), address) == TestSessionBusVerdict::Private;
        if (!markedPrivate || !verifiedPrivate) {
            QFAIL("test_session_screensaver requires an isolated private session bus (PHOSPHOR_TEST_PRIVATE_BUS=1)");
        }
        QVERIFY2(QDBusConnection::sessionBus().isConnected(), "Private session bus is not connected");
        QVERIFY(m_runtimeDir.isValid());
        ::chmod(m_runtimeDir.path().toUtf8().constData(), 0700);
        m_prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", m_runtimeDir.path().toUtf8());
    }

    void cleanupTestCase()
    {
        if (m_prevRuntimeDir.isEmpty()) {
            qunsetenv("XDG_RUNTIME_DIR");
        } else {
            qputenv("XDG_RUNTIME_DIR", m_prevRuntimeDir);
        }
    }

    void testIntrospectionAndSignaturesOnBothPaths()
    {
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(800, 600)})));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        SessionManagerOptions opts;
        opts.enableScreenSaverBridge = true;
        opts.lockCommand = QStringList{QStringLiteral("mock-lock")};
        opts.processLauncher = [](const QStringList&, const QProcessEnvironment&, const QString&) {
            return true;
        };

        SessionManager mgr(&comp, std::move(opts));
        QVERIFY(mgr.start());
        auto sessGuard = qScopeGuard([&mgr]() {
            mgr.stop();
        });

        QDBusConnection client =
            QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("ss-introspect-client"));
        auto clientGuard = qScopeGuard([]() {
            QDBusConnection::disconnectFromBus(QStringLiteral("ss-introspect-client"));
        });
        QVERIFY(client.isConnected());

        for (const QString& path : {kPrimaryPath, kAliasPath}) {
            const QDBusMessage reply = callAsync(client, path, QStringLiteral("org.freedesktop.DBus.Introspectable"),
                                                 QStringLiteral("Introspect"));
            QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
            QCOMPARE(reply.arguments().size(), 1);

            const ParsedInterface parsed = parseScreenSaverIntrospection(reply.arguments().at(0).toString());
            QVERIFY2(parsed.found, qPrintable(QStringLiteral("org.freedesktop.ScreenSaver missing on ") + path));

            QVERIFY(parsed.methods.contains(QStringLiteral("Inhibit")));
            QCOMPARE(parsed.methods.value(QStringLiteral("Inhibit")).inTypes,
                     (QStringList{QStringLiteral("s"), QStringLiteral("s")}));
            QCOMPARE(parsed.methods.value(QStringLiteral("Inhibit")).outTypes, (QStringList{QStringLiteral("u")}));

            QVERIFY(parsed.methods.contains(QStringLiteral("UnInhibit")));
            QCOMPARE(parsed.methods.value(QStringLiteral("UnInhibit")).inTypes, (QStringList{QStringLiteral("u")}));
            QVERIFY(parsed.methods.value(QStringLiteral("UnInhibit")).outTypes.isEmpty());

            QVERIFY(parsed.methods.contains(QStringLiteral("Throttle")));
            QCOMPARE(parsed.methods.value(QStringLiteral("Throttle")).inTypes,
                     (QStringList{QStringLiteral("s"), QStringLiteral("s")}));
            QCOMPARE(parsed.methods.value(QStringLiteral("Throttle")).outTypes, (QStringList{QStringLiteral("u")}));

            QVERIFY(parsed.methods.contains(QStringLiteral("UnThrottle")));
            QCOMPARE(parsed.methods.value(QStringLiteral("UnThrottle")).inTypes, (QStringList{QStringLiteral("u")}));
            QVERIFY(parsed.methods.value(QStringLiteral("UnThrottle")).outTypes.isEmpty());

            QVERIFY(parsed.methods.contains(QStringLiteral("Lock")));
            QVERIFY(parsed.methods.value(QStringLiteral("Lock")).inTypes.isEmpty());
            QVERIFY(parsed.methods.value(QStringLiteral("Lock")).outTypes.isEmpty());

            QVERIFY(parsed.methods.contains(QStringLiteral("SimulateUserActivity")));
            QVERIFY(parsed.methods.value(QStringLiteral("SimulateUserActivity")).inTypes.isEmpty());
            QVERIFY(parsed.methods.value(QStringLiteral("SimulateUserActivity")).outTypes.isEmpty());

            QVERIFY(parsed.methods.contains(QStringLiteral("GetActive")));
            QVERIFY(parsed.methods.value(QStringLiteral("GetActive")).inTypes.isEmpty());
            QCOMPARE(parsed.methods.value(QStringLiteral("GetActive")).outTypes, (QStringList{QStringLiteral("b")}));

            QVERIFY(parsed.methods.contains(QStringLiteral("GetActiveTime")));
            QVERIFY(parsed.methods.value(QStringLiteral("GetActiveTime")).inTypes.isEmpty());
            QCOMPARE(parsed.methods.value(QStringLiteral("GetActiveTime")).outTypes,
                     (QStringList{QStringLiteral("u")}));

            QVERIFY(parsed.methods.contains(QStringLiteral("GetSessionIdleTime")));
            QVERIFY(parsed.methods.value(QStringLiteral("GetSessionIdleTime")).inTypes.isEmpty());
            QCOMPARE(parsed.methods.value(QStringLiteral("GetSessionIdleTime")).outTypes,
                     (QStringList{QStringLiteral("u")}));

            QVERIFY(parsed.methods.contains(QStringLiteral("SetActive")));
            QCOMPARE(parsed.methods.value(QStringLiteral("SetActive")).inTypes, (QStringList{QStringLiteral("b")}));
            QCOMPARE(parsed.methods.value(QStringLiteral("SetActive")).outTypes, (QStringList{QStringLiteral("b")}));

            QVERIFY(parsed.signalsMap.contains(QStringLiteral("ActiveChanged")));
            QCOMPARE(parsed.signalsMap.value(QStringLiteral("ActiveChanged")), (QStringList{QStringLiteral("b")}));
        }
    }

    void testMethodsSignalsAndPeerDisconnectCleanup()
    {
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(800, 600)})));
        auto compGuard = qScopeGuard([&comp]() {
            comp.setClockOverrideNs(std::nullopt);
            comp.shutdown();
        });

        const std::uint64_t t0 = 50'000'000'000ULL;
        comp.setClockOverrideNs(t0);
        comp.notifyUserActivity();

        int lockLaunchCount = 0;
        SessionManagerOptions opts;
        opts.enableScreenSaverBridge = true;
        opts.lockCommand = QStringList{QStringLiteral("mock-lock")};
        opts.idleLockTimeoutSec = 0;
        opts.idleDpmsTimeoutSec = 0;
        opts.processLauncher = [&](const QStringList& args, const QProcessEnvironment&, const QString&) {
            if (!args.isEmpty() && args.first() == QLatin1String("mock-lock")) {
                ++lockLaunchCount;
            }
            return true;
        };

        SessionManager mgr(&comp, std::move(opts));
        QVERIFY(mgr.start());
        auto sessGuard = qScopeGuard([&mgr]() {
            mgr.stop();
        });

        QDBusConnection peerA = QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("ss-peer-a"));
        QDBusConnection peerB = QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("ss-peer-b"));
        auto disconnectPeers = qScopeGuard([]() {
            QDBusConnection::disconnectFromBus(QStringLiteral("ss-peer-a"));
            QDBusConnection::disconnectFromBus(QStringLiteral("ss-peer-b"));
        });
        QVERIFY(peerA.isConnected());
        QVERIFY(peerB.isConnected());

        SignalRecorder primarySignals;
        SignalRecorder aliasSignals;
        QVERIFY(peerB.connect(kService, kPrimaryPath, kInterface, QStringLiteral("ActiveChanged"), &primarySignals,
                              SLOT(onActiveChanged(bool))));
        QVERIFY(peerB.connect(kService, kAliasPath, kInterface, QStringLiteral("ActiveChanged"), &aliasSignals,
                              SLOT(onActiveChanged(bool))));

        // 1. GetActive / GetActiveTime / GetSessionIdleTime + SimulateUserActivity.
        QDBusMessage reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("GetActive"));
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).toBool(), false);

        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("GetActiveTime"));
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).value<quint32>(), quint32{0});

        comp.setClockOverrideNs(t0 + 9'200'000'000ULL);
        reply = callAsync(peerB, kAliasPath, kInterface, QStringLiteral("GetSessionIdleTime"));
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).value<quint32>(), quint32{9});

        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("SimulateUserActivity"));
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);

        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("GetSessionIdleTime"));
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).value<quint32>(), quint32{0});

        // 2. Lock() and SetActive(true) / SetActive(false) security + ActiveChanged signals.
        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("Lock"));
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(lockLaunchCount, 1);

        reply = callAsync(peerB, kAliasPath, kInterface, QStringLiteral("SetActive"), {true});
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).toBool(), true);
        QCOMPARE(lockLaunchCount, 2);

        const std::uint64_t lockT = t0 + 15'000'000'000ULL;
        comp.setClockOverrideNs(lockT);
        comp.setSessionLocked(true);

        QTRY_COMPARE_WITH_TIMEOUT(primarySignals.values.size(), 1, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(aliasSignals.values.size(), 1, 2000);
        QCOMPARE(primarySignals.values.at(0), true);
        QCOMPARE(aliasSignals.values.at(0), true);

        // Redundant lock notification must not emit a duplicate ActiveChanged signal.
        mgr.handleSessionLockedChanged(true);
        QTest::qWait(50);
        QCOMPARE(primarySignals.values.size(), 1);
        QCOMPARE(aliasSignals.values.size(), 1);

        reply = callAsync(peerB, kAliasPath, kInterface, QStringLiteral("GetActive"));
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).toBool(), true);

        comp.setClockOverrideNs(lockT + 6'400'000'000ULL);
        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("GetActiveTime"));
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).value<quint32>(), quint32{6});

        // Security: SetActive(false) over D-Bus must NOT unlock an active session lock.
        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("SetActive"), {false});
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).toBool(), false);
        QVERIFY(comp.isSessionLocked());

        // Unlock -> emits ActiveChanged(false) on both paths and resets GetActiveTime to 0.
        comp.setSessionLocked(false);
        QTRY_COMPARE_WITH_TIMEOUT(primarySignals.values.size(), 2, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(aliasSignals.values.size(), 2, 2000);
        QCOMPARE(primarySignals.values.at(1), false);
        QCOMPARE(aliasSignals.values.at(1), false);

        reply = callAsync(peerB, kAliasPath, kInterface, QStringLiteral("GetActiveTime"));
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).value<quint32>(), quint32{0});

        // SetActive(false) when already unlocked returns true.
        reply = callAsync(peerB, kAliasPath, kInterface, QStringLiteral("SetActive"), {false});
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(reply.arguments().value(0).toBool(), true);

        // 3. Inhibit + Throttle on peerA, cross-peer rejection from peerB, and automatic
        //    QDBusServiceWatcher cleanup when peerA disconnects.
        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("Inhibit"),
                          {QStringLiteral("player"), QStringLiteral("Video")});
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        const quint32 inh1 = reply.arguments().value(0).value<quint32>();
        QVERIFY(inh1 != 0);
        QCOMPARE(mgr.screenSaverInhibitCount(), 1u);

        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("Throttle"),
                          {QStringLiteral("backup"), QStringLiteral("Backup")});
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        const quint32 thr1 = reply.arguments().value(0).value<quint32>();
        QVERIFY(thr1 != 0);
        QCOMPARE(mgr.screenSaverThrottleCount(), 1u);

        // Removing peerA's inhibit must keep watching peerA while its throttle is still held.
        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("UnInhibit"), {inh1});
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(mgr.screenSaverInhibitCount(), 0u);
        QCOMPARE(mgr.screenSaverThrottleCount(), 1u);

        // Re-add an inhibit on peerA as well, then test cross-peer UnThrottle rejection from peerB.
        reply = callAsync(peerA, kPrimaryPath, kInterface, QStringLiteral("Inhibit"),
                          {QStringLiteral("player"), QStringLiteral("Video 2")});
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QVERIFY(reply.arguments().value(0).value<quint32>() != 0);
        QCOMPARE(mgr.screenSaverInhibitCount(), 1u);

        reply = callAsync(peerB, kAliasPath, kInterface, QStringLiteral("UnThrottle"), {thr1});
        QCOMPARE(reply.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(mgr.screenSaverThrottleCount(), 1u);

        // Disconnecting peerA closes its D-Bus socket and cleans up BOTH its active inhibit and its active throttle
        // via QDBusServiceWatcher.
        peerA = QDBusConnection(QString());
        QDBusConnection::disconnectFromBus(QStringLiteral("ss-peer-a"));
        QTRY_COMPARE_WITH_TIMEOUT(mgr.screenSaverInhibitCount(), 0u, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(mgr.screenSaverThrottleCount(), 0u, 2000);
        QVERIFY(!comp.idle().isInhibited());
    }

private:
    QTemporaryDir m_runtimeDir;
    QByteArray m_prevRuntimeDir;
};

QTEST_GUILESS_MAIN(TestSessionScreenSaver)

#include "test_session_screensaver.moc"
