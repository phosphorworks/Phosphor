// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <qpa/AccessibilityBridge.h>

#include <QtCore/QLoggingCategory>
#include <QtDBus/QDBusMessage>
#include <QtDBus/QDBusPendingCallWatcher>
#include <QtDBus/QDBusPendingReply>
#include <QtDBus/QDBusServiceWatcher>
#include <QtDBus/QDBusVariant>
#include <QtGui/private/qspiaccessiblebridge_p.h>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcAccessibility, "phosphor.qpa.accessibility")

const QString kBusService = QStringLiteral("org.a11y.Bus");
const QString kBusPath = QStringLiteral("/org/a11y/bus");
const QString kStatusInterface = QStringLiteral("org.a11y.Status");
const QString kPropertiesInterface = QStringLiteral("org.freedesktop.DBus.Properties");
const QString kProbeName = QStringLiteral("phosphor-accessibility-probe");
/// The name that the bridge of Qt gives its connection. It leaves the connection open.
const QString kBridgeName = QStringLiteral("a11y");
constexpr int kMaxFailures = 5;
constexpr int kCheckMs = 5000;
constexpr qint64 kStayedMs = 60'000; ///< A bridge that ends after this time was good, so the next failure is the first
const QString kRegistryService = QStringLiteral("org.a11y.atspi.Registry");

/// Calls @p done with the reply of @p message, or with an error, and never waits.
template<typename... Values, typename Done>
void call(QObject* owner, const QDBusConnection& bus, const QDBusMessage& message, Done&& done)
{
    auto* const watcher = new QDBusPendingCallWatcher(bus.asyncCall(message), owner);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, owner,
                     [done = std::forward<Done>(done)](QDBusPendingCallWatcher* finished) {
                         finished->deleteLater();
                         done(QDBusPendingReply<Values...>(*finished));
                     });
}

} // namespace

AccessibilityBridge::AccessibilityBridge(QDBusConnection sessionBus, std::chrono::milliseconds retryDelay,
                                         QObject* parent)
    : QObject(parent)
    , m_sessionBus(std::move(sessionBus))
    , m_retryDelay(retryDelay)
{
    if (!m_sessionBus.isConnected()) {
        return;
    }
    m_retry.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, &AccessibilityBridge::readStatus);
    m_check.setSingleShot(true);
    m_check.setInterval(kCheckMs);
    connect(&m_check, &QTimer::timeout, this, &AccessibilityBridge::checkBridge);
    auto* const watcher =
        new QDBusServiceWatcher(kBusService, m_sessionBus, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString&, const QString&, const QString& newOwner) {
                onBusOwnerChanged(newOwner);
            });
    m_sessionBus.connect(kBusService, kBusPath, kPropertiesInterface, QStringLiteral("PropertiesChanged"), this,
                         SLOT(onPropertiesChanged(QString)));

    // A call to the service would start it, so ask the bus first if it runs.
    QDBusMessage hasOwner =
        QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
                                       QStringLiteral("org.freedesktop.DBus"), QStringLiteral("NameHasOwner"));
    hasOwner << kBusService;
    call<bool>(this, m_sessionBus, hasOwner, [this](const QDBusPendingReply<bool>& reply) {
        if (!reply.isError() && reply.value()) {
            readStatus();
        }
    });
}

AccessibilityBridge::~AccessibilityBridge()
{
    dropBridge();
    closeProbe();
}

void AccessibilityBridge::onBusOwnerChanged(const QString& newOwner)
{
    // The old bus is gone, and so is each answer that did not come yet.
    ++m_statusRequest;
    ++m_start;
    m_starting = false;
    m_statusChanged = false;
    m_failures = 0;
    m_retry.stop();
    dropBridge();
    closeProbe();
    if (!newOwner.isEmpty()) {
        readStatus();
    }
}

void AccessibilityBridge::onPropertiesChanged(const QString& interfaceName)
{
    if (interfaceName != kStatusInterface) {
        return;
    }
    if (m_starting) {
        m_statusChanged = true;
        return;
    }
    m_failures = 0;
    readStatus();
}

void AccessibilityBridge::readStatus()
{
    m_retry.stop();
    QDBusMessage getAll =
        QDBusMessage::createMethodCall(kBusService, kBusPath, kPropertiesInterface, QStringLiteral("GetAll"));
    getAll.setAutoStartService(false);
    getAll << kStatusInterface;
    // An answer can come after a newer change. When an answer arrives before its watcher exists, Qt delivers it one
    // turn of the event loop later than a signal. The bridge of Qt reads the status by itself, so it can already be on
    // for a new reader. The old answer would take the bridge away from that reader.
    call<QVariantMap>(this, m_sessionBus, getAll, [this, request = ++m_statusRequest](const auto& reply) {
        if (request != m_statusRequest) {
            return;
        }
        if (m_starting) {
            m_statusChanged = true;
            return;
        }
        if (reply.isError()) {
            qCWarning(lcAccessibility) << "The accessibility bus gave no status:" << reply.error().message();
            retryLater();
            return;
        }
        const QVariantMap status = reply.value();
        const bool isWanted = status.value(QStringLiteral("ScreenReaderEnabled")).toBool()
            || status.value(QStringLiteral("IsEnabled")).toBool();
        if (!isWanted) {
            dropBridge();
            closeProbe();
        } else if (!m_bridge) {
            askAddress();
        }
    });
}

void AccessibilityBridge::askAddress()
{
    m_retry.stop();
    m_starting = true;
    const int start = ++m_start;
    // The bridge of Qt goes to this address when it is set, so ask the registry there.
    if (const QString address = qEnvironmentVariable("AT_SPI_BUS_ADDRESS"); !address.isEmpty()) {
        askRegistry(address);
        return;
    }
    QDBusMessage getAddress =
        QDBusMessage::createMethodCall(kBusService, kBusPath, kBusService, QStringLiteral("GetAddress"));
    getAddress.setAutoStartService(false);
    call<QString>(this, m_sessionBus, getAddress, [this, start](const QDBusPendingReply<QString>& reply) {
        if (start != m_start) {
            return;
        }
        if (reply.isError() || reply.value().isEmpty()) {
            qCWarning(lcAccessibility) << "The accessibility bus gave no address:" << reply.error().message();
            failStart();
            return;
        }
        askRegistry(reply.value());
    });
}

void AccessibilityBridge::askRegistry(const QString& address)
{
    const QDBusConnection probe = QDBusConnection::connectToBus(address, kProbeName);
    m_probeOpen = true;
    if (!probe.isConnected()) {
        qCWarning(lcAccessibility) << "No connection to the accessibility bus:" << probe.lastError().message();
        failStart();
        return;
    }
    // Before the call, so that an end right after the answer is not lost.
    m_registryWatcher =
        std::make_unique<QDBusServiceWatcher>(kRegistryService, probe, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(m_registryWatcher.get(), &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString&, const QString& oldOwner, const QString&) {
                // The call below can start the first one.
                if (!oldOwner.isEmpty()) {
                    onRegistryLost();
                }
            });
    // The bus starts the registry for this call. The registry reads the property in its event loop, thus after its
    // start. A D-Bus library can answer a Peer.Ping before that.
    QDBusMessage childCount =
        QDBusMessage::createMethodCall(kRegistryService, QStringLiteral("/org/a11y/atspi/accessible/root"),
                                       kPropertiesInterface, QStringLiteral("Get"));
    childCount << QStringLiteral("org.a11y.atspi.Accessible") << QStringLiteral("ChildCount");
    call<QDBusVariant>(this, probe, childCount, [this, start = m_start](const QDBusPendingReply<QDBusVariant>& reply) {
        if (start != m_start) {
            return;
        }
        if (reply.isError()) {
            qCWarning(lcAccessibility) << "The accessibility registry does not answer:" << reply.error().message();
            failStart();
            return;
        }
        const bool isOld = m_statusChanged;
        finishStart();
        if (isOld) {
            closeProbe();
            readStatus();
        } else {
            makeBridge();
        }
    });
}

void AccessibilityBridge::finishStart()
{
    m_starting = false;
    m_statusChanged = false;
}

void AccessibilityBridge::failStart()
{
    ++m_start; // An answer that still comes has no effect.
    if (m_statusChanged) {
        m_failures = 0;
    }
    finishStart();
    closeProbe();
    retryLater();
}

void AccessibilityBridge::retryLater()
{
    if (++m_failures <= kMaxFailures) {
        m_retry.start(m_retryDelay * (1 << (m_failures - 1)));
    } else {
        qCWarning(lcAccessibility) << "No more tries until the accessibility status changes or its bus starts again";
    }
}

void AccessibilityBridge::makeBridge()
{
    m_bridge = std::make_unique<QSpiAccessibleBridge>();
    m_bridgeAge.start();
    m_check.start();
    qCInfo(lcAccessibility) << "Accessibility is on";
}

void AccessibilityBridge::checkBridge()
{
    if (m_bridge && !m_bridge->isActive()) {
        dropBridge();
        closeProbe();
        retryLater();
    }
}

void AccessibilityBridge::onRegistryLost()
{
    if (m_starting) {
        failStart();
        return;
    }
    if (!m_bridge) {
        return;
    }
    // Drop the bridge at once: each event that Qt handles before that can ask for a new registry and wait for it. A new
    // registry does not know Phosphor, and the bridge of Qt tells its name only once.
    qCInfo(lcAccessibility) << "The accessibility registry ended";
    if (m_bridgeAge.hasExpired(kStayedMs)) {
        m_failures = 0;
    }
    dropBridge();
    closeProbe();
    retryLater();
}

void AccessibilityBridge::dropBridge()
{
    m_check.stop();
    if (!m_bridge) {
        return;
    }
    // Qt sends no event after this, also to the objects that it made.
    m_bridge->setActive(false);
    m_bridge.reset();
    QDBusConnection::disconnectFromBus(kBridgeName);
    qCInfo(lcAccessibility) << "Accessibility is off";
}

void AccessibilityBridge::closeProbe()
{
    if (m_registryWatcher) {
        // This can run in a signal of the watcher.
        m_registryWatcher->disconnect(this);
        m_registryWatcher.release()->deleteLater();
    }
    if (m_probeOpen) {
        QDBusConnection::disconnectFromBus(kProbeName);
        m_probeOpen = false;
    }
}

} // namespace Phosphor
