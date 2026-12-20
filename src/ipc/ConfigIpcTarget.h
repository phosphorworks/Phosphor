// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorIpc/IpcCallContext.h>

#include <QObject>
#include <QPointer>
#include <QVariantMap>

#include <functional>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;
class PhosphorConfigManager;
class PlacementController;
class PluginHost;
class SessionManager;
class XwaylandManager;

/**
 * @brief IPC target registered under "config" (workspace#6 Phase 11).
 *
 * Exposes config.list, config.reload, config.validate, config.schema, and
 * config.diagnostics, and broadcasts config.reloaded events. config.reload also
 * reloads the settings file of the placement engine (engineConfigPath).
 */
class ConfigIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    ConfigIpcTarget(PhosphorConfigManager* config, Compositor* compositor, XwaylandManager* xwayland,
                    SessionManager* session, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~ConfigIpcTarget() override = default;

    void setOnReloadedCallback(std::function<void()> callback);
    void setPluginHost(PluginHost* pluginHost);
    void setPlacementController(PlacementController* placement) noexcept;

    Q_INVOKABLE QVariantMap list();
    Q_INVOKABLE QVariantMap reload();
    Q_INVOKABLE QVariantMap validate(const QString& path = {});
    Q_INVOKABLE QVariantMap schema();
    Q_INVOKABLE QVariantMap diagnostics();

    void emitReloaded(bool ok);

    /// The settings file of the placement engine (tiling, snapping, gaps, layouts), or an empty string when no
    /// placement engine runs.
    [[nodiscard]] QString engineConfigPath() const;

Q_SIGNALS:
    void reloaded(const QVariantMap& state);

private:
    [[nodiscard]] QVariantMap stateMap() const;

    PhosphorConfigManager* m_config = nullptr;
    Compositor* m_compositor = nullptr;
    XwaylandManager* m_xwayland = nullptr;
    SessionManager* m_session = nullptr;
    PhosphorIpc::IpcRouter* m_router = nullptr;
    QPointer<PluginHost> m_pluginHost;
    PlacementController* m_placement = nullptr;
    std::function<void()> m_onReloaded;
};

} // namespace Phosphor
