// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/ShellMessage.h>

#include <PhosphorIpc/IpcClient.h>

#include <QJsonArray>
#include <QLoggingCategory>

#include <utility>

Q_LOGGING_CATEGORY(lcPhosphorShellMessage, "phosphor.shell.message")

namespace Phosphor {

namespace {
/// A shell that hangs takes the connection and gives no answer.
constexpr int kAnswerTimeoutMs = 5000;
} // namespace

ShellMessage::ShellMessage(QString socketPath, QObject* parent)
    : QObject(parent)
    , m_socketPath(std::move(socketPath))
{
}

ShellMessage::~ShellMessage() = default;

void ShellMessage::show(const QString& icon, const QString& text, const QString& screenName)
{
    drop();
    m_client = new PhosphorIpc::IpcClient(this);
    // The connection does not start.
    QObject::connect(m_client, &PhosphorIpc::IpcClient::closed, this, [this, text] {
        qCWarning(lcPhosphorShellMessage) << "No shell shows the message:" << text;
        drop();
    });
    QObject::connect(m_client, &PhosphorIpc::IpcClient::connected, this, [this, icon, text, screenName] {
        // From here on, a lost connection comes to the callback of the call.
        m_client->disconnect(this);
        m_client->call(
            QStringLiteral("osd"), QStringLiteral("showText"), QJsonArray{icon, text, screenName},
            [this, text, client = m_client](const PhosphorIpc::IpcReply& reply) {
                // A client that was dropped lives until the event loop deletes it.
                if (client != m_client) {
                    return;
                }
                if (reply.isError()) {
                    qCWarning(lcPhosphorShellMessage)
                        << "The shell does not show the message:" << text << reply.errorMessage;
                }
                drop();
            },
            kAnswerTimeoutMs);
    });
    (void)m_client->connectToServer(m_socketPath);
}

void ShellMessage::drop()
{
    if (m_client) {
        // This can run in a callback of the client.
        m_client->disconnect(this);
        m_client->deleteLater();
        m_client = nullptr;
    }
}

} // namespace Phosphor
