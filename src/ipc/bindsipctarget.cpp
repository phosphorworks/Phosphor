// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/BindsIpcTarget.h>

#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <scripting/PluginHost.h>
#include <session/SessionManager.h>
#include <xwayland/XwaylandManager.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <string_view>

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
    if (keysym == kKeysymAboveTab) {
        return QStringLiteral("Above_Tab");
    }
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
    QString key;
    QString combo;
    if (bind.trigger == BindTriggerKind::MouseButton) {
        key = QString::fromStdString(formatMouseButtonName(bind.mouseButton));
        QStringList comboParts = mods;
        comboParts.append(key);
        combo = comboParts.join(QLatin1Char('+'));
    } else if (bind.trigger == BindTriggerKind::Wheel) {
        key = QString::fromLatin1(wheelDirectionName(bind.wheelDirection));
        QStringList comboParts = mods;
        comboParts.append(key);
        combo = comboParts.join(QLatin1Char('+'));
    } else if (bind.trigger == BindTriggerKind::Switch) {
        key = QString::fromLatin1(switchEventKindName(bind.switchEvent));
        combo = key;
    } else if (bind.trigger == BindTriggerKind::ModifierTap) {
        if (bind.keysym != 0) {
            key = keysymName(bind.keysym);
        } else {
            key = mods.isEmpty() ? QString() : mods.first();
        }
        combo = key;
    } else {
        key = keysymName(bind.keysym);
        QStringList comboParts = mods;
        comboParts.append(key);
        combo = comboParts.join(QLatin1Char('+'));
    }

    QStringList cmd;
    cmd.reserve(static_cast<qsizetype>(bind.command.size()));
    for (const std::string& arg : bind.command) {
        cmd.append(QString::fromUtf8(arg.data(), static_cast<qsizetype>(arg.size())));
    }

    QString kindStr;
    if (bind.isShortcut) {
        kindStr = QStringLiteral("shortcut");
    } else if (!bind.action.empty() && bind.command.empty()) {
        kindStr = QStringLiteral("action");
    } else {
        kindStr = QStringLiteral("command");
    }

    QVariantMap map;
    map.insert(QStringLiteral("id"), QString::fromUtf8(bind.id.data(), static_cast<qsizetype>(bind.id.size())));
    map.insert(QStringLiteral("kind"), kindStr);
    map.insert(QStringLiteral("trigger"), QString::fromLatin1(bindTriggerKindName(bind.trigger)));
    map.insert(QStringLiteral("mods"), mods);
    map.insert(QStringLiteral("modsMask"), static_cast<int>(bind.mods));
    map.insert(QStringLiteral("keysym"), static_cast<int>(bind.keysym));
    map.insert(QStringLiteral("key"), key);
    map.insert(QStringLiteral("combo"), combo);
    map.insert(QStringLiteral("action"), QString::fromStdString(bind.action));
    map.insert(QStringLiteral("command"), cmd);
    map.insert(QStringLiteral("submap"), QString::fromStdString(bind.submap));
    map.insert(QStringLiteral("allowWhenLocked"), (bind.flags & BindFlagAllowWhenLocked) != 0);
    map.insert(QStringLiteral("repeat"), (bind.flags & BindFlagRepeat) != 0);
    map.insert(QStringLiteral("onRelease"), (bind.flags & BindFlagOnRelease) != 0);
    map.insert(QStringLiteral("inhibitBypass"), (bind.flags & BindFlagInhibitBypass) != 0);
    return map;
}

} // namespace

BindsIpcTarget::BindsIpcTarget(Compositor* compositor, PhosphorConfigManager* config, XwaylandManager* xwayland,
                               SessionManager* session, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , IpcTargetContext(compositor)
    , m_config(config)
    , m_xwayland(xwayland)
    , m_session(session)
    , m_router(router)
{
    if (m_compositor) {
        m_compositor->input().setSubmapChangedCallback(&BindsIpcTarget::handleSubmapChanged, this);
    }
}

BindsIpcTarget::~BindsIpcTarget()
{
    if (m_compositor) {
        m_compositor->input().setSubmapChangedCallback(nullptr, nullptr);
    }
}

void BindsIpcTarget::handleSubmapChanged(void* userData, std::string_view submap)
{
    auto* const self = static_cast<BindsIpcTarget*>(userData);
    if (!self) {
        return;
    }
    const QString name = QString::fromUtf8(submap.data(), static_cast<qsizetype>(submap.size()));
    Q_EMIT self->submapChanged(name);
    if (self->m_router) {
        self->m_router->broadcastEvent(QStringLiteral("binds"), QStringLiteral("submapChanged"), QJsonArray{name});
    }
}

QString BindsIpcTarget::submap()
{
    if (!requireCompositor()) {
        return {};
    }
    return QString::fromStdString(m_compositor->input().activeSubmap());
}

bool BindsIpcTarget::setSubmap(const QString& name)
{
    const bool reduced = isReduced();
    if (!requireCompositor()) {
        return false;
    }
    const QString trimmed = name.trimmed();
    const bool isReset = trimmed.isEmpty() || trimmed.compare(QLatin1String("reset"), Qt::CaseInsensitive) == 0
        || trimmed.compare(QLatin1String("default"), Qt::CaseInsensitive) == 0;
    if (isReset) {
        m_compositor->input().setActiveSubmap({});
        return true;
    }
    if (reduced) {
        return fail(PhosphorIpc::ErrorCode::SessionLocked,
                    QStringLiteral("The session is locked. Only the empty submap works then"));
    }
    const QByteArray utf8 = trimmed.toUtf8();
    const std::string_view sv(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    if (!isValidSubmapName(sv)) {
        return failArgument(QLatin1StringView("name"),
                            QStringLiteral("Submap name must be 1 to 64 printable ASCII characters without spaces"));
    }
    const auto& binds = m_compositor->input().binds();
    if (std::none_of(binds.begin(), binds.end(), [sv](const Keybind& bind) {
            return bind.submap == sv;
        })) {
        return fail(IpcErrorCode::NoSubmap, QStringLiteral("No bind has the submap: %1").arg(trimmed));
    }
    m_compositor->input().setActiveSubmap(std::string(sv));
    return true;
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
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Binds reload is unavailable"));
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
    if (!ok) {
        fail(IpcErrorCode::InvalidConfig, m_config->lastError(),
             QJsonObject{{QStringLiteral("configPath"), m_config->configPath()},
                         {QStringLiteral("usingDefaults"), m_config->usingDefaults()}});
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
