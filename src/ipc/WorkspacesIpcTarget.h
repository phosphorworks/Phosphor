// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>
#include <ipc/StateEvent.h>

#include <core/Handle.h>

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
 * steps along the row, layout modes and tags. Broadcasts workspaceChanged,
 * workspacesUpdated, activeOutputChanged, tagsChanged and settingsChanged events.
 */
class WorkspacesIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    WorkspacesIpcTarget(Compositor* compositor, PlacementController* placement, PhosphorIpc::IpcRouter* router,
                        QObject* parent = nullptr);
    ~WorkspacesIpcTarget() override;

    Q_INVOKABLE QVariantList list();
    /// The workspace settings that apply now: mode, dynamic, count, wrap and names. While the session is not locked,
    /// also privateTags and redactionMode.
    Q_INVOKABLE QVariantMap settings();
    Q_INVOKABLE bool setMode(const QString& mode);
    /// Name a workspace until the session ends. An empty name takes the name away. A dynamic workspace with a name
    /// stays when it is empty.
    Q_INVOKABLE bool rename(const QString& workspace, const QString& name);
    Q_INVOKABLE bool setPinned(const QString& workspace, bool pinned);
    Q_INVOKABLE bool activate(const QString& workspace);
    /// Only with workspaces for each output. The workspace that shows there stays active.
    Q_INVOKABLE bool moveToOutput(const QString& workspace, const QString& output);
    Q_INVOKABLE bool activateOnOutput(const QString& workspace, const QString& output);
    /// The answer has `changed`, which is false at the end of the row.
    Q_INVOKABLE QVariantMap activateDirection(const QString& direction, const QString& output = {}, bool wrap = false);
    /// Without a name and with dynamic workspaces, this gives the empty workspace at the end of the row.
    Q_INVOKABLE QVariantMap create(const QString& name = {});
    Q_INVOKABLE QVariantMap createOnOutput(const QString& name, const QString& output);
    Q_INVOKABLE bool remove(const QString& workspace);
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
    Q_INVOKABLE QVariantMap privacyRedactionMode();
    /// The state that a shell shows: the workspaces, tags, windows, tab groups, portals and scratchpads,
    /// `fullscreenOutputs`, the names of the outputs that show a fullscreen window now, and `activeOutput`, the
    /// output of the active window, or the one below the pointer.
    Q_INVOKABLE QVariantMap liveSnapshot();

Q_SIGNALS:
    void workspaceChanged(const QVariantMap& workspace);
    void workspacesUpdated(const QVariantList& workspaces);
    /// The pointer went to @p output while no window is active. This does not tell that another window is active, or
    /// that the active window moved to another output.
    void activeOutputChanged(const QString& output);
    /// The answer of listTags() for no output.
    void tagsChanged(const QVariantMap& tags);
    /// The answer of settings().
    void settingsChanged(const QVariantMap& settings);

private:
    /// Every workspace, also for an event, which must not ask isReduced().
    [[nodiscard]] QVariantList describeAll() const;
    [[nodiscard]] QVariantMap describeWorkspace(WorkspaceId id) const;
    [[nodiscard]] QString activeOutputName() const;
    [[nodiscard]] QVariantMap describeTags(OutputId output) const;
    [[nodiscard]] QVariantMap describeSettings(bool withPrivateFields) const;
    /// The mode that places the windows of the workspace, also when the workspace has no mode of its own.
    [[nodiscard]] WorkspaceLayoutMode runningLayoutMode(WorkspaceId id) const;
    /// Wire name of the running layout mode (built-in alias or canonical custom plugin modeId).
    [[nodiscard]] QString runningLayoutModeName(WorkspaceId id) const;

    bool m_broadcastQueued = false;
    PhosphorIpc::IpcRouter* m_router = nullptr;
    StateEvent m_tags;
    StateEvent m_settings;
};

} // namespace Phosphor
