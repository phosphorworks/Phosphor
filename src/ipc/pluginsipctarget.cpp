// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/PluginsIpcTarget.h>

#include <core/Compositor.h>
#include <scripting/PluginHost.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

#include <utility>

namespace Phosphor {

namespace {

/// Takes out what no answer has while the session is locked, and no event: paths of files, and the text of an error,
/// which can have one.
QVariantList withoutPrivateFields(QVariantList plugins)
{
    for (QVariant& entry : plugins) {
        QVariantMap plugin = entry.toMap();
        plugin.remove(QStringLiteral("path"));
        plugin.remove(QStringLiteral("lastError"));
        entry = plugin;
    }
    return plugins;
}

QVariantMap withoutPrivateFields(QVariantMap status)
{
    const QString plugins = QStringLiteral("plugins");
    status.remove(QStringLiteral("paths"));
    status.insert(plugins, withoutPrivateFields(status.value(plugins).toList()));
    return status;
}

} // namespace

PluginsIpcTarget::PluginsIpcTarget(PluginHost* host, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , IpcTargetContext(host ? host->compositor() : nullptr)
    , m_host(host)
    , m_router(router)
{
    if (m_host) {
        connect(m_host, &PluginHost::changed, this, &PluginsIpcTarget::broadcastChanged);
    }
    if (m_compositor) {
        m_compositor->addSessionUnlockObserver(SessionUnlockObserver{this, &PluginsIpcTarget::handleUnlocked});
    }
}

PluginsIpcTarget::~PluginsIpcTarget()
{
    if (m_compositor) {
        m_compositor->removeSessionUnlockObserver(this);
    }
}

void PluginsIpcTarget::handleUnlocked(void* userData)
{
    auto* const self = static_cast<PluginsIpcTarget*>(userData);
    if (std::exchange(self->m_leftOut, false)) {
        self->broadcastChanged();
    }
}

void PluginsIpcTarget::broadcastChanged()
{
    Q_EMIT changed();
    if (m_router && m_host && m_router->hasSubscribers(QStringLiteral("plugins"), QStringLiteral("changed"))) {
        m_router->broadcastEvent(
            QStringLiteral("plugins"), QStringLiteral("changed"),
            QJsonArray{QJsonObject::fromVariantMap(withoutPrivateFields(m_host->statusVariantMap()))});
    }
}

bool PluginsIpcTarget::requireHost()
{
    return m_host || fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Plugin host is unavailable"));
}

QVariantMap PluginsIpcTarget::status()
{
    const bool reduced = isReduced();
    if (!requireHost()) {
        return {};
    }
    m_leftOut = m_leftOut || reduced;
    const QVariantMap status = m_host->statusVariantMap();
    return reduced ? withoutPrivateFields(status) : status;
}

QVariantList PluginsIpcTarget::list()
{
    const bool reduced = isReduced();
    if (!requireHost()) {
        return {};
    }
    m_leftOut = m_leftOut || reduced;
    const QVariantList plugins = m_host->listVariantList();
    return reduced ? withoutPrivateFields(plugins) : plugins;
}

QVariantMap PluginsIpcTarget::reload()
{
    if (!requireHost()) {
        return {};
    }
    m_host->reloadAll();
    return m_host->statusVariantMap();
}

bool PluginsIpcTarget::enable(const QString& pluginId)
{
    if (!requireHost()) {
        return false;
    }
    const char* const code = !m_host->hasPlugin(pluginId) ? IpcErrorCode::NoPlugin
        : !m_host->config().enabled                       ? PhosphorIpc::ErrorCode::Unavailable
                                                          : PhosphorIpc::ErrorCode::CallFailed;
    QString error;
    return m_host->enablePlugin(pluginId, &error) || fail(code, error);
}

bool PluginsIpcTarget::disable(const QString& pluginId)
{
    QString error;
    // It fails only for an unknown plugin.
    return requireHost() && (m_host->disablePlugin(pluginId, &error) || fail(IpcErrorCode::NoPlugin, error));
}

QVariantMap PluginsIpcTarget::invoke(const QString& pluginId, const QString& actionName, const QVariantMap& args)
{
    if (!requireHost()) {
        return {};
    }
    const PluginInvokeResult result = m_host->invokeAction(pluginId, actionName, args);
    if (result.ok) {
        return result.toVariantMap();
    }
    switch (result.failure) {
    case PluginInvokeFailure::PluginsOff:
        fail(PhosphorIpc::ErrorCode::Unavailable, result.error);
        break;
    case PluginInvokeFailure::UnknownPlugin:
        fail(IpcErrorCode::NoPlugin, result.error);
        break;
    case PluginInvokeFailure::BadActionName:
        failArgument(QLatin1StringView("actionName"), result.error);
        break;
    case PluginInvokeFailure::PluginOff:
    case PluginInvokeFailure::NoActions:
        fail(PhosphorIpc::ErrorCode::NotSupported, result.error);
        break;
    case PluginInvokeFailure::Call:
        fail(PhosphorIpc::ErrorCode::CallFailed,
             result.error.isEmpty() ? QStringLiteral("Plugin action failed") : result.error);
        break;
    }
    return {};
}

} // namespace Phosphor
