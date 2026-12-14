// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/BindsIpcTarget.h>

#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <scripting/PluginHost.h>
#include <session/SessionManager.h>
#include <xwayland/XwaylandManager.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QStringList>

#include <xkbcommon/xkbcommon.h>

namespace Phosphor {

namespace {

[[nodiscard]] QStringList modifierNames(std::uint32_t mods)
{
    QStringList names;
    if (mods & ModSuper) {
        names.append(QStringLiteral("Super"));
    }
    if (mods & ModCtrl) {
        names.append(QStringLiteral("Ctrl"));
    }
    if (mods & ModAlt) {
        names.append(QStringLiteral("Alt"));
    }
    if (mods & ModShift) {
        names.append(QStringLiteral("Shift"));
    }
    return names;
}

[[nodiscard]] QString keysymName(std::uint32_t keysym)
{
    char buf[64]{};
    const int len = xkb_keysym_get_name(static_cast<xkb_keysym_t>(keysym), buf, sizeof(buf));
    if (len > 0) {
        return QString::fromUtf8(buf, len);
    }
    return QStringLiteral("0x%1").arg(keysym, 0, 16);
}

[[nodiscard]] QVariantMap describeBind(const Keybind& bind)
{
    const QStringList mods = modifierNames(bind.mods);
    const QString key = keysymName(bind.keysym);
    QStringList comboParts = mods;
    comboParts.append(key);

    QStringList cmd;
    cmd.reserve(static_cast<qsizetype>(bind.command.size()));
    for (const std::string& arg : bind.command) {
        cmd.append(QString::fromUtf8(arg.data(), static_cast<qsizetype>(arg.size())));
    }

    QVariantMap map;
    map.insert(QStringLiteral("id"), QString::fromUtf8(bind.id.data(), static_cast<qsizetype>(bind.id.size())));
    map.insert(QStringLiteral("kind"), bind.isShortcut ? QStringLiteral("shortcut") : QStringLiteral("command"));
    map.insert(QStringLiteral("mods"), mods);
    map.insert(QStringLiteral("modsMask"), static_cast<int>(bind.mods));
    map.insert(QStringLiteral("keysym"), static_cast<int>(bind.keysym));
    map.insert(QStringLiteral("key"), key);
    map.insert(QStringLiteral("combo"), comboParts.join(QLatin1Char('+')));
    map.insert(QStringLiteral("command"), cmd);
    return map;
}

} // namespace

BindsIpcTarget::BindsIpcTarget(Compositor* compositor, PhosphorConfigManager* config, XwaylandManager* xwayland,
                               SessionManager* session, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_config(config)
    , m_xwayland(xwayland)
    , m_session(session)
    , m_router(router)
{
}

void BindsIpcTarget::setOnReloadedCallback(std::function<void(bool)> callback)
{
    m_onReloaded = std::move(callback);
}

void BindsIpcTarget::setPluginHost(PluginHost* pluginHost)
{
    m_pluginHost = pluginHost;
}

QVariantList BindsIpcTarget::list()
{
    QVariantList result;
    if (!m_compositor) {
        return result;
    }
    const auto& allBinds = m_compositor->input().binds();
    result.reserve(static_cast<qsizetype>(allBinds.size()));
    for (const Keybind& bind : allBinds) {
        result.append(describeBind(bind));
    }
    return result;
}

void BindsIpcTarget::emitReloaded()
{
    const QVariantList current = list();
    Q_EMIT reloaded(current);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("binds"), QStringLiteral("reloaded"),
                                 QJsonArray{QJsonArray::fromVariantList(current)});
    }
}

QVariantMap BindsIpcTarget::reload()
{
    if (!m_compositor || !m_config) {
        sendErrorReply(QStringLiteral("Binds reload is unavailable"));
        return {};
    }
    const bool ok = m_config->reload();
    m_config->applyTo(*m_compositor, m_xwayland, m_session);
    if (ok && m_pluginHost) {
        m_pluginHost->applyConfig(m_config->data().plugins);
    }
    emitReloaded();
    if (m_onReloaded) {
        m_onReloaded(ok);
    }
    const QVariantList current = list();
    QVariantMap result;
    result.insert(QStringLiteral("ok"), ok);
    result.insert(QStringLiteral("usingDefaults"), m_config->usingDefaults());
    result.insert(QStringLiteral("lastError"), m_config->lastError());
    result.insert(QStringLiteral("count"), static_cast<int>(current.size()));
    result.insert(QStringLiteral("binds"), current);
    return result;
}

} // namespace Phosphor
