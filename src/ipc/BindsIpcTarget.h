// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorIpc/IpcCallContext.h>

#include <QObject>
#include <QPointer>
#include <QVariantList>
#include <QVariantMap>

#include <functional>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;
class PhosphorConfigManager;
class PluginHost;
class SessionManager;
class XwaylandManager;

/**
 * @brief IPC target registered under "binds" (workspace#6 Phase 11).
 *
 * Exposes binds.list and binds.reload, and broadcasts binds.reloaded events.
 */
class BindsIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    BindsIpcTarget(Compositor* compositor, PhosphorConfigManager* config, XwaylandManager* xwayland,
                   SessionManager* session, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~BindsIpcTarget() override = default;

    void setOnReloadedCallback(std::function<void(bool)> callback);
    void setPluginHost(PluginHost* pluginHost);

    Q_INVOKABLE QVariantList list();
    Q_INVOKABLE QVariantMap reload();

    void emitReloaded();

Q_SIGNALS:
    void reloaded(const QVariantList& binds);

private:
    Compositor* m_compositor = nullptr;
    PhosphorConfigManager* m_config = nullptr;
    XwaylandManager* m_xwayland = nullptr;
    SessionManager* m_session = nullptr;
    PhosphorIpc::IpcRouter* m_router = nullptr;
    QPointer<PluginHost> m_pluginHost;
    std::function<void(bool)> m_onReloaded;
};

} // namespace Phosphor
