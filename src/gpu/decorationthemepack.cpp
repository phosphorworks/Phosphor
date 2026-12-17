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
    auto appendUnique = [&paths](const QString& candidate) {
        if (!candidate.isEmpty() && !paths.contains(candidate)) {
            paths.append(candidate);
        }
    };
    const QString dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!dataHome.isEmpty()) {
        appendUnique(QDir(dataHome).filePath(QStringLiteral("phosphor-works/decorations")));
        // Installed phosphor-packages stores (user-installed decoration theme packs).
        appendUnique(QDir(dataHome).filePath(QStringLiteral("phosphor-works/phosphor/packages")));
        appendUnique(QDir(dataHome).filePath(QStringLiteral("phosphor-works/packages")));
    }
    const QStringList sysDirs = QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation);
    for (const QString& base : sysDirs) {
        appendUnique(QDir(base).filePath(QStringLiteral("phosphor-works/decorations")));
        appendUnique(QDir(base).filePath(QStringLiteral("phosphor-works/phosphor/packages")));
        appendUnique(QDir(base).filePath(QStringLiteral("phosphor-works/packages")));
    }
    appendUnique(QStringLiteral("/usr/share/phosphor-works/decorations"));
    appendUnique(QStringLiteral("/usr/share/phosphor-works/phosphor/packages"));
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
    auto readNineSlice = [](const QJsonObject& ns) -> NineSliceInsets {
        auto readSlice = [&ns](QLatin1String k) -> std::int32_t {
            const double d = ns.value(k).toDouble(0.0);
            if (!std::isfinite(d)) {
                return 0;
            }
            return static_cast<std::int32_t>(std::lround(std::clamp(d, 0.0, 256.0)));
        };
        NineSliceInsets out;
        out.left = readSlice(QLatin1String("left"));
        out.top = readSlice(QLatin1String("top"));
        out.right = readSlice(QLatin1String("right"));
        out.bottom = readSlice(QLatin1String("bottom"));
        return out;
    };

    if (obj.value(QLatin1String("nineSlice")).isObject()) {
        pack.titlebarNineSlice = readNineSlice(obj.value(QLatin1String("nineSlice")).toObject());
    }
    if (obj.value(QLatin1String("frameSvg")).isString()) {
        pack.frameActiveSvg = readContainedAsset(canonRoot, obj.value(QLatin1String("frameSvg")).toString());
    }
    if (obj.value(QLatin1String("frameInactiveSvg")).isString()) {
        pack.frameInactiveSvg = readContainedAsset(canonRoot, obj.value(QLatin1String("frameInactiveSvg")).toString());
    }
    if (obj.value(QLatin1String("frameNineSlice")).isObject()) {
        pack.frameNineSlice = readNineSlice(obj.value(QLatin1String("frameNineSlice")).toObject());
    }
    if (obj.value(QLatin1String("cornerOrnaments")).isObject()) {
        const QJsonObject co = obj.value(QLatin1String("cornerOrnaments")).toObject();
        if (co.value(QLatin1String("topLeft")).isString()) {
            pack.cornerOrnaments.topLeft = readContainedAsset(canonRoot, co.value(QLatin1String("topLeft")).toString());
        }
        if (co.value(QLatin1String("topRight")).isString()) {
            pack.cornerOrnaments.topRight =
                readContainedAsset(canonRoot, co.value(QLatin1String("topRight")).toString());
        }
        if (co.value(QLatin1String("bottomLeft")).isString()) {
            pack.cornerOrnaments.bottomLeft =
                readContainedAsset(canonRoot, co.value(QLatin1String("bottomLeft")).toString());
        }
        if (co.value(QLatin1String("bottomRight")).isString()) {
            pack.cornerOrnaments.bottomRight =
                readContainedAsset(canonRoot, co.value(QLatin1String("bottomRight")).toString());
        }
        if (co.value(QLatin1String("size")).isDouble()) {
            const double d = co.value(QLatin1String("size")).toDouble(16.0);
            if (std::isfinite(d)) {
                pack.cornerOrnaments.sizePx = static_cast<std::int32_t>(std::lround(std::clamp(d, 4.0, 128.0)));
            }
        }
    }

    // Parse titlebar padding and button layout / hit-test geometry from manifest.
    const QJsonValue padVal = obj.contains(QLatin1String("titlebarPadding"))
        ? obj.value(QLatin1String("titlebarPadding"))
        : obj.value(QLatin1String("padding"));
    if (padVal.isObject()) {
        const QJsonObject po = padVal.toObject();
        auto readPad = [&po](QLatin1String k, std::int32_t fallback, double maxVal) -> std::int32_t {
            if (!po.value(k).isDouble()) {
                return fallback;
            }
            const double d = po.value(k).toDouble(static_cast<double>(fallback));
            if (!std::isfinite(d)) {
                return fallback;
            }
            return static_cast<std::int32_t>(std::lround(std::clamp(d, 0.0, maxVal)));
        };
        pack.layoutMetrics.paddingLeft = readPad(QLatin1String("left"), pack.layoutMetrics.paddingLeft, 128.0);
        pack.layoutMetrics.paddingTop = readPad(QLatin1String("top"), pack.layoutMetrics.paddingTop, 64.0);
        pack.layoutMetrics.paddingRight = readPad(QLatin1String("right"), pack.layoutMetrics.paddingRight, 128.0);
        pack.layoutMetrics.paddingBottom = readPad(QLatin1String("bottom"), pack.layoutMetrics.paddingBottom, 64.0);
    }
    if (obj.value(QLatin1String("buttonSize")).isDouble()) {
        const double d = obj.value(QLatin1String("buttonSize")).toDouble(0.0);
        if (std::isfinite(d) && d > 0.0) {
            pack.layoutMetrics.buttonSize = static_cast<std::int32_t>(std::lround(std::clamp(d, 8.0, 64.0)));
        }
    }
    if (obj.value(QLatin1String("buttonGap")).isDouble()) {
        const double d = obj.value(QLatin1String("buttonGap")).toDouble(2.0);
        if (std::isfinite(d)) {
            pack.layoutMetrics.buttonGap = static_cast<std::int32_t>(std::lround(std::clamp(d, 0.0, 32.0)));
        }
    }
    if (obj.value(QLatin1String("buttonMargin")).isDouble()) {
        const double d = obj.value(QLatin1String("buttonMargin")).toDouble(8.0);
        if (std::isfinite(d)) {
            pack.layoutMetrics.buttonMargin = static_cast<std::int32_t>(std::lround(std::clamp(d, 0.0, 64.0)));
        }
    }
    if (obj.value(QLatin1String("buttonRects")).isObject()) {
        const QJsonObject rects = obj.value(QLatin1String("buttonRects")).toObject();
        for (const QLatin1String btnKey : {QLatin1String("minimize"), QLatin1String("maximize"), QLatin1String("close"),
                                           QLatin1String("pin"), QLatin1String("shade")}) {
            if (!rects.value(btnKey).isObject()) {
                continue;
            }
            SsdButton btn = SsdButton::None;
            if (!parseSsdButton(std::string_view(btnKey.data(), static_cast<std::size_t>(btnKey.size())), btn)) {
                continue;
            }
            const QJsonObject rObj = rects.value(btnKey).toObject();
            const double dx = rObj.value(QLatin1String("x")).toDouble(0.0);
            const double dy = rObj.value(QLatin1String("y")).toDouble(0.0);
            const double dw = rObj.value(QLatin1String("width")).toDouble(0.0);
            const double dh = rObj.value(QLatin1String("height")).toDouble(0.0);
            if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dw) || !std::isfinite(dh) || dw <= 0.0
                || dh <= 0.0) {
                continue;
            }
            const std::size_t idx = static_cast<std::size_t>(btn);
            if (idx > 0 && idx < pack.layoutMetrics.buttonHitRects.size()) {
                pack.layoutMetrics.buttonHitRects[idx] = RectI{
                    static_cast<std::int32_t>(std::lround(std::clamp(dx, -2048.0, 2048.0))),
                    static_cast<std::int32_t>(std::lround(std::clamp(dy, -256.0, 256.0))),
                    static_cast<std::int32_t>(std::lround(std::clamp(dw, 4.0, 128.0))),
                    static_cast<std::int32_t>(std::lround(std::clamp(dh, 4.0, 128.0))),
                };
                pack.layoutMetrics.hasCustomButtonRects = true;
            }
        }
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
    QStringList dirs;
    auto appendCleaned = [&dirs](const QString& raw) {
        const QString cleaned = QDir::cleanPath(raw.trimmed());
        if (!cleaned.isEmpty() && !dirs.contains(cleaned)) {
            dirs.append(cleaned);
        }
    };
    for (const QString& p : extraPaths) {
        appendCleaned(p);
    }
    for (const QString& def : defaultDecorationThemeSearchPaths()) {
        appendCleaned(def);
    }

    std::vector<DecorationThemePack> packs;
    std::unordered_set<std::string> seenIds;
    auto tryAddDir = [&](const QString& candidateDir, bool requireDecorationPayload) {
        auto loaded = loadDecorationThemePackFromDir(candidateDir);
        if (!loaded.has_value()) {
            return;
        }
        if (requireDecorationPayload) {
            const bool hasPayload = !loaded->titlebarActiveSvg.isEmpty() || !loaded->titlebarInactiveSvg.isEmpty()
                || loaded->hasFrameChrome() || !loaded->buttons.isEmpty() || !loaded->surfaceShaderPack.isEmpty()
                || !loaded->paletteDefaults.isEmpty() || loaded->titleBarHeight.has_value()
                || loaded->cornerRadius.has_value();
            if (!hasPayload) {
                return;
            }
        }
        if (seenIds.insert(loaded->id.toStdString()).second) {
            packs.push_back(std::move(*loaded));
        }
    };

    for (const QString& dirPath : dirs) {
        const QDir d(dirPath);
        if (!d.exists()) {
            continue;
        }
        const bool isPackagesRoot = QFileInfo(dirPath).fileName() == QLatin1String("packages");
        const QFileInfoList entries = d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo& fi : entries) {
            tryAddDir(fi.absoluteFilePath(), /*requireDecorationPayload=*/isPackagesRoot);
            // Installed phosphor-packages may place decoration theme packs under <pkg>/decorations/<theme>/.
            const QDir nestedDecorations(QDir(fi.absoluteFilePath()).filePath(QStringLiteral("decorations")));
            if (nestedDecorations.exists()) {
                const QFileInfoList subEntries =
                    nestedDecorations.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
                for (const QFileInfo& sub : subEntries) {
                    tryAddDir(sub.absoluteFilePath(), /*requireDecorationPayload=*/false);
                }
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
