// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QDBusConnection>
#include <QDBusPendingCall>
#include <QDBusServiceWatcher>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>

#include <chrono>

namespace Phosphor {

/**
 * @brief Shows messages of Phosphor through the notification server of the session (org.freedesktop.Notifications).
 *
 * The server is a program of the session, so it starts after Phosphor. A message waits until there is one. Phosphor
 * never starts a server for it. A message also waits while setHeld() holds them.
 */
class DesktopNotifier final : public QObject
{
    Q_OBJECT

public:
    /// More messages do not wait. When one more comes, the oldest one is dropped.
    static constexpr qsizetype MaxWaiting = 8;
    static constexpr std::chrono::milliseconds FirstRetry = std::chrono::seconds(1);
    static constexpr std::chrono::milliseconds LongestRetry = std::chrono::seconds(30);

    explicit DesktopNotifier(const QDBusConnection& bus, QObject* parent = nullptr);

    /// @p title and @p body are plain text. A message that waits is never taken back.
    void show(const QString& title, const QString& body);

    /// While @p held is true, no message goes to the server. They go when it is false again.
    void setHeld(bool held);

private:
    struct Message
    {
        QString title;
        QString body;
    };

    /// Sends the first message that waits, after the server told what it knows. One is on its way at a time, so they
    /// stay in their order.
    void sendNext();
    void onCapabilities(const QDBusPendingCall& call, int serversSeen);
    void notify(bool markup);
    void retryLater(const QString& error);
    void onNewServer();

    QDBusConnection m_bus;
    QDBusServiceWatcher m_server;
    /// Asks again a server that has the name but gives no good answer. The time between two tries grows.
    QTimer m_retry;
    std::chrono::milliseconds m_retryDelay = FirstRetry;
    QList<Message> m_waiting;
    /// Counts the servers that came. A message that found no server goes again when one came meanwhile.
    int m_serversSeen = 0;
    bool m_sending = false;
    bool m_held = false;
};

} // namespace Phosphor
