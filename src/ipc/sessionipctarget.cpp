// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/SessionIpcTarget.h>

#include <core/Compositor.h>
#include <session/SessionManager.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>

namespace Phosphor {

SessionIpcTarget::SessionIpcTarget(Compositor* compositor, SessionManager* session, PhosphorIpc::IpcRouter* router,
                                   QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_session(session)
    , m_router(router)
{
    if (m_compositor) {
        SystemBellObserver obs;
        obs.userData = this;
        obs.onSystemBell = &SessionIpcTarget::handleSystemBell;
        m_compositor->setSystemBellObserver(obs);
    }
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

SessionIpcTarget::~SessionIpcTarget()
{
    if (m_compositor) {
        m_compositor->setSystemBellObserver(SystemBellObserver{});
    }
}

void SessionIpcTarget::handleSystemBell(void* userData, const SystemBellEvent& event)
{
    auto* self = static_cast<SessionIpcTarget*>(userData);
    if (!self) {
        return;
    }
    const QString windowId = QString::fromUtf8(event.windowId.data(), static_cast<qsizetype>(event.windowId.size()));
    const QString appId = QString::fromUtf8(event.appId.data(), static_cast<qsizetype>(event.appId.size()));
    const QString title = QString::fromUtf8(event.title.data(), static_cast<qsizetype>(event.title.size()));
    const QString output = QString::fromUtf8(event.outputName.data(), static_cast<qsizetype>(event.outputName.size()));
    const qint64 timestampMs = static_cast<qint64>(event.timestampMs);

    const QVariantMap payload{
        {QStringLiteral("windowId"), windowId},
        {QStringLiteral("appId"), appId},
        {QStringLiteral("title"), title},
        {QStringLiteral("output"), output},
        {QStringLiteral("timestampMs"), timestampMs},
    };
    const QPointer<SessionIpcTarget> guard(self);
    Q_EMIT self->systemBell(payload);
    if (guard && guard->m_router) {
        const QJsonObject obj{
            {QStringLiteral("windowId"), windowId},
            {QStringLiteral("appId"), appId},
            {QStringLiteral("title"), title},
            {QStringLiteral("output"), output},
            {QStringLiteral("timestampMs"), timestampMs},
        };
        guard->m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("systemBell"), QJsonArray{obj});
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
    QVariantMap status;
    if (m_session) {
        status = m_session->statusMap();
    } else {
        status.insert(QStringLiteral("running"), m_compositor != nullptr);
        status.insert(QStringLiteral("locked"), m_compositor ? m_compositor->isSessionLocked() : false);
    }
    // The version of the running compositor. After an update, phosphorctl can have a newer one.
    status.insert(QStringLiteral("version"), QStringLiteral(PHOSPHOR_VERSION_STRING));
    return status;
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
