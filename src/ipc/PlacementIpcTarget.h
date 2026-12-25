// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorIpc/IpcCallContext.h>

#include <QObject>
#include <QString>
#include <QVariantMap>

namespace Phosphor {

class Compositor;
class PlacementController;

/**
 * @brief IPC target registered under "placement" (workspace#6 Phase 6).
 *
 * Exposes status and direct placement actions backed by the in-process
 * EngineRuntime and atomic Compositor layout transactions.
 */
class PlacementIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    PlacementIpcTarget(Compositor* compositor, PlacementController* placement, QObject* parent = nullptr);
    ~PlacementIpcTarget() override = default;

    Q_INVOKABLE QVariantMap status();
    /// Reads the changed files of the placement engine, also while the reload after a change is off.
    Q_INVOKABLE bool reload();
    Q_INVOKABLE bool retile(const QString& screenId = {});
    Q_INVOKABLE bool toggleFloat(const QString& windowId);
    Q_INVOKABLE bool resizeStep(const QString& windowId, const QString& edges, int dx, int dy);

private:
    Compositor* m_compositor = nullptr;
    PlacementController* m_placement = nullptr;
};

} // namespace Phosphor
