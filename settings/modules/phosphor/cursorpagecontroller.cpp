// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "cursorpagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QStandardPaths>
#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinCursorSize = 16;
constexpr int kMaxCursorSize = 96;
constexpr int kMinHideAfterInactiveMs = 0;
constexpr int kMaxHideAfterInactiveMs = 600000;

[[nodiscard]] int parseClampedInt(const QJsonValue& val, int minVal, int maxVal, int fallback)
{
    if (!val.isDouble()) {
        return fallback;
    }
    const double d = val.toDouble(std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(d)) {
        return fallback;
    }
    return static_cast<int>(std::lround(std::clamp(d, static_cast<double>(minVal), static_cast<double>(maxVal))));
}
} // namespace

CursorPageController::CursorPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                           QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    CursorState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
    m_availableThemes = discoverLocalCursorThemes();

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this]() {
            if (m_ipc && m_ipc->isConnected()) {
                refreshThemes();
            } else {
                ++m_themesRefreshGen;
                setAvailableThemes(discoverLocalCursorThemes());
            }
        });
        if (m_ipc->isConnected()) {
            refreshThemes();
        }
    }
}

QString CursorPageController::theme() const
{
    return m_staged.theme;
}

void CursorPageController::setTheme(const QString& theme)
{
    CursorState next = m_staged;
    next.theme = theme.trimmed();
    setStaged(next);
}

int CursorPageController::size() const noexcept
{
    return m_staged.size;
}

void CursorPageController::setSize(int size)
{
    CursorState next = m_staged;
    next.size = std::clamp(size, kMinCursorSize, kMaxCursorSize);
    setStaged(next);
}

int CursorPageController::hideAfterInactiveMs() const noexcept
{
    return m_staged.hideAfterInactiveMs;
}

void CursorPageController::setHideAfterInactiveMs(int ms)
{
    CursorState next = m_staged;
    next.hideAfterInactiveMs = std::clamp(ms, kMinHideAfterInactiveMs, kMaxHideAfterInactiveMs);
    setStaged(next);
}

bool CursorPageController::hideWhenTyping() const noexcept
{
    return m_staged.hideWhenTyping;
}

void CursorPageController::setHideWhenTyping(bool enabled)
{
    CursorState next = m_staged;
    next.hideWhenTyping = enabled;
    setStaged(next);
}

QString CursorPageController::hardwarePolicy() const
{
    return m_staged.hardwarePolicy;
}

void CursorPageController::setHardwarePolicy(const QString& policy)
{
    CursorState next = m_staged;
    next.hardwarePolicy = normalizeHardwarePolicy(policy);
    setStaged(next);
}

bool CursorPageController::shakeToFind() const noexcept
{
    return m_staged.shakeToFind;
}

void CursorPageController::setShakeToFind(bool enabled)
{
    CursorState next = m_staged;
    next.shakeToFind = enabled;
    setStaged(next);
}

QStringList CursorPageController::availableThemes() const
{
    return m_availableThemes;
}

QVariantList CursorPageController::themeModel() const
{
    QVariantList items;
    items.reserve(m_availableThemes.size() + 2);
    items.append(QVariantMap{
        {QStringLiteral("text"), QCoreApplication::translate("phosphor", "System default")},
        {QStringLiteral("value"), QString()},
    });
    bool foundCurrent = m_staged.theme.isEmpty();
    for (const QString& name : m_availableThemes) {
        if (name == m_staged.theme) {
            foundCurrent = true;
        }
        items.append(QVariantMap{
            {QStringLiteral("text"), name},
            {QStringLiteral("value"), name},
        });
    }
    if (!foundCurrent && !m_staged.theme.isEmpty()) {
        items.append(QVariantMap{
            {QStringLiteral("text"), m_staged.theme},
            {QStringLiteral("value"), m_staged.theme},
        });
    }
    return items;
}

int CursorPageController::minSize() const noexcept
{
    return kMinCursorSize;
}

int CursorPageController::maxSize() const noexcept
{
    return kMaxCursorSize;
}

int CursorPageController::minHideAfterInactiveMs() const noexcept
{
    return kMinHideAfterInactiveMs;
}

int CursorPageController::maxHideAfterInactiveMs() const noexcept
{
    return kMaxHideAfterInactiveMs;
}

void CursorPageController::refreshThemes()
{
    const quint64 gen = ++m_themesRefreshGen;
    if (!m_ipc || !m_ipc->isConnected()) {
        setAvailableThemes(discoverLocalCursorThemes());
        return;
    }
    const QPointer<CursorPageController> guard(this);
    m_ipc->call(QStringLiteral("input"), QStringLiteral("cursorThemes"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || !guard->m_ipc || !guard->m_ipc->isConnected() || gen != guard->m_themesRefreshGen
                        || reply.isError() || !reply.result.isArray()) {
                        return;
                    }
                    QStringList themes;
                    const QJsonArray arr = reply.result.toArray();
                    themes.reserve(arr.size());
                    for (const QJsonValue& v : arr) {
                        const QString name = v.toString().trimmed();
                        if (!name.isEmpty() && name != QLatin1String("default")) {
                            themes.append(name);
                        }
                    }
                    guard->setAvailableThemes(themes);
                });
}

bool CursorPageController::isDirty() const
{
    return m_dirty;
}

bool CursorPageController::supportsReset() const
{
    return true;
}

void CursorPageController::apply()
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
    if (!m_store->readSectionObject(QStringLiteral("cursor"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    if (m_staged.theme.isEmpty()) {
        obj.remove(QLatin1String("theme"));
    } else {
        obj.insert(QLatin1String("theme"), m_staged.theme);
    }
    obj.insert(QLatin1String("size"), m_staged.size);
    obj.insert(QLatin1String("hideAfterInactiveMs"), m_staged.hideAfterInactiveMs);
    obj.insert(QLatin1String("hideWhenTyping"), m_staged.hideWhenTyping);
    obj.insert(QLatin1String("hardwarePolicy"), m_staged.hardwarePolicy);
    obj.insert(QLatin1String("shakeToFind"), m_staged.shakeToFind);

    if (!m_store->writeSectionObject(QStringLiteral("cursor"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void CursorPageController::discard()
{
    CursorState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void CursorPageController::resetToDefaults()
{
    setStaged(CursorState{});
}

bool CursorPageController::loadFromStore(CursorState& outState, QString& errorOut) const
{
    outState = CursorState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("cursor"), obj, errorOut)) {
        return false;
    }
    if (obj.value(QLatin1String("theme")).isString()) {
        outState.theme = obj.value(QLatin1String("theme")).toString().trimmed();
    }
    if (obj.contains(QLatin1String("size"))) {
        outState.size = parseClampedInt(obj.value(QLatin1String("size")), kMinCursorSize, kMaxCursorSize, 24);
    }
    if (obj.contains(QLatin1String("hideAfterInactiveMs"))) {
        outState.hideAfterInactiveMs = parseClampedInt(obj.value(QLatin1String("hideAfterInactiveMs")),
                                                       kMinHideAfterInactiveMs, kMaxHideAfterInactiveMs, 0);
    }
    if (obj.contains(QLatin1String("hideWhenTyping"))) {
        outState.hideWhenTyping = obj.value(QLatin1String("hideWhenTyping")).toBool(false);
    }
    if (obj.contains(QLatin1String("hardwarePolicy"))) {
        outState.hardwarePolicy = normalizeHardwarePolicy(obj.value(QLatin1String("hardwarePolicy")).toString());
    }
    if (obj.contains(QLatin1String("shakeToFind"))) {
        outState.shakeToFind = obj.value(QLatin1String("shakeToFind")).toBool(false);
    }
    return true;
}

QString CursorPageController::normalizeHardwarePolicy(const QString& policy)
{
    const QString lower = policy.trimmed().toLower();
    if (lower == QLatin1String("software") || lower == QLatin1String("force-software")
        || lower == QLatin1String("force_software")) {
        return QStringLiteral("software");
    }
    return QStringLiteral("auto");
}

QStringList CursorPageController::discoverLocalCursorThemes()
{
    QStringList dirs;
    const QStringList dataLocations = QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation);
    for (const QString& base : dataLocations) {
        if (!base.isEmpty()) {
            dirs.append(QDir(base).filePath(QStringLiteral("icons")));
        }
    }
    const QString home = QDir::homePath();
    if (!home.isEmpty()) {
        dirs.append(QDir(home).filePath(QStringLiteral(".icons")));
    }
    dirs.append(QStringLiteral("/usr/share/pixmaps"));

    std::set<QString> unique;
    for (const QString& dirPath : dirs) {
        const QDir root(dirPath);
        if (!root.exists()) {
            continue;
        }
        const QFileInfoList entries = root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo& info : entries) {
            const QString name = info.fileName();
            if (!name.isEmpty() && name != QLatin1String("default")
                && QDir(info.filePath()).exists(QStringLiteral("cursors"))) {
                unique.insert(name);
            }
        }
    }

    QStringList out;
    out.reserve(static_cast<qsizetype>(unique.size()));
    for (const QString& name : unique) {
        out.append(name);
    }
    return out;
}

void CursorPageController::setAvailableThemes(const QStringList& themes)
{
    if (m_availableThemes == themes) {
        return;
    }
    m_availableThemes = themes;
    Q_EMIT availableThemesChanged();
    Q_EMIT themeModelChanged();
}

void CursorPageController::setStaged(const CursorState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    const bool themeChanged = (m_staged.theme != next.theme);
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
    if (themeChanged) {
        Q_EMIT themeModelChanged();
    }
}

void CursorPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
