// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pointerlookdomain.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QStandardPaths>

#include <algorithm>
#include <set>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinCursorSize = 16;
constexpr int kMaxCursorSize = 96;
constexpr int kMinHideAfterInactiveMs = 0;
constexpr int kMaxHideAfterInactiveMs = 600000;
} // namespace

PointerLookDomain::PointerLookDomain(PhosphorConfigStore* store, PhosphorIpcBridge* ipc, QObject* parent)
    : StagingDomain(parent)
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
                setAvailableThemes(discoverLocalCursorThemes(), false);
            }
        });
        if (m_ipc->isConnected()) {
            refreshThemes();
        }
    }
}

QString PointerLookDomain::theme() const
{
    return m_staged.theme;
}

void PointerLookDomain::setTheme(const QString& theme)
{
    CursorState next = m_staged;
    next.theme = theme.trimmed();
    setStaged(next);
}

int PointerLookDomain::size() const noexcept
{
    return m_staged.size;
}

void PointerLookDomain::setSize(int size)
{
    CursorState next = m_staged;
    next.size = std::clamp(size, kMinCursorSize, kMaxCursorSize);
    setStaged(next);
}

int PointerLookDomain::hideAfterInactiveMs() const noexcept
{
    return m_staged.hideAfterInactiveMs;
}

void PointerLookDomain::setHideAfterInactiveMs(int ms)
{
    CursorState next = m_staged;
    next.hideAfterInactiveMs = std::clamp(ms, kMinHideAfterInactiveMs, kMaxHideAfterInactiveMs);
    setStaged(next);
}

bool PointerLookDomain::hideWhenTyping() const noexcept
{
    return m_staged.hideWhenTyping;
}

void PointerLookDomain::setHideWhenTyping(bool enabled)
{
    CursorState next = m_staged;
    next.hideWhenTyping = enabled;
    setStaged(next);
}

QString PointerLookDomain::hardwarePolicy() const
{
    return m_staged.hardwarePolicy;
}

void PointerLookDomain::setHardwarePolicy(const QString& policy)
{
    CursorState next = m_staged;
    next.hardwarePolicy = normalizeHardwarePolicy(policy);
    setStaged(next);
}

bool PointerLookDomain::shakeToFind() const noexcept
{
    return m_staged.shakeToFind;
}

void PointerLookDomain::setShakeToFind(bool enabled)
{
    CursorState next = m_staged;
    next.shakeToFind = enabled;
    setStaged(next);
}

QStringList PointerLookDomain::availableThemes() const
{
    return m_availableThemes;
}

bool PointerLookDomain::isThemeMissing() const
{
    const QString& theme = m_staged.theme;
    // Only Phosphor knows each folder that it reads. The names of some themes that work are not in its list: "default",
    // and a theme that has only the name of another one.
    return m_hasThemesOfPhosphor && !theme.isEmpty() && theme != QLatin1String("default")
        && !m_availableThemes.contains(theme) && std::ranges::none_of(themeFolders(), [&theme](const QString& folder) {
               return QFileInfo::exists(folder + QLatin1Char('/') + theme + QStringLiteral("/index.theme"));
           });
}

int PointerLookDomain::minSize() const noexcept
{
    return kMinCursorSize;
}

int PointerLookDomain::maxSize() const noexcept
{
    return kMaxCursorSize;
}

int PointerLookDomain::minHideAfterInactiveMs() const noexcept
{
    return kMinHideAfterInactiveMs;
}

int PointerLookDomain::maxHideAfterInactiveMs() const noexcept
{
    return kMaxHideAfterInactiveMs;
}

void PointerLookDomain::refreshThemes()
{
    const quint64 gen = ++m_themesRefreshGen;
    if (!m_ipc || !m_ipc->isConnected()) {
        setAvailableThemes(discoverLocalCursorThemes(), false);
        return;
    }
    const QPointer<PointerLookDomain> guard(this);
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
                    guard->setAvailableThemes(themes, true);
                });
}

bool PointerLookDomain::isDirty() const
{
    return m_dirty;
}

bool PointerLookDomain::supportsReset() const
{
    return true;
}

void PointerLookDomain::apply()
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
    const auto write = [](const CursorState& state, QJsonObject& obj) {
        if (state.theme.isEmpty()) {
            obj.remove(QLatin1String("theme"));
        } else {
            obj.insert(QLatin1String("theme"), state.theme);
        }
        obj.insert(QLatin1String("size"), state.size);
        obj.insert(QLatin1String("hideAfterInactiveMs"), state.hideAfterInactiveMs);
        obj.insert(QLatin1String("hideWhenTyping"), state.hideWhenTyping);
        obj.insert(QLatin1String("hardwarePolicy"), state.hardwarePolicy);
        obj.insert(QLatin1String("shakeToFind"), state.shakeToFind);
    };
    if (!m_store->saveSection(QStringLiteral("cursor"), m_saved, m_staged, write, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    Q_EMIT applyResult(true, QString());
}

void PointerLookDomain::discard()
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

void PointerLookDomain::resetToDefaults()
{
    setStaged(CursorState{});
}

bool PointerLookDomain::loadFromStore(CursorState& outState, QString& errorOut) const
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
        outState.size = wholeNumber(obj.value(QLatin1String("size")), kMinCursorSize, kMaxCursorSize, 24);
    }
    if (obj.contains(QLatin1String("hideAfterInactiveMs"))) {
        outState.hideAfterInactiveMs = wholeNumber(obj.value(QLatin1String("hideAfterInactiveMs")),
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

QString PointerLookDomain::normalizeHardwarePolicy(const QString& policy)
{
    const QString lower = policy.trimmed().toLower();
    if (lower == QLatin1String("software") || lower == QLatin1String("force-software")
        || lower == QLatin1String("force_software")) {
        return QStringLiteral("software");
    }
    return QStringLiteral("auto");
}

QStringList PointerLookDomain::themeFolders()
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
    return dirs;
}

QStringList PointerLookDomain::discoverLocalCursorThemes()
{
    const QStringList dirs = themeFolders();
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

void PointerLookDomain::setAvailableThemes(const QStringList& themes, bool isFromPhosphor)
{
    const bool isOther = m_availableThemes != themes;
    if (!isOther && m_hasThemesOfPhosphor == isFromPhosphor) {
        return;
    }
    m_availableThemes = themes;
    m_hasThemesOfPhosphor = isFromPhosphor;
    if (isOther) {
        Q_EMIT availableThemesChanged();
    }
    Q_EMIT isThemeMissingChanged();
}

void PointerLookDomain::setStaged(const CursorState& next)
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
        Q_EMIT isThemeMissingChanged();
    }
}

void PointerLookDomain::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
