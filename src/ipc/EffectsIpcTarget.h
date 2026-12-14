// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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

/**
 * @brief IPC target registered under "effects" (workspace#6 Phase 12).
 *
 * Exposes live controls for workspace overview, wobbly windows, backdrop blur,
 * animations, window shading, and tab groups, and broadcasts overviewChanged
 * and tabGroupsChanged events.
 */
class EffectsIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    EffectsIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~EffectsIpcTarget() override;

    Q_INVOKABLE QVariantMap status();
    Q_INVOKABLE bool setOverview(bool active);
    Q_INVOKABLE bool toggleOverview();
    Q_INVOKABLE bool setWobbly(bool enabled);
    Q_INVOKABLE bool setAnimations(bool enabled);
    Q_INVOKABLE bool setBlur(bool enabled, int radiusPx = -1, double strength = -1.0);
    Q_INVOKABLE bool shadeWindow(const QString& stableId, bool shaded);
    Q_INVOKABLE QString groupWindows(const QString& firstStableId, const QString& secondStableId);
    Q_INVOKABLE bool ungroupWindow(const QString& stableId);
    Q_INVOKABLE bool activateTab(const QString& stableId);
    Q_INVOKABLE QVariantList listTabGroups();

Q_SIGNALS:
    void overviewChanged(bool active);
    void tabGroupsChanged();

private:
    static void handleOverviewChanged(void* userData, bool active);
    static void handleTabGroupsChanged(void* userData);

    Compositor* m_compositor = nullptr;
    PhosphorIpc::IpcRouter* m_router = nullptr;
};

} // namespace Phosphor
