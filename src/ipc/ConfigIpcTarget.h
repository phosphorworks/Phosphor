// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>

#include <QJsonValue>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>

#include <expected>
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
struct ConfigChangeError;
struct ConfigKey;

/**
 * @brief IPC target registered under "config" (workspace#6 Phase 11).
 *
 * config.list, config.validate, config.schema and config.diagnostics tell the state of the whole configuration.
 * config.get, config.set and config.unset work on one setting. config.changed tells the paths of the settings that got
 * another value, also after a reload, and config.reloaded tells each reload. config.reload also reloads the files of
 * the placement engine, and config.reloadEngine reloads only those.
 */
class ConfigIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    ConfigIpcTarget(PhosphorConfigManager* config, Compositor* compositor, XwaylandManager* xwayland,
                    SessionManager* session, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~ConfigIpcTarget() override = default;

    void setOnReloadedCallback(std::function<void()> callback);
    /// @p callback runs after config.set and config.unset, with the path of the setting.
    void setOnSettingChangedCallback(std::function<void(const QString& path)> callback);
    /// @p callback runs when the configuration has new values that the compositor does not have yet.
    /// @p appliesOutputs is true when the entries of the outputs apply next.
    void setBeforeApplyCallback(std::function<void(bool appliesOutputs)> callback);
    void setPluginHost(PluginHost* pluginHost);
    void setPlacementController(PlacementController* placement) noexcept;

    Q_INVOKABLE QVariantMap list();
    Q_INVOKABLE QVariantMap get(const QString& path);
    Q_INVOKABLE bool set(const QString& path, const QVariant& value, bool persist = true);
    Q_INVOKABLE bool unset(const QString& path, bool persist = true);
    Q_INVOKABLE QVariantMap reload();
    /// Reads the changed files of the placement engine: its settings, rules, layouts, templates and tiling scripts.
    Q_INVOKABLE bool reloadEngine();
    Q_INVOKABLE QVariantMap validate(const QString& path = {});
    Q_INVOKABLE QVariantMap schema();
    Q_INVOKABLE QVariantMap diagnostics();

    void emitReloaded(bool ok);

    /// Null without a configuration
    [[nodiscard]] PhosphorConfigManager* config() const noexcept
    {
        return m_config;
    }
    /// Changes the setting @p path in the file and applies it, as config.set does. An undefined @p value goes back to
    /// the default.
    std::expected<void, ConfigChangeError> save(const QString& path, const QJsonValue& value);
    /// The IPC error for a change that failed
    [[nodiscard]] static const char* errorCodeOf(const ConfigChangeError& error);

    /// The settings file of the placement engine (tiling, snapping, gaps, layouts), or an empty string when no
    /// placement engine runs.
    [[nodiscard]] QString engineConfigPath() const;

Q_SIGNALS:
    void reloaded(const QVariantMap& state);
    void changed(const QStringList& paths);

private:
    /// The setting @p path. Without one, it sends the error and gives null.
    [[nodiscard]] const ConfigKey* requireSetting(const QString& path);
    /// Changes the setting and applies it. An undefined @p value goes back to the default.
    std::expected<void, ConfigChangeError> applyChange(const ConfigKey& key, const QJsonValue& value, bool persists);
    /// Like applyChange(), and sends the error.
    bool change(const ConfigKey& key, const QJsonValue& value, bool persists);
    /// Tells the settings that have another value than in @p before.
    void tellChanges(const QMap<QString, QJsonValue>& before);

    [[nodiscard]] QVariantMap stateMap() const;

    PhosphorConfigManager* m_config = nullptr;
    XwaylandManager* m_xwayland = nullptr;
    SessionManager* m_session = nullptr;
    PhosphorIpc::IpcRouter* m_router = nullptr;
    QPointer<PluginHost> m_pluginHost;
    std::function<void()> m_onReloaded;
    std::function<void(bool appliesOutputs)> m_beforeApply;
    std::function<void(const QString& path)> m_onSettingChanged;
};

} // namespace Phosphor
