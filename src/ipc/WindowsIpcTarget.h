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
struct ViewCold;

/// The fields of a window that nobody gets while the session is locked: the title, the tag and the description.
void addPrivateViewFields(QVariantMap& view, const ViewCold& cold);

/**
 * @brief IPC target registered under "windows" (workspace#6 Phase 6).
 *
 * Exposes window inspection and control verbs (list, focus, close,
 * moveToWorkspace, moveToOutput, pinToWorkspace, setSticky, setFloating,
 * setFullscreen, setMaximized, setShaded, setGeometry, setProperties and others) and broadcasts window lifecycle events
 * via IpcRouter::broadcastEvent(). While the session is locked, the answers and the events have no private field of a
 * window. After the unlock, windowMetadataChanged comes for each window.
 */
class WindowsIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    WindowsIpcTarget(Compositor* compositor, PlacementController* placement, PhosphorIpc::IpcRouter* router,
                     QObject* parent = nullptr);
    ~WindowsIpcTarget() override;

    Q_INVOKABLE QVariantList list();
    Q_INVOKABLE QVariantMap get(const QString& windowId);
    /// The window with the focus. The answer is empty when no window has it.
    Q_INVOKABLE QVariantMap active();
    Q_INVOKABLE bool focus(const QString& windowId);
    /// The answer has `changed`, which is false when no window is in that direction.
    Q_INVOKABLE QVariantMap focusDirection(const QString& direction);
    /// A shell gives the token to an app that a command activates. The app then gives the focus to its own window.
    Q_INVOKABLE QVariantMap createActivationToken(const QString& appId = {});
    Q_INVOKABLE bool close(const QString& windowId);
    Q_INVOKABLE bool moveToWorkspace(const QString& windowId, const QString& workspace);
    Q_INVOKABLE bool moveToOutput(const QString& windowId, const QString& output);
    Q_INVOKABLE bool pinToWorkspace(const QString& windowId, const QString& workspace);
    Q_INVOKABLE bool unpinFromWorkspace(const QString& windowId, const QString& workspace);
    Q_INVOKABLE bool setWorkspaces(const QString& windowId, const QStringList& workspaces);
    Q_INVOKABLE bool setSticky(const QString& windowId, bool sticky);
    Q_INVOKABLE bool setFloating(const QString& windowId, bool floating);
    Q_INVOKABLE bool setFullscreen(const QString& windowId, bool fullscreen);
    Q_INVOKABLE bool setMaximized(const QString& windowId, bool maximized);
    Q_INVOKABLE bool setShaded(const QString& windowId, bool shaded);
    Q_INVOKABLE bool setMinimized(const QString& windowId, bool minimized);
    Q_INVOKABLE bool setGeometry(const QString& windowId, int x, int y, int width, int height);
    Q_INVOKABLE bool raise(const QString& windowId);
    Q_INVOKABLE bool lower(const QString& windowId);
    /// Each value wins over the window rules until the window closes. A null gives the property back to the rules.
    Q_INVOKABLE bool setProperties(const QString& windowId, const QVariantMap& properties);
    Q_INVOKABLE QVariantList listGroups();
    Q_INVOKABLE QVariantMap createGroup(const QString& windowId);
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
    /// `windowIds`: the stableId of each window, from the lowest to the highest.
    void stackingChanged(const QVariantMap& order);

private:
    [[nodiscard]] TabGroupId resolveGroup(const QString& groupOrWindowId) const;
    [[nodiscard]] QVariantMap describeView(ViewId id, bool withPrivateFields) const;
    [[nodiscard]] QVariantMap describeStacking() const;
    static void handleUnlocked(void* userData);
    void broadcastViewEvent(const QString& signalName, ViewId id);

    PhosphorIpc::IpcRouter* m_router = nullptr;
    StateEvent m_stacking;
};

} // namespace Phosphor
