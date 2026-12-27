// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QObject>
#include <QtCore/QTimer>
#include <QtDBus/QDBusConnection>
#include <QtGui/qpa/qplatformaccessibility.h>

#include <chrono>
#include <memory>

class QDBusServiceWatcher;

namespace Phosphor {

/**
 * @brief Makes the QML surfaces of Phosphor known to a screen reader, over AT-SPI.
 *
 * Qt has a bridge to AT-SPI (`QSpiAccessibleBridge`), but it waits for answers on the thread that makes it. That
 * thread is the one of the compositor. The programs behind the accessibility bus can start on that request, and they
 * can open an X11 display, which is a request to Phosphor. So each side would wait for the other.
 *
 * This class asks without a wait, and it makes the bridge of Qt only after the accessibility bus is on and its
 * registry gave an answer. When the registry ends, the bridge goes away, and this class starts again.
 *
 * One limit stays, because Qt has no option for it. Each connection to the accessibility bus waits for the bus. The
 * bridge of Qt waits for the registry when it starts and when a program adds or removes a listener. A program that
 * hangs at that moment stops Phosphor for the time limit of the call. A registry that ends at that moment does so
 * until the next one is ready.
 *
 * While no program wants accessibility, there is no bridge, no second bus connection and no accessibility event: only
 * one watch on the session bus. The bridge goes away when the last program turns accessibility off. It also goes away
 * when the accessibility bus ends, because the bridge of Qt does not connect to a new bus.
 */
class AccessibilityBridge final : public QObject
{
    Q_OBJECT

public:
    /// The time before the second try. Each next one doubles it.
    static constexpr std::chrono::milliseconds kRetryDelay{1000};

    explicit AccessibilityBridge(QDBusConnection sessionBus, std::chrono::milliseconds retryDelay = kRetryDelay,
                                 QObject* parent = nullptr);
    ~AccessibilityBridge() override;

    /// The bridge of Qt, or nullptr while no program wants accessibility.
    [[nodiscard]] QPlatformAccessibility* platformAccessibility() const noexcept
    {
        return m_bridge.get();
    }

private Q_SLOTS:
    void onPropertiesChanged(const QString& interfaceName);

private:
    void onBusOwnerChanged(const QString& newOwner);
    void readStatus();
    void askAddress();
    void askRegistry(const QString& address);
    void finishStart();
    void failStart();
    /// Try again later. The status stays on, so no signal asks for it.
    void retryLater();
    void makeBridge();
    /// The bridge of Qt connects by itself, and it only logs a failure.
    void checkBridge();
    void onRegistryLost();
    void dropBridge();
    void closeProbe();

    QDBusConnection m_sessionBus;
    std::chrono::milliseconds m_retryDelay;
    std::unique_ptr<QPlatformAccessibility> m_bridge;
    std::unique_ptr<QDBusServiceWatcher> m_registryWatcher; ///< On the probe connection, from the start of a try
    QTimer m_retry;
    QTimer m_check;
    QElapsedTimer m_bridgeAge;
    int m_failures = 0; ///< Since a bridge that stayed, or since the last change of the status
    /// The number of the newest request for the status. An answer to an earlier one, or of an earlier bus, has no
    /// effect.
    int m_statusRequest = 0;
    int m_start = 0; ///< The number of the current start. An answer to an earlier one has no effect.
    /// A request for the address or for the answer of the registry is on its way.
    bool m_starting = false;
    bool m_statusChanged = false; ///< While a start was on its way
    bool m_probeOpen = false;
};

} // namespace Phosphor
