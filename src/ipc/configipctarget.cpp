// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/ConfigIpcTarget.h>

#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <scripting/PluginHost.h>
#include <session/SessionManager.h>
#include <xwayland/XwaylandManager.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

namespace Phosphor {

ConfigIpcTarget::ConfigIpcTarget(PhosphorConfigManager* config, Compositor* compositor, XwaylandManager* xwayland,
                                 SessionManager* session, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , m_config(config)
    , m_compositor(compositor)
    , m_xwayland(xwayland)
    , m_session(session)
    , m_router(router)
{
}

void ConfigIpcTarget::setOnReloadedCallback(std::function<void()> callback)
{
    m_onReloaded = std::move(callback);
}

void ConfigIpcTarget::setPluginHost(PluginHost* pluginHost)
{
    m_pluginHost = pluginHost;
}

QVariantMap ConfigIpcTarget::list()
{
    if (!m_config) {
        sendErrorReply(QStringLiteral("Configuration manager is unavailable"));
        return {};
    }
    return m_config->toVariantMap();
}

void ConfigIpcTarget::emitReloaded(bool ok)
{
    if (!m_config) {
        return;
    }
    QVariantMap payload = m_config->toVariantMap();
    payload.insert(QStringLiteral("ok"), ok);
    Q_EMIT reloaded(payload);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("config"), QStringLiteral("reloaded"),
                                 QJsonArray{QJsonObject::fromVariantMap(payload)});
    }
}

QVariantMap ConfigIpcTarget::reload()
{
    if (!m_config || !m_compositor) {
        sendErrorReply(QStringLiteral("Configuration manager is unavailable"));
        return {};
    }
    const bool ok = m_config->reload();
    m_config->applyTo(*m_compositor, m_xwayland, m_session);
    if (ok && m_pluginHost) {
        m_pluginHost->applyConfig(m_config->data().plugins);
    }
    if (ok && m_session) {
        m_session->runReloadCommands();
    }
    emitReloaded(ok);
    if (m_onReloaded) {
        m_onReloaded();
    }
    QVariantMap result = m_config->toVariantMap();
    result.insert(QStringLiteral("ok"), ok);
    return result;
}

QVariantMap ConfigIpcTarget::validate(const QString& path)
{
    if (!m_config) {
        sendErrorReply(QStringLiteral("Configuration manager is unavailable"));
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
