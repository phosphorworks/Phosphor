// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pluginspagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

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
} // namespace

PluginsPageController::PluginsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                             QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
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
                if (!m_liveStatus.isEmpty() || !m_livePlugins.isEmpty()) {
                    m_liveStatus.clear();
                    m_livePlugins.clear();
                    Q_EMIT liveStatusChanged();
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

bool PluginsPageController::isIpcConnected() const noexcept
{
    return !m_ipc.isNull() && m_ipc->isConnected();
}

bool PluginsPageController::enabled() const noexcept
{
    return m_staged.enabled;
}

void PluginsPageController::setEnabled(bool enabled)
{
    PluginsState next = m_staged;
    next.enabled = enabled;
    setStaged(next);
}

QStringList PluginsPageController::paths() const
{
    return m_staged.paths;
}

bool PluginsPageController::addSearchPath(const QString& path)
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

bool PluginsPageController::removeSearchPath(int index)
{
    if (index < 0 || index >= m_staged.paths.size()) {
        return false;
    }
    PluginsState next = m_staged;
    next.paths.removeAt(index);
    setStaged(next);
    return true;
}

QStringList PluginsPageController::disabled() const
{
    return m_staged.disabled;
}

bool PluginsPageController::addDisabledPlugin(const QString& pluginId)
{
    const QString trimmed = pluginId.trimmed();
    if (trimmed.isEmpty() || m_staged.disabled.contains(trimmed)) {
        return false;
    }
    PluginsState next = m_staged;
    next.disabled.append(trimmed);
    setStaged(next);
    return true;
}

bool PluginsPageController::removeDisabledPlugin(const QString& pluginId)
{
    const QString trimmed = pluginId.trimmed();
    const int idx = m_staged.disabled.indexOf(trimmed);
    if (idx < 0) {
        return false;
    }
    PluginsState next = m_staged;
    next.disabled.removeAt(idx);
    setStaged(next);
    return true;
}

bool PluginsPageController::isPluginDisabled(const QString& pluginId) const
{
    return m_staged.disabled.contains(pluginId.trimmed());
}

void PluginsPageController::setPluginDisabled(const QString& pluginId, bool disabled)
{
    if (disabled) {
        (void)addDisabledPlugin(pluginId);
    } else {
        (void)removeDisabledPlugin(pluginId);
    }
}

int PluginsPageController::timeoutMs() const noexcept
{
    return m_staged.timeoutMs;
}

void PluginsPageController::setTimeoutMs(int ms)
{
    PluginsState next = m_staged;
    next.timeoutMs = std::clamp(ms, kMinTimeoutMs, kMaxTimeoutMs);
    setStaged(next);
}

int PluginsPageController::memoryCapMiB() const noexcept
{
    return m_staged.memoryCapMiB;
}

void PluginsPageController::setMemoryCapMiB(int mib)
{
    PluginsState next = m_staged;
    next.memoryCapMiB = std::clamp(mib, kMinMemoryCapMiB, kMaxMemoryCapMiB);
    setStaged(next);
}

int PluginsPageController::minTimeoutMs() const noexcept
{
    return kMinTimeoutMs;
}

int PluginsPageController::maxTimeoutMs() const noexcept
{
    return kMaxTimeoutMs;
}

int PluginsPageController::minMemoryCapMiB() const noexcept
{
    return kMinMemoryCapMiB;
}

int PluginsPageController::maxMemoryCapMiB() const noexcept
{
    return kMaxMemoryCapMiB;
}

QVariantList PluginsPageController::livePlugins() const
{
    return m_livePlugins;
}

QVariantMap PluginsPageController::liveStatus() const
{
    return m_liveStatus;
}

void PluginsPageController::refreshStatus()
{
    if (!isIpcConnected()) {
        return;
    }
    const quint64 gen = ++m_statusGen;
    const QPointer<PluginsPageController> guard(this);
    m_ipc->call(QStringLiteral("plugins"), QStringLiteral("status"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || !guard->isIpcConnected() || gen != guard->m_statusGen || reply.isError()
                        || !reply.result.isObject()) {
                        return;
                    }
                    const QVariantMap nextStatus = reply.result.toObject().toVariantMap();
                    const QVariantList nextPlugins = nextStatus.value(QLatin1String("plugins")).toList();
                    if (guard->m_liveStatus != nextStatus || guard->m_livePlugins != nextPlugins) {
                        guard->m_liveStatus = nextStatus;
                        guard->m_livePlugins = nextPlugins;
                        Q_EMIT guard->liveStatusChanged();
                    }
                });
}

void PluginsPageController::reloadPlugins()
{
    if (!isIpcConnected()) {
        return;
    }
    const QPointer<PluginsPageController> guard(this);
    m_ipc->call(QStringLiteral("plugins"), QStringLiteral("reload"), {}, [guard](const PhosphorIpc::IpcReply&) {
        if (guard) {
            guard->refreshStatus();
        }
    });
}

bool PluginsPageController::isDirty() const
{
    return m_dirty;
}

bool PluginsPageController::supportsReset() const
{
    return true;
}

void PluginsPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QJsonObject obj;
    QString err;
    if (!m_store->readSectionObject(QStringLiteral("plugins"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    obj.insert(QLatin1String("enabled"), m_staged.enabled);
    QJsonArray pathArr;
    for (const QString& p : m_staged.paths) {
        pathArr.append(p);
    }
    obj.insert(QLatin1String("paths"), pathArr);
    QJsonArray disabledArr;
    for (const QString& idStr : m_staged.disabled) {
        disabledArr.append(idStr);
    }
    obj.insert(QLatin1String("disabled"), disabledArr);
    obj.insert(QLatin1String("timeoutMs"), m_staged.timeoutMs);
    obj.insert(QLatin1String("memoryCapMiB"), m_staged.memoryCapMiB);

    if (!m_store->writeSectionObject(QStringLiteral("plugins"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void PluginsPageController::discard()
{
    PluginsState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void PluginsPageController::resetToDefaults()
{
    setStaged(PluginsState{});
}

bool PluginsPageController::loadFromStore(PluginsState& outState, QString& errorOut) const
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
            const QString cleaned = QDir::cleanPath(item.toString().trimmed());
            if (!cleaned.isEmpty() && !outState.paths.contains(cleaned)) {
                outState.paths.append(cleaned);
            }
        }
    }
    if (obj.value(QLatin1String("disabled")).isArray()) {
        for (const QJsonValue& item : obj.value(QLatin1String("disabled")).toArray()) {
            const QString trimmed = item.toString().trimmed();
            if (!trimmed.isEmpty() && !outState.disabled.contains(trimmed)) {
                outState.disabled.append(trimmed);
            }
        }
    }
    if (obj.contains(QLatin1String("timeoutMs"))) {
        outState.timeoutMs = std::clamp(obj.value(QLatin1String("timeoutMs")).toInt(100), kMinTimeoutMs, kMaxTimeoutMs);
    }
    if (obj.contains(QLatin1String("memoryCapMiB"))) {
        outState.memoryCapMiB =
            std::clamp(obj.value(QLatin1String("memoryCapMiB")).toInt(16), kMinMemoryCapMiB, kMaxMemoryCapMiB);
    }
    return true;
}

void PluginsPageController::setStaged(const PluginsState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
}

void PluginsPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
