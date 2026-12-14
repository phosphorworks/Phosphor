// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/SessionIpcTarget.h>

#include <core/Compositor.h>
#include <session/SessionManager.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QCoreApplication>
#include <QJsonArray>

namespace Phosphor {

SessionIpcTarget::SessionIpcTarget(Compositor* compositor, SessionManager* session, PhosphorIpc::IpcRouter* router,
                                   QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_session(session)
    , m_router(router)
{
    if (m_session) {
        QObject::connect(m_session, &SessionManager::lockedChanged, this, [this](bool locked) {
            Q_EMIT lockedChanged(locked);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("lockedChanged"),
                                         QJsonArray{locked});
            }
        });
    }
}

bool SessionIpcTarget::quit()
{
    if (m_session) {
        return m_session->requestQuit();
    }
    QCoreApplication::quit();
    return true;
}

bool SessionIpcTarget::lock()
{
    if (!m_session) {
        sendErrorReply(QStringLiteral("Session manager is unavailable"));
        return false;
    }
    if (!m_session->requestLock()) {
        sendErrorReply(QStringLiteral("Failed to launch lock client"));
        return false;
    }
    return true;
}

QVariantMap SessionIpcTarget::status()
{
    if (m_session) {
        return m_session->statusMap();
    }
    QVariantMap fallback;
    fallback.insert(QStringLiteral("running"), m_compositor != nullptr);
    fallback.insert(QStringLiteral("locked"), m_compositor ? m_compositor->isSessionLocked() : false);
    return fallback;
}

} // namespace Phosphor
