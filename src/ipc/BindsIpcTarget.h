// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>

#include <QObject>
#include <QVariantList>
#include <QVariantMap>

#include <string_view>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;

/**
 * @brief IPC target registered under "binds" (workspace#6 Phase 11).
 *
 * Exposes binds.list, binds.actions, binds.run, binds.submap and binds.setSubmap, and broadcasts
 * binds.reloaded and binds.submapChanged events. config.reload reads the binds again.
 */
class BindsIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    BindsIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~BindsIpcTarget() override;

    Q_INVOKABLE QVariantList list();
    Q_INVOKABLE QVariantList actions();
    Q_INVOKABLE QVariantMap run(const QString& action, bool confirm = false);
    Q_INVOKABLE QVariantMap submap();
    Q_INVOKABLE bool setSubmap(const QString& name);

    /// Broadcasts binds.reloaded after a reload of the configuration. It has no binds, because their commands have
    /// paths of files, and the event also goes out while the session is locked.
    void emitReloaded();

Q_SIGNALS:
    void reloaded();
    void submapChanged(const QString& submap);

private:
    static void handleSubmapChanged(void* userData, std::string_view submap);
    PhosphorIpc::IpcRouter* m_router = nullptr;
};

} // namespace Phosphor
