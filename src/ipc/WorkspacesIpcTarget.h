// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <PhosphorIpc/IpcCallContext.h>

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
class PlacementController;
enum class WorkspaceLayoutMode : std::uint8_t;

/**
 * @brief IPC target registered under "workspaces" (workspace#6 Phase 6, workspace#128).
 *
 * Exposes workspace listing, per-output creation and activation, removal,
 * steps along the row, and sticky or multi-workspace pinning. Broadcasts
 * workspaceChanged and workspacesUpdated events.
 */
class WorkspacesIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    WorkspacesIpcTarget(Compositor* compositor, PlacementController* placement, PhosphorIpc::IpcRouter* router,
                        QObject* parent = nullptr);
    ~WorkspacesIpcTarget() override = default;

    Q_INVOKABLE QVariantList list();
    /// The workspace settings that apply now: mode, dynamic, count, wrap and names.
    Q_INVOKABLE QVariantMap settings();
    Q_INVOKABLE bool setMode(const QString& mode);
    /// Name a workspace until the session ends. An empty name takes the name away. A dynamic workspace with a name
    /// stays when it is empty.
    Q_INVOKABLE bool rename(const QString& workspace, const QString& name);
    Q_INVOKABLE bool setPinned(const QString& workspace, bool pinned);
    Q_INVOKABLE bool activate(const QString& workspace);
    Q_INVOKABLE bool activateOnOutput(const QString& workspace, const QString& output);
    Q_INVOKABLE bool activateDirection(const QString& direction, const QString& output = {}, bool wrap = false);
    /// Without a name and with dynamic workspaces, this gives the empty workspace at the end of the row.
    Q_INVOKABLE QVariantMap create(const QString& name = {});
    Q_INVOKABLE QVariantMap createOnOutput(const QString& name, const QString& output);
    Q_INVOKABLE bool remove(const QString& workspace);
    Q_INVOKABLE bool moveWindow(const QString& windowId, const QString& workspace);
    Q_INVOKABLE bool pinWindow(const QString& windowId, const QString& workspace);
    Q_INVOKABLE bool unpinWindow(const QString& windowId, const QString& workspace);
    Q_INVOKABLE bool setWindowWorkspaces(const QString& windowId, const QStringList& workspaces);
    Q_INVOKABLE bool setWindowSticky(const QString& windowId, bool sticky);
    Q_INVOKABLE bool setLayoutMode(const QString& workspace, const QString& mode, const QString& scriptId = {});
    Q_INVOKABLE QVariantMap layoutMode(const QString& workspace);
    Q_INVOKABLE bool cycleLayoutMode(const QString& workspace = {});
    Q_INVOKABLE QVariantMap listTags(const QString& output = {});
    Q_INVOKABLE bool setActiveTags(const QStringList& tags, const QString& output = {});
    Q_INVOKABLE bool toggleActiveTag(const QString& tag, const QString& output = {});
    Q_INVOKABLE bool clearActiveTags(const QString& output = {});
    Q_INVOKABLE bool setTagPrivate(const QString& tag, bool isPrivate);
    Q_INVOKABLE QStringList privateTags();
    Q_INVOKABLE bool setPrivacyRedactionMode(const QString& mode);
    Q_INVOKABLE QString privacyRedactionMode();
    /// The state that a shell shows: the workspaces, tags, windows, tab groups, portals and scratchpads, and
    /// `fullscreenOutputs`, the names of the outputs that show a fullscreen window now.
    Q_INVOKABLE QVariantMap liveSnapshot();

Q_SIGNALS:
    void workspaceChanged(const QVariantMap& workspace);
    void workspacesUpdated(const QVariantList& workspaces);

private:
    [[nodiscard]] WorkspaceId resolveWorkspace(const QString& workspace) const noexcept;
    [[nodiscard]] OutputId resolveOutput(const QString& output) const noexcept;
    [[nodiscard]] ViewId resolveView(const QString& windowId) const noexcept;
    [[nodiscard]] QVariantMap describeWorkspace(WorkspaceId id) const;
    /// The mode that places the windows of the workspace, also when the workspace has no mode of its own.
    [[nodiscard]] WorkspaceLayoutMode runningLayoutMode(WorkspaceId id) const;

    bool m_broadcastQueued = false;
    Compositor* m_compositor = nullptr;
    PlacementController* m_placement = nullptr;
    PhosphorIpc::IpcRouter* m_router = nullptr;
};

} // namespace Phosphor
