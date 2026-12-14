// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorIpc/IpcCallContext.h>

#include <QObject>
#include <QVariantMap>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;
class SessionManager;

/**
 * @brief IPC target registered under "session" (workspace#6 Phase 11).
 *
 * Exposes session.quit, session.lock, and session.status, and broadcasts
 * session.lockedChanged events when ext_session_lock_v1 state transitions.
 */
class SessionIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    SessionIpcTarget(Compositor* compositor, SessionManager* session, PhosphorIpc::IpcRouter* router,
                     QObject* parent = nullptr);
    ~SessionIpcTarget() override = default;

    Q_INVOKABLE bool quit();
    Q_INVOKABLE bool lock();
    Q_INVOKABLE QVariantMap status();

Q_SIGNALS:
    void lockedChanged(bool locked);

private:
    Compositor* m_compositor = nullptr;
    SessionManager* m_session = nullptr;
    PhosphorIpc::IpcRouter* m_router = nullptr;
};

} // namespace Phosphor
