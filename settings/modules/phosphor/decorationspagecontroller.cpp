// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "decorationspagecontroller.h"

#include "phosphorconfigstore.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinTitleBarHeight = 0;
constexpr int kMaxTitleBarHeight = 128;
constexpr int kMinBorderWidth = 0;
constexpr int kMaxBorderWidth = 32;
constexpr int kMinCornerRadius = 0;
constexpr int kMaxCornerRadius = 64;
constexpr int kMinShadowRadius = 0;
constexpr int kMaxShadowRadius = 128;
constexpr int kMinShadowOffset = -64;
constexpr int kMaxShadowOffset = 64;
} // namespace

DecorationsPageController::DecorationsPageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
{
    QString err;
    DecorationsState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

QString DecorationsPageController::decorationMode() const
{
    return m_staged.mode;
}

void DecorationsPageController::setDecorationMode(const QString& mode)
{
    DecorationsState next = m_staged;
    next.mode = normalizeMode(mode);
    setStaged(next);
}

bool DecorationsPageController::ssdEnabled() const noexcept
{
    return m_staged.enabled;
}

void DecorationsPageController::setSsdEnabled(bool enabled)
{
    DecorationsState next = m_staged;
    next.enabled = enabled;
    setStaged(next);
}

int DecorationsPageController::titleBarHeight() const noexcept
{
    return m_staged.titleBarHeight;
}

void DecorationsPageController::setTitleBarHeight(int height)
{
    DecorationsState next = m_staged;
    next.titleBarHeight = std::clamp(height, kMinTitleBarHeight, kMaxTitleBarHeight);
    setStaged(next);
}

int DecorationsPageController::borderWidth() const noexcept
{
    return m_staged.borderWidth;
}

void DecorationsPageController::setBorderWidth(int width)
{
    DecorationsState next = m_staged;
    next.borderWidth = std::clamp(width, kMinBorderWidth, kMaxBorderWidth);
    setStaged(next);
}

int DecorationsPageController::cornerRadius() const noexcept
{
    return m_staged.cornerRadius;
}

void DecorationsPageController::setCornerRadius(int radius)
{
    DecorationsState next = m_staged;
    next.cornerRadius = std::clamp(radius, kMinCornerRadius, kMaxCornerRadius);
    setStaged(next);
}

bool DecorationsPageController::shadowEnabled() const noexcept
{
    return m_staged.shadowEnabled;
}

void DecorationsPageController::setShadowEnabled(bool enabled)
{
    DecorationsState next = m_staged;
    next.shadowEnabled = enabled;
    setStaged(next);
}

int DecorationsPageController::shadowRadius() const noexcept
{
    return m_staged.shadowRadius;
}

void DecorationsPageController::setShadowRadius(int radius)
{
    DecorationsState next = m_staged;
    next.shadowRadius = std::clamp(radius, kMinShadowRadius, kMaxShadowRadius);
    setStaged(next);
}

int DecorationsPageController::shadowOffsetX() const noexcept
{
    return m_staged.shadowOffsetX;
}

void DecorationsPageController::setShadowOffsetX(int offsetX)
{
    DecorationsState next = m_staged;
    next.shadowOffsetX = std::clamp(offsetX, kMinShadowOffset, kMaxShadowOffset);
    setStaged(next);
}

int DecorationsPageController::shadowOffsetY() const noexcept
{
    return m_staged.shadowOffsetY;
}

void DecorationsPageController::setShadowOffsetY(int offsetY)
{
    DecorationsState next = m_staged;
    next.shadowOffsetY = std::clamp(offsetY, kMinShadowOffset, kMaxShadowOffset);
    setStaged(next);
}

QString DecorationsPageController::borderPack() const
{
    return m_staged.borderPack;
}

void DecorationsPageController::setBorderPack(const QString& packId)
{
    DecorationsState next = m_staged;
    next.borderPack = packId.trimmed();
    setStaged(next);
}

QString DecorationsPageController::shadowPack() const
{
    return m_staged.shadowPack;
}

void DecorationsPageController::setShadowPack(const QString& packId)
{
    DecorationsState next = m_staged;
    next.shadowPack = packId.trimmed();
    setStaged(next);
}

int DecorationsPageController::minTitleBarHeight() const noexcept
{
    return kMinTitleBarHeight;
}

int DecorationsPageController::maxTitleBarHeight() const noexcept
{
    return kMaxTitleBarHeight;
}

int DecorationsPageController::minBorderWidth() const noexcept
{
    return kMinBorderWidth;
}

int DecorationsPageController::maxBorderWidth() const noexcept
{
    return kMaxBorderWidth;
}

int DecorationsPageController::minCornerRadius() const noexcept
{
    return kMinCornerRadius;
}

int DecorationsPageController::maxCornerRadius() const noexcept
{
    return kMaxCornerRadius;
}

int DecorationsPageController::minShadowRadius() const noexcept
{
    return kMinShadowRadius;
}

int DecorationsPageController::maxShadowRadius() const noexcept
{
    return kMaxShadowRadius;
}

bool DecorationsPageController::isDirty() const
{
    return m_dirty;
}

bool DecorationsPageController::supportsReset() const
{
    return true;
}

void DecorationsPageController::apply()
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
    if (!m_store->readSectionObject(QStringLiteral("decorations"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    obj.insert(QLatin1String("mode"), m_staged.mode);
    obj.insert(QLatin1String("enabled"), m_staged.enabled);
    obj.insert(QLatin1String("titleBarHeight"), m_staged.titleBarHeight);
    obj.insert(QLatin1String("borderWidth"), m_staged.borderWidth);
    obj.insert(QLatin1String("cornerRadius"), m_staged.cornerRadius);
    // Clear per-corner cornerRadii when the user explicitly edited the uniform
    // cornerRadius so the compositor does not ignore the new uniform value.
    if (m_staged.cornerRadius != m_saved.cornerRadius) {
        obj.remove(QLatin1String("cornerRadii"));
    }
    obj.insert(QLatin1String("shadowEnabled"), m_staged.shadowEnabled);
    obj.insert(QLatin1String("shadowRadius"), m_staged.shadowRadius);
    obj.insert(QLatin1String("shadowOffsetX"), m_staged.shadowOffsetX);
    obj.insert(QLatin1String("shadowOffsetY"), m_staged.shadowOffsetY);
    obj.insert(QLatin1String("borderPack"), m_staged.borderPack);
    obj.insert(QLatin1String("shadowPack"), m_staged.shadowPack);

    if (!m_store->writeSectionObject(QStringLiteral("decorations"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void DecorationsPageController::discard()
{
    DecorationsState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void DecorationsPageController::resetToDefaults()
{
    setStaged(DecorationsState{});
}

bool DecorationsPageController::loadFromStore(DecorationsState& outState, QString& errorOut) const
{
    outState = DecorationsState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("decorations"), obj, errorOut)) {
        return false;
    }
    if (obj.contains(QLatin1String("mode"))) {
        outState.mode = normalizeMode(obj.value(QLatin1String("mode")).toString());
    }
    if (obj.contains(QLatin1String("enabled"))) {
        outState.enabled = obj.value(QLatin1String("enabled")).toBool(true);
    }
    if (obj.contains(QLatin1String("titleBarHeight"))) {
        outState.titleBarHeight =
            std::clamp(obj.value(QLatin1String("titleBarHeight")).toInt(42), kMinTitleBarHeight, kMaxTitleBarHeight);
    }
    if (obj.contains(QLatin1String("borderWidth"))) {
        outState.borderWidth =
            std::clamp(obj.value(QLatin1String("borderWidth")).toInt(2), kMinBorderWidth, kMaxBorderWidth);
    }
    if (obj.contains(QLatin1String("cornerRadius"))) {
        outState.cornerRadius =
            std::clamp(obj.value(QLatin1String("cornerRadius")).toInt(14), kMinCornerRadius, kMaxCornerRadius);
    }
    const QJsonValue radiiVal = obj.value(QLatin1String("cornerRadii"));
    if (radiiVal.isArray()) {
        const QJsonArray arr = radiiVal.toArray();
        if (arr.size() == 4 && arr.at(0).isDouble()) {
            const double first = arr.at(0).toDouble();
            if (std::isfinite(first)) {
                outState.cornerRadius =
                    std::clamp(static_cast<int>(std::lround(first)), kMinCornerRadius, kMaxCornerRadius);
            }
        }
    }
    if (obj.contains(QLatin1String("shadowEnabled"))) {
        outState.shadowEnabled = obj.value(QLatin1String("shadowEnabled")).toBool(false);
    }
    if (obj.contains(QLatin1String("shadowRadius"))) {
        outState.shadowRadius =
            std::clamp(obj.value(QLatin1String("shadowRadius")).toInt(16), kMinShadowRadius, kMaxShadowRadius);
    }
    if (obj.contains(QLatin1String("shadowOffsetX"))) {
        outState.shadowOffsetX =
            std::clamp(obj.value(QLatin1String("shadowOffsetX")).toInt(0), kMinShadowOffset, kMaxShadowOffset);
    }
    if (obj.contains(QLatin1String("shadowOffsetY"))) {
        outState.shadowOffsetY =
            std::clamp(obj.value(QLatin1String("shadowOffsetY")).toInt(4), kMinShadowOffset, kMaxShadowOffset);
    }
    if (obj.contains(QLatin1String("borderPack"))) {
        outState.borderPack = obj.value(QLatin1String("borderPack")).toString().trimmed();
    }
    if (obj.contains(QLatin1String("shadowPack"))) {
        outState.shadowPack = obj.value(QLatin1String("shadowPack")).toString().trimmed();
    }
    return true;
}

QString DecorationsPageController::normalizeMode(const QString& mode)
{
    const QString lower = mode.trimmed().toLower();
    if (lower == QLatin1String("server") || lower == QLatin1String("ssd") || lower == QLatin1String("server-side")) {
        return QStringLiteral("server");
    }
    if (lower == QLatin1String("client") || lower == QLatin1String("csd") || lower == QLatin1String("client-side")) {
        return QStringLiteral("client");
    }
    if (lower == QLatin1String("auto")) {
        return QStringLiteral("auto");
    }
    return QStringLiteral("server");
}

void DecorationsPageController::setStaged(const DecorationsState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
}

void DecorationsPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
