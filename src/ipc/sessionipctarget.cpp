// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/SessionIpcTarget.h>

#include <core/Compositor.h>
#include <session/SessionManager.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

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

void SessionIpcTarget::setProjectSessionDirectory(const QString& directory)
{
    m_projectSessions.setBaseDirectory(directory);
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

QVariantMap SessionIpcTarget::saveProjectSession(const QString& name)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return {};
    }
    QString error;
    QVariantMap summary;
    if (!m_projectSessions.saveSession(*m_compositor, name, &error, &summary)) {
        sendErrorReply(error);
        return {};
    }
    const QByteArray nameUtf8 = name.toUtf8();
    m_compositor->setActiveProjectName(
        std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())));
    Q_EMIT projectSessionSaved(summary);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("projectSessionSaved"),
                                 QJsonArray{QJsonObject::fromVariantMap(summary)});
    }
    return summary;
}

QVariantMap SessionIpcTarget::restoreProjectSession(const QString& name)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return {};
    }
    const ProjectSessionRestoreResult res = m_projectSessions.restoreSession(*m_compositor, name);
    if (!res.ok) {
        sendErrorReply(res.error);
        return {};
    }
    const QByteArray nameUtf8 = name.toUtf8();
    m_compositor->setActiveProjectName(
        std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())));
    const QVariantMap map = res.toVariantMap();
    Q_EMIT projectSessionRestored(map);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("projectSessionRestored"),
                                 QJsonArray{QJsonObject::fromVariantMap(map)});
    }
    return map;
}

QStringList SessionIpcTarget::listProjectSessions()
{
    return m_projectSessions.listSessions();
}

bool SessionIpcTarget::deleteProjectSession(const QString& name)
{
    QString error;
    if (!m_projectSessions.deleteSession(name, &error)) {
        sendErrorReply(error);
        return false;
    }
    return true;
}

} // namespace Phosphor
