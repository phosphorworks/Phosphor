// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The bridge to a screen reader, against a fake accessibility bus. The private session bus of ctest stands in for the
// session bus and for the accessibility bus.

#include <qpa/PhosphorPlatformIntegration.h>

#include <QAccessible>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusObjectPath>
#include <QDBusVariant>
#include <QDBusVirtualObject>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QTest>
#include <QThread>
#include <QTimer>
#include <QtPlugin>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

const QString kBusService = QStringLiteral("org.a11y.Bus");
const QString kRegistryService = QStringLiteral("org.a11y.atspi.Registry");
const QString kFakeName = QStringLiteral("fake-accessibility");
const QString kFakeRegistryName = QStringLiteral("fake-accessibility-registry");

/// A wait for the registry of the test bus lasts 8 seconds.
constexpr qint64 kStopMs = 5000;

/// The launcher of the accessibility bus and its registry. They answer in a thread of their own, as other programs do.
class FakeBus final : public QDBusVirtualObject
{
public:
    std::atomic<bool> screenReader{false};
    std::atomic<bool> registryAnswers{true};
    std::atomic<bool> registryFails{false};
    std::atomic<bool> statusAnswers{true};
    std::atomic<int> statusCalls{0};
    std::atomic<int> addressCalls{0};
    std::atomic<int> registryCalls{0};
    std::atomic<int> listenerCalls{0};

    [[nodiscard]] QString introspect(const QString&) const override
    {
        return {};
    }

    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override
    {
        const QString member = message.member();
        if (member == QLatin1String("GetAddress")) {
            ++addressCalls;
            return connection.send(message.createReply(qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS")));
        }
        if (member == QLatin1String("GetAll")) {
            const QVariantMap status{{QStringLiteral("ScreenReaderEnabled"), screenReader.load()},
                                     {QStringLiteral("IsEnabled"), false}};
            const QDBusMessage answer = message.createReply(status);
            const bool answers = statusAnswers;
            if (!answers) {
                const std::scoped_lock lock(m_mutex);
                m_heldStatus = answer;
            }
            // After the status is read and held, because a test changes both when it sees the call.
            ++statusCalls;
            return !answers || connection.send(answer);
        }
        if (member == QLatin1String("GetRegisteredEvents")) {
            ++listenerCalls;
        }
        if (member != QLatin1String("Get")) {
            return false;
        }
        const QString property = message.arguments().value(1).toString();
        if (property == QLatin1String("ChildCount")) {
            const bool fails = registryFails;
            const bool answers = registryAnswers;
            if (!fails && !answers) {
                // As from a program that did not start yet.
                const std::scoped_lock lock(m_mutex);
                m_held = message;
            }
            // After the call is held, because a test asks for its answer when it sees the call.
            ++registryCalls;
            if (fails) {
                return connection.send(message.createErrorReply(QDBusError::Failed, QStringLiteral("not ready")));
            }
            return !answers || connection.send(message.createReply(asVariant(0)));
        }
        return connection.send(
            message.createReply(asVariant(property == QLatin1String("ScreenReaderEnabled") && screenReader.load())));
    }

    /// Answers the call that got no answer before.
    bool answerNow()
    {
        const std::scoped_lock lock(m_mutex);
        registryAnswers = true;
        return m_held && QDBusConnection(kFakeRegistryName).send(m_held->createReply(asVariant(0)));
    }

    /// Sends the status that it held, with the values of the time of the call.
    bool sendHeldStatus()
    {
        const std::scoped_lock lock(m_mutex);
        return m_heldStatus && QDBusConnection(kFakeName).send(*m_heldStatus);
    }

private:
    std::mutex m_mutex;
    std::optional<QDBusMessage> m_held;
    std::optional<QDBusMessage> m_heldStatus;

    static QVariant asVariant(const QVariant& value)
    {
        return QVariant::fromValue(QDBusVariant(value));
    }
};

} // namespace

class TestAccessibilityBridge : public QObject
{
    Q_OBJECT

private:
    QThread m_thread;
    std::unique_ptr<FakeBus> m_fake;

    /// Registers the fake on @p connection in the thread of the fake. Qt makes a child for the object there, and the
    /// child would have no parent in any other thread.
    bool registerFake(QDBusConnection connection)
    {
        bool registered = false;
        QMetaObject::invokeMethod(
            m_fake.get(),
            [&] {
                registered = connection.registerVirtualObject(QStringLiteral("/org/a11y"), m_fake.get(),
                                                              QDBusConnection::SubPath);
            },
            Qt::BlockingQueuedConnection);
        return registered;
    }

    void publish()
    {
        QDBusConnection bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, kFakeName);
        QVERIFY(registerFake(bus));
        publishRegistry();
        QVERIFY(bus.registerService(kBusService));
    }

    /// The registry is a program of its own.
    void publishRegistry()
    {
        QDBusConnection registry = QDBusConnection::connectToBus(QDBusConnection::SessionBus, kFakeRegistryName);
        QVERIFY(registerFake(registry));
        QVERIFY(registry.registerService(kRegistryService));
    }

    void setScreenReader(bool isOn)
    {
        m_fake->screenReader = isOn;
        QDBusMessage changed = QDBusMessage::createSignal(QStringLiteral("/org/a11y/bus"),
                                                          QStringLiteral("org.freedesktop.DBus.Properties"),
                                                          QStringLiteral("PropertiesChanged"));
        changed << QStringLiteral("org.a11y.Status") << QVariantMap{{QStringLiteral("ScreenReaderEnabled"), isOn}}
                << QStringList{};
        QVERIFY(QDBusConnection(kFakeName).send(changed));
    }

    /// The longest time without a turn of the event loop while @p work runs.
    template<typename Work>
    qint64 longestFrame(Work&& work)
    {
        QElapsedTimer last;
        qint64 longestMs = 0;
        QTimer frame;
        connect(&frame, &QTimer::timeout, this, [&] {
            longestMs = std::max(longestMs, last.restart());
        });
        last.start();
        frame.start(5);
        work();
        return std::max(longestMs, last.elapsed());
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY2(qEnvironmentVariableIsSet("PHOSPHOR_TEST_PRIVATE_BUS"),
                 "This test needs the private bus that ctest gives it. Run it through ctest.");
        QVERIFY(QDBusConnection::sessionBus().isConnected());
        QVERIFY(PhosphorPlatformIntegration::instance());
        (void)QFile::remove(qEnvironmentVariable("PHOSPHOR_TEST_BUS_STARTED"));
        m_thread.start();
    }

    void init()
    {
        m_fake = std::make_unique<FakeBus>();
        m_fake->moveToThread(&m_thread);
    }

    void cleanup()
    {
        PhosphorPlatformIntegration::instance()->stopAccessibility();
        QDBusConnection::disconnectFromBus(kFakeRegistryName);
        QDBusConnection::disconnectFromBus(kFakeName);
        QThread* const home = thread();
        QMetaObject::invokeMethod(
            m_fake.get(),
            [this, home] {
                m_fake->moveToThread(home);
            },
            Qt::BlockingQueuedConnection);
        m_fake.reset();
    }

    void cleanupTestCase()
    {
        m_thread.quit();
        m_thread.wait();
    }

    /// Phosphor does not start the accessibility bus, and it waits for a program that does.
    void staysOffWithoutTheBus()
    {
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
        QTest::qWait(100);
        QVERIFY(!QAccessible::isActive());
        QVERIFY(!QFile::exists(qEnvironmentVariable("PHOSPHOR_TEST_BUS_STARTED")));

        m_fake->screenReader = true;
        publish();
        QTRY_VERIFY(QAccessible::isActive());
        QVERIFY(!QFile::exists(qEnvironmentVariable("PHOSPHOR_TEST_BUS_STARTED")));

        // The bus of this test can start the service, so the checks above can fail.
        PhosphorPlatformIntegration::instance()->stopAccessibility();
        QVERIFY(QDBusConnection(kFakeName).unregisterService(kBusService));
        const QDBusPendingCall call = QDBusConnection::sessionBus().asyncCall(QDBusMessage::createMethodCall(
            kBusService, QStringLiteral("/org/a11y/bus"), kBusService, QStringLiteral("GetAddress")));
        // The bus keeps the call until the service ends, and it would give it to the fake of the next test.
        QTRY_VERIFY(call.isFinished());
        QVERIFY(QFile::exists(qEnvironmentVariable("PHOSPHOR_TEST_BUS_STARTED")));
    }

    /// Without a screen reader, there is no second connection and no accessibility event.
    void costsNothingWithoutAReader()
    {
        publish();
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
        QTRY_COMPARE(m_fake->statusCalls.load(), 1);
        QTest::qWait(100);
        QVERIFY(!QAccessible::isActive());
        QVERIFY(!QDBusConnection(QStringLiteral("a11y")).isConnected());
        QCOMPARE(m_fake->addressCalls.load(), 0);
        QCOMPARE(m_fake->registryCalls.load(), 0);

        setScreenReader(true);
        QTRY_VERIFY(QAccessible::isActive());
        QCOMPARE(m_fake->registryCalls.load(), 1);
        QVERIFY(QDBusConnection(QStringLiteral("a11y")).isConnected());

        // When the last reader goes, the second connection goes too. The next reader gets a new one.
        setScreenReader(false);
        QTRY_VERIFY(!QDBusConnection(QStringLiteral("a11y")).isConnected());
        QVERIFY(!QAccessible::isActive());
        setScreenReader(true);
        QTRY_VERIFY(QAccessible::isActive());
    }

    /// The accessibility bus can end and start again while a reader is on.
    void followsANewBus()
    {
        publish();
        m_fake->screenReader = true;
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
        QTRY_VERIFY(QAccessible::isActive());
        QVERIFY(QDBusConnection(kFakeName).unregisterService(kBusService));
        QTRY_VERIFY(!QAccessible::isActive());
        QVERIFY(QDBusConnection(kFakeName).registerService(kBusService));
        QTRY_VERIFY(QAccessible::isActive());
        QCOMPARE(m_fake->registryCalls.load(), 2);
    }

    /// The status stays on after a registry that was not ready, so no signal starts the next try.
    void triesAgainAfterAFailure()
    {
        publish();
        m_fake->screenReader = true;
        m_fake->registryFails = true;
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
        QTRY_COMPARE(m_fake->registryCalls.load(), 1);
        QVERIFY(!QAccessible::isActive());
        m_fake->registryFails = false;
        QTRY_VERIFY(QAccessible::isActive());
        QCOMPARE(m_fake->registryCalls.load(), 2);
    }

    /// The first try and five more. After them, only a change of the status starts it again.
    void stopsAfterFiveMoreTries()
    {
        publish();
        m_fake->screenReader = true;
        m_fake->registryFails = true;
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus(),
                                                                    std::chrono::milliseconds(5));
        QTRY_COMPARE(m_fake->registryCalls.load(), 6);
        // The longest of the times between the tries is 80 ms.
        QTest::qWait(500);
        QCOMPARE(m_fake->registryCalls.load(), 6);
        QVERIFY(!QAccessible::isActive());

        m_fake->registryFails = false;
        setScreenReader(true);
        QTRY_VERIFY(QAccessible::isActive());
        QCOMPARE(m_fake->registryCalls.load(), 7);
    }

    /// The status changes while the registry starts.
    void followsAChangeDuringTheStart()
    {
        publish();
        m_fake->screenReader = true;
        m_fake->registryAnswers = false;
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
        QTRY_COMPARE(m_fake->registryCalls.load(), 1);
        setScreenReader(false);
        // The connection stays, so the call gets no error, and only the owner of the name tells that the registry went.
        QVERIFY(QDBusConnection(kFakeRegistryName).unregisterService(kRegistryService));
        m_fake->registryAnswers = true;
        QVERIFY(QDBusConnection(kFakeRegistryName).registerService(kRegistryService));
        // The start fails with the old registry, and the next try sees that no reader is there.
        QTest::qWait(1500);
        QVERIFY(!QAccessible::isActive());
        QCOMPARE(m_fake->registryCalls.load(), 1);
        setScreenReader(true);
        QTRY_VERIFY(QAccessible::isActive());
    }

    /// The reader goes while the registry starts, and then the registry answers.
    void readsTheStatusAgainAfterTheStart()
    {
        publish();
        m_fake->screenReader = true;
        m_fake->registryAnswers = false;
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
        QTRY_COMPARE(m_fake->registryCalls.load(), 1);
        const int statusCalls = m_fake->statusCalls;
        setScreenReader(false);
        QTest::qWait(50);
        QVERIFY(m_fake->answerNow());
        QTRY_VERIFY(m_fake->statusCalls.load() > statusCalls);
        QTest::qWait(50);
        QVERIFY(!QAccessible::isActive());
        QVERIFY(!QDBusConnection(QStringLiteral("a11y")).isConnected());
    }

    /// The reader goes and comes back, and the answer from the time between comes last. The bridge of Qt reads the
    /// status by itself and is on for the reader already, so the old answer must not take it away.
    void anOldStatusDoesNotStopTheBridge()
    {
        publish();
        m_fake->screenReader = true;
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
        QTRY_VERIFY(QAccessible::isActive());
        const QString phosphor = QDBusConnection(QStringLiteral("a11y")).baseService();

        int statusCalls = m_fake->statusCalls;
        m_fake->statusAnswers = false;
        setScreenReader(false);
        QTRY_COMPARE(m_fake->statusCalls.load(), statusCalls + 1);
        QTRY_VERIFY(!QAccessible::isActive());

        m_fake->statusAnswers = true;
        statusCalls = m_fake->statusCalls;
        setScreenReader(true);
        QTRY_COMPARE(m_fake->statusCalls.load(), statusCalls + 1);
        QTRY_VERIFY(QAccessible::isActive());
        QVERIFY(m_fake->sendHeldStatus());
        QTest::qWait(100);
        QVERIFY(QAccessible::isActive());
        QCOMPARE(QDBusConnection(QStringLiteral("a11y")).baseService(), phosphor);
        QCOMPARE(m_fake->registryCalls.load(), 1);

        // The newest answer still counts.
        setScreenReader(false);
        QTRY_VERIFY(!QDBusConnection(QStringLiteral("a11y")).isConnected());
    }

    /// A program on the accessibility bus reads the name of an item in a window of QML.
    void aReaderGetsTheNamesOfTheItems()
    {
        publish();
        m_fake->screenReader = true;
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
        QTRY_VERIFY(QAccessible::isActive());

        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(
            "import QtQuick\n"
            "Window { title: 'Panel'\n"
            "Item { Accessible.role: Accessible.Button; Accessible.name: 'Snap all' } }",
            QUrl());
        const std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        // The process answers itself, so each call goes over the bus and nothing waits in between.
        QString phosphor = QDBusConnection(QStringLiteral("a11y")).baseService();
        const auto ask = [&](const QString& path, const QString& interface, const QString& member,
                             const QVariantList& arguments) {
            QDBusMessage message = QDBusMessage::createMethodCall(phosphor, path, interface, member);
            message.setArguments(arguments);
            const QDBusPendingCall call = QDBusConnection(kFakeName).asyncCall(message);
            (void)QTest::qWaitFor([&call] {
                return call.isFinished();
            });
            return call.reply().arguments().value(0);
        };
        const QString accessible = QStringLiteral("org.a11y.atspi.Accessible");
        const auto childOf = [&](const QString& path, int index) {
            const auto reference =
                ask(path, accessible, QStringLiteral("GetChildAtIndex"), {index}).value<QDBusArgument>();
            QString service;
            QDBusObjectPath child;
            reference.beginStructure();
            reference >> service >> child;
            reference.endStructure();
            return child.path();
        };
        const QString panel = childOf(QStringLiteral("/org/a11y/atspi/accessible/root"), 0);
        const QString button = childOf(panel, 0);
        const auto nameOf = [&](const QString& path) {
            return ask(path, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"),
                       {accessible, QStringLiteral("Name")})
                .value<QDBusVariant>()
                .variant()
                .toString();
        };
        QCOMPARE(nameOf(panel), QStringLiteral("Panel"));
        QCOMPARE(nameOf(button), QStringLiteral("Snap all"));

        // The window stays while the reader goes and a new one comes.
        setScreenReader(false);
        // The bridge of Qt goes off before Phosphor drops it, and it could come on again for the new reader. This part
        // is about a new bridge, so wait until the connection of the first one is gone.
        QTRY_VERIFY(!QDBusConnection(QStringLiteral("a11y")).isConnected());
        QVERIFY(!QAccessible::isActive());
        window->setProperty("title", QStringLiteral("Other"));
        setScreenReader(true);
        QTRY_VERIFY(QAccessible::isActive());
        QTRY_VERIFY(QDBusConnection(QStringLiteral("a11y")).isConnected());
        phosphor = QDBusConnection(QStringLiteral("a11y")).baseService();
        QCOMPARE(nameOf(childOf(QStringLiteral("/org/a11y/atspi/accessible/root"), 0)), QStringLiteral("Other"));
    }

    /// The registry can start slowly, and it can wait for Phosphor itself. The compositor continues.
    void doesNotWaitForTheRegistry()
    {
        publish();
        m_fake->screenReader = true;
        m_fake->registryAnswers = false;
        const qint64 longestMs = longestFrame([this] {
            PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
            QTRY_COMPARE(m_fake->registryCalls.load(), 1);
            QTest::qWait(300);
        });
        QVERIFY(!QAccessible::isActive());
        QVERIFY2(longestMs < kStopMs, qPrintable(QStringLiteral("a frame came after %1 ms").arg(longestMs)));
    }

    /// The registry ends while a reader is on. The bus can start another one, but Phosphor does not wait for it. A new
    /// one gets Phosphor again.
    void aRegistryThatEndsDoesNotStopTheCompositor()
    {
        publish();
        m_fake->screenReader = true;
        PhosphorPlatformIntegration::instance()->startAccessibility(QDBusConnection::sessionBus());
        QTRY_VERIFY(QAccessible::isActive());
        QTRY_VERIFY(m_fake->listenerCalls.load() > 0);
        const int calls = m_fake->listenerCalls;
        QDBusMessage listener = QDBusMessage::createSignal(QStringLiteral("/org/a11y/atspi/registry"),
                                                           QStringLiteral("org.a11y.atspi.Registry"),
                                                           QStringLiteral("EventListenerRegistered"));
        listener << QStringLiteral(":1.99") << QStringLiteral("object:announcement") << QStringList{};
        QVERIFY(QDBusConnection(kFakeRegistryName).send(listener));
        QTRY_VERIFY(m_fake->listenerCalls.load() > calls);
        // Qt has its answer.
        QTest::qWait(100);

        const qint64 longestMs = longestFrame([] {
            QDBusConnection::disconnectFromBus(kFakeRegistryName);
            QTRY_VERIFY(!QAccessible::isActive());
        });
        QVERIFY2(longestMs < kStopMs, qPrintable(QStringLiteral("a frame came after %1 ms").arg(longestMs)));
        publishRegistry();
        QTRY_VERIFY(QAccessible::isActive());
        QCOMPARE(m_fake->registryCalls.load(), 2);
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "phosphor");
    QGuiApplication app(argc, argv);
    TestAccessibilityBridge test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_accessibility_bridge.moc"
