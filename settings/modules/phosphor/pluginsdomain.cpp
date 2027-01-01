// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pluginsdomain.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"
#include "writablevalues.h"

#include <QCoreApplication>
#include <QDir>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinTimeoutMs = 10;
constexpr int kMaxTimeoutMs = 5000;
constexpr int kMinMemoryCapMiB = 1;
constexpr int kMaxMemoryCapMiB = 256;

QString shownFolder(const QJsonValue& entry)
{
    return QDir::cleanPath(entry.toString().trimmed());
}

QString shownId(const QJsonValue& entry)
{
    return entry.toString().trimmed();
}
} // namespace

PluginsDomain::PluginsDomain(PhosphorConfigStore* store, PhosphorIpcBridge* ipc, QObject* parent)
    : StagingDomain(parent)
    , m_store(store)
    , m_ipc(ipc)
    , m_defaults(writableValues(*this, staticMetaObject))
{
    QString err;
    PluginsState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            Q_EMIT ipcConnectedChanged();
            if (isIpcConnected()) {
                refreshStatus();
            } else {
                ++m_statusGen;
                if (!m_livePlugins.isEmpty()) {
                    m_livePlugins.clear();
                    Q_EMIT pluginsChanged();
                }
            }
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString&, const QJsonArray&) {
                    if (target == QLatin1String("plugins") || target == QLatin1String("config")) {
                        refreshStatus();
                    }
                });
        if (m_ipc->isConnected()) {
            refreshStatus();
        }
    }
}

bool PluginsDomain::isIpcConnected() const noexcept
{
    return !m_ipc.isNull() && m_ipc->isConnected();
}

bool PluginsDomain::enabled() const noexcept
{
    return m_staged.enabled;
}

void PluginsDomain::setEnabled(bool enabled)
{
    PluginsState next = m_staged;
    next.enabled = enabled;
    setStaged(next);
}

QStringList PluginsDomain::paths() const
{
    return m_staged.paths;
}

bool PluginsDomain::addSearchPath(const QString& path)
{
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    const QString cleaned = QDir::cleanPath(trimmed);
    if (cleaned.isEmpty() || m_staged.paths.contains(cleaned)) {
        return false;
    }
    PluginsState next = m_staged;
    next.paths.append(cleaned);
    setStaged(next);
    return true;
}

bool PluginsDomain::addFolder(const QUrl& folder)
{
    return addSearchPath(folder.toLocalFile());
}

bool PluginsDomain::removeSearchPath(int index)
{
    if (index < 0 || index >= m_staged.paths.size()) {
        return false;
    }
    PluginsState next = m_staged;
    next.paths.removeAt(index);
    setStaged(next);
    return true;
}

QStringList PluginsDomain::disabled() const
{
    return m_staged.disabled;
}

void PluginsDomain::setPluginDisabled(const QString& pluginId, bool disabled)
{
    if (pluginId.isEmpty() || m_staged.disabled.contains(pluginId) == disabled) {
        return;
    }
    PluginsState next = m_staged;
    if (disabled) {
        next.disabled.append(pluginId);
    } else {
        next.disabled.removeAll(pluginId);
    }
    setStaged(next);
}

int PluginsDomain::timeoutMs() const noexcept
{
    return m_staged.timeoutMs;
}

void PluginsDomain::setTimeoutMs(int ms)
{
    PluginsState next = m_staged;
    next.timeoutMs = std::clamp(ms, kMinTimeoutMs, kMaxTimeoutMs);
    setStaged(next);
}

int PluginsDomain::memoryCapMiB() const noexcept
{
    return m_staged.memoryCapMiB;
}

void PluginsDomain::setMemoryCapMiB(int mib)
{
    PluginsState next = m_staged;
    next.memoryCapMiB = std::clamp(mib, kMinMemoryCapMiB, kMaxMemoryCapMiB);
    setStaged(next);
}

int PluginsDomain::minTimeoutMs() const noexcept
{
    return kMinTimeoutMs;
}

int PluginsDomain::maxTimeoutMs() const noexcept
{
    return kMaxTimeoutMs;
}

int PluginsDomain::minMemoryCapMiB() const noexcept
{
    return kMinMemoryCapMiB;
}

int PluginsDomain::maxMemoryCapMiB() const noexcept
{
    return kMaxMemoryCapMiB;
}

QVariantList PluginsDomain::plugins() const
{
    QVariantList result;
    QStringList ids;
    const auto add = [&](const QString& id, const QString& name, const QString& error) {
        if (id.isEmpty() || ids.contains(id)) {
            return;
        }
        ids.append(id);
        result.append(QVariantMap{{QStringLiteral("id"), id},
                                  {QStringLiteral("name"), name.isEmpty() ? id : name},
                                  {QStringLiteral("error"), error}});
    };
    for (const QVariant& plugin : m_livePlugins) {
        const QVariantMap map = plugin.toMap();
        add(map.value(QStringLiteral("id")).toString(), map.value(QStringLiteral("name")).toString(),
            map.value(QStringLiteral("lastError")).toString());
    }
    // A plugin that the user turns on again stays in the list until the save.
    for (const QString& id : m_saved.disabled + m_staged.disabled) {
        add(id, id, QString());
    }
    return result;
}

QVariantMap PluginsDomain::defaults() const
{
    return m_defaults;
}

void PluginsDomain::refreshStatus()
{
    if (!isIpcConnected()) {
        return;
    }
    const quint64 gen = ++m_statusGen;
    const QPointer<PluginsDomain> guard(this);
    m_ipc->call(QStringLiteral("plugins"), QStringLiteral("status"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || !guard->isIpcConnected() || gen != guard->m_statusGen || reply.isError()
                        || !reply.result.isObject()) {
                        return;
                    }
                    const QVariantList plugins =
                        reply.result.toObject().value(QLatin1String("plugins")).toArray().toVariantList();
                    if (guard->m_livePlugins != plugins) {
                        guard->m_livePlugins = plugins;
                        Q_EMIT guard->pluginsChanged();
                    }
                });
}

void PluginsDomain::reloadPlugins()
{
    if (!isIpcConnected()) {
        return;
    }
    const QPointer<PluginsDomain> guard(this);
    m_ipc->call(QStringLiteral("plugins"), QStringLiteral("reload"), {}, [guard](const PhosphorIpc::IpcReply&) {
        if (guard) {
            guard->refreshStatus();
        }
    });
}

bool PluginsDomain::isDirty() const
{
    return m_dirty;
}

bool PluginsDomain::supportsReset() const
{
    return true;
}

void PluginsDomain::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QString err;
    const auto write = [this](const PluginsState& state, QJsonObject& obj) {
        const auto inFile = [](const QString& text) {
            return QJsonValue(text);
        };
        obj.insert(QLatin1String("enabled"), state.enabled);
        writeTexts(obj, QLatin1StringView("paths"), m_saved.paths, state.paths, &shownFolder, inFile, true);
        writeTexts(obj, QLatin1StringView("disabled"), m_saved.disabled, state.disabled, &shownId, inFile, true);
        obj.insert(QLatin1String("timeoutMs"), state.timeoutMs);
        obj.insert(QLatin1String("memoryCapMiB"), state.memoryCapMiB);
    };
    if (!m_store->saveSection(QStringLiteral("plugins"), m_saved, m_staged, write, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    // The file can have entries that came after the page read it.
    PluginsState reloaded;
    m_saved = loadFromStore(reloaded, err) ? reloaded : m_staged;
    setStaged(m_saved);
    Q_EMIT pluginsChanged();
    Q_EMIT applyResult(true, QString());
}

void PluginsDomain::discard()
{
    PluginsState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT pluginsChanged();
    Q_EMIT discardResult(true, QString());
}

void PluginsDomain::resetToDefaults()
{
    setStaged(PluginsState{});
}

bool PluginsDomain::loadFromStore(PluginsState& outState, QString& errorOut) const
{
    outState = PluginsState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("plugins"), obj, errorOut)) {
        return false;
    }
    if (obj.contains(QLatin1String("enabled"))) {
        outState.enabled = obj.value(QLatin1String("enabled")).toBool(true);
    }
    if (obj.value(QLatin1String("paths")).isArray()) {
        for (const QJsonValue& item : obj.value(QLatin1String("paths")).toArray()) {
            const QString cleaned = shownFolder(item);
            if (!cleaned.isEmpty() && !outState.paths.contains(cleaned)) {
                outState.paths.append(cleaned);
            }
        }
    }
    if (obj.value(QLatin1String("disabled")).isArray()) {
        for (const QJsonValue& item : obj.value(QLatin1String("disabled")).toArray()) {
            const QString trimmed = shownId(item);
            if (!trimmed.isEmpty() && !outState.disabled.contains(trimmed)) {
                outState.disabled.append(trimmed);
            }
        }
    }
    if (obj.contains(QLatin1String("timeoutMs"))) {
        outState.timeoutMs =
            usableNumber(obj.value(QLatin1String("timeoutMs")), kMinTimeoutMs, kMaxTimeoutMs, outState.timeoutMs);
    }
    if (obj.contains(QLatin1String("memoryCapMiB"))) {
        outState.memoryCapMiB = usableNumber(obj.value(QLatin1String("memoryCapMiB")), kMinMemoryCapMiB,
                                             kMaxMemoryCapMiB, outState.memoryCapMiB);
    }
    return true;
}

void PluginsDomain::setStaged(const PluginsState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    const bool hasOtherPlugins = m_staged.disabled != next.disabled;
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
    if (hasOtherPlugins) {
        Q_EMIT pluginsChanged();
    }
}

void PluginsDomain::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
