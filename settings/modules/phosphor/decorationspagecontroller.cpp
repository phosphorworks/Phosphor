// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "decorationspagecontroller.h"

#include "phosphorconfigstore.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QVariantMap>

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
constexpr int kMinResizeBorderPx = 0;
constexpr int kMaxResizeBorderPx = 32;
constexpr int kMinSnapResistancePx = 0;
constexpr int kMaxSnapResistancePx = 64;
constexpr int kMinInactiveDimPercent = 0;
constexpr int kMaxInactiveDimPercent = 85;
constexpr int kMinInactiveDimDurationMs = 0;
constexpr int kMaxInactiveDimDurationMs = 2000;
constexpr int kMaxButtonsPerSide = 5;
constexpr qint64 kMaxManifestBytes = 256 * 1024;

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

bool DecorationsPageController::DecorationsState::windowsEquals(const DecorationsState& other) const noexcept
{
    return titlebarDoubleClick == other.titlebarDoubleClick && titlebarMiddleClick == other.titlebarMiddleClick
        && titlebarWheelUp == other.titlebarWheelUp && titlebarWheelDown == other.titlebarWheelDown
        && floatingPlacement == other.floatingPlacement && resizeBorderPx == other.resizeBorderPx
        && snapResistancePx == other.snapResistancePx
        && std::abs(inactiveDimStrength - other.inactiveDimStrength) < 1e-3
        && inactiveDimDurationMs == other.inactiveDimDurationMs;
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
        && surfacePackPaths == other.surfacePackPaths && decorationTheme == other.decorationTheme
        && themeFollowsPalette == other.themeFollowsPalette && themeSearchPaths == other.themeSearchPaths
        && leftButtons == other.leftButtons && rightButtons == other.rightButtons && windowsEquals(other)
        && tabIndicatorEquals(other);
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
    refreshDecorationThemes();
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

QString DecorationsPageController::decorationTheme() const
{
    return m_staged.decorationTheme;
}

void DecorationsPageController::setDecorationTheme(const QString& themeId)
{
    DecorationsState next = m_staged;
    const QString trimmed = themeId.trimmed();
    next.decorationTheme = (trimmed.compare(QLatin1String("phosphor"), Qt::CaseInsensitive) == 0) ? QString() : trimmed;
    setStaged(next);
    refreshDecorationThemes();
}

bool DecorationsPageController::themeFollowsPalette() const noexcept
{
    return m_staged.themeFollowsPalette;
}

void DecorationsPageController::setThemeFollowsPalette(bool follows)
{
    DecorationsState next = m_staged;
    next.themeFollowsPalette = follows;
    setStaged(next);
}

QStringList DecorationsPageController::themeSearchPaths() const
{
    return m_staged.themeSearchPaths;
}

bool DecorationsPageController::addThemeSearchPath(const QString& path)
{
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    const QString cleaned = QDir::cleanPath(trimmed);
    if (cleaned.isEmpty() || m_staged.themeSearchPaths.contains(cleaned)) {
        return false;
    }
    DecorationsState next = m_staged;
    next.themeSearchPaths.append(cleaned);
    setStaged(next);
    refreshDecorationThemes();
    return true;
}

bool DecorationsPageController::removeThemeSearchPath(int index)
{
    if (index < 0 || index >= m_staged.themeSearchPaths.size()) {
        return false;
    }
    DecorationsState next = m_staged;
    next.themeSearchPaths.removeAt(index);
    setStaged(next);
    refreshDecorationThemes();
    return true;
}

QVariantList DecorationsPageController::availableDecorationThemes() const
{
    return m_availableThemes;
}

void DecorationsPageController::refreshDecorationThemes()
{
    QVariantList result;
    result.append(QVariantMap{
        {QStringLiteral("id"), QString()},
        {QStringLiteral("name"), QCoreApplication::translate("phosphor", "Phosphor (Built-in)")},
        {QStringLiteral("description"),
         QCoreApplication::translate("phosphor", "Formal Phosphor window chrome using active design-language tokens.")},
    });

    // Match discoverDecorationThemePacks() precedence: custom themeSearchPaths first, then XDG data dirs + /usr/share.
    QStringList roots;
    for (const QString& extra : m_staged.themeSearchPaths) {
        const QString cleaned = QDir::cleanPath(extra.trimmed());
        if (!cleaned.isEmpty() && !roots.contains(cleaned)) {
            roots.append(cleaned);
        }
    }
    auto appendRoot = [&roots](const QString& cand) {
        const QString cleaned = QDir::cleanPath(cand.trimmed());
        if (!cleaned.isEmpty() && !roots.contains(cleaned)) {
            roots.append(cleaned);
        }
    };
    const QString dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!dataHome.isEmpty()) {
        appendRoot(QDir(dataHome).filePath(QStringLiteral("phosphor-works/decorations")));
        appendRoot(QDir(dataHome).filePath(QStringLiteral("phosphor-works/phosphor/packages")));
        appendRoot(QDir(dataHome).filePath(QStringLiteral("phosphor-works/packages")));
    }
    for (const QString& base : QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation)) {
        appendRoot(QDir(base).filePath(QStringLiteral("phosphor-works/decorations")));
        appendRoot(QDir(base).filePath(QStringLiteral("phosphor-works/phosphor/packages")));
        appendRoot(QDir(base).filePath(QStringLiteral("phosphor-works/packages")));
    }
    appendRoot(QStringLiteral("/usr/share/phosphor-works/decorations"));
    appendRoot(QStringLiteral("/usr/share/phosphor-works/phosphor/packages"));

    auto hasContainedAsset = [](const QString& canonRoot, const QJsonValue& relVal) -> bool {
        if (!relVal.isString()) {
            return false;
        }
        const QString trimmed = relVal.toString().trimmed();
        if (trimmed.isEmpty() || QDir::isAbsolutePath(trimmed)) {
            return false;
        }
        const QFileInfo fi(QDir(canonRoot).filePath(trimmed));
        if (!fi.exists() || !fi.isFile() || fi.size() <= 0) {
            return false;
        }
        const QString canonAsset = fi.canonicalFilePath();
        return (canonRoot == QLatin1String("/"))
            ? canonAsset.startsWith(QLatin1Char('/'))
            : (canonAsset == canonRoot || canonAsset.startsWith(canonRoot + QLatin1Char('/')));
    };

    auto hasValidDecorationPayload = [&hasContainedAsset](const QString& canonRoot, const QJsonObject& obj) -> bool {
        if (hasContainedAsset(canonRoot, obj.value(QLatin1String("titlebarSvg")))
            || hasContainedAsset(canonRoot, obj.value(QLatin1String("titlebarInactiveSvg")))
            || hasContainedAsset(canonRoot, obj.value(QLatin1String("frameSvg")))
            || hasContainedAsset(canonRoot, obj.value(QLatin1String("frameInactiveSvg")))) {
            return true;
        }
        if (obj.value(QLatin1String("cornerOrnaments")).isObject()) {
            const QJsonObject co = obj.value(QLatin1String("cornerOrnaments")).toObject();
            for (const QLatin1String ck : {QLatin1String("topLeft"), QLatin1String("topRight"),
                                           QLatin1String("bottomLeft"), QLatin1String("bottomRight")}) {
                if (hasContainedAsset(canonRoot, co.value(ck))) {
                    return true;
                }
            }
        }
        if (obj.value(QLatin1String("buttons")).isObject()) {
            const QJsonObject btns = obj.value(QLatin1String("buttons")).toObject();
            for (const QLatin1String bk : {QLatin1String("minimize"), QLatin1String("maximize"), QLatin1String("close"),
                                           QLatin1String("pin"), QLatin1String("shade")}) {
                if (!btns.value(bk).isObject()) {
                    continue;
                }
                const QJsonObject bObj = btns.value(bk).toObject();
                for (const QLatin1String sk : {QLatin1String("normal"), QLatin1String("hover"),
                                               QLatin1String("pressed"), QLatin1String("inactive")}) {
                    if (hasContainedAsset(canonRoot, bObj.value(sk))) {
                        return true;
                    }
                }
            }
        }
        if (obj.value(QLatin1String("surfaceShaderPack")).isString()
            && !obj.value(QLatin1String("surfaceShaderPack")).toString().trimmed().isEmpty()) {
            return true;
        }
        if (obj.value(QLatin1String("titleBarHeight")).isDouble()
            && std::isfinite(obj.value(QLatin1String("titleBarHeight")).toDouble())) {
            return true;
        }
        if (obj.value(QLatin1String("cornerRadius")).isDouble()
            && std::isfinite(obj.value(QLatin1String("cornerRadius")).toDouble())) {
            return true;
        }
        if (obj.value(QLatin1String("paletteDefaults")).isObject()) {
            const QJsonObject pal = obj.value(QLatin1String("paletteDefaults")).toObject();
            for (auto it = pal.constBegin(); it != pal.constEnd(); ++it) {
                if (it.value().isString() && !it.value().toString().trimmed().isEmpty()) {
                    return true;
                }
            }
        }
        return false;
    };

    auto readPackFromDir = [](const QString& dirPath, QVariantMap& outEntry, QString& outId, QJsonObject* outObj,
                              QString* outCanonRoot) -> bool {
        const QFileInfo dirFi(dirPath);
        if (!dirFi.exists() || !dirFi.isDir()) {
            return false;
        }
        const QString canonRoot = dirFi.canonicalFilePath();
        if (canonRoot.isEmpty()) {
            return false;
        }
        const QFileInfo manifestFi(QDir(canonRoot).filePath(QStringLiteral("manifest.json")));
        if (!manifestFi.exists() || !manifestFi.isFile()) {
            return false;
        }
        const QString canonManifest = manifestFi.canonicalFilePath();
        const bool contained = (canonRoot == QLatin1String("/"))
            ? canonManifest.startsWith(QLatin1Char('/'))
            : (canonManifest == canonRoot || canonManifest.startsWith(canonRoot + QLatin1Char('/')));
        if (!contained) {
            return false;
        }
        QFile f(canonManifest);
        if (!f.open(QIODevice::ReadOnly)) {
            return false;
        }
        const QByteArray raw = f.read(kMaxManifestBytes + 1);
        if (raw.isEmpty() || raw.size() > kMaxManifestBytes) {
            return false;
        }
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            return false;
        }
        const QJsonObject obj = doc.object();
        QString packId = obj.value(QLatin1String("id")).toString().trimmed();
        if (packId.isEmpty()) {
            packId = QFileInfo(canonRoot).fileName().trimmed();
        }
        if (packId.isEmpty() || packId.size() > 128) {
            return false;
        }
        QString packName = obj.value(QLatin1String("name")).toString().trimmed();
        if (packName.isEmpty()) {
            packName = packId;
        }
        outId = packId;
        outEntry = QVariantMap{
            {QStringLiteral("id"), packId},
            {QStringLiteral("name"), packName},
            {QStringLiteral("description"), obj.value(QLatin1String("description")).toString().trimmed()},
            {QStringLiteral("surfaceShaderPack"), obj.value(QLatin1String("surfaceShaderPack")).toString().trimmed()},
        };
        if (outObj) {
            *outObj = obj;
        }
        if (outCanonRoot) {
            *outCanonRoot = canonRoot;
        }
        return true;
    };

    QStringList seenIds;
    auto tryAddThemeDir = [&](const QString& candidateDir, bool requireDecorationPayload) {
        QVariantMap entry;
        QString packId;
        QJsonObject obj;
        QString canonRoot;
        if (!readPackFromDir(candidateDir, entry, packId, &obj, &canonRoot) || seenIds.contains(packId)) {
            return;
        }
        if (packId.compare(QLatin1String("phosphor"), Qt::CaseInsensitive) == 0) {
            return;
        }
        if (requireDecorationPayload && !hasValidDecorationPayload(canonRoot, obj)) {
            return;
        }
        seenIds.append(packId);
        result.append(entry);
    };

    for (const QString& rootPath : roots) {
        const QDir rootDir(rootPath);
        if (!rootDir.exists()) {
            continue;
        }
        const bool isPackagesRoot = QFileInfo(rootPath).fileName() == QLatin1String("packages");
        const QFileInfoList entries = rootDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo& fi : entries) {
            tryAddThemeDir(fi.absoluteFilePath(), /*requireDecorationPayload=*/isPackagesRoot);
            const QDir nested(QDir(fi.absoluteFilePath()).filePath(QStringLiteral("decorations")));
            if (nested.exists()) {
                for (const QFileInfo& sub : nested.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
                    tryAddThemeDir(sub.absoluteFilePath(), /*requireDecorationPayload=*/false);
                }
            }
        }
    }

    const bool isBuiltinSelected = m_staged.decorationTheme.isEmpty()
        || m_staged.decorationTheme.compare(QLatin1String("phosphor"), Qt::CaseInsensitive) == 0;
    if (!isBuiltinSelected && !seenIds.contains(m_staged.decorationTheme)) {
        QVariantMap absEntry;
        QString absId;
        if (QDir::isAbsolutePath(m_staged.decorationTheme)
            && readPackFromDir(m_staged.decorationTheme, absEntry, absId, nullptr, nullptr)) {
            absEntry.insert(QStringLiteral("id"), m_staged.decorationTheme);
            result.append(absEntry);
        } else {
            result.append(QVariantMap{
                {QStringLiteral("id"), m_staged.decorationTheme},
                {QStringLiteral("name"),
                 QCoreApplication::translate("phosphor", "%1 (not installed)").arg(m_staged.decorationTheme)},
                {QStringLiteral("description"),
                 QCoreApplication::translate("phosphor",
                                             "Configured decoration theme pack not found in search paths.")},
            });
        }
    }

    if (m_availableThemes != result) {
        m_availableThemes = result;
        Q_EMIT themeOptionsChanged();
    }
}

QStringList DecorationsPageController::leftButtons() const
{
    return m_staged.leftButtons;
}

QStringList DecorationsPageController::rightButtons() const
{
    return m_staged.rightButtons;
}

bool DecorationsPageController::addTitlebarButton(const QString& side, const QString& button)
{
    const QString normBtn = normalizeButtonName(button);
    if (normBtn.isEmpty()) {
        return false;
    }
    const bool isLeft = (side.trimmed().toLower() == QLatin1String("left"));
    const bool isRight = (side.trimmed().toLower() == QLatin1String("right"));
    if (!isLeft && !isRight) {
        return false;
    }
    DecorationsState next = m_staged;
    QStringList& target = isLeft ? next.leftButtons : next.rightButtons;
    if (target.size() >= kMaxButtonsPerSide || target.contains(normBtn)) {
        return false;
    }
    target.append(normBtn);
    setStaged(next);
    return true;
}

bool DecorationsPageController::removeTitlebarButton(const QString& side, int index)
{
    const bool isLeft = (side.trimmed().toLower() == QLatin1String("left"));
    const bool isRight = (side.trimmed().toLower() == QLatin1String("right"));
    if (!isLeft && !isRight) {
        return false;
    }
    DecorationsState next = m_staged;
    QStringList& target = isLeft ? next.leftButtons : next.rightButtons;
    if (index < 0 || index >= target.size()) {
        return false;
    }
    target.removeAt(index);
    setStaged(next);
    return true;
}

bool DecorationsPageController::moveTitlebarButton(const QString& side, int index, int delta)
{
    const bool isLeft = (side.trimmed().toLower() == QLatin1String("left"));
    const bool isRight = (side.trimmed().toLower() == QLatin1String("right"));
    if ((!isLeft && !isRight) || delta == 0) {
        return false;
    }
    DecorationsState next = m_staged;
    QStringList& target = isLeft ? next.leftButtons : next.rightButtons;
    const int dst = index + delta;
    if (index < 0 || index >= target.size() || dst < 0 || dst >= target.size()) {
        return false;
    }
    target.swapItemsAt(index, dst);
    setStaged(next);
    return true;
}

bool DecorationsPageController::moveTitlebarButtonToOtherSide(const QString& side, int index)
{
    const bool isLeft = (side.trimmed().toLower() == QLatin1String("left"));
    const bool isRight = (side.trimmed().toLower() == QLatin1String("right"));
    if (!isLeft && !isRight) {
        return false;
    }
    DecorationsState next = m_staged;
    QStringList& src = isLeft ? next.leftButtons : next.rightButtons;
    QStringList& dst = isLeft ? next.rightButtons : next.leftButtons;
    if (index < 0 || index >= src.size() || dst.size() >= kMaxButtonsPerSide) {
        return false;
    }
    const QString btn = src.at(index);
    if (dst.contains(btn)) {
        return false;
    }
    src.removeAt(index);
    dst.append(btn);
    setStaged(next);
    return true;
}

QString DecorationsPageController::titlebarDoubleClick() const
{
    return m_staged.titlebarDoubleClick;
}

void DecorationsPageController::setTitlebarDoubleClick(const QString& action)
{
    DecorationsState next = m_staged;
    next.titlebarDoubleClick = normalizeTitlebarAction(action, QStringLiteral("shade"));
    setStaged(next);
}

QString DecorationsPageController::titlebarMiddleClick() const
{
    return m_staged.titlebarMiddleClick;
}

void DecorationsPageController::setTitlebarMiddleClick(const QString& action)
{
    DecorationsState next = m_staged;
    next.titlebarMiddleClick = normalizeTitlebarAction(action, QStringLiteral("none"));
    setStaged(next);
}

QString DecorationsPageController::titlebarWheelUp() const
{
    return m_staged.titlebarWheelUp;
}

void DecorationsPageController::setTitlebarWheelUp(const QString& action)
{
    DecorationsState next = m_staged;
    next.titlebarWheelUp = normalizeTitlebarAction(action, QStringLiteral("none"));
    setStaged(next);
}

QString DecorationsPageController::titlebarWheelDown() const
{
    return m_staged.titlebarWheelDown;
}

void DecorationsPageController::setTitlebarWheelDown(const QString& action)
{
    DecorationsState next = m_staged;
    next.titlebarWheelDown = normalizeTitlebarAction(action, QStringLiteral("none"));
    setStaged(next);
}

QString DecorationsPageController::floatingPlacement() const
{
    return m_staged.floatingPlacement;
}

void DecorationsPageController::setFloatingPlacement(const QString& policy)
{
    DecorationsState next = m_staged;
    next.floatingPlacement = normalizeFloatingPlacement(policy);
    setStaged(next);
}

int DecorationsPageController::resizeBorderPx() const noexcept
{
    return m_staged.resizeBorderPx;
}

void DecorationsPageController::setResizeBorderPx(int px)
{
    DecorationsState next = m_staged;
    next.resizeBorderPx = std::clamp(px, kMinResizeBorderPx, kMaxResizeBorderPx);
    setStaged(next);
}

int DecorationsPageController::snapResistancePx() const noexcept
{
    return m_staged.snapResistancePx;
}

void DecorationsPageController::setSnapResistancePx(int px)
{
    DecorationsState next = m_staged;
    next.snapResistancePx = std::clamp(px, kMinSnapResistancePx, kMaxSnapResistancePx);
    setStaged(next);
}

double DecorationsPageController::inactiveDimStrength() const noexcept
{
    return m_staged.inactiveDimStrength;
}

void DecorationsPageController::setInactiveDimStrength(double strength)
{
    DecorationsState next = m_staged;
    next.inactiveDimStrength = std::isfinite(strength) ? std::clamp(strength, 0.0, 0.85) : 0.0;
    setStaged(next);
}

int DecorationsPageController::inactiveDimDurationMs() const noexcept
{
    return m_staged.inactiveDimDurationMs;
}

void DecorationsPageController::setInactiveDimDurationMs(int ms)
{
    DecorationsState next = m_staged;
    next.inactiveDimDurationMs = std::clamp(ms, kMinInactiveDimDurationMs, kMaxInactiveDimDurationMs);
    setStaged(next);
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

int DecorationsPageController::minResizeBorderPx() const noexcept
{
    return kMinResizeBorderPx;
}

int DecorationsPageController::maxResizeBorderPx() const noexcept
{
    return kMaxResizeBorderPx;
}

int DecorationsPageController::minSnapResistancePx() const noexcept
{
    return kMinSnapResistancePx;
}

int DecorationsPageController::maxSnapResistancePx() const noexcept
{
    return kMaxSnapResistancePx;
}

int DecorationsPageController::minInactiveDimPercent() const noexcept
{
    return kMinInactiveDimPercent;
}

int DecorationsPageController::maxInactiveDimPercent() const noexcept
{
    return kMaxInactiveDimPercent;
}

int DecorationsPageController::minInactiveDimDurationMs() const noexcept
{
    return kMinInactiveDimDurationMs;
}

int DecorationsPageController::maxInactiveDimDurationMs() const noexcept
{
    return kMaxInactiveDimDurationMs;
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

    QString err;
    const bool windowsChanged = !m_staged.windowsEquals(m_saved);
    const bool committed = m_store->mutateRoot(
        [&](QJsonObject& root) {
            QJsonObject obj = root.value(QLatin1String("decorations")).toObject();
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
            if (obj.contains(QLatin1String("activeBorderColor"))
                || m_staged.activeBorderColor != m_saved.activeBorderColor) {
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
            if (m_staged.borderPack != m_saved.borderPack) {
                if (m_staged.borderPack.isEmpty() || m_staged.borderPack == QLatin1String("border")) {
                    obj.remove(QLatin1String("borderPack"));
                } else {
                    obj.insert(QLatin1String("borderPack"), m_staged.borderPack);
                }
            }
            if (m_staged.shadowPack != m_saved.shadowPack) {
                if (m_staged.shadowPack.isEmpty() || m_staged.shadowPack == QLatin1String("shadow")) {
                    obj.remove(QLatin1String("shadowPack"));
                } else {
                    obj.insert(QLatin1String("shadowPack"), m_staged.shadowPack);
                }
            }
            if (obj.contains(QLatin1String("surfacePackPaths"))
                || m_staged.surfacePackPaths != m_saved.surfacePackPaths) {
                if (m_staged.surfacePackPaths.isEmpty()) {
                    obj.remove(QLatin1String("surfacePackPaths"));
                } else {
                    QJsonArray pathArr;
                    for (const QString& p : m_staged.surfacePackPaths) {
                        pathArr.append(p);
                    }
                    obj.insert(QLatin1String("surfacePackPaths"), pathArr);
                }
            }
            if (obj.contains(QLatin1String("decorationTheme")) || m_staged.decorationTheme != m_saved.decorationTheme) {
                if (m_staged.decorationTheme.isEmpty()) {
                    obj.remove(QLatin1String("decorationTheme"));
                } else {
                    obj.insert(QLatin1String("decorationTheme"), m_staged.decorationTheme);
                }
            }
            if (obj.contains(QLatin1String("themeFollowsPalette"))
                || m_staged.themeFollowsPalette != m_saved.themeFollowsPalette) {
                obj.insert(QLatin1String("themeFollowsPalette"), m_staged.themeFollowsPalette);
            }
            if (obj.contains(QLatin1String("themeSearchPaths"))
                || m_staged.themeSearchPaths != m_saved.themeSearchPaths) {
                if (m_staged.themeSearchPaths.isEmpty()) {
                    obj.remove(QLatin1String("themeSearchPaths"));
                } else {
                    QJsonArray themePaths;
                    for (const QString& p : m_staged.themeSearchPaths) {
                        themePaths.append(p);
                    }
                    obj.insert(QLatin1String("themeSearchPaths"), themePaths);
                }
            }
            if (obj.contains(QLatin1String("leftButtons")) || m_staged.leftButtons != m_saved.leftButtons) {
                QJsonArray lbArr;
                for (const QString& b : m_staged.leftButtons) {
                    lbArr.append(b);
                }
                obj.insert(QLatin1String("leftButtons"), lbArr);
            }
            if (obj.contains(QLatin1String("rightButtons")) || m_staged.rightButtons != m_saved.rightButtons) {
                QJsonArray rbArr;
                for (const QString& b : m_staged.rightButtons) {
                    rbArr.append(b);
                }
                obj.insert(QLatin1String("rightButtons"), rbArr);
            }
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
            root.insert(QLatin1String("decorations"), obj);

            if (root.contains(QLatin1String("windows")) || windowsChanged) {
                QJsonObject winObj = root.value(QLatin1String("windows")).toObject();
                winObj.insert(QLatin1String("titlebarDoubleClick"), m_staged.titlebarDoubleClick);
                winObj.insert(QLatin1String("titlebarMiddleClick"), m_staged.titlebarMiddleClick);
                winObj.insert(QLatin1String("titlebarWheelUp"), m_staged.titlebarWheelUp);
                winObj.insert(QLatin1String("titlebarWheelDown"), m_staged.titlebarWheelDown);
                winObj.insert(QLatin1String("floatingPlacement"), m_staged.floatingPlacement);
                winObj.insert(QLatin1String("resizeBorderPx"), m_staged.resizeBorderPx);
                winObj.insert(QLatin1String("snapResistancePx"), m_staged.snapResistancePx);
                winObj.insert(QLatin1String("inactiveDimStrength"), m_staged.inactiveDimStrength);
                winObj.insert(QLatin1String("inactiveDimDurationMs"), m_staged.inactiveDimDurationMs);
                root.insert(QLatin1String("windows"), winObj);
            }
        },
        QStringLiteral("decorations"), err);

    if (!committed) {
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
    refreshDecorationThemes();
    Q_EMIT discardResult(true, QString());
}

void DecorationsPageController::resetToDefaults()
{
    setStaged(DecorationsState{});
    refreshDecorationThemes();
}

bool DecorationsPageController::loadFromStore(DecorationsState& outState, QString& errorOut) const
{
    outState = DecorationsState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const QJsonObject obj = root.value(QLatin1String("decorations")).toObject();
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
            std::clamp(obj.value(QLatin1String("titleBarHeight")).toInt(36), kMinTitleBarHeight, kMaxTitleBarHeight);
    }
    if (obj.contains(QLatin1String("borderWidth"))) {
        outState.borderWidth =
            std::clamp(obj.value(QLatin1String("borderWidth")).toInt(1), kMinBorderWidth, kMaxBorderWidth);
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
        outState.shadowEnabled = obj.value(QLatin1String("shadowEnabled")).toBool(true);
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
    if (obj.value(QLatin1String("decorationTheme")).isString()) {
        const QString trimmed = obj.value(QLatin1String("decorationTheme")).toString().trimmed();
        outState.decorationTheme =
            (trimmed.compare(QLatin1String("phosphor"), Qt::CaseInsensitive) == 0) ? QString() : trimmed;
    }
    if (obj.value(QLatin1String("themeFollowsPalette")).isBool()) {
        outState.themeFollowsPalette = obj.value(QLatin1String("themeFollowsPalette")).toBool();
    }
    if (obj.value(QLatin1String("themeSearchPaths")).isArray()) {
        for (const QJsonValue& v : obj.value(QLatin1String("themeSearchPaths")).toArray()) {
            const QString cleaned = QDir::cleanPath(v.toString().trimmed());
            if (!cleaned.isEmpty() && !outState.themeSearchPaths.contains(cleaned)) {
                outState.themeSearchPaths.append(cleaned);
            }
        }
    }
    auto parseButtons = [](const QJsonValue& val, QStringList& dst) {
        if (!val.isArray()) {
            return;
        }
        dst.clear();
        for (const QJsonValue& item : val.toArray()) {
            if (!item.isString() || dst.size() >= kMaxButtonsPerSide) {
                continue;
            }
            const QString norm = normalizeButtonName(item.toString());
            if (!norm.isEmpty() && !dst.contains(norm)) {
                dst.append(norm);
            }
        }
    };
    if (obj.contains(QLatin1String("leftButtons"))) {
        parseButtons(obj.value(QLatin1String("leftButtons")), outState.leftButtons);
    }
    if (obj.contains(QLatin1String("rightButtons"))) {
        parseButtons(obj.value(QLatin1String("rightButtons")), outState.rightButtons);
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
    if (root.value(QLatin1String("windows")).isObject()) {
        const QJsonObject winObj = root.value(QLatin1String("windows")).toObject();
        if (winObj.value(QLatin1String("titlebarDoubleClick")).isString()) {
            outState.titlebarDoubleClick = normalizeTitlebarAction(
                winObj.value(QLatin1String("titlebarDoubleClick")).toString(), outState.titlebarDoubleClick);
        }
        if (winObj.value(QLatin1String("titlebarMiddleClick")).isString()) {
            outState.titlebarMiddleClick = normalizeTitlebarAction(
                winObj.value(QLatin1String("titlebarMiddleClick")).toString(), outState.titlebarMiddleClick);
        }
        if (winObj.value(QLatin1String("titlebarWheelUp")).isString()) {
            outState.titlebarWheelUp = normalizeTitlebarAction(
                winObj.value(QLatin1String("titlebarWheelUp")).toString(), outState.titlebarWheelUp);
        }
        if (winObj.value(QLatin1String("titlebarWheelDown")).isString()) {
            outState.titlebarWheelDown = normalizeTitlebarAction(
                winObj.value(QLatin1String("titlebarWheelDown")).toString(), outState.titlebarWheelDown);
        }
        if (winObj.value(QLatin1String("floatingPlacement")).isString()) {
            outState.floatingPlacement =
                normalizeFloatingPlacement(winObj.value(QLatin1String("floatingPlacement")).toString());
        }
        if (winObj.contains(QLatin1String("resizeBorderPx"))) {
            outState.resizeBorderPx = std::clamp(winObj.value(QLatin1String("resizeBorderPx")).toInt(8),
                                                 kMinResizeBorderPx, kMaxResizeBorderPx);
        }
        if (winObj.contains(QLatin1String("snapResistancePx"))) {
            outState.snapResistancePx = std::clamp(winObj.value(QLatin1String("snapResistancePx")).toInt(12),
                                                   kMinSnapResistancePx, kMaxSnapResistancePx);
        }
        if (winObj.value(QLatin1String("inactiveDimStrength")).isDouble()) {
            const double d = winObj.value(QLatin1String("inactiveDimStrength")).toDouble(0.0);
            outState.inactiveDimStrength = std::isfinite(d) ? std::clamp(d, 0.0, 0.85) : 0.0;
        }
        if (winObj.contains(QLatin1String("inactiveDimDurationMs"))) {
            outState.inactiveDimDurationMs = std::clamp(winObj.value(QLatin1String("inactiveDimDurationMs")).toInt(160),
                                                        kMinInactiveDimDurationMs, kMaxInactiveDimDurationMs);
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

QString DecorationsPageController::normalizeButtonName(const QString& button)
{
    const QString lower = button.trimmed().toLower();
    if (lower == QLatin1String("minimize") || lower == QLatin1String("min")) {
        return QStringLiteral("minimize");
    }
    if (lower == QLatin1String("maximize") || lower == QLatin1String("max")) {
        return QStringLiteral("maximize");
    }
    if (lower == QLatin1String("close")) {
        return QStringLiteral("close");
    }
    if (lower == QLatin1String("pin") || lower == QLatin1String("sticky") || lower == QLatin1String("keep-above")) {
        return QStringLiteral("pin");
    }
    if (lower == QLatin1String("shade")) {
        return QStringLiteral("shade");
    }
    return {};
}

QString DecorationsPageController::normalizeTitlebarAction(const QString& action, const QString& fallback)
{
    const QString lower = action.trimmed().toLower();
    if (lower == QLatin1String("none") || lower == QLatin1String("off")) {
        return QStringLiteral("none");
    }
    if (lower == QLatin1String("maximize")) {
        return QStringLiteral("maximize");
    }
    if (lower == QLatin1String("shade")) {
        return QStringLiteral("shade");
    }
    if (lower == QLatin1String("minimize")) {
        return QStringLiteral("minimize");
    }
    if (lower == QLatin1String("close")) {
        return QStringLiteral("close");
    }
    if (lower == QLatin1String("pin") || lower == QLatin1String("sticky")) {
        return QStringLiteral("pin");
    }
    if (lower == QLatin1String("lower")) {
        return QStringLiteral("lower");
    }
    if (lower == QLatin1String("fullscreen") || lower == QLatin1String("toggle-fullscreen")) {
        return QStringLiteral("fullscreen");
    }
    return fallback;
}

QString DecorationsPageController::normalizeFloatingPlacement(const QString& policy)
{
    const QString lower = policy.trimmed().toLower();
    if (lower == QLatin1String("smart") || lower == QLatin1String("minimal-overlap")) {
        return QStringLiteral("smart");
    }
    if (lower == QLatin1String("centered") || lower == QLatin1String("center")) {
        return QStringLiteral("centered");
    }
    if (lower == QLatin1String("under-cursor") || lower == QLatin1String("under_cursor")
        || lower == QLatin1String("cursor")) {
        return QStringLiteral("under-cursor");
    }
    return QStringLiteral("cascade");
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
