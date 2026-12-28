// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/ShellCheatsheet.h>

#include <PhosphorIpc/IpcClient.h>
#include <PhosphorIpc/IpcProtocol.h>

#include <QJsonArray>

#include <utility>

namespace Phosphor {

using namespace std::chrono_literals;

ShellCheatsheet::ShellCheatsheet(QString socketPath, QObject* parent, Clock clock)
    : QObject(parent)
    , m_socketPath(std::move(socketPath))
    , m_clock(std::move(clock))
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
        if (!isTooLate()) {
            return;
        }
        drop();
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
        m_sentAt = m_clock();
        m_client->call(QStringLiteral("cheatsheet"), QStringLiteral("toggle"), QJsonArray{screenName},
                       [this, screenId, client = m_client](const PhosphorIpc::IpcReply& reply) {
                           // A client that was dropped lives until the event loop deletes it.
                           if (client == m_client) {
                               answer(screenId, reply);
                           }
                       });
    });
    (void)m_client->connectToServer(m_socketPath);
}

void ShellCheatsheet::answer(const QString& screenId, const PhosphorIpc::IpcReply& reply)
{
    const bool tooLate = isTooLate();
    drop();
    using namespace PhosphorIpc;
    if (reply.fromClient || tooLate || reply.errorCode == QLatin1StringView(ErrorCode::CallAbandoned)) {
        return; // The answer is lost, and the shell can have opened its sheet.
    }
    // The shell is there and refuses, so no sheet of the engine may cover its lock or its dialog.
    const bool refused = reply.errorCode == QLatin1StringView(ErrorCode::SessionLocked)
        || reply.errorCode == QLatin1StringView(ErrorCode::DialogOpen);
    // Any other error tells that the shell did not open its sheet.
    if (reply.isError() && !refused) {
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

bool ShellCheatsheet::isTooLate() const
{
    return m_sentAt && m_clock() - *m_sentAt >= 5s;
}

void ShellCheatsheet::drop()
{
    m_sentAt.reset();
    if (m_client) {
        // This can run in a callback of the client.
        m_client->disconnect(this);
        m_client->deleteLater();
        m_client = nullptr;
    }
}

} // namespace Phosphor
