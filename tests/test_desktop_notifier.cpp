// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <session/DesktopNotifier.h>
#include <session/TestSessionBus.h>

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusServiceWatcher>
#include <QDBusVirtualObject>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QStringList>
#include <QTest>

#include <utility>

using namespace Phosphor;

namespace DesktopNotifierTest {

const QString kService = QStringLiteral("org.freedesktop.Notifications");
const QString kPath = QStringLiteral("/org/freedesktop/Notifications");

/// The notification server of the test. It has a connection of its own, as another program has.
class Server : public QDBusVirtualObject
{
public:
    explicit Server(const QString& connection = QStringLiteral("notification-server"))
        : m_connection(connection)
    {
    }

    ~Server() override
    {
        leave();
    }

    bool start()
    {
        QDBusConnection bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, m_connection);
        return bus.registerVirtualObject(kPath, this)
            && bus.interface()->registerService(kService, QDBusConnectionInterface::ReplaceExistingService,
                                                QDBusConnectionInterface::AllowReplacement)
            == QDBusConnectionInterface::ServiceRegistered;
    }

    /// Starts it and waits until this program knows it.
    bool startAndWait()
    {
        QDBusServiceWatcher watcher(kService, QDBusConnection::sessionBus(), QDBusServiceWatcher::WatchForOwnerChange);
        QSignalSpy came(&watcher, &QDBusServiceWatcher::serviceOwnerChanged);
        if (!start() || !(came.count() > 0 || came.wait())) {
            return false;
        }
        QTest::qWait(50);
        return true;
    }

    bool stop()
    {
        QDBusConnection bus(m_connection);
        bus.unregisterObject(kPath);
        return bus.unregisterService(kService);
    }

    /// Ends the connection, as a program that crashes does.
    void leave()
    {
        QDBusConnection::disconnectFromBus(m_connection);
    }

    QString introspect(const QString&) const override
    {
        return {};
    }

    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override
    {
        if (message.member() == QLatin1String("GetCapabilities")) {
            ++asked;
            if (!hasCapabilities) {
                return connection.send(message.createErrorReply(QDBusError::UnknownMethod, QStringLiteral("Unknown")));
            }
            if (isSilent) {
                message.setDelayedReply(true);
                return true;
            }
            if (!isReady) {
                return connection.send(message.createErrorReply(QDBusError::UnknownObject, QStringLiteral("Not yet")));
            }
            return connection.send(message.createReply(QVariant(capabilities)));
        }
        if (message.member() != QLatin1String("Notify") || message.signature() != QLatin1String("susssasa{sv}i")) {
            return false;
        }
        if (notifyFailures > 0) {
            --notifyFailures;
            return connection.send(message.createErrorReply(QDBusError::UnknownObject, QStringLiteral("Not yet")));
        }
        if (!notifyError.isEmpty()) {
            return connection.send(message.createErrorReply(std::exchange(notifyError, {}), QStringLiteral("Not now")));
        }
        const QVariantList args = message.arguments();
        shown.append(args.at(3).toString() + QLatin1String(" | ") + args.at(4).toString());
        return connection.send(message.createReply(QVariant::fromValue(uint(shown.size()))));
    }

    QStringList capabilities{QStringLiteral("body")};
    QStringList shown;
    int asked = 0;
    bool isSilent = false;
    bool isReady = true;
    bool hasCapabilities = true;
    QString notifyError; ///< The error of the next Notify.
    int notifyFailures = 0; ///< So many calls of Notify come before the object is there.

private:
    QString m_connection;
};

} // namespace DesktopNotifierTest

using namespace DesktopNotifierTest;

class TestDesktopNotifier : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        // Never the bus of the user.
        const QString address = qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS");
        if (qEnvironmentVariable("PHOSPHOR_TEST_PRIVATE_BUS") != QLatin1String("1")
            || classifyTestSessionBus(address, userSessionBusPaths(), address) != TestSessionBusVerdict::Private) {
            QFAIL("test_desktop_notifier needs the private session bus that ctest gives it. Install dbus-run-session.");
        }
        QVERIFY(QDBusConnection::sessionBus().isConnected());
    }

    void theServerGetsPlainText()
    {
        Server server;
        QVERIFY(server.start());
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("a.json: <b> & \"c\""));
        QTRY_COMPARE(server.shown, QStringList{QStringLiteral("Mistake | a.json: <b> & \"c\"")});

        // This server knows markup, so it must not read the text as such.
        server.shown.clear();
        server.capabilities.append(QStringLiteral("body-markup"));
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("a.json: <b> & \"c\""));
        QTRY_COMPARE(server.shown, QStringList{QStringLiteral("Mistake | a.json: &lt;b&gt; &amp; \"c\"")});
    }

    void aHeldMessageWaitsForTheRelease()
    {
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("before"));
        QTest::qWait(200);
        notifier.setHeld(true);
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("held"));
        Server server;
        QVERIFY(server.start());
        QTest::qWait(300);
        QCOMPARE(server.shown, QStringList());
        const QStringList both{QStringLiteral("Mistake | before"), QStringLiteral("Mistake | held")};
        notifier.setHeld(false);
        QTRY_COMPARE(server.shown, both);

        // The hold comes while the server still answers what it knows.
        server.shown.clear();
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("late"));
        notifier.setHeld(true);
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("later"));
        QTest::qWait(300);
        QCOMPARE(server.shown, QStringList());
        notifier.setHeld(false);
        const QStringList inOrder{QStringLiteral("Mistake | late"), QStringLiteral("Mistake | later")};
        QTRY_COMPARE(server.shown, inOrder);
        QTest::qWait(200);
        QCOMPARE(server.shown.size(), 2);
    }

    void aServerThatEndsLosesNoMessage()
    {
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        const QStringList both{QStringLiteral("Mistake | first"), QStringLiteral("Mistake | second")};
        {
            // It ends while it owes an answer.
            Server silent(QStringLiteral("silent-server"));
            silent.isSilent = true;
            QVERIFY(silent.start());
            notifier.show(QStringLiteral("Mistake"), QStringLiteral("first"));
            notifier.show(QStringLiteral("Mistake"), QStringLiteral("second"));
            QTRY_COMPARE(silent.asked, 1);
        }
        Server server;
        QVERIFY(server.start());
        QTRY_COMPARE(server.shown, both);
    }

    void aServerThatIsGoneBeforeTheMessageLosesNone()
    {
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        const QStringList both{QStringLiteral("Mistake | first"), QStringLiteral("Mistake | second")};
        Server server;
        QVERIFY(server.startAndWait());
        server.notifyError = QStringLiteral("org.freedesktop.DBus.Error.NameHasNoOwner");
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("first"));
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("second"));
        QTRY_VERIFY(server.notifyError.isEmpty());
        QTest::qWait(200);
        QCOMPARE(server.shown, QStringList());

        // Another server takes the name from this one, so the name is never free.
        Server next(QStringLiteral("next-server"));
        QVERIFY(next.start());
        QTRY_COMPARE(next.shown, both);
        QCOMPARE(server.shown, QStringList());
    }

    void aServerThatIsNotReadyGetsTheMessageLater()
    {
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        Server server;
        QVERIFY(server.startAndWait());
        server.isReady = false;
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("a"));
        // After 1 s and after 2 s more.
        QElapsedTimer time;
        time.start();
        QTRY_VERIFY_WITH_TIMEOUT(server.asked >= 3, 15000);
        QVERIFY2(time.elapsed() >= 2500, qPrintable(QString::number(time.elapsed())));
        QCOMPARE(server.shown, QStringList());
        server.isReady = true;
        QTRY_COMPARE_WITH_TIMEOUT(server.shown, QStringList{QStringLiteral("Mistake | a")}, 15000);

        // The same server fails one more time. The next try comes after 1 s again, and not after 8 s.
        server.asked = 0;
        server.isReady = false;
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("b"));
        QTRY_COMPARE(server.asked, 1);
        server.isReady = true;
        const QStringList both{QStringLiteral("Mistake | a"), QStringLiteral("Mistake | b")};
        QTRY_COMPARE_WITH_TIMEOUT(server.shown, both, 5000);
    }

    void aServerThatIsNotReadyForTheMessageGetsItLater_data()
    {
        QTest::addColumn<QString>("error");
        QTest::newRow("object") << QStringLiteral("org.freedesktop.DBus.Error.UnknownObject");
        QTest::newRow("method") << QStringLiteral("org.freedesktop.DBus.Error.UnknownMethod");
    }

    void aServerThatIsNotReadyForTheMessageGetsItLater()
    {
        QFETCH(const QString, error);
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        Server server;
        QVERIFY(server.startAndWait());
        server.notifyError = error;
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("a"));
        QTRY_VERIFY(server.notifyError.isEmpty());
        QCOMPARE(server.shown, QStringList());
        QTRY_COMPARE_WITH_TIMEOUT(server.shown, QStringList{QStringLiteral("Mistake | a")}, 5000);
    }

    /// The server tells what it knows each time, but it does not take the message.
    void theTimeBetweenTheTriesGrows()
    {
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        Server server;
        QVERIFY(server.startAndWait());
        server.notifyFailures = 2;
        QTest::ignoreMessage(QtWarningMsg, "The notification server is not ready: \"Not yet\"");
        QTest::failOnWarning();
        QElapsedTimer time;
        time.start();
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("a"));
        QTRY_COMPARE(server.notifyFailures, 1);
        // A new message does not change the time of the next try.
        for (int i = 0; i < 3; ++i) {
            notifier.show(QStringLiteral("Mistake"), QString::number(i));
        }
        QTest::qWait(200);
        QCOMPARE(server.asked, 1);
        QTRY_COMPARE_WITH_TIMEOUT(server.shown.size(), 4, 15000);
        QVERIFY2(time.elapsed() >= 2500, qPrintable(QString::number(time.elapsed())));
        QCOMPARE(server.shown.first(), QStringLiteral("Mistake | a"));
    }

    void noTryComesDuringAHold()
    {
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        Server server;
        QVERIFY(server.startAndWait());
        server.notifyFailures = 1;
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("a"));
        QTRY_COMPARE(server.notifyFailures, 0);
        notifier.setHeld(true);
        QTest::qWait(1500);
        QCOMPARE(server.shown, QStringList());
        notifier.setHeld(false);
        QTRY_COMPARE(server.shown, QStringList{QStringLiteral("Mistake | a")});
    }

    void aServerThatDoesNotTellWhatItKnowsGetsTheMessage()
    {
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        Server server;
        QVERIFY(server.startAndWait());
        server.hasCapabilities = false;
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("a <b>"));
        QTRY_COMPARE(server.shown, QStringList{QStringLiteral("Mistake | a <b>")});
        QCOMPARE(server.asked, 1);
    }

    void aMessageWaitsForTheServer()
    {
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        for (int i = 0; i <= DesktopNotifier::MaxWaiting; ++i) {
            notifier.show(QStringLiteral("Mistake"), QString::number(i));
        }
        QTest::qWait(200);
        Server server;
        QVERIFY(server.start());
        QTRY_COMPARE(server.shown.size(), DesktopNotifier::MaxWaiting);
        QCOMPARE(server.shown.first(), QStringLiteral("Mistake | 1"));
        QCOMPARE(server.shown.last(), QStringLiteral("Mistake | 8"));

        // The server ends, and another one comes. It gets only the new message.
        QVERIFY(server.stop());
        server.shown.clear();
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("new"));
        QTest::qWait(200);
        QVERIFY(server.start());
        QTRY_COMPARE(server.shown, QStringList{QStringLiteral("Mistake | new")});
        QTest::qWait(200);
        QCOMPARE(server.shown.size(), 1);
    }

    void aServerThatComesAtTheSameTimeGetsTheMessage()
    {
        DesktopNotifier notifier(QDBusConnection::sessionBus());
        Server server;
        // The answer that there is no server and the news of the server both wait for the event loop.
        notifier.show(QStringLiteral("Mistake"), QStringLiteral("early"));
        QVERIFY(server.start());
        QTRY_COMPARE(server.shown, QStringList{QStringLiteral("Mistake | early")});
        QTest::qWait(200);
        QCOMPARE(server.shown.size(), 1);
    }
};

QTEST_GUILESS_MAIN(TestDesktopNotifier)

#include "test_desktop_notifier.moc"
