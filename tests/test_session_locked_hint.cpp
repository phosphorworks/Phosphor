// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The logind LockedHint, against a fake logind. The private session bus of ctest stands in for the system bus.

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <session/SessionManager.h>

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusObjectPath>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>

#include <chrono>
#include <memory>
#include <vector>

using namespace Phosphor;

namespace {

const QString kService = QStringLiteral("org.freedesktop.login1");
const QString kManagerPath = QStringLiteral("/org/freedesktop/login1");
const QString kSessionPath = QStringLiteral("/org/freedesktop/login1/session/_37");

class FakeSession final : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.login1.Session")
    Q_PROPERTY(bool LockedHint READ lockedHint)

public:
    [[nodiscard]] bool lockedHint() const
    {
        ++reads;
        return hint;
    }

    bool hint = false;
    mutable int reads = 0;
    /// The values that the compositor set.
    QList<bool> calls;

public Q_SLOTS:
    Q_SCRIPTABLE void SetLockedHint(bool locked)
    {
        hint = locked;
        calls.append(locked);
    }
};

class FakeManager final : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.login1.Manager")

public Q_SLOTS:
    Q_SCRIPTABLE QDBusObjectPath GetSessionByPID(uint)
    {
        return QDBusObjectPath(kSessionPath);
    }
};

/// A compositor and its session manager, with a lock command that only counts.
struct Desktop
{
    Compositor comp;
    std::unique_ptr<SessionManager> session;
    int lockLaunches = 0;
    bool launches = true;

    bool start()
    {
        std::vector<OutputSpec> specs{OutputSpec{.name = "OUT-1", .width = 640, .height = 480}};
        if (!comp.init(std::make_unique<HeadlessBackend>(std::move(specs)))) {
            return false;
        }
        SessionManagerOptions options;
        options.lockCommand = QStringList{QStringLiteral("mock-lock")};
        options.connectLogind = true;
        options.lockRestartDelay = std::chrono::milliseconds(1);
        options.processLauncher = [this](const QStringList&, const QProcessEnvironment&, const QString&) {
            ++lockLaunches;
            return launches;
        };
        session = std::make_unique<SessionManager>(&comp, std::move(options));
        return session->start();
    }

    ~Desktop()
    {
        session.reset();
        comp.shutdown();
    }
};

} // namespace

class TestSessionLockedHint : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_runtimeDir;
    FakeManager m_manager;
    std::unique_ptr<FakeSession> m_session;

    static QDBusConnection logindBus()
    {
        return QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("fake-logind"));
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY2(qEnvironmentVariableIsSet("PHOSPHOR_TEST_PRIVATE_BUS"),
                 "This test needs the private bus that ctest gives it. Run it through ctest.");
        qputenv("DBUS_SYSTEM_BUS_ADDRESS", qgetenv("DBUS_SESSION_BUS_ADDRESS"));
        // The path of a build directory can be too long for the name of a socket.
        qputenv("XDG_RUNTIME_DIR", m_runtimeDir.path().toUtf8());
        QDBusConnection bus = logindBus();
        QVERIFY(bus.isConnected());
        QVERIFY(bus.registerObject(kManagerPath, &m_manager, QDBusConnection::ExportScriptableSlots));
        QVERIFY(bus.registerService(kService));
    }

    void init()
    {
        m_session = std::make_unique<FakeSession>();
        QVERIFY(logindBus().registerObject(kSessionPath, m_session.get(),
                                           QDBusConnection::ExportScriptableSlots
                                               | QDBusConnection::ExportScriptableProperties));
    }

    void cleanup()
    {
        logindBus().unregisterObject(kSessionPath);
        m_session.reset();
    }

    void hintFollowsTheLock()
    {
        Desktop desktop;
        QVERIFY(desktop.start());
        QCOMPARE(desktop.session->statusMap().value(QStringLiteral("fullSession")), QVariant(true));
        QTRY_COMPARE(m_session->reads, 1);
        desktop.comp.setSessionLocked(true);
        QTRY_COMPARE(m_session->calls, QList<bool>({true}));
        desktop.comp.setSessionLocked(false);
        QTRY_COMPARE(m_session->calls, QList<bool>({true, false}));
        QCOMPARE(desktop.lockLaunches, 0);
    }

    /// The lock comes before the answer of logind to the first read.
    void lockBeforeTheFirstRead()
    {
        Desktop desktop;
        QVERIFY(desktop.start());
        desktop.comp.setSessionLocked(true);
        QCOMPARE(m_session->reads, 0);
        QTRY_COMPARE(m_session->calls, QList<bool>({true}));
        QCOMPARE(desktop.lockLaunches, 0);
    }

    /// A compositor that ends while the session is locked leaves the hint. The next one locks the session again.
    void nextCompositorLocksAgain()
    {
        {
            Desktop desktop;
            QVERIFY(desktop.start());
            desktop.comp.setSessionLocked(true);
            QTRY_COMPARE(m_session->calls, QList<bool>({true}));
        }
        m_session->calls.clear();
        m_session->reads = 0;
        Desktop next;
        QVERIFY(next.start());
        // The first starts can fail, because the desktop shell still starts.
        QTRY_VERIFY(next.lockLaunches >= 2);
        // The hint stays set while the lock client starts.
        next.comp.setSessionLocked(true);
        const int launches = next.lockLaunches;
        QTest::qWait(100);
        QCOMPARE(next.lockLaunches, launches);
        next.comp.setSessionLocked(false);
        QTRY_COMPARE(m_session->calls, QList<bool>({false}));
        QVERIFY(!m_session->hint);
    }

    /// No try starts a lock client, so the session stays open, and the hint says so.
    void hintClearsWhenTheLockFailsAtTheStart()
    {
        m_session->hint = true;
        Desktop desktop;
        desktop.launches = false;
        QVERIFY(desktop.start());
        QTRY_COMPARE(m_session->calls, QList<bool>({false}));
        QCOMPARE(desktop.lockLaunches, 1 + SessionManager::MaxLockRestarts);
    }
};

QTEST_GUILESS_MAIN(TestSessionLockedHint)
#include "test_session_locked_hint.moc"
