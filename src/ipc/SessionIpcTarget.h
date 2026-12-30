// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>
#include <ipc/StateEvent.h>

#include <config/ProjectSessionStore.h>

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;
class SessionManager;
struct SystemBellEvent;

/**
 * @brief IPC target registered under "session" (workspace#6 Phase 11, workspace#106).
 *
 * Exposes session.quit, session.lock, session.status, the holds of the idle time (inhibitIdle, releaseIdle,
 * inhibitors, workspace#203), the captures of the screen (captures), and atomic named project
 * session management (saveProjectSession, restoreProjectSession, activeProject,
 * listProjectSessions, deleteProjectSession), and broadcasts session events
 * including system bell notifications (workspace#188).
 */
class SessionIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    /// The longest time of session.inhibitIdle: one week.
    static constexpr int MaxIdleHoldMinutes = 7 * 24 * 60;

    SessionIpcTarget(Compositor* compositor, SessionManager* session, PhosphorIpc::IpcRouter* router,
                     QObject* parent = nullptr);
    ~SessionIpcTarget() override;

    void setProjectSessionDirectory(const QString& directory);

    /// Closes all apps, so it needs @p confirm.
    Q_INVOKABLE bool quit(bool confirm = false);
    Q_INVOKABLE bool lock();
    Q_INVOKABLE QVariantMap status();
    Q_INVOKABLE QVariantMap inhibitIdle(const QString& reason, int minutes = 0, bool untilDisconnect = false);
    Q_INVOKABLE bool releaseIdle(const QString& id);
    Q_INVOKABLE bool claimIdle();
    Q_INVOKABLE QVariantList inhibitors();
    Q_INVOKABLE QVariantList captures();
    Q_INVOKABLE QVariantMap saveProjectSession(const QString& name);
    Q_INVOKABLE QVariantMap restoreProjectSession(const QString& name);
    Q_INVOKABLE QStringList listProjectSessions();
    Q_INVOKABLE bool deleteProjectSession(const QString& name);
    /// The `name` of the project session that was saved or restored last. Empty: there is none.
    Q_INVOKABLE QVariantMap activeProject();

Q_SIGNALS:
    void lockedChanged(bool locked);
    void idleChanged(const QVariantMap& state);
    void idleClaimChanged(const QVariantMap& claim);
    void capturesChanged(const QVariantMap& state);
    void projectSessionSaved(const QVariantMap& summary);
    void projectSessionRestored(const QVariantMap& result);
    void projectSessionDeleted(const QVariantMap& project);
    void activeProjectChanged(const QVariantMap& project);
    void systemBell(const QVariantMap& event);

private:
    void tellIdleState();
    void tellIdleClaim();
    void tellLocked(bool locked);
    static void handleUnlocked(void* userData);
    /// Fails the call for @p name. @p fallback is the code when the name is good and its file is there.
    bool failProjectSession(const QString& name, const char* fallback, const QString& message);
    [[nodiscard]] QVariantMap describeActiveProject() const;
    static void handleCapturesChanged(void* userData);
    static void handleSystemBell(void* userData, const SystemBellEvent& event);

    SessionManager* m_session = nullptr;
    PhosphorIpc::IpcRouter* m_router = nullptr;
    ProjectSessionStore m_projectSessions;
    StateEvent m_activeProject;
    /// An answer behind the lock had no reason, so the clients ask again after the unlock.
    bool m_leftOutReason = false;
    /// An answer of status() had no private fields, and lockedChanged did not tell of an unlock since.
    bool m_leftOutStatus = false;
};

} // namespace Phosphor
