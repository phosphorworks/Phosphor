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

/**
 * @brief IPC target registered under "windows" (workspace#6 Phase 6).
 *
 * Exposes window inspection and control verbs (list, focus, close,
 * moveToWorkspace, moveToOutput, setFloating, setFullscreen, setMaximized) and
 * broadcasts window lifecycle events via IpcRouter::broadcastEvent().
 */
class WindowsIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    WindowsIpcTarget(Compositor* compositor, PlacementController* placement, PhosphorIpc::IpcRouter* router,
                     QObject* parent = nullptr);
    ~WindowsIpcTarget() override = default;

    Q_INVOKABLE QVariantList list();
    Q_INVOKABLE QVariantMap get(const QString& windowId);
    Q_INVOKABLE bool focus(const QString& windowId);
    Q_INVOKABLE bool focusDirection(const QString& direction);
    Q_INVOKABLE bool close(const QString& windowId);
    Q_INVOKABLE bool moveToWorkspace(const QString& windowId, const QString& workspace);
    Q_INVOKABLE bool moveToOutput(const QString& windowId, const QString& outputName);
    Q_INVOKABLE bool setFloating(const QString& windowId, bool floating);
    Q_INVOKABLE bool setFullscreen(const QString& windowId, bool fullscreen);
    Q_INVOKABLE bool setMaximized(const QString& windowId, bool maximized);
    Q_INVOKABLE QVariantList listGroups();
    Q_INVOKABLE QString createGroup(const QString& windowId);
    Q_INVOKABLE bool addToGroup(const QString& groupOrWindowId, const QString& windowId);
    Q_INVOKABLE bool removeFromGroup(const QString& windowId);
    Q_INVOKABLE bool activateTab(const QString& groupOrWindowId, const QString& windowId = {});
    Q_INVOKABLE bool cycleTab(const QString& groupOrWindowId, int delta = 1);
    Q_INVOKABLE bool addTag(const QString& windowId, const QString& tag);
    Q_INVOKABLE bool removeTag(const QString& windowId, const QString& tag);
    Q_INVOKABLE bool setTags(const QString& windowId, const QStringList& tags);
    Q_INVOKABLE bool setPrivate(const QString& windowId, bool isPrivate);
    Q_INVOKABLE QVariantMap createPortal(const QString& windowId, int x = -1, int y = -1, int width = 0,
                                         int height = 0);
    Q_INVOKABLE bool removePortal(const QString& portalOrWindowId);
    Q_INVOKABLE bool togglePortal(const QString& windowId);
    Q_INVOKABLE QVariantList listPortals();
    Q_INVOKABLE bool setPortalGeometry(const QString& portalId, int x, int y, int width, int height);
    Q_INVOKABLE bool bindScratchpad(const QString& name, const QString& windowId,
                                    const QString& scope = QStringLiteral("global"), const QString& project = {});
    Q_INVOKABLE bool unbindScratchpad(const QString& name);
    Q_INVOKABLE bool toggleScratchpad(const QString& name);
    Q_INVOKABLE bool showScratchpad(const QString& name);
    Q_INVOKABLE bool hideScratchpad(const QString& name);
    Q_INVOKABLE QVariantList listScratchpads();

Q_SIGNALS:
    void windowOpened(const QVariantMap& window);
    void windowClosed(const QString& windowId);
    void windowFocused(const QString& windowId);
    void windowGeometryChanged(const QVariantMap& window);
    void windowMetadataChanged(const QVariantMap& window);
    void windowStateChanged(const QVariantMap& window);
    void tabGroupsChanged(const QVariantList& groups);
    void portalsChanged(const QVariantList& portals);
    void scratchpadsChanged(const QVariantList& scratchpads);

private:
    [[nodiscard]] ViewId resolveView(const QString& windowId) const noexcept;
    [[nodiscard]] TabGroupId resolveGroup(const QString& groupOrWindowId) const noexcept;
    [[nodiscard]] WorkspaceId resolveWorkspace(const QString& workspace) const noexcept;
    [[nodiscard]] OutputId resolveOutput(const QString& outputName) const noexcept;
    [[nodiscard]] QVariantMap describeView(ViewId id) const;
    void broadcastViewEvent(const QString& signalName, ViewId id);

    Compositor* m_compositor = nullptr;
    PlacementController* m_placement = nullptr;
    PhosphorIpc::IpcRouter* m_router = nullptr;
};

} // namespace Phosphor
