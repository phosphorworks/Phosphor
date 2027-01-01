// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "phosphoripcbridge.h"

#include "phosphormodulelogging.h"

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QCoreApplication>
#include <QFileInfo>
#include <QPointer>

namespace Phosphor::ControlModule {

namespace {
constexpr int kReconnectIntervalMs = 2500;
constexpr int kConnectTimeoutMs = 1500;
} // namespace

PhosphorIpcBridge::PhosphorIpcBridge(QString socketPath, QObject* parent)
    : QObject(parent)
    , m_socketPath(socketPath.isEmpty() ? resolveDefaultSocketPath() : std::move(socketPath))
{
    m_client.setConnectTimeout(kConnectTimeoutMs);
    m_reconnectTimer.setSingleShot(true);
    m_reconnectTimer.setInterval(kReconnectIntervalMs);

    connect(&m_reconnectTimer, &QTimer::timeout, this, &PhosphorIpcBridge::attemptConnect);
    connect(&m_client, &PhosphorIpc::IpcClient::connected, this, [this] {
        m_reconnectTimer.stop();
        setConnected(true);
        subscribeSignals();
    });
    connect(&m_client, &PhosphorIpc::IpcClient::closed, this, [this](const QString& reason) {
        qCDebug(lcPhosphorControlModule) << "Phosphor IPC connection closed:" << reason;
        // Ignore queued closed() notifications from a superseded connection when
        // reconnect() or start() has already opened a fresh attempt.
        if (m_client.state() != PhosphorIpc::IpcClient::State::Unconnected) {
            return;
        }
        setConnected(false);
        if (m_started && !m_socketPath.isEmpty()) {
            m_reconnectTimer.start();
        }
    });
    connect(&m_client, &PhosphorIpc::IpcClient::eventReceived, this,
            [this](qint64, const QString& target, const QString& signalName, const QJsonArray& args) {
                Q_EMIT eventReceived(target, signalName, args);
            });
}

PhosphorIpcBridge::~PhosphorIpcBridge()
{
    m_started = false;
    m_connected = false;
    m_reconnectTimer.stop();
    m_client.disconnect(this);
    if (m_client.state() != PhosphorIpc::IpcClient::State::Unconnected) {
        m_client.close();
    }
}

QString PhosphorIpcBridge::resolveDefaultSocketPath()
{
    if (qEnvironmentVariableIsSet("PHOSPHOR_CONTROL_SOCKET")) {
        return qEnvironmentVariable("PHOSPHOR_CONTROL_SOCKET");
    }
    const QString envSocket = qEnvironmentVariable("PHOSPHOR_SOCKET");
    if (!envSocket.isEmpty()) {
        return envSocket;
    }
    return PhosphorIpc::IpcRouter::displaySocketPath(QStringLiteral("phosphor"));
}

bool PhosphorIpcBridge::isConnected() const noexcept
{
    return m_connected;
}

QString PhosphorIpcBridge::socketPath() const
{
    return m_socketPath;
}

void PhosphorIpcBridge::start()
{
    if (m_started) {
        return;
    }
    m_started = true;
    attemptConnect();
}

void PhosphorIpcBridge::stop()
{
    m_started = false;
    m_reconnectTimer.stop();
    if (m_client.state() != PhosphorIpc::IpcClient::State::Unconnected) {
        m_client.close();
    }
    setConnected(false);
}

void PhosphorIpcBridge::reconnect()
{
    m_reconnectTimer.stop();
    if (m_client.state() != PhosphorIpc::IpcClient::State::Unconnected) {
        m_client.close();
    }
    setConnected(false);
    if (m_started) {
        attemptConnect();
    }
}

void PhosphorIpcBridge::call(const QString& target, const QString& method, const QJsonArray& args,
                             ReplyCallback callback)
{
    if (!m_connected || m_client.state() != PhosphorIpc::IpcClient::State::Connected) {
        if (callback) {
            PhosphorIpc::IpcReply reply;
            reply.errorCode = QString::fromLatin1(PhosphorIpc::ClientErrorCode::NotConnected);
            reply.errorMessage = QCoreApplication::translate("phosphor", "Phosphor IPC socket is not connected.");
            reply.fromClient = true;
            QTimer::singleShot(0, this, [cb = std::move(callback), reply]() {
                cb(reply);
            });
        }
        return;
    }
    (void)m_client.call(target, method, args, std::move(callback));
}

void PhosphorIpcBridge::attemptConnect()
{
    if (!m_started || m_socketPath.isEmpty()) {
        return;
    }
    if (m_client.state() != PhosphorIpc::IpcClient::State::Unconnected) {
        return;
    }
    if (!QFileInfo::exists(m_socketPath)) {
        m_reconnectTimer.start();
        return;
    }
    if (!m_client.connectToServer(m_socketPath)) {
        m_reconnectTimer.start();
    }
}

void PhosphorIpcBridge::subscribeSignals()
{
    if (!m_connected) {
        return;
    }
    const QPointer<PhosphorIpcBridge> guard(this);
    auto makeLogReply = [guard](const char* topic) {
        return [guard, topic](const PhosphorIpc::IpcReply& reply) {
            if (guard && reply.isError()) {
                qCWarning(lcPhosphorControlModule)
                    << "Failed to subscribe to" << topic << ":" << reply.errorCode << reply.errorMessage;
            }
        };
    };
    (void)m_client.subscribe(QStringLiteral("outputs"), QStringLiteral("outputAdded"),
                             makeLogReply("outputs.outputAdded"));
    (void)m_client.subscribe(QStringLiteral("outputs"), QStringLiteral("outputChanged"),
                             makeLogReply("outputs.outputChanged"));
    (void)m_client.subscribe(QStringLiteral("outputs"), QStringLiteral("outputRemoved"),
                             makeLogReply("outputs.outputRemoved"));
    (void)m_client.subscribe(QStringLiteral("outputs"), QStringLiteral("configurationReverted"),
                             makeLogReply("outputs.configurationReverted"));
    (void)m_client.subscribe(QStringLiteral("outputs"), QStringLiteral("profileChanged"),
                             makeLogReply("outputs.profileChanged"));
    (void)m_client.subscribe(QStringLiteral("input"), QStringLiteral("deviceAdded"), makeLogReply("input.deviceAdded"));
    (void)m_client.subscribe(QStringLiteral("input"), QStringLiteral("deviceRemoved"),
                             makeLogReply("input.deviceRemoved"));
    (void)m_client.subscribe(QStringLiteral("binds"), QStringLiteral("reloaded"), makeLogReply("binds.reloaded"));
    (void)m_client.subscribe(QStringLiteral("binds"), QStringLiteral("submapChanged"),
                             makeLogReply("binds.submapChanged"));
    (void)m_client.subscribe(QStringLiteral("config"), QStringLiteral("reloaded"), makeLogReply("config.reloaded"));
    (void)m_client.subscribe(QStringLiteral("accessibility"), QStringLiteral("changed"),
                             makeLogReply("accessibility.changed"));
    (void)m_client.subscribe(QStringLiteral("plugins"), QStringLiteral("changed"), makeLogReply("plugins.changed"));
    (void)m_client.subscribe(QStringLiteral("session"), QStringLiteral("lockedChanged"),
                             makeLogReply("session.lockedChanged"));
    (void)m_client.subscribe(QStringLiteral("session"), QStringLiteral("idleClaimChanged"),
                             makeLogReply("session.idleClaimChanged"));
}

void PhosphorIpcBridge::setConnected(bool value)
{
    if (m_connected == value) {
        return;
    }
    m_connected = value;
    Q_EMIT connectedChanged();
}

} // namespace Phosphor::ControlModule
