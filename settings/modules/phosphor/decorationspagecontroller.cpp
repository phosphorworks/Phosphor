// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "decorationspagecontroller.h"

#include "phosphorconfigstore.h"

#include <QCoreApplication>
#include <QDir>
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

[[nodiscard]] bool isHexDigit(QChar ch) noexcept
{
    const char16_t u = ch.unicode();
    return (u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f') || (u >= u'A' && u <= u'F');
}
} // namespace

bool DecorationsPageController::DecorationsState::tabIndicatorEquals(const DecorationsState& other) const noexcept
{
    return tabIndicatorEnabled == other.tabIndicatorEnabled && tabIndicatorStyle == other.tabIndicatorStyle
        && tabIndicatorEdge == other.tabIndicatorEdge
        && std::abs(tabIndicatorFraction - other.tabIndicatorFraction) < 1e-3
        && tabIndicatorSpacingPx == other.tabIndicatorSpacingPx
        && tabIndicatorBarThicknessPx == other.tabIndicatorBarThicknessPx
        && tabIndicatorChipThicknessPx == other.tabIndicatorChipThicknessPx
        && tabIndicatorChipRadiusPx == other.tabIndicatorChipRadiusPx;
}

bool DecorationsPageController::DecorationsState::operator==(const DecorationsState& other) const noexcept
{
    return mode == other.mode && enabled == other.enabled && compact == other.compact
        && titleBarHeight == other.titleBarHeight && borderWidth == other.borderWidth
        && inactiveBorderWidth == other.inactiveBorderWidth && cornerRadius == other.cornerRadius
        && activeTitleColor == other.activeTitleColor && inactiveTitleColor == other.inactiveTitleColor
        && activeBorderColor == other.activeBorderColor && inactiveBorderColor == other.inactiveBorderColor
        && shadowEnabled == other.shadowEnabled && shadowRadius == other.shadowRadius
        && shadowOffsetX == other.shadowOffsetX && shadowOffsetY == other.shadowOffsetY
        && shadowColor == other.shadowColor && borderPack == other.borderPack && shadowPack == other.shadowPack
        && surfacePackPaths == other.surfacePackPaths && tabIndicatorEquals(other);
}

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

bool DecorationsPageController::compact() const noexcept
{
    return m_staged.compact;
}

void DecorationsPageController::setCompact(bool enabled)
{
    DecorationsState next = m_staged;
    next.compact = enabled;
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

int DecorationsPageController::inactiveBorderWidth() const noexcept
{
    return m_staged.inactiveBorderWidth;
}

void DecorationsPageController::setInactiveBorderWidth(int width)
{
    DecorationsState next = m_staged;
    next.inactiveBorderWidth = std::clamp(width, kMinBorderWidth, kMaxBorderWidth);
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

QString DecorationsPageController::activeTitleColor() const
{
    return m_staged.activeTitleColor;
}

void DecorationsPageController::setActiveTitleColor(const QString& hex)
{
    DecorationsState next = m_staged;
    next.activeTitleColor = normalizeHexColor(hex, m_staged.activeTitleColor);
    setStaged(next);
}

QString DecorationsPageController::inactiveTitleColor() const
{
    return m_staged.inactiveTitleColor;
}

void DecorationsPageController::setInactiveTitleColor(const QString& hex)
{
    DecorationsState next = m_staged;
    next.inactiveTitleColor = normalizeHexColor(hex, m_staged.inactiveTitleColor);
    setStaged(next);
}

QString DecorationsPageController::activeBorderColor() const
{
    return m_staged.activeBorderColor;
}

void DecorationsPageController::setActiveBorderColor(const QString& hex)
{
    DecorationsState next = m_staged;
    next.activeBorderColor = normalizeHexColor(hex, m_staged.activeBorderColor);
    setStaged(next);
}

QString DecorationsPageController::inactiveBorderColor() const
{
    return m_staged.inactiveBorderColor;
}

void DecorationsPageController::setInactiveBorderColor(const QString& hex)
{
    DecorationsState next = m_staged;
    next.inactiveBorderColor = normalizeHexColor(hex, m_staged.inactiveBorderColor);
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

QString DecorationsPageController::shadowColor() const
{
    return m_staged.shadowColor;
}

void DecorationsPageController::setShadowColor(const QString& hex)
{
    DecorationsState next = m_staged;
    next.shadowColor = normalizeHexColor(hex, m_staged.shadowColor);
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

QStringList DecorationsPageController::surfacePackPaths() const
{
    return m_staged.surfacePackPaths;
}

bool DecorationsPageController::addSurfacePackPath(const QString& path)
{
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    const QString cleaned = QDir::cleanPath(trimmed);
    if (cleaned.isEmpty() || m_staged.surfacePackPaths.contains(cleaned)) {
        return false;
    }
    DecorationsState next = m_staged;
    next.surfacePackPaths.append(cleaned);
    setStaged(next);
    return true;
}

bool DecorationsPageController::removeSurfacePackPath(int index)
{
    if (index < 0 || index >= m_staged.surfacePackPaths.size()) {
        return false;
    }
    DecorationsState next = m_staged;
    next.surfacePackPaths.removeAt(index);
    setStaged(next);
    return true;
}

bool DecorationsPageController::tabIndicatorEnabled() const noexcept
{
    return m_staged.tabIndicatorEnabled;
}

void DecorationsPageController::setTabIndicatorEnabled(bool enabled)
{
    DecorationsState next = m_staged;
    next.tabIndicatorEnabled = enabled;
    setStaged(next);
}

QString DecorationsPageController::tabIndicatorStyle() const
{
    return m_staged.tabIndicatorStyle;
}

void DecorationsPageController::setTabIndicatorStyle(const QString& style)
{
    DecorationsState next = m_staged;
    next.tabIndicatorStyle = normalizeTabStyle(style);
    setStaged(next);
}

QString DecorationsPageController::tabIndicatorEdge() const
{
    return m_staged.tabIndicatorEdge;
}

void DecorationsPageController::setTabIndicatorEdge(const QString& edge)
{
    DecorationsState next = m_staged;
    next.tabIndicatorEdge = normalizeTabEdge(edge);
    setStaged(next);
}

double DecorationsPageController::tabIndicatorFraction() const noexcept
{
    return m_staged.tabIndicatorFraction;
}

void DecorationsPageController::setTabIndicatorFraction(double fraction)
{
    DecorationsState next = m_staged;
    next.tabIndicatorFraction = std::isfinite(fraction) ? std::clamp(fraction, 0.05, 1.0) : 0.5;
    setStaged(next);
}

int DecorationsPageController::tabIndicatorSpacingPx() const noexcept
{
    return m_staged.tabIndicatorSpacingPx;
}

void DecorationsPageController::setTabIndicatorSpacingPx(int spacingPx)
{
    DecorationsState next = m_staged;
    next.tabIndicatorSpacingPx = std::clamp(spacingPx, 0, 64);
    setStaged(next);
}

int DecorationsPageController::tabIndicatorBarThicknessPx() const noexcept
{
    return m_staged.tabIndicatorBarThicknessPx;
}

void DecorationsPageController::setTabIndicatorBarThicknessPx(int thicknessPx)
{
    DecorationsState next = m_staged;
    next.tabIndicatorBarThicknessPx = std::clamp(thicknessPx, 1, 64);
    setStaged(next);
}

int DecorationsPageController::tabIndicatorChipThicknessPx() const noexcept
{
    return m_staged.tabIndicatorChipThicknessPx;
}

void DecorationsPageController::setTabIndicatorChipThicknessPx(int thicknessPx)
{
    DecorationsState next = m_staged;
    next.tabIndicatorChipThicknessPx = std::clamp(thicknessPx, 1, 64);
    setStaged(next);
}

int DecorationsPageController::tabIndicatorChipRadiusPx() const noexcept
{
    return m_staged.tabIndicatorChipRadiusPx;
}

void DecorationsPageController::setTabIndicatorChipRadiusPx(int radiusPx)
{
    DecorationsState next = m_staged;
    next.tabIndicatorChipRadiusPx = std::clamp(radiusPx, 0, 64);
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

int DecorationsPageController::minShadowOffset() const noexcept
{
    return kMinShadowOffset;
}

int DecorationsPageController::maxShadowOffset() const noexcept
{
    return kMaxShadowOffset;
}

int DecorationsPageController::minTabIndicatorFractionPercent() const noexcept
{
    return 5;
}

int DecorationsPageController::maxTabIndicatorFractionPercent() const noexcept
{
    return 100;
}

int DecorationsPageController::minTabIndicatorSpacingPx() const noexcept
{
    return 0;
}

int DecorationsPageController::maxTabIndicatorSpacingPx() const noexcept
{
    return 64;
}

int DecorationsPageController::minTabIndicatorThicknessPx() const noexcept
{
    return 1;
}

int DecorationsPageController::maxTabIndicatorThicknessPx() const noexcept
{
    return 64;
}

int DecorationsPageController::minTabIndicatorChipRadiusPx() const noexcept
{
    return 0;
}

int DecorationsPageController::maxTabIndicatorChipRadiusPx() const noexcept
{
    return 64;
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
    obj.insert(QLatin1String("compact"), m_staged.compact);
    obj.insert(QLatin1String("titleBarHeight"), m_staged.titleBarHeight);
    obj.insert(QLatin1String("inactiveBorderWidth"), m_staged.inactiveBorderWidth);
    obj.insert(QLatin1String("activeTitleColor"), m_staged.activeTitleColor);
    obj.insert(QLatin1String("inactiveTitleColor"), m_staged.inactiveTitleColor);
    // Keep surface-pack-derived keys sparse so editing unrelated decoration fields
    // (such as borderPack, shadowPack, or surfacePackPaths) does not overwrite pack defaults.
    if (obj.contains(QLatin1String("borderWidth")) || m_staged.borderWidth != m_saved.borderWidth) {
        obj.insert(QLatin1String("borderWidth"), m_staged.borderWidth);
    }
    if (obj.contains(QLatin1String("cornerRadius")) || m_staged.cornerRadius != m_saved.cornerRadius) {
        obj.insert(QLatin1String("cornerRadius"), m_staged.cornerRadius);
    }
    // Clear per-corner cornerRadii when the user explicitly edited the uniform
    // cornerRadius so the compositor does not ignore the new uniform value.
    if (m_staged.cornerRadius != m_saved.cornerRadius) {
        obj.remove(QLatin1String("cornerRadii"));
    }
    if (obj.contains(QLatin1String("activeBorderColor")) || m_staged.activeBorderColor != m_saved.activeBorderColor) {
        obj.insert(QLatin1String("activeBorderColor"), m_staged.activeBorderColor);
    }
    if (obj.contains(QLatin1String("inactiveBorderColor"))
        || m_staged.inactiveBorderColor != m_saved.inactiveBorderColor) {
        obj.insert(QLatin1String("inactiveBorderColor"), m_staged.inactiveBorderColor);
    }
    if (obj.contains(QLatin1String("shadowEnabled")) || m_staged.shadowEnabled != m_saved.shadowEnabled) {
        obj.insert(QLatin1String("shadowEnabled"), m_staged.shadowEnabled);
    }
    if (obj.contains(QLatin1String("shadowRadius")) || m_staged.shadowRadius != m_saved.shadowRadius) {
        obj.insert(QLatin1String("shadowRadius"), m_staged.shadowRadius);
    }
    if (obj.contains(QLatin1String("shadowOffsetX")) || m_staged.shadowOffsetX != m_saved.shadowOffsetX) {
        obj.insert(QLatin1String("shadowOffsetX"), m_staged.shadowOffsetX);
    }
    if (obj.contains(QLatin1String("shadowOffsetY")) || m_staged.shadowOffsetY != m_saved.shadowOffsetY) {
        obj.insert(QLatin1String("shadowOffsetY"), m_staged.shadowOffsetY);
    }
    if (obj.contains(QLatin1String("shadowColor")) || m_staged.shadowColor != m_saved.shadowColor) {
        obj.insert(QLatin1String("shadowColor"), m_staged.shadowColor);
    }
    obj.insert(QLatin1String("borderPack"), m_staged.borderPack);
    obj.insert(QLatin1String("shadowPack"), m_staged.shadowPack);
    QJsonArray pathArr;
    for (const QString& p : m_staged.surfacePackPaths) {
        pathArr.append(p);
    }
    obj.insert(QLatin1String("surfacePackPaths"), pathArr);
    if (obj.contains(QLatin1String("tabIndicator")) || !m_staged.tabIndicatorEquals(m_saved)) {
        QJsonObject tiObj = obj.value(QLatin1String("tabIndicator")).toObject();
        tiObj.insert(QLatin1String("enabled"), m_staged.tabIndicatorEnabled);
        tiObj.insert(QLatin1String("style"), m_staged.tabIndicatorStyle);
        tiObj.insert(QLatin1String("edge"), m_staged.tabIndicatorEdge);
        tiObj.insert(QLatin1String("fraction"), m_staged.tabIndicatorFraction);
        tiObj.insert(QLatin1String("spacingPx"), m_staged.tabIndicatorSpacingPx);
        tiObj.insert(QLatin1String("barThicknessPx"), m_staged.tabIndicatorBarThicknessPx);
        tiObj.insert(QLatin1String("chipThicknessPx"), m_staged.tabIndicatorChipThicknessPx);
        tiObj.insert(QLatin1String("chipRadiusPx"), m_staged.tabIndicatorChipRadiusPx);
        obj.insert(QLatin1String("tabIndicator"), tiObj);
    }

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
    if (obj.contains(QLatin1String("compact"))) {
        outState.compact = obj.value(QLatin1String("compact")).toBool(false);
    }
    if (obj.contains(QLatin1String("titleBarHeight"))) {
        outState.titleBarHeight =
            std::clamp(obj.value(QLatin1String("titleBarHeight")).toInt(42), kMinTitleBarHeight, kMaxTitleBarHeight);
    }
    if (obj.contains(QLatin1String("borderWidth"))) {
        outState.borderWidth =
            std::clamp(obj.value(QLatin1String("borderWidth")).toInt(2), kMinBorderWidth, kMaxBorderWidth);
    }
    if (obj.contains(QLatin1String("inactiveBorderWidth"))) {
        outState.inactiveBorderWidth =
            std::clamp(obj.value(QLatin1String("inactiveBorderWidth")).toInt(1), kMinBorderWidth, kMaxBorderWidth);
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
    if (obj.contains(QLatin1String("activeTitleColor"))) {
        outState.activeTitleColor =
            normalizeHexColor(obj.value(QLatin1String("activeTitleColor")).toString(), outState.activeTitleColor);
    }
    if (obj.contains(QLatin1String("inactiveTitleColor"))) {
        outState.inactiveTitleColor =
            normalizeHexColor(obj.value(QLatin1String("inactiveTitleColor")).toString(), outState.inactiveTitleColor);
    }
    if (obj.contains(QLatin1String("activeBorderColor"))) {
        outState.activeBorderColor =
            normalizeHexColor(obj.value(QLatin1String("activeBorderColor")).toString(), outState.activeBorderColor);
    }
    if (obj.contains(QLatin1String("inactiveBorderColor"))) {
        outState.inactiveBorderColor =
            normalizeHexColor(obj.value(QLatin1String("inactiveBorderColor")).toString(), outState.inactiveBorderColor);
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
    if (obj.contains(QLatin1String("shadowColor"))) {
        outState.shadowColor =
            normalizeHexColor(obj.value(QLatin1String("shadowColor")).toString(), outState.shadowColor);
    }
    if (obj.contains(QLatin1String("borderPack"))) {
        outState.borderPack = obj.value(QLatin1String("borderPack")).toString().trimmed();
    }
    if (obj.contains(QLatin1String("shadowPack"))) {
        outState.shadowPack = obj.value(QLatin1String("shadowPack")).toString().trimmed();
    }
    if (obj.value(QLatin1String("surfacePackPaths")).isArray()) {
        for (const QJsonValue& v : obj.value(QLatin1String("surfacePackPaths")).toArray()) {
            const QString cleaned = QDir::cleanPath(v.toString().trimmed());
            if (!cleaned.isEmpty() && !outState.surfacePackPaths.contains(cleaned)) {
                outState.surfacePackPaths.append(cleaned);
            }
        }
    }
    if (obj.value(QLatin1String("tabIndicator")).isObject()) {
        const QJsonObject tiObj = obj.value(QLatin1String("tabIndicator")).toObject();
        if (tiObj.contains(QLatin1String("enabled"))) {
            outState.tabIndicatorEnabled = tiObj.value(QLatin1String("enabled")).toBool(true);
        }
        if (tiObj.contains(QLatin1String("style"))) {
            outState.tabIndicatorStyle = normalizeTabStyle(tiObj.value(QLatin1String("style")).toString());
        }
        if (tiObj.contains(QLatin1String("edge"))) {
            outState.tabIndicatorEdge = normalizeTabEdge(tiObj.value(QLatin1String("edge")).toString());
        }
        if (tiObj.contains(QLatin1String("fraction"))) {
            const double v = tiObj.value(QLatin1String("fraction")).toDouble(0.5);
            outState.tabIndicatorFraction = std::isfinite(v) ? std::clamp(v, 0.05, 1.0) : 0.5;
        }
        if (tiObj.contains(QLatin1String("spacingPx"))) {
            outState.tabIndicatorSpacingPx = std::clamp(tiObj.value(QLatin1String("spacingPx")).toInt(4), 0, 64);
        }
        if (tiObj.contains(QLatin1String("barThicknessPx"))) {
            outState.tabIndicatorBarThicknessPx =
                std::clamp(tiObj.value(QLatin1String("barThicknessPx")).toInt(4), 1, 64);
        }
        if (tiObj.contains(QLatin1String("chipThicknessPx"))) {
            outState.tabIndicatorChipThicknessPx =
                std::clamp(tiObj.value(QLatin1String("chipThicknessPx")).toInt(28), 1, 64);
        }
        if (tiObj.contains(QLatin1String("chipRadiusPx"))) {
            outState.tabIndicatorChipRadiusPx = std::clamp(tiObj.value(QLatin1String("chipRadiusPx")).toInt(6), 0, 64);
        }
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

QString DecorationsPageController::normalizeHexColor(const QString& color, const QString& fallback)
{
    const QString trimmed = color.trimmed();
    if (!trimmed.startsWith(QLatin1Char('#'))) {
        return fallback;
    }
    const QString digits = trimmed.mid(1);
    if (digits.size() != 6 && digits.size() != 8) {
        return fallback;
    }
    for (const QChar ch : digits) {
        if (!isHexDigit(ch)) {
            return fallback;
        }
    }
    if (digits.size() == 6) {
        return QStringLiteral("#ff") + digits.toLower();
    }
    return QLatin1Char('#') + digits.toLower();
}

QString DecorationsPageController::normalizeTabStyle(const QString& style)
{
    const QString lower = style.trimmed().toLower();
    return lower == QLatin1String("chips") ? QStringLiteral("chips") : QStringLiteral("bar");
}

QString DecorationsPageController::normalizeTabEdge(const QString& edge)
{
    const QString lower = edge.trimmed().toLower();
    return lower == QLatin1String("top") ? QStringLiteral("top") : QStringLiteral("left");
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
