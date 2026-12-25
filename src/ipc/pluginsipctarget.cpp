// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/PluginsIpcTarget.h>

#include <scripting/PluginHost.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

namespace Phosphor {

PluginsIpcTarget::PluginsIpcTarget(PluginHost* host, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , m_host(host)
    , m_router(router)
{
    if (m_host) {
        connect(m_host, &PluginHost::changed, this, &PluginsIpcTarget::broadcastChanged);
    }
}

void PluginsIpcTarget::broadcastChanged()
{
    Q_EMIT changed();
    if (m_router && m_host && m_router->hasSubscribers(QStringLiteral("plugins"), QStringLiteral("changed"))) {
        m_router->broadcastEvent(QStringLiteral("plugins"), QStringLiteral("changed"),
                                 QJsonArray{QJsonObject::fromVariantMap(m_host->statusVariantMap())});
    }
}

QVariantMap PluginsIpcTarget::status()
{
    if (!m_host) {
        sendErrorReply(QString::fromLatin1(PhosphorIpc::ErrorCode::Unavailable),
                       QStringLiteral("Plugin host is unavailable"));
        return {};
    }
    return m_host->statusVariantMap();
}

QVariantList PluginsIpcTarget::list()
{
    if (!m_host) {
        sendErrorReply(QString::fromLatin1(PhosphorIpc::ErrorCode::Unavailable),
                       QStringLiteral("Plugin host is unavailable"));
        return {};
    }
    return m_host->listVariantList();
}

QVariantMap PluginsIpcTarget::reload()
{
    if (!m_host) {
        sendErrorReply(QString::fromLatin1(PhosphorIpc::ErrorCode::Unavailable),
                       QStringLiteral("Plugin host is unavailable"));
        return {};
    }
    m_host->reloadAll();
    return m_host->statusVariantMap();
}

bool PluginsIpcTarget::enable(const QString& pluginId)
{
    if (!m_host) {
        sendErrorReply(QString::fromLatin1(PhosphorIpc::ErrorCode::Unavailable),
                       QStringLiteral("Plugin host is unavailable"));
        return false;
    }
    QString err;
    if (!m_host->enablePlugin(pluginId, &err)) {
        sendErrorReply(err.isEmpty() ? QStringLiteral("Failed to enable plugin") : err);
        return false;
    }
    return true;
}

bool PluginsIpcTarget::disable(const QString& pluginId)
{
    if (!m_host) {
        sendErrorReply(QString::fromLatin1(PhosphorIpc::ErrorCode::Unavailable),
                       QStringLiteral("Plugin host is unavailable"));
        return false;
    }
    QString err;
    if (!m_host->disablePlugin(pluginId, &err)) {
        sendErrorReply(err.isEmpty() ? QStringLiteral("Failed to disable plugin") : err);
        return false;
    }
    return true;
}

QVariantMap PluginsIpcTarget::invoke(const QString& pluginId, const QString& actionName, const QVariantMap& args)
{
    if (!m_host) {
        sendErrorReply(QString::fromLatin1(PhosphorIpc::ErrorCode::Unavailable),
                       QStringLiteral("Plugin host is unavailable"));
        return {};
    }
    const PluginInvokeResult res = m_host->invokeAction(pluginId, actionName, args);
    if (!res.ok) {
        sendErrorReply(res.error.isEmpty() ? QStringLiteral("Plugin action failed") : res.error);
        return {};
    }
    return res.toVariantMap();
}

} // namespace Phosphor
