// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>

#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class PluginHost;

/**
 * @brief IPC target registered under "plugins" (Phase 13d).
 *
 * Exposes live inspection, reload, enable/disable, and custom action
 * invocation for sandboxed Luau compositor plugins. While the session is locked, and in the event, there is no path
 * of a file and no error text of a script.
 */
class PluginsIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    PluginsIpcTarget(PluginHost* host, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~PluginsIpcTarget() override;

    Q_INVOKABLE QVariantMap status();
    Q_INVOKABLE QVariantList list();
    Q_INVOKABLE QVariantMap reload();
    Q_INVOKABLE bool enable(const QString& pluginId);
    Q_INVOKABLE bool disable(const QString& pluginId);
    Q_INVOKABLE QVariantMap invoke(const QString& pluginId, const QString& actionName, const QVariantMap& args = {});

Q_SIGNALS:
    void changed();

private:
    [[nodiscard]] bool requireHost();
    void broadcastChanged();
    static void handleUnlocked(void* userData);

    QPointer<PluginHost> m_host;
    QPointer<PhosphorIpc::IpcRouter> m_router;
    /// An answer behind the lock had no private fields, so the clients ask again after the unlock.
    bool m_leftOut = false;
};

} // namespace Phosphor
