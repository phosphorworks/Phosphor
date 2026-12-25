// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/ShortcutsIpcTarget.h>

#include <core/Compositor.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QMetaType>
#include <QSet>

#include <string>

namespace Phosphor {

namespace {

[[nodiscard]] QString fromUtf8View(std::string_view view)
{
    return QString::fromUtf8(view.data(), static_cast<qsizetype>(view.size()));
}

[[nodiscard]] QVariantMap describeShortcut(const GlobalShortcutEntry& entry)
{
    QVariantMap map;
    map.insert(QStringLiteral("id"), fromUtf8View(entry.id));
    map.insert(QStringLiteral("description"), fromUtf8View(entry.description));
    map.insert(QStringLiteral("triggerDescription"), fromUtf8View(entry.triggerDescription));
    map.insert(QStringLiteral("preferredTrigger"), fromUtf8View(entry.preferredTrigger));
    map.insert(QStringLiteral("bound"), entry.bound);
    return map;
}

[[nodiscard]] QVariantList describeShortcuts(const std::vector<GlobalShortcutEntry>& entries)
{
    QVariantList list;
    list.reserve(static_cast<qsizetype>(entries.size()));
    for (const GlobalShortcutEntry& entry : entries) {
        list.append(describeShortcut(entry));
    }
    return list;
}

[[nodiscard]] QVariantMap describeSession(const GlobalShortcutSessionInfo& info)
{
    QVariantMap map;
    map.insert(QStringLiteral("sessionId"), fromUtf8View(info.sessionId));
    map.insert(QStringLiteral("appId"), fromUtf8View(info.appId));
    map.insert(QStringLiteral("shortcutCount"), static_cast<int>(info.shortcutCount));
    map.insert(QStringLiteral("boundCount"), static_cast<int>(info.boundCount));
    return map;
}

[[nodiscard]] bool readOptionalStringField(const QVariantMap& map, const QString& key, QString& outValue,
                                           QString& outError)
{
    if (!map.contains(key)) {
        return true;
    }
    const QVariant value = map.value(key);
    if (!value.isValid() || value.isNull()) {
        return true;
    }
    if (value.metaType().id() != QMetaType::QString) {
        outError = QStringLiteral("Shortcut field '%1' must be a string").arg(key);
        return false;
    }
    outValue = value.toString();
    return true;
}

} // namespace

ShortcutsIpcTarget::ShortcutsIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , IpcTargetContext(compositor)
    , m_router(router)
{
    if (m_compositor) {
        GlobalShortcutObserver observer;
        observer.userData = this;
        observer.onActivated = &ShortcutsIpcTarget::handleActivated;
        observer.onDeactivated = &ShortcutsIpcTarget::handleDeactivated;
        observer.onShortcutsChanged = &ShortcutsIpcTarget::handleShortcutsChanged;
        m_compositor->globalShortcuts().setObserver(observer);
    }
    if (m_router) {
        QObject::connect(m_router, &PhosphorIpc::IpcRouter::connectionClosed, this,
                         &ShortcutsIpcTarget::handleConnectionClosed);
    }
}

ShortcutsIpcTarget::~ShortcutsIpcTarget()
{
    if (m_compositor) {
        m_compositor->globalShortcuts().setObserver(GlobalShortcutObserver{});
    }
}

void ShortcutsIpcTarget::untrackSession(const QString& sessionId)
{
    const auto ownerIt = m_sessionOwnerConnection.find(sessionId);
    if (ownerIt == m_sessionOwnerConnection.end()) {
        return;
    }
    const quint64 connId = ownerIt.value();
    m_sessionOwnerConnection.erase(ownerIt);
    const auto connIt = m_sessionsByConnection.find(connId);
    if (connIt != m_sessionsByConnection.end()) {
        connIt->remove(sessionId);
        if (connIt->isEmpty()) {
            m_sessionsByConnection.erase(connIt);
        }
    }
}

void ShortcutsIpcTarget::handleConnectionClosed(quint64 connectionId)
{
    const QSet<QString> owned = m_sessionsByConnection.take(connectionId);
    if (owned.isEmpty()) {
        return;
    }
    for (const QString& sessionId : owned) {
        m_sessionOwnerConnection.remove(sessionId);
    }
    if (!m_compositor) {
        return;
    }
    const QPointer<ShortcutsIpcTarget> guard(this);
    for (const QString& sessionId : owned) {
        if (!guard || !guard->m_compositor) {
            return;
        }
        const std::uint64_t nowMs = guard->m_compositor->currentMonotonicNs() / 1'000'000ULL;
        const QByteArray sidUtf8 = sessionId.toUtf8();
        const std::string_view sidView(sidUtf8.constData(), static_cast<std::size_t>(sidUtf8.size()));
        (void)guard->m_compositor->globalShortcuts().closeSession(sidView, nowMs);
    }
}

void ShortcutsIpcTarget::handleActivated(void* userData, std::string_view sessionId, std::string_view shortcutId,
                                         std::uint64_t timestampMs)
{
    auto* const self = static_cast<ShortcutsIpcTarget*>(userData);
    if (!self) {
        return;
    }
    QVariantMap payload;
    payload.insert(QStringLiteral("sessionId"), fromUtf8View(sessionId));
    payload.insert(QStringLiteral("shortcutId"), fromUtf8View(shortcutId));
    payload.insert(QStringLiteral("timestamp"), QVariant::fromValue<qint64>(static_cast<qint64>(timestampMs)));
    const QPointer<ShortcutsIpcTarget> guard(self);
    Q_EMIT self->activated(payload);
    if (guard && guard->m_router) {
        guard->m_router->broadcastEvent(QStringLiteral("shortcuts"), QStringLiteral("activated"),
                                        QJsonArray{QJsonObject::fromVariantMap(payload)});
    }
}

void ShortcutsIpcTarget::handleDeactivated(void* userData, std::string_view sessionId, std::string_view shortcutId,
                                           std::uint64_t timestampMs)
{
    auto* const self = static_cast<ShortcutsIpcTarget*>(userData);
    if (!self) {
        return;
    }
    QVariantMap payload;
    payload.insert(QStringLiteral("sessionId"), fromUtf8View(sessionId));
    payload.insert(QStringLiteral("shortcutId"), fromUtf8View(shortcutId));
    payload.insert(QStringLiteral("timestamp"), QVariant::fromValue<qint64>(static_cast<qint64>(timestampMs)));
    const QPointer<ShortcutsIpcTarget> guard(self);
    Q_EMIT self->deactivated(payload);
    if (guard && guard->m_router) {
        guard->m_router->broadcastEvent(QStringLiteral("shortcuts"), QStringLiteral("deactivated"),
                                        QJsonArray{QJsonObject::fromVariantMap(payload)});
    }
}

void ShortcutsIpcTarget::handleShortcutsChanged(void* userData, std::string_view sessionId,
                                                const std::vector<GlobalShortcutEntry>& shortcuts)
{
    auto* const self = static_cast<ShortcutsIpcTarget*>(userData);
    if (!self) {
        return;
    }
    QVariantMap payload;
    payload.insert(QStringLiteral("sessionId"), fromUtf8View(sessionId));
    payload.insert(QStringLiteral("shortcuts"), describeShortcuts(shortcuts));
    const QPointer<ShortcutsIpcTarget> guard(self);
    Q_EMIT self->shortcutsChanged(payload);
    if (guard && guard->m_router) {
        guard->m_router->broadcastEvent(QStringLiteral("shortcuts"), QStringLiteral("shortcutsChanged"),
                                        QJsonArray{QJsonObject::fromVariantMap(payload)});
    }
}

bool ShortcutsIpcTarget::createSession(const QString& sessionId, const QString& appId)
{
    if (!requireCompositor()) {
        return false;
    }
    const QByteArray sidUtf8 = sessionId.toUtf8();
    const QByteArray appUtf8 = appId.toUtf8();
    const std::string_view sidView(sidUtf8.constData(), static_cast<std::size_t>(sidUtf8.size()));
    const std::string_view appView(appUtf8.constData(), static_cast<std::size_t>(appUtf8.size()));

    if (!isValidGlobalShortcutSessionId(sidView)) {
        failArgument(QLatin1StringView("sessionId"), QStringLiteral("Invalid shortcut session ID"));
        return false;
    }
    if (!isValidGlobalShortcutAppId(appView)) {
        failArgument(QLatin1StringView("appId"), QStringLiteral("Invalid application ID"));
        return false;
    }
    auto& registry = m_compositor->globalShortcuts();
    if (registry.hasSession(sidView)) {
        failArgument(QLatin1StringView("sessionId"), QStringLiteral("Shortcut session already exists"));
        return false;
    }
    if (registry.sessionCount() >= GlobalShortcutLimits::kMaxSessions) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Maximum number of shortcut sessions reached"));
        return false;
    }
    if (!registry.createSession(sidView, appView)) {
        sendErrorReply(QStringLiteral("Failed to create shortcut session"));
        return false;
    }
    untrackSession(sessionId);
    const quint64 connId = connectionId();
    if (connId != 0u) {
        m_sessionOwnerConnection.insert(sessionId, connId);
        m_sessionsByConnection[connId].insert(sessionId);
    }
    return true;
}

bool ShortcutsIpcTarget::closeSession(const QString& sessionId)
{
    if (!requireCompositor()) {
        return false;
    }
    const QByteArray sidUtf8 = sessionId.toUtf8();
    const std::string_view sidView(sidUtf8.constData(), static_cast<std::size_t>(sidUtf8.size()));
    if (!isValidGlobalShortcutSessionId(sidView)) {
        failArgument(QLatin1StringView("sessionId"), QStringLiteral("Invalid shortcut session ID"));
        return false;
    }
    auto& registry = m_compositor->globalShortcuts();
    if (!registry.hasSession(sidView)) {
        fail(IpcErrorCode::NoShortcutSession, QStringLiteral("Unknown shortcut session"));
        return false;
    }
    untrackSession(sessionId);
    const std::uint64_t nowMs = m_compositor->currentMonotonicNs() / 1'000'000ULL;
    if (!registry.closeSession(sidView, nowMs)) {
        fail(IpcErrorCode::NoShortcutSession, QStringLiteral("Unknown shortcut session"));
        return false;
    }
    return true;
}

QVariantList ShortcutsIpcTarget::bind(const QString& sessionId, const QVariantList& shortcuts)
{
    if (!requireCompositor()) {
        return {};
    }
    const QByteArray sidUtf8 = sessionId.toUtf8();
    const std::string_view sidView(sidUtf8.constData(), static_cast<std::size_t>(sidUtf8.size()));
    if (!isValidGlobalShortcutSessionId(sidView)) {
        failArgument(QLatin1StringView("sessionId"), QStringLiteral("Invalid shortcut session ID"));
        return {};
    }
    if (!m_compositor->globalShortcuts().hasSession(sidView)) {
        fail(IpcErrorCode::NoShortcutSession, QStringLiteral("Unknown shortcut session"));
        return {};
    }
    if (static_cast<std::size_t>(shortcuts.size()) > GlobalShortcutLimits::kMaxShortcutsPerSession) {
        failArgument(QLatin1StringView("shortcuts"), QStringLiteral("Shortcut count exceeds session limit"));
        return {};
    }

    std::vector<GlobalShortcutRequest> requests;
    requests.reserve(static_cast<std::size_t>(shortcuts.size()));
    QSet<QString> seenIds;
    seenIds.reserve(shortcuts.size());

    for (const QVariant& item : shortcuts) {
        if (item.metaType().id() != QMetaType::QVariantMap) {
            failArgument(QLatin1StringView("shortcuts"), QStringLiteral("Each shortcut entry must be an object"));
            return {};
        }
        const QVariantMap map = item.toMap();
        const QVariant idVar = map.value(QStringLiteral("id"));
        if (idVar.metaType().id() != QMetaType::QString) {
            failArgument(QLatin1StringView("shortcuts"),
                         QStringLiteral("Each shortcut entry must include a string 'id'"));
            return {};
        }
        const QString idStr = idVar.toString();
        const QByteArray idUtf8 = idStr.toUtf8();
        const std::string_view idView(idUtf8.constData(), static_cast<std::size_t>(idUtf8.size()));
        if (!isValidGlobalShortcutId(idView)) {
            failArgument(QLatin1StringView("shortcuts"), QStringLiteral("Invalid shortcut ID"));
            return {};
        }
        if (seenIds.contains(idStr)) {
            failArgument(QLatin1StringView("shortcuts"), QStringLiteral("Duplicate shortcut ID in bind request"));
            return {};
        }
        seenIds.insert(idStr);

        QString descStr;
        QString err;
        if (!readOptionalStringField(map, QStringLiteral("description"), descStr, err)) {
            failArgument(QLatin1StringView("shortcuts"), err);
            return {};
        }
        QString prefStr;
        const QString prefKey = map.contains(QStringLiteral("preferredTrigger")) ? QStringLiteral("preferredTrigger")
                                                                                 : QStringLiteral("preferred_trigger");
        if (!readOptionalStringField(map, prefKey, prefStr, err)) {
            failArgument(QLatin1StringView("shortcuts"), err);
            return {};
        }

        const QByteArray descUtf8 = descStr.toUtf8();
        const QByteArray prefUtf8 = prefStr.toUtf8();
        if (!isValidGlobalShortcutDescription(
                std::string_view(descUtf8.constData(), static_cast<std::size_t>(descUtf8.size())))) {
            failArgument(QLatin1StringView("shortcuts"), QStringLiteral("Invalid shortcut description"));
            return {};
        }
        if (!isValidGlobalShortcutTriggerText(
                std::string_view(prefUtf8.constData(), static_cast<std::size_t>(prefUtf8.size())))) {
            failArgument(QLatin1StringView("shortcuts"), QStringLiteral("Invalid preferredTrigger value"));
            return {};
        }

        GlobalShortcutRequest req;
        req.id.assign(idUtf8.constData(), static_cast<std::size_t>(idUtf8.size()));
        req.description.assign(descUtf8.constData(), static_cast<std::size_t>(descUtf8.size()));
        req.preferredTrigger.assign(prefUtf8.constData(), static_cast<std::size_t>(prefUtf8.size()));
        requests.push_back(std::move(req));
    }

    std::vector<GlobalShortcutEntry> boundEntries;
    const std::uint64_t nowMs = m_compositor->currentMonotonicNs() / 1'000'000ULL;
    if (!m_compositor->globalShortcuts().bindShortcuts(sidView, requests, nowMs, &boundEntries)) {
        sendErrorReply(QStringLiteral("Failed to bind shortcuts"));
        return {};
    }
    return describeShortcuts(boundEntries);
}

QVariantList ShortcutsIpcTarget::list(const QString& sessionId)
{
    if (!requireCompositor()) {
        return {};
    }
    const QByteArray sidUtf8 = sessionId.toUtf8();
    const std::string_view sidView(sidUtf8.constData(), static_cast<std::size_t>(sidUtf8.size()));
    if (!isValidGlobalShortcutSessionId(sidView)) {
        failArgument(QLatin1StringView("sessionId"), QStringLiteral("Invalid shortcut session ID"));
        return {};
    }
    std::vector<GlobalShortcutEntry> entries;
    if (!m_compositor->globalShortcuts().listShortcuts(sidView, entries)) {
        fail(IpcErrorCode::NoShortcutSession, QStringLiteral("Unknown shortcut session"));
        return {};
    }
    return describeShortcuts(entries);
}

QVariantList ShortcutsIpcTarget::sessions()
{
    if (!requireCompositor()) {
        return {};
    }
    const std::vector<GlobalShortcutSessionInfo> infos = m_compositor->globalShortcuts().sessions();
    QVariantList result;
    result.reserve(static_cast<qsizetype>(infos.size()));
    for (const GlobalShortcutSessionInfo& info : infos) {
        result.append(describeSession(info));
    }
    return result;
}

} // namespace Phosphor
