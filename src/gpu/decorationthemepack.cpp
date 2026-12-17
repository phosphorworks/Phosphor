// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/DecorationThemePack.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace Phosphor {

namespace {

constexpr qint64 kMaxManifestBytes = 256 * 1024;
constexpr qint64 kMaxSvgAssetBytes = 512 * 1024;

[[nodiscard]] QString hexRgbFromRgba(const std::array<float, 4>& rgba)
{
    QColor c;
    c.setRgbF(std::clamp(rgba[0], 0.0f, 1.0f), std::clamp(rgba[1], 0.0f, 1.0f), std::clamp(rgba[2], 0.0f, 1.0f),
              std::clamp(rgba[3], 0.0f, 1.0f));
    return c.name(QColor::HexRgb);
}

[[nodiscard]] QString lerpHexRgb(const std::array<float, 4>& a, const std::array<float, 4>& b, float t)
{
    const float u = std::clamp(t, 0.0f, 1.0f);
    std::array<float, 4> blended{
        a[0] + (b[0] - a[0]) * u,
        a[1] + (b[1] - a[1]) * u,
        a[2] + (b[2] - a[2]) * u,
        a[3] + (b[3] - a[3]) * u,
    };
    return hexRgbFromRgba(blended);
}

[[nodiscard]] bool isPathContainedInRoot(const QString& canonRoot, const QString& canonPath)
{
    if (canonRoot.isEmpty() || canonPath.isEmpty()) {
        return false;
    }
    if (canonRoot == QLatin1String("/")) {
        return canonPath.startsWith(QLatin1Char('/'));
    }
    return canonPath == canonRoot || canonPath.startsWith(canonRoot + QLatin1Char('/'));
}

[[nodiscard]] QByteArray readContainedAsset(const QString& packCanonicalRoot, const QString& relPath)
{
    const QString trimmed = relPath.trimmed();
    if (trimmed.isEmpty() || QDir::isAbsolutePath(trimmed)) {
        return {};
    }
    const QFileInfo fi(QDir(packCanonicalRoot).filePath(trimmed));
    if (!fi.exists() || !fi.isFile()) {
        return {};
    }
    const QString canonFile = fi.canonicalFilePath();
    if (!isPathContainedInRoot(packCanonicalRoot, canonFile)) {
        return {};
    }
    QFile f(canonFile);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QByteArray bytes = f.read(kMaxSvgAssetBytes + 1);
    if (bytes.isEmpty() || bytes.size() > kMaxSvgAssetBytes) {
        return {};
    }
    return bytes;
}

[[nodiscard]] QString sanitizeTokenColor(const QString& candidate, const QString& fallback)
{
    const QColor c(candidate.trimmed());
    if (!c.isValid()) {
        return fallback;
    }
    return c.name(QColor::HexRgb);
}

} // namespace

QStringList defaultDecorationThemeSearchPaths()
{
    QStringList paths;
    const QString dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!dataHome.isEmpty()) {
        paths.append(QDir(dataHome).filePath(QStringLiteral("phosphor-works/decorations")));
    }
    const QStringList sysDirs = QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation);
    for (const QString& base : sysDirs) {
        const QString cand = QDir(base).filePath(QStringLiteral("phosphor-works/decorations"));
        if (!paths.contains(cand)) {
            paths.append(cand);
        }
    }
    const QString fallbackUsr = QStringLiteral("/usr/share/phosphor-works/decorations");
    if (!paths.contains(fallbackUsr)) {
        paths.append(fallbackUsr);
    }
    return paths;
}

std::optional<DecorationThemePack> loadDecorationThemePackFromDir(const QString& packDir)
{
    const QFileInfo dirInfo(packDir);
    if (!dirInfo.exists() || !dirInfo.isDir()) {
        return std::nullopt;
    }
    const QString canonRoot = dirInfo.canonicalFilePath();
    if (canonRoot.isEmpty()) {
        return std::nullopt;
    }
    const QFileInfo manifestFi(QDir(canonRoot).filePath(QStringLiteral("manifest.json")));
    if (!manifestFi.exists() || !manifestFi.isFile()) {
        return std::nullopt;
    }
    const QString canonManifest = manifestFi.canonicalFilePath();
    if (!isPathContainedInRoot(canonRoot, canonManifest)) {
        return std::nullopt;
    }
    QFile mf(canonManifest);
    if (!mf.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    const QByteArray raw = mf.read(kMaxManifestBytes + 1);
    if (raw.isEmpty() || raw.size() > kMaxManifestBytes) {
        return std::nullopt;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return std::nullopt;
    }

    const QJsonObject obj = doc.object();
    DecorationThemePack pack;
    pack.rootDir = canonRoot;
    pack.id = obj.value(QLatin1String("id")).toString().trimmed();
    if (pack.id.isEmpty()) {
        pack.id = QFileInfo(canonRoot).fileName().trimmed();
    }
    if (pack.id.isEmpty() || pack.id.size() > 128) {
        return std::nullopt;
    }
    pack.name = obj.value(QLatin1String("name")).toString().trimmed();
    if (pack.name.isEmpty()) {
        pack.name = pack.id;
    }
    pack.description = obj.value(QLatin1String("description")).toString().trimmed();
    pack.author = obj.value(QLatin1String("author")).toString().trimmed();
    pack.version = obj.value(QLatin1String("version")).toString().trimmed();
    pack.surfaceShaderPack = obj.value(QLatin1String("surfaceShaderPack")).toString().trimmed();

    if (obj.value(QLatin1String("titleBarHeight")).isDouble()) {
        const double d = obj.value(QLatin1String("titleBarHeight")).toDouble();
        if (std::isfinite(d)) {
            pack.titleBarHeight = static_cast<std::int32_t>(std::lround(std::clamp(d, 0.0, 128.0)));
        }
    }
    if (obj.value(QLatin1String("cornerRadius")).isDouble()) {
        const double d = obj.value(QLatin1String("cornerRadius")).toDouble();
        if (std::isfinite(d)) {
            pack.cornerRadius = static_cast<std::int32_t>(std::lround(std::clamp(d, 0.0, 64.0)));
        }
    }

    if (obj.value(QLatin1String("titlebarSvg")).isString()) {
        pack.titlebarActiveSvg = readContainedAsset(canonRoot, obj.value(QLatin1String("titlebarSvg")).toString());
    }
    if (obj.value(QLatin1String("titlebarInactiveSvg")).isString()) {
        pack.titlebarInactiveSvg =
            readContainedAsset(canonRoot, obj.value(QLatin1String("titlebarInactiveSvg")).toString());
    }
    if (obj.value(QLatin1String("nineSlice")).isObject()) {
        const QJsonObject ns = obj.value(QLatin1String("nineSlice")).toObject();
        auto readSlice = [&ns](QLatin1String k) -> std::int32_t {
            const double d = ns.value(k).toDouble(0.0);
            if (!std::isfinite(d)) {
                return 0;
            }
            return static_cast<std::int32_t>(std::lround(std::clamp(d, 0.0, 256.0)));
        };
        pack.titlebarNineSlice.left = readSlice(QLatin1String("left"));
        pack.titlebarNineSlice.top = readSlice(QLatin1String("top"));
        pack.titlebarNineSlice.right = readSlice(QLatin1String("right"));
        pack.titlebarNineSlice.bottom = readSlice(QLatin1String("bottom"));
    }

    if (obj.value(QLatin1String("buttons")).isObject()) {
        const QJsonObject btns = obj.value(QLatin1String("buttons")).toObject();
        for (const QLatin1String btnKey : {QLatin1String("minimize"), QLatin1String("maximize"), QLatin1String("close"),
                                           QLatin1String("pin"), QLatin1String("shade")}) {
            if (!btns.value(btnKey).isObject()) {
                continue;
            }
            const QJsonObject bObj = btns.value(btnKey).toObject();
            DecorationButtonSvgs svgs;
            if (bObj.value(QLatin1String("normal")).isString()) {
                svgs.normal = readContainedAsset(canonRoot, bObj.value(QLatin1String("normal")).toString());
            }
            if (bObj.value(QLatin1String("hover")).isString()) {
                svgs.hover = readContainedAsset(canonRoot, bObj.value(QLatin1String("hover")).toString());
            }
            if (bObj.value(QLatin1String("pressed")).isString()) {
                svgs.pressed = readContainedAsset(canonRoot, bObj.value(QLatin1String("pressed")).toString());
            }
            if (bObj.value(QLatin1String("inactive")).isString()) {
                svgs.inactive = readContainedAsset(canonRoot, bObj.value(QLatin1String("inactive")).toString());
            }
            if (!svgs.normal.isEmpty() || !svgs.hover.isEmpty() || !svgs.pressed.isEmpty()
                || !svgs.inactive.isEmpty()) {
                pack.buttons.insert(QString(btnKey), std::move(svgs));
            }
        }
    }

    if (obj.value(QLatin1String("paletteDefaults")).isObject()) {
        const QJsonObject pal = obj.value(QLatin1String("paletteDefaults")).toObject();
        for (auto it = pal.constBegin(); it != pal.constEnd(); ++it) {
            if (it.value().isString()) {
                const QColor c(it.value().toString().trimmed());
                if (c.isValid()) {
                    pack.paletteDefaults.insert(it.key().trimmed(), c.name(QColor::HexRgb));
                }
            }
        }
    }
    return pack;
}

std::vector<DecorationThemePack> discoverDecorationThemePacks(const QStringList& extraPaths)
{
    QStringList dirs = extraPaths;
    for (const QString& def : defaultDecorationThemeSearchPaths()) {
        if (!dirs.contains(def)) {
            dirs.append(def);
        }
    }

    std::vector<DecorationThemePack> packs;
    std::unordered_set<std::string> seenIds;
    for (const QString& dirPath : dirs) {
        const QDir d(dirPath);
        if (!d.exists()) {
            continue;
        }
        const QFileInfoList entries = d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo& fi : entries) {
            auto loaded = loadDecorationThemePackFromDir(fi.absoluteFilePath());
            if (!loaded.has_value()) {
                continue;
            }
            if (seenIds.insert(loaded->id.toStdString()).second) {
                packs.push_back(std::move(*loaded));
            }
        }
    }
    return packs;
}

std::optional<DecorationThemePack> loadDecorationThemePack(const QString& themeId, const QStringList& extraPaths)
{
    const QString trimmed = themeId.trimmed();
    if (trimmed.isEmpty()) {
        return std::nullopt;
    }
    if (QDir::isAbsolutePath(trimmed)) {
        return loadDecorationThemePackFromDir(trimmed);
    }
    const auto packs = discoverDecorationThemePacks(extraPaths);
    for (const DecorationThemePack& p : packs) {
        if (p.id == trimmed) {
            return p;
        }
    }
    return std::nullopt;
}

QByteArray resolveDecorationThemeSvgTokens(const QByteArray& rawSvg, const DecorationThemePack& pack,
                                           const DecorationStyle& style, float focusFade)
{
    if (rawSvg.isEmpty() || !rawSvg.contains("{{")) {
        return rawSvg;
    }
    auto pickToken = [&](const QString& tokenName, const QString& styleHex) -> QByteArray {
        if (style.themeFollowsPalette) {
            return styleHex.toUtf8();
        }
        if (pack.paletteDefaults.contains(tokenName)) {
            return sanitizeTokenColor(pack.paletteDefaults.value(tokenName), styleHex).toUtf8();
        }
        return styleHex.toUtf8();
    };

    const QString titleBgHex = lerpHexRgb(style.inactiveTitleColor, style.activeTitleColor, focusFade);
    const QString surfaceHex = hexRgbFromRgba(style.shellSurfaceColor);
    const QString borderHex = lerpHexRgb(style.inactiveBorderColor, style.activeBorderColor, focusFade);
    const QString textHex = lerpHexRgb(style.mutedTextColor, style.textColor, focusFade);
    const QString mutedHex = hexRgbFromRgba(style.mutedTextColor);
    const QString accentHex = hexRgbFromRgba(style.accentColor);
    const QString dangerHex = hexRgbFromRgba(style.dangerColor);

    QByteArray out = rawSvg;
    out.replace("{{accent}}", pickToken(QStringLiteral("accent"), accentHex));
    out.replace("{{surface}}", pickToken(QStringLiteral("surface"), surfaceHex));
    out.replace("{{titleBg}}", pickToken(QStringLiteral("titleBg"), titleBgHex));
    out.replace("{{border}}", pickToken(QStringLiteral("border"), borderHex));
    out.replace("{{text}}", pickToken(QStringLiteral("text"), textHex));
    out.replace("{{muted}}", pickToken(QStringLiteral("muted"), mutedHex));
    out.replace("{{danger}}", pickToken(QStringLiteral("danger"), dangerHex));
    return out;
}

} // namespace Phosphor
