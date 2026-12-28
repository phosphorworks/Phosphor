// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/ConfigIpcTarget.h>

#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <placement/PlacementController.h>
#include <scripting/PluginHost.h>
#include <session/SessionManager.h>
#include <xwayland/XwaylandManager.h>

#include <PhosphorEngineRuntime/EngineRuntime.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

namespace Phosphor {

ConfigIpcTarget::ConfigIpcTarget(PhosphorConfigManager* config, Compositor* compositor, XwaylandManager* xwayland,
                                 SessionManager* session, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , IpcTargetContext(compositor)
    , m_config(config)
    , m_xwayland(xwayland)
    , m_session(session)
    , m_router(router)
{
}

void ConfigIpcTarget::setOnReloadedCallback(std::function<void()> callback)
{
    m_onReloaded = std::move(callback);
}

void ConfigIpcTarget::setOnSettingChangedCallback(std::function<void(const QString& path)> callback)
{
    m_onSettingChanged = std::move(callback);
}

void ConfigIpcTarget::setBeforeApplyCallback(std::function<void(bool appliesOutputs)> callback)
{
    m_beforeApply = std::move(callback);
}

void ConfigIpcTarget::setPluginHost(PluginHost* pluginHost)
{
    m_pluginHost = pluginHost;
}

void ConfigIpcTarget::setPlacementController(PlacementController* placement) noexcept
{
    m_placement = placement;
}

QString ConfigIpcTarget::engineConfigPath() const
{
    const PhosphorEngineRuntime::Settings* const settings =
        m_placement && m_placement->runtime() ? m_placement->runtime()->settings() : nullptr;
    return settings ? settings->configFilePath() : QString();
}

QVariantMap ConfigIpcTarget::stateMap() const
{
    QVariantMap state = m_config->toVariantMap();
    if (const QString enginePath = engineConfigPath(); !enginePath.isEmpty()) {
        state.insert(QStringLiteral("engineConfigPath"), enginePath);
    }
    return state;
}

QVariantMap ConfigIpcTarget::list()
{
    if (!m_config) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Configuration manager is unavailable"));
        return {};
    }
    return stateMap();
}

const ConfigKey* ConfigIpcTarget::requireSetting(const QString& path)
{
    if (!m_config || !m_compositor) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Configuration manager is unavailable"));
        return nullptr;
    }
    const auto key = findConfigKey(path);
    if (!key) {
        failArgument(QLatin1StringView("path"), key.error());
        return nullptr;
    }
    return *key;
}

QVariantMap ConfigIpcTarget::get(const QString& path)
{
    const ConfigKey* const key = requireSetting(path);
    if (!key) {
        return {};
    }
    const ConfigSetting setting = m_config->setting(*key);
    return {{QStringLiteral("value"), setting.value.toVariant()},
            {QStringLiteral("default"), setting.defaultValue.toVariant()},
            {QStringLiteral("saved"), setting.isSaved}};
}

bool ConfigIpcTarget::set(const QString& path, const QVariant& value, bool persist)
{
    const ConfigKey* const key = requireSetting(path);
    if (!key) {
        return false;
    }
    QJsonValue wanted = QJsonValue::fromVariant(value);
    // On a command line, the transform 90 and the keyboard variant 3 look like numbers.
    if (wanted.isDouble() && (key->type == ConfigKey::Type::Text || key->type == ConfigKey::Type::Word)) {
        wanted = value.toString();
    }
    return change(*key, wanted, persist);
}

bool ConfigIpcTarget::unset(const QString& path, bool persist)
{
    const ConfigKey* const key = requireSetting(path);
    return key && change(*key, QJsonValue::Undefined, persist);
}

bool ConfigIpcTarget::change(const ConfigKey& key, const QJsonValue& value, bool persists)
{
    const auto done = applyChange(key, value, persists);
    if (!done && done.error().kind == ConfigChangeError::Kind::WrongValue) {
        return failArgument(value.isUndefined() ? QLatin1StringView("path") : QLatin1StringView("value"),
                            done.error().reason);
    }
    return done || fail(errorCodeOf(done.error()), done.error().reason);
}

const char* ConfigIpcTarget::errorCodeOf(const ConfigChangeError& error)
{
    switch (error.kind) {
    case ConfigChangeError::Kind::WrongValue:
        return PhosphorIpc::ErrorCode::InvalidArg;
    case ConfigChangeError::Kind::FaultyFile:
        return IpcErrorCode::InvalidConfig;
    case ConfigChangeError::Kind::NoFile:
        return PhosphorIpc::ErrorCode::NotSupported;
    case ConfigChangeError::Kind::NotWritten:
        break;
    }
    return PhosphorIpc::ErrorCode::WriteFailed;
}

std::expected<void, ConfigChangeError> ConfigIpcTarget::save(const QString& path, const QJsonValue& value)
{
    const auto key = findConfigKey(path);
    if (!key) {
        return std::unexpected(ConfigChangeError{.kind = ConfigChangeError::Kind::WrongValue, .reason = key.error()});
    }
    return applyChange(**key, value, /*persists=*/true);
}

std::expected<void, ConfigChangeError> ConfigIpcTarget::applyChange(const ConfigKey& key, const QJsonValue& value,
                                                                    bool persists)
{
    const PhosphorConfigManager before = *m_config;
    if (auto done = m_config->changeSetting(key, value, persists, m_compositor->input().keyboardConfig()); !done) {
        return done;
    }
    if (m_beforeApply) {
        m_beforeApply(m_config->activeProfileName() != before.activeProfileName()
                      || m_config->outputEntries() != before.outputEntries());
    }
    const QString path(key.path);
    m_config->applySetting(path, before, *m_compositor, m_xwayland, m_session);
    if (m_pluginHost && path.startsWith(QLatin1StringView("plugins."))) {
        m_pluginHost->applyConfig(m_config->data().plugins);
    }
    if (m_onSettingChanged) {
        m_onSettingChanged(path);
    }
    tellChanges(before.settingValues());
    return {};
}

void ConfigIpcTarget::tellChanges(const QMap<QString, QJsonValue>& before)
{
    QStringList paths;
    for (const auto& [path, value] : m_config->settingValues().asKeyValueRange()) {
        if (before.value(path) != value) {
            paths.append(path);
        }
    }
    if (paths.isEmpty()) {
        return;
    }
    Q_EMIT changed(paths);
    if (m_router) {
        // As a value: braces around an array alone copy it, and each path is then an argument.
        m_router->broadcastEvent(QStringLiteral("config"), QStringLiteral("changed"),
                                 QJsonArray{QJsonValue(QJsonArray::fromStringList(paths))});
    }
}

void ConfigIpcTarget::emitReloaded(bool ok)
{
    if (!m_config) {
        return;
    }
    // The event also goes out behind the lock, so it has no path and no text of the file. config.list has the rest.
    const QVariantMap payload{{QStringLiteral("ok"), ok}, {QStringLiteral("usingDefaults"), m_config->usingDefaults()}};
    Q_EMIT reloaded(payload);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("config"), QStringLiteral("reloaded"),
                                 QJsonArray{QJsonObject::fromVariantMap(payload)});
    }
}

QVariantMap ConfigIpcTarget::reload()
{
    if (!m_config || !m_compositor) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Configuration manager is unavailable"));
        return {};
    }
    const QMap<QString, QJsonValue> before = m_config->settingValues();
    const bool ok = m_config->reload();
    if (m_beforeApply) {
        m_beforeApply(/*appliesOutputs=*/true); // Also when the file has a mistake
    }
    m_config->applyTo(*m_compositor, m_xwayland, m_session);
    if (ok && m_pluginHost) {
        m_pluginHost->applyConfig(m_config->data().plugins);
    }
    if (ok && m_session) {
        m_session->runReloadCommands();
    }
    // The placement engine keeps its settings (tiling, snapping, gaps), rules and layouts in files of its own.
    // Unsaved edits (a setter within the save delay) stay.
    if (m_placement && m_placement->runtime()) {
        m_placement->runtime()->reloadChangedFiles();
        // A change from effects.setAnimations ends here, as the changes of the other effect setters do in applyTo().
        m_placement->applyAnimationSetting();
    }
    emitReloaded(ok);
    if (m_onReloaded) {
        m_onReloaded();
    }
    tellChanges(before);
    QVariantMap result = stateMap();
    result.insert(QStringLiteral("ok"), ok);
    if (!ok) {
        fail(IpcErrorCode::InvalidConfig, m_config->lastError(), QJsonObject::fromVariantMap(diagnostics()));
    }
    return result;
}

bool ConfigIpcTarget::reloadEngine()
{
    if (!m_placement || !m_placement->runtime()) {
        return fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("The placement engine does not run"));
    }
    m_placement->runtime()->reloadChangedFiles();
    m_placement->applyAnimationSetting();
    return true;
}

QVariantMap ConfigIpcTarget::validate(const QString& path)
{
    if (!m_config) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Configuration manager is unavailable"));
        return {};
    }
    return m_config->validateFile(path);
}

QVariantMap ConfigIpcTarget::schema()
{
    return PhosphorConfigManager::configSchema();
}

QVariantMap ConfigIpcTarget::diagnostics()
{
    QVariantMap out;
    if (m_config) {
        out.insert(QStringLiteral("configPath"), m_config->configPath());
        out.insert(QStringLiteral("usingDefaults"), m_config->usingDefaults());
        out.insert(QStringLiteral("lastError"), m_config->lastError());
        out.insert(QStringLiteral("configWatchReload"), m_config->data().configWatchReload);
    }
    if (const QString enginePath = engineConfigPath(); !enginePath.isEmpty()) {
        out.insert(QStringLiteral("engineConfigPath"), enginePath);
    }
    if (m_compositor) {
        const RenderCompatibilityConfig& rc = m_compositor->renderCompatibilityConfig();
        out.insert(QStringLiteral("primaryGpu"), QString::fromStdString(rc.primaryGpu));
        out.insert(QStringLiteral("directScanout"), rc.directScanout);
        out.insert(QStringLiteral("explicitSync"), rc.explicitSync);
        out.insert(QStringLiteral("vfrIdle"), rc.vfrIdle);
    }
    return out;
}

} // namespace Phosphor
