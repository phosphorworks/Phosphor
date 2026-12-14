// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <PhosphorIpc/IpcCallContext.h>

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;
class PlacementController;

/**
 * @brief IPC target registered under "workspaces" (workspace#6 Phase 6).
 *
 * Exposes workspace listing, activation, creation, removal, and window moves,
 * and broadcasts workspaceChanged / workspacesUpdated events.
 */
class WorkspacesIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    WorkspacesIpcTarget(Compositor* compositor, PlacementController* placement, PhosphorIpc::IpcRouter* router,
                        QObject* parent = nullptr);
    ~WorkspacesIpcTarget() override = default;

    Q_INVOKABLE QVariantList list();
    Q_INVOKABLE bool activate(const QString& workspace);
    Q_INVOKABLE QVariantMap create(const QString& name = {});
    Q_INVOKABLE bool remove(const QString& workspace);
    Q_INVOKABLE bool moveWindow(const QString& windowId, const QString& workspace);

Q_SIGNALS:
    void workspaceChanged(const QVariantMap& workspace);
    void workspacesUpdated(const QVariantList& workspaces);

private:
    [[nodiscard]] WorkspaceId resolveWorkspace(const QString& workspace) const noexcept;
    [[nodiscard]] ViewId resolveView(const QString& windowId) const noexcept;
    [[nodiscard]] QVariantMap describeWorkspace(WorkspaceId id) const;

    Compositor* m_compositor = nullptr;
    PlacementController* m_placement = nullptr;
    PhosphorIpc::IpcRouter* m_router = nullptr;
};

} // namespace Phosphor
