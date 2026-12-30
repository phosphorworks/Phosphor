// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/SessionIpcTarget.h>

#include <core/Compositor.h>
#include <session/SessionManager.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>

#include <chrono>
#include <utility>

namespace Phosphor {

SessionIpcTarget::SessionIpcTarget(Compositor* compositor, SessionManager* session, PhosphorIpc::IpcRouter* router,
                                   QObject* parent)
    : QObject(parent)
    , IpcTargetContext(compositor)
    , m_session(session)
    , m_router(router)
    , m_activeProject(
          this,
          [this]() {
              return describeActiveProject();
          },
          [this](const QVariantMap&, const QVariantMap& project) {
              Q_EMIT activeProjectChanged(project);
              if (m_router) {
                  m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("activeProjectChanged"),
                                           QJsonArray{QJsonObject::fromVariantMap(project)});
              }
          })
{
    if (m_compositor) {
        m_compositor->setStateObserver(StatePart::ActiveProject,
                                       {this, [](void* userData) {
                                            static_cast<SessionIpcTarget*>(userData)->m_activeProject.check();
                                        }});
        SystemBellObserver obs;
        obs.userData = this;
        obs.onSystemBell = &SessionIpcTarget::handleSystemBell;
        m_compositor->setSystemBellObserver(obs);
        m_compositor->imageCopyCapture().setObserver(this, &SessionIpcTarget::handleCapturesChanged);
        m_compositor->addSessionUnlockObserver(SessionUnlockObserver{this, &SessionIpcTarget::handleUnlocked});
    }
    if (m_session) {
        QObject::connect(m_session, &SessionManager::lockedChanged, this, &SessionIpcTarget::tellLocked);
        QObject::connect(m_session, &SessionManager::idleStateChanged, this, &SessionIpcTarget::tellIdleState);
        QObject::connect(m_session, &SessionManager::idleClaimChanged, this, &SessionIpcTarget::tellIdleClaim);
        if (m_router) {
            QObject::connect(m_router, &PhosphorIpc::IpcRouter::connectionClosed, m_session,
                             &SessionManager::releaseIdleHoldsOf);
            QObject::connect(m_router, &PhosphorIpc::IpcRouter::connectionClosed, m_session,
                             &SessionManager::releaseIdleClaimOf);
        }
    }
}

SessionIpcTarget::~SessionIpcTarget()
{
    if (m_compositor) {
        m_compositor->setSystemBellObserver(SystemBellObserver{});
        m_compositor->setStateObserver(StatePart::ActiveProject, {});
        m_compositor->imageCopyCapture().setObserver(nullptr, nullptr);
        m_compositor->removeSessionUnlockObserver(this);
    }
}

void SessionIpcTarget::handleUnlocked(void* userData)
{
    auto* const self = static_cast<SessionIpcTarget*>(userData);
    // The session manager tells nothing of a lock that ended before the outputs showed it.
    if (self->m_leftOutStatus) {
        self->tellLocked(false);
    }
    if (std::exchange(self->m_leftOutReason, false)) {
        self->tellIdleState();
    }
}

void SessionIpcTarget::tellLocked(bool locked)
{
    m_leftOutStatus = m_leftOutStatus && locked;
    Q_EMIT lockedChanged(locked);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("lockedChanged"), QJsonArray{locked});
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
    const QString output = QString::fromUtf8(event.outputName.data(), static_cast<qsizetype>(event.outputName.size()));
    const qint64 timestampMs = static_cast<qint64>(event.timestampMs);

    const QVariantMap payload{
        {QStringLiteral("windowId"), windowId},
        {QStringLiteral("appId"), appId},
        {QStringLiteral("output"), output},
        {QStringLiteral("timestampMs"), timestampMs},
    };
    const QPointer<SessionIpcTarget> guard(self);
    Q_EMIT self->systemBell(payload);
    if (guard && guard->m_router) {
        const QJsonObject obj{
            {QStringLiteral("windowId"), windowId},
            {QStringLiteral("appId"), appId},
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

bool SessionIpcTarget::quit(bool confirm)
{
    if (!confirm) {
        fail(PhosphorIpc::ErrorCode::NotConfirmed,
             QStringLiteral("This closes all apps of the session. Give confirm=true to do it"));
        return false;
    }
    if (m_session) {
        return m_session->requestQuit();
    }
    QCoreApplication::quit();
    return true;
}

bool SessionIpcTarget::lock()
{
    if (!m_session) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Session manager is unavailable"));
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
    const bool reduced = isReduced();
    QVariantMap status;
    if (m_session) {
        status = m_session->statusMap();
        if (reduced) {
            // They have paths. lockedChanged tells the clients to ask again after the unlock.
            m_leftOutStatus = true;
            status.remove(QStringLiteral("ipcSocketPath"));
            status.remove(QStringLiteral("lockCommand"));
        }
    } else {
        status.insert(QStringLiteral("running"), m_compositor != nullptr);
        status.insert(QStringLiteral("locked"), m_compositor ? m_compositor->isSessionLocked() : false);
    }
    // The version of the running compositor. After an update, phosphorctl can have a newer one.
    status.insert(QStringLiteral("version"), QStringLiteral(PHOSPHOR_VERSION_STRING));
    return status;
}

void SessionIpcTarget::tellIdleState()
{
    const SessionManager::IdleState idle = m_session->idleState();
    const QVariantMap state{{QStringLiteral("idle"), idle.idle},
                            {QStringLiteral("inhibited"), idle.inhibited},
                            {QStringLiteral("inhibitorCount"), static_cast<int>(idle.inhibitorCount)}};
    Q_EMIT idleChanged(state);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("idleChanged"),
                                 QJsonArray{QJsonObject::fromVariantMap(state)});
    }
}

void SessionIpcTarget::tellIdleClaim()
{
    const QVariantMap claim{{QStringLiteral("claimed"), m_session->isIdleClaimed()},
                            {QStringLiteral("claimedBy"), m_session->idleClaimedBy()}};
    Q_EMIT idleClaimChanged(claim);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("idleClaimChanged"),
                                 QJsonArray{QJsonObject::fromVariantMap(claim)});
    }
}

QVariantMap SessionIpcTarget::inhibitIdle(const QString& reason, int minutes, bool untilDisconnect)
{
    if (reason.trimmed().isEmpty()) {
        failArgument(QLatin1StringView("reason"), QStringLiteral("The reason is empty"));
        return {};
    }
    if (minutes < 0 || minutes > MaxIdleHoldMinutes) {
        failArgument(QLatin1StringView("minutes"),
                     QStringLiteral("minutes must be from 0 to %1").arg(MaxIdleHoldMinutes));
        return {};
    }
    if (!m_session) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Session manager is unavailable"));
        return {};
    }
    const auto id = m_session->inhibitIdle({.app = processName(connectionPid()),
                                            .reason = reason.trimmed(),
                                            .duration = std::chrono::minutes(minutes),
                                            .connection = untilDisconnect ? connectionId() : 0});
    if (!id) {
        fail(PhosphorIpc::ErrorCode::Unavailable, id.error());
        return {};
    }
    return {{QStringLiteral("id"), *id}};
}

bool SessionIpcTarget::releaseIdle(const QString& id)
{
    if (m_session && m_session->releaseIdle(id)) {
        return true;
    }
    return fail(IpcErrorCode::NoIdleHold, QStringLiteral("Unknown hold: %1").arg(id));
}

bool SessionIpcTarget::claimIdle()
{
    if (!m_session) {
        return fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Session manager is unavailable"));
    }
    const auto claimed = m_session->claimIdle(connectionId(), processName(connectionPid()));
    if (!claimed) {
        return fail(PhosphorIpc::ErrorCode::Unavailable, claimed.error());
    }
    return true;
}

QVariantList SessionIpcTarget::inhibitors()
{
    const bool hasReason = !isReduced();
    QVariantList list;
    if (!m_session) {
        return list;
    }
    for (const IdleInhibitor& inhibitor : m_session->idleInhibitors()) {
        QVariantMap entry{{QStringLiteral("id"), inhibitor.id},
                          {QStringLiteral("app"), inhibitor.app},
                          {QStringLiteral("kind"), inhibitor.kind}};
        if (hasReason) {
            entry.insert(QStringLiteral("reason"), inhibitor.reason);
        } else {
            m_leftOutReason = m_leftOutReason || !inhibitor.reason.isEmpty();
        }
        list.append(entry);
    }
    return list;
}

void SessionIpcTarget::handleCapturesChanged(void* userData)
{
    auto* const self = static_cast<SessionIpcTarget*>(userData);
    const QVariantMap state{
        {QStringLiteral("count"), static_cast<int>(self->m_compositor->imageCopyCapture().captureCount())}};
    const QPointer<SessionIpcTarget> guard(self);
    Q_EMIT self->capturesChanged(state);
    if (guard && guard->m_router) {
        guard->m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("capturesChanged"),
                                        QJsonArray{QJsonObject::fromVariantMap(state)});
    }
}

QVariantList SessionIpcTarget::captures()
{
    // It has no private field, so a reduced answer is the whole one.
    (void)isReduced();
    QVariantList list;
    if (!requireCompositor()) {
        return list;
    }
    for (const ExtImageCopyCaptureGlobal::Capture& capture : m_compositor->imageCopyCapture().captures()) {
        const OutputCold* const output = m_compositor->outputs().cold(capture.output);
        const ViewCold* const view = m_compositor->views().cold(capture.view);
        list.append(QVariantMap{
            {QStringLiteral("id"), QStringLiteral("capture-%1").arg(capture.id)},
            {QStringLiteral("app"), processName(capture.pid)},
            {QStringLiteral("source"), capture.isWindow ? QStringLiteral("window") : QStringLiteral("output")},
            {QStringLiteral("output"), output ? QString::fromStdString(output->name) : QString()},
            {QStringLiteral("windowId"), view ? QString::fromStdString(view->stableId) : QString()},
        });
    }
    return list;
}

bool SessionIpcTarget::failProjectSession(const QString& name, const char* fallback, const QString& message)
{
    if (!ProjectSessionStore::isValidSessionName(name)) {
        return failArgument(QLatin1StringView("name"), message);
    }
    return fail(m_projectSessions.isMissing(name) ? IpcErrorCode::NoProjectSession : fallback, message);
}

QVariantMap SessionIpcTarget::saveProjectSession(const QString& name)
{
    if (!requireCompositor()) {
        return {};
    }
    QString error;
    QVariantMap summary;
    if (!m_projectSessions.saveSession(*m_compositor, name, &error, &summary)) {
        // A new name has no file yet, so only the name itself can be wrong.
        if (ProjectSessionStore::isValidSessionName(name)) {
            fail(PhosphorIpc::ErrorCode::WriteFailed, error);
        } else {
            failArgument(QLatin1StringView("name"), error);
        }
        return {};
    }
    const QByteArray nameUtf8 = name.toUtf8();
    m_compositor->setActiveProjectName(
        std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())));
    // The caller gets the path of the file. The event goes to each program that listens.
    QVariantMap told = summary;
    told.remove(QStringLiteral("path"));
    Q_EMIT projectSessionSaved(told);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("projectSessionSaved"),
                                 QJsonArray{QJsonObject::fromVariantMap(told)});
    }
    return summary;
}

QVariantMap SessionIpcTarget::restoreProjectSession(const QString& name)
{
    if (!requireCompositor()) {
        return {};
    }
    const ProjectSessionRestoreResult res = m_projectSessions.restoreSession(*m_compositor, name);
    if (!res.ok) {
        failProjectSession(name, IpcErrorCode::InvalidProjectSession, res.error);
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
        return failProjectSession(name, PhosphorIpc::ErrorCode::WriteFailed, error);
    }
    const QVariantMap project{{QStringLiteral("name"), name}};
    Q_EMIT projectSessionDeleted(project);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("session"), QStringLiteral("projectSessionDeleted"),
                                 QJsonArray{QJsonObject::fromVariantMap(project)});
    }
    return true;
}

QVariantMap SessionIpcTarget::describeActiveProject() const
{
    const std::string_view name = m_compositor ? m_compositor->activeProjectSession() : std::string_view();
    return {{QStringLiteral("name"), QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()))}};
}

QVariantMap SessionIpcTarget::activeProject()
{
    return requireCompositor() ? describeActiveProject() : QVariantMap{};
}

} // namespace Phosphor
