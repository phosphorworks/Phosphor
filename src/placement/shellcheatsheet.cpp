// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/ShellCheatsheet.h>

#include <PhosphorIpc/IpcClient.h>

#include <QJsonArray>
#include <QTimer>

#include <chrono>

namespace Phosphor {

using namespace std::chrono_literals;

ShellCheatsheet::ShellCheatsheet(QString socketPath, QObject* parent)
    : QObject(parent)
    , m_socketPath(std::move(socketPath))
{
}

ShellCheatsheet::~ShellCheatsheet() = default;

void ShellCheatsheet::setHandlers(Handlers handlers)
{
    m_handlers = std::move(handlers);
}

void ShellCheatsheet::toggle(const QString& screenId, const QString& screenName)
{
    if (m_client) {
        return;
    }
    m_client = new PhosphorIpc::IpcClient(this);
    // The shell did not get the request when the connection does not start.
    QObject::connect(m_client, &PhosphorIpc::IpcClient::closed, this, [this, screenId] {
        if (m_client) {
            drop();
            if (m_handlers.fallback) {
                m_handlers.fallback(screenId);
            }
        }
    });
    QObject::connect(m_client, &PhosphorIpc::IpcClient::connected, this, [this, screenId, screenName] {
        // From here on, a lost connection comes to the callback of the call.
        m_client->disconnect(this);
        // A shell that does not answer must not block the key.
        QTimer::singleShot(5s, m_client, [this] {
            drop();
        });
        m_client->call(QStringLiteral("cheatsheet"), QStringLiteral("toggleForScreen"), QJsonArray{screenName},
                       [this, screenId](const PhosphorIpc::IpcReply& reply) {
                           answer(screenId, reply);
                       });
    });
    (void)m_client->connectToServer(m_socketPath);
}

void ShellCheatsheet::answer(const QString& screenId, const PhosphorIpc::IpcReply& reply)
{
    drop();
    if (reply.fromClient) {
        return; // The answer is lost, and the shell can have opened its sheet.
    }
    if (reply.isError() || !reply.result.toBool(true)) {
        if (m_handlers.fallback) {
            m_handlers.fallback(screenId);
        }
    } else if (m_handlers.accepted) {
        m_handlers.accepted();
    }
}

void ShellCheatsheet::cancel()
{
    drop();
}

void ShellCheatsheet::drop()
{
    if (m_client) {
        // This can run in a callback of the client.
        m_client->disconnect(this);
        m_client->deleteLater();
        m_client = nullptr;
    }
}

} // namespace Phosphor
