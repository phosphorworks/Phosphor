// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorIpc/IpcCallContext.h>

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
 * invocation for sandboxed Luau compositor plugins.
 */
class PluginsIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    PluginsIpcTarget(PluginHost* host, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~PluginsIpcTarget() override = default;

    Q_INVOKABLE QVariantMap status();
    Q_INVOKABLE QVariantList list();
    Q_INVOKABLE QVariantMap reload();
    Q_INVOKABLE bool enable(const QString& pluginId);
    Q_INVOKABLE bool disable(const QString& pluginId);
    Q_INVOKABLE QVariantMap invoke(const QString& pluginId, const QString& actionName, const QVariantMap& args = {});

Q_SIGNALS:
    void changed();

private:
    void broadcastChanged();

    QPointer<PluginHost> m_host;
    QPointer<PhosphorIpc::IpcRouter> m_router;
};

} // namespace Phosphor
