// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <session/DesktopNotifier.h>

#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QLoggingCategory>
#include <QStringList>
#include <QVariantMap>

#include <algorithm>
#include <utility>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcNotifier, "phosphor.session.notifier", QtInfoMsg)

const QString kService = QStringLiteral("org.freedesktop.Notifications");
const QString kPath = QStringLiteral("/org/freedesktop/Notifications");

/// A server that knows markup shows these characters only in this form. Another server shows the text as it is.
[[nodiscard]] QString withoutMarkup(QString text)
{
    return text.replace(QLatin1Char('&'), QLatin1String("&amp;"))
        .replace(QLatin1Char('<'), QLatin1String("&lt;"))
        .replace(QLatin1Char('>'), QLatin1String("&gt;"));
}

[[nodiscard]] QDBusMessage callOf(const QString& method)
{
    QDBusMessage call = QDBusMessage::createMethodCall(kService, kPath, kService, method);
    call.setAutoStartService(false);
    return call;
}

[[nodiscard]] bool isNoServer(const QDBusError& error)
{
    // The bus gives the second name to a call that must not start a service. Qt has no type for it.
    return error.type() == QDBusError::ServiceUnknown
        || error.name() == QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner");
}

} // namespace

DesktopNotifier::DesktopNotifier(const QDBusConnection& bus, QObject* parent)
    : QObject(parent)
    , m_bus(bus)
    , m_server(kService, bus, QDBusServiceWatcher::WatchForOwnerChange)
{
    // A server can also take the name from another one, which is no new registration.
    connect(&m_server, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString&, const QString&, const QString& newOwner) {
                if (!newOwner.isEmpty()) {
                    onNewServer();
                }
            });
    m_retry.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, &DesktopNotifier::sendNext);
}

void DesktopNotifier::show(const QString& title, const QString& body)
{
    if (!m_bus.isConnected()) {
        qCWarning(lcNotifier) << "There is no session bus to show a message:" << body;
        return;
    }
    if (m_waiting.size() >= MaxWaiting) {
        m_waiting.removeFirst();
    }
    m_waiting.append({title, body});
    // A server that is not ready gets no try for each new message.
    if (!m_retry.isActive()) {
        sendNext();
    }
}

void DesktopNotifier::setHeld(bool held)
{
    m_held = held;
    sendNext();
}

void DesktopNotifier::sendNext()
{
    if (m_sending || m_held || m_waiting.isEmpty() || !m_bus.isConnected()) {
        return;
    }
    m_sending = true;
    auto* const watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(callOf(QStringLiteral("GetCapabilities"))), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, seen = m_serversSeen](QDBusPendingCallWatcher* done) {
                done->deleteLater();
                m_sending = false;
                onCapabilities(*done, seen);
            });
}

void DesktopNotifier::onCapabilities(const QDBusPendingCall& call, int serversSeen)
{
    if (m_held || m_waiting.isEmpty()) {
        return;
    }
    const QDBusPendingReply<QStringList> reply = call;
    if (!reply.isError()) {
        if (serversSeen == m_serversSeen) {
            notify(reply.value().contains(QLatin1String("body-markup")));
        } else {
            // The answer can be from the server before this one.
            sendNext();
        }
        return;
    }
    // Nothing is shown yet, so the message can wait.
    if (serversSeen != m_serversSeen) {
        sendNext();
    } else if (reply.error().type() == QDBusError::UnknownMethod) {
        // Most such servers never tell it, so the message does not wait. Without markup is the form that each server
        // can show. Only a server that is not ready yet and knows markup can then read a character wrong.
        notify(false);
    } else if (!isNoServer(reply.error())) {
        retryLater(reply.error().message());
    }
}

void DesktopNotifier::retryLater(const QString& error)
{
    // A server can take its name before it is ready.
    if (m_retryDelay == FirstRetry) {
        qCWarning(lcNotifier) << "The notification server is not ready:" << error;
    }
    m_retry.start(m_retryDelay);
    m_retryDelay = std::min(m_retryDelay * 2, LongestRetry);
}

void DesktopNotifier::notify(bool markup)
{
    m_sending = true;
    const Message message = m_waiting.takeFirst();
    QDBusMessage call = callOf(QStringLiteral("Notify"));
    // The name of the program, no notification to replace, no icon, no actions, and the time of the server.
    call << QStringLiteral("Phosphor") << 0U << QString() << message.title
         << (markup ? withoutMarkup(message.body) : message.body) << QStringList() << QVariantMap() << -1;
    auto* const watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, message, serversSeen = m_serversSeen](QDBusPendingCallWatcher* done) {
                done->deleteLater();
                m_sending = false;
                const QDBusPendingReply<uint> reply = *done;
                // Some servers answer with the second error before their object is there.
                const bool isNotReady = reply.isError()
                    && (reply.error().type() == QDBusError::UnknownObject
                        || reply.error().type() == QDBusError::UnknownMethod);
                if (isNotReady || (reply.isError() && isNoServer(reply.error()))) {
                    // It is the oldest one, so it does not come back to a full list.
                    if (m_waiting.size() < MaxWaiting) {
                        m_waiting.prepend(message);
                    }
                    if (serversSeen != m_serversSeen) {
                        sendNext();
                    } else if (isNotReady) {
                        retryLater(reply.error().message());
                    }
                    return;
                }
                if (reply.isError()) {
                    // The server can have shown it, so it does not go again.
                    qCWarning(lcNotifier)
                        << "The notification server did not take a message:" << reply.error().message() << message.body;
                }
                m_retryDelay = FirstRetry;
                sendNext();
            });
}

void DesktopNotifier::onNewServer()
{
    ++m_serversSeen;
    m_retry.stop();
    m_retryDelay = FirstRetry;
    sendNext();
}

} // namespace Phosphor
