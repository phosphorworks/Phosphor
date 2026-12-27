// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>
#include <ipc/StateEvent.h>

#include <QObject>
#include <QPointer>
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
 * @brief IPC target registered under "effects" (workspace#6 Phase 12).
 *
 * Exposes live controls for workspace overview, wobbly windows, backdrop blur,
 * animations, shader-pack inspection, and per-window rule/effects status, and
 * broadcasts overviewChanged, statusChanged and reloaded events. The setters change only the running state.
 */
class EffectsIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    EffectsIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~EffectsIpcTarget() override;

    /// Attach optional PlacementController for shader-pack, curve, and rule inspection.
    void setPlacementController(PlacementController* placement);

    Q_INVOKABLE QVariantMap status();
    Q_INVOKABLE QVariantMap packs();
    Q_INVOKABLE QVariantMap windowEffects(const QString& windowId);
    Q_INVOKABLE bool reloadRules();
    Q_INVOKABLE bool setOverview(bool active);
    Q_INVOKABLE bool toggleOverview();
    Q_INVOKABLE QVariantMap overviewState();
    Q_INVOKABLE bool setWobbly(bool enabled);
    Q_INVOKABLE bool setAnimations(bool enabled);
    Q_INVOKABLE bool setBlur(bool enabled, int radiusPx = -1, double strength = -1.0);

Q_SIGNALS:
    void overviewChanged(bool active);
    /// All of status(), after a change of a setting. The overview, an animation and a pack are no reason for it.
    void statusChanged(const QVariantMap& status);
    /// The window rules or a set of effect packs applied again.
    void reloaded(const QVariantMap& status);

private:
    /// The part of status() whose changes statusChanged() tells.
    [[nodiscard]] QVariantMap describeSettings() const;
    void tellReloadedSoon();
    static void handleOverviewChanged(void* userData, bool active);

    PhosphorIpc::IpcRouter* m_router = nullptr;
    bool m_reloadedQueued = false;
    StateEvent m_settings;
};

} // namespace Phosphor
