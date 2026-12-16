// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorIpc/IpcClient.h>

#include <QJsonArray>
#include <QObject>
#include <QString>
#include <QTimer>

#include <functional>

namespace Phosphor::ControlModule {

/**
 * Manages the non-blocking PhosphorIpc::IpcClient connection to a running
 * Phosphor compositor socket ($PHOSPHOR_CONTROL_SOCKET, $PHOSPHOR_SOCKET,
 * or PhosphorIpc::IpcRouter::displaySocketPath("phosphor")).
 */
class PhosphorIpcBridge final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool connected READ isConnected NOTIFY connectedChanged)
    Q_PROPERTY(QString socketPath READ socketPath CONSTANT)

public:
    explicit PhosphorIpcBridge(QString socketPath = {}, QObject* parent = nullptr);
    ~PhosphorIpcBridge() override;

    [[nodiscard]] static QString resolveDefaultSocketPath();

    [[nodiscard]] bool isConnected() const noexcept;
    [[nodiscard]] QString socketPath() const;

    void start();
    void stop();
    Q_INVOKABLE void reconnect();

    using ReplyCallback = PhosphorIpc::IpcClient::Callback;
    void call(const QString& target, const QString& method, const QJsonArray& args = {}, ReplyCallback callback = {});

    /// Send one short blocking IPC call on a dedicated local socket, used during
    /// teardown so a pending config reload is not dropped when the host exits.
    bool callBlocking(const QString& target, const QString& method, const QJsonArray& args = {}, int timeoutMs = 1000);

Q_SIGNALS:
    void connectedChanged();
    void eventReceived(const QString& target, const QString& signalName, const QJsonArray& args);

private:
    void attemptConnect();
    void subscribeSignals();
    void setConnected(bool value);

    QString m_socketPath;
    PhosphorIpc::IpcClient m_client;
    QTimer m_reconnectTimer;
    bool m_started = false;
    bool m_connected = false;
};

} // namespace Phosphor::ControlModule
