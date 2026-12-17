// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <config/PhosphorConfig.h>
#include <config/SurfacePackTheme.h>
#include <core/Compositor.h>
#include <session/SessionManager.h>
#include <xwayland/XwaylandManager.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLoggingCategory>
#include <QProcess>
#include <QStandardPaths>

#include <algorithm>
#include <cmath>
#include <limits>

namespace Phosphor {

Q_LOGGING_CATEGORY(lcPhosphorConfig, "phosphor.config", QtInfoMsg)

namespace {

[[nodiscard]] bool parseColorString(const QString& text, std::array<float, 4>& outStraightRgba)
{
    const QColor c(text);
    if (!c.isValid()) {
        return false;
    }
    outStraightRgba = {
        static_cast<float>(c.redF()),
        static_cast<float>(c.greenF()),
        static_cast<float>(c.blueF()),
        static_cast<float>(c.alphaF()),
    };
    return true;
}

[[nodiscard]] QString formatColorHex(const std::array<float, 4>& straightRgba)
{
    const float r = std::clamp(straightRgba[0], 0.0f, 1.0f);
    const float g = std::clamp(straightRgba[1], 0.0f, 1.0f);
    const float b = std::clamp(straightRgba[2], 0.0f, 1.0f);
    const float a = std::clamp(straightRgba[3], 0.0f, 1.0f);
    QColor c;
    c.setRgbF(r, g, b, a);
    return c.name(QColor::HexArgb);
}

[[nodiscard]] bool parseOutputTransformValue(const QJsonValue& val, std::int32_t& outTransform)
{
    if (val.isDouble()) {
        const double d = val.toDouble();
        if (!std::isfinite(d) || d < -0.5 || d > 7.5) {
            return false;
        }
        const int n = static_cast<int>(std::lround(d));
        if (n >= 0 && n <= 7) {
            outTransform = n;
            return true;
        }
        return false;
    }
    if (!val.isString()) {
        return false;
    }
    const QString lowered = val.toString().trimmed().toLower();
    bool ok = false;
    const int n = lowered.toInt(&ok);
    if (ok && n >= 0 && n <= 7) {
        outTransform = n;
        return true;
    }
    if (lowered == QLatin1String("normal")) {
        outTransform = 0;
        return true;
    }
    if (lowered == QLatin1String("90")) {
        outTransform = 1;
        return true;
    }
    if (lowered == QLatin1String("180")) {
        outTransform = 2;
        return true;
    }
    if (lowered == QLatin1String("270")) {
        outTransform = 3;
        return true;
    }
    if (lowered == QLatin1String("flipped")) {
        outTransform = 4;
        return true;
    }
    if (lowered == QLatin1String("flipped-90")) {
        outTransform = 5;
        return true;
    }
    if (lowered == QLatin1String("flipped-180")) {
        outTransform = 6;
        return true;
    }
    if (lowered == QLatin1String("flipped-270")) {
        outTransform = 7;
        return true;
    }
    return false;
}

[[nodiscard]] QString outputTransformName(std::int32_t transform)
{
    switch (transform) {
    case 1:
        return QStringLiteral("90");
    case 2:
        return QStringLiteral("180");
    case 3:
        return QStringLiteral("270");
    case 4:
        return QStringLiteral("flipped");
    case 5:
        return QStringLiteral("flipped-90");
    case 6:
        return QStringLiteral("flipped-180");
    case 7:
        return QStringLiteral("flipped-270");
    case 0:
    default:
        return QStringLiteral("normal");
    }
}

[[nodiscard]] const OutputConfigEntry* findMatchingOutputEntry(const std::vector<OutputConfigEntry>& entries,
                                                               const QString& name, const QString& make,
                                                               const QString& model, const QString& serial)
{
    auto edidMatches = [&](const OutputConfigEntry& e) {
        const bool hasEdid = !e.make.isEmpty() || !e.model.isEmpty() || !e.serial.isEmpty();
        if (!hasEdid) {
            return false;
        }
        if (!e.make.isEmpty() && e.make != make) {
            return false;
        }
        if (!e.model.isEmpty() && e.model != model) {
            return false;
        }
        if (!e.serial.isEmpty() && e.serial != serial) {
            return false;
        }
        return true;
    };

    // 1. Prefer an EDID match that includes a serial number.
    for (const OutputConfigEntry& e : entries) {
        if (!e.serial.isEmpty() && edidMatches(e)) {
            return &e;
        }
    }
    // 2. Prefer an EDID make/model match that also matches connector name (handles identical monitors without serial).
    for (const OutputConfigEntry& e : entries) {
        if (e.serial.isEmpty() && !e.name.isEmpty() && e.name == name && edidMatches(e)) {
            return &e;
        }
    }
    // 3. Fall back to any EDID make/model match (survives port move).
    for (const OutputConfigEntry& e : entries) {
        if (e.serial.isEmpty() && edidMatches(e)) {
            return &e;
        }
    }
    // 4. Fall back to connector-name match only for entries with no EDID constraints.
    for (const OutputConfigEntry& e : entries) {
        if (e.make.isEmpty() && e.model.isEmpty() && e.serial.isEmpty() && !e.name.isEmpty() && e.name == name) {
            return &e;
        }
    }
    return nullptr;
}

[[nodiscard]] QString focusPolicyName(FocusPolicy p)
{
    switch (p) {
    case FocusPolicy::Click:
        return QStringLiteral("click");
    case FocusPolicy::FollowMouse:
        return QStringLiteral("follow-mouse");
    case FocusPolicy::Sloppy:
        return QStringLiteral("sloppy");
    }
    return QStringLiteral("click");
}

} // namespace

PhosphorConfigManager::PhosphorConfigManager(QString configPath)
    : m_configPath(configPath.isEmpty() ? defaultConfigPath() : std::move(configPath))
{
}

QString PhosphorConfigManager::defaultConfigPath()
{
    const QString configBase = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    return QDir(configBase).filePath(QStringLiteral("phosphor/config.json"));
}

void PhosphorConfigManager::setConfigPath(const QString& path)
{
    m_configPath = path.isEmpty() ? defaultConfigPath() : path;
}

void PhosphorConfigManager::setCliBinds(std::vector<ConfigBindEntry> cliBinds)
{
    m_cliBinds = std::move(cliBinds);
}

bool PhosphorConfigManager::reload()
{
    m_lastError.clear();
    PhosphorConfigData next{};

    QFile file(m_configPath);
    if (!file.exists()) {
        const auto packRes = resolveDecorationStyleFromSurfacePacks(next.surfacePackPaths, next.borderPackId,
                                                                    next.shadowPackId, next.packParameterOverrides);
        next.decorationStyle = packRes.style;
        m_loadedSurfacePacks = packRes.loadedPacks;
        m_data = std::move(next);
        m_usingDefaults = true;
        return true;
    }

    if (!file.open(QIODevice::ReadOnly)) {
        m_lastError = QStringLiteral("Failed to open config file: %1").arg(file.errorString());
        if (m_hasLoadedValidConfig) {
            qCWarning(lcPhosphorConfig) << m_lastError << "- keeping previous valid configuration";
            return false;
        }
        qCWarning(lcPhosphorConfig) << m_lastError << "- falling back to defaults";
        const auto packRes = resolveDecorationStyleFromSurfacePacks();
        next.decorationStyle = packRes.style;
        m_loadedSurfacePacks = packRes.loadedPacks;
        m_data = std::move(next);
        m_usingDefaults = true;
        return false;
    }

    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        m_lastError = QStringLiteral("Invalid JSON in config file (%1 at offset %2)")
                          .arg(parseErr.errorString())
                          .arg(parseErr.offset);
        if (m_hasLoadedValidConfig) {
            qCWarning(lcPhosphorConfig) << m_lastError << "- keeping previous valid configuration";
            return false;
        }
        qCWarning(lcPhosphorConfig) << m_lastError << "- falling back to defaults";
        const auto packRes = resolveDecorationStyleFromSurfacePacks();
        next.decorationStyle = packRes.style;
        m_loadedSurfacePacks = packRes.loadedPacks;
        m_data = std::move(next);
        m_usingDefaults = true;
        return false;
    }

    const QJsonObject root = doc.object();

    // 1. Decorations & surface packs.
    const QJsonObject decObj = root.value(QLatin1String("decorations")).toObject();
    if (decObj.contains(QLatin1String("borderPack"))) {
        next.borderPackId = decObj.value(QLatin1String("borderPack")).toString();
    }
    if (decObj.contains(QLatin1String("shadowPack"))) {
        next.shadowPackId = decObj.value(QLatin1String("shadowPack")).toString();
    }
    if (decObj.value(QLatin1String("surfacePackPaths")).isArray()) {
        for (const QJsonValue& v : decObj.value(QLatin1String("surfacePackPaths")).toArray()) {
            const QString p = v.toString();
            if (!p.isEmpty()) {
                next.surfacePackPaths.append(p);
            }
        }
    }
    if (decObj.value(QLatin1String("packParameters")).isObject()) {
        next.packParameterOverrides = decObj.value(QLatin1String("packParameters")).toObject().toVariantMap();
    }

    const auto packRes = resolveDecorationStyleFromSurfacePacks(next.surfacePackPaths, next.borderPackId,
                                                                next.shadowPackId, next.packParameterOverrides);
    next.decorationStyle = packRes.style;
    m_loadedSurfacePacks = packRes.loadedPacks;

    if (decObj.contains(QLatin1String("mode"))) {
        DecorationMode parsed = DecorationMode::ServerSide;
        const QByteArray raw = decObj.value(QLatin1String("mode")).toString().toUtf8();
        if (parseDecorationMode(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), parsed)) {
            next.decorationMode = parsed;
        }
    }
    if (decObj.contains(QLatin1String("enabled"))) {
        next.decorationStyle.enabled = decObj.value(QLatin1String("enabled")).toBool(true);
    }
    if (decObj.contains(QLatin1String("compact"))) {
        next.decorationStyle.compact = decObj.value(QLatin1String("compact")).toBool(false);
    }
    if (decObj.contains(QLatin1String("titleBarHeight"))) {
        next.decorationStyle.titleBarHeight =
            std::clamp<std::int32_t>(decObj.value(QLatin1String("titleBarHeight")).toInt(42), 0, 128);
    }
    if (decObj.contains(QLatin1String("borderWidth"))) {
        next.decorationStyle.borderWidth =
            std::clamp<std::int32_t>(decObj.value(QLatin1String("borderWidth")).toInt(2), 0, 32);
    }
    if (decObj.contains(QLatin1String("inactiveBorderWidth"))) {
        next.decorationStyle.inactiveBorderWidth =
            std::clamp<std::int32_t>(decObj.value(QLatin1String("inactiveBorderWidth")).toInt(1), 0, 32);
    }
    if (decObj.contains(QLatin1String("cornerRadius"))) {
        const auto r =
            static_cast<std::uint16_t>(std::clamp<int>(decObj.value(QLatin1String("cornerRadius")).toInt(10), 0, 64));
        next.decorationStyle.cornerRadii = {r, r, r, r};
    }
    if (decObj.value(QLatin1String("cornerRadii")).isArray()) {
        const QJsonArray arr = decObj.value(QLatin1String("cornerRadii")).toArray();
        if (arr.size() == 4) {
            for (int i = 0; i < 4; ++i) {
                next.decorationStyle.cornerRadii[static_cast<std::size_t>(i)] =
                    static_cast<std::uint16_t>(std::clamp<int>(arr[i].toInt(0), 0, 64));
            }
        }
    }
    if (decObj.contains(QLatin1String("activeTitleColor"))) {
        (void)parseColorString(decObj.value(QLatin1String("activeTitleColor")).toString(),
                               next.decorationStyle.activeTitleColor);
    }
    if (decObj.contains(QLatin1String("inactiveTitleColor"))) {
        (void)parseColorString(decObj.value(QLatin1String("inactiveTitleColor")).toString(),
                               next.decorationStyle.inactiveTitleColor);
    }
    if (decObj.contains(QLatin1String("activeBorderColor"))) {
        (void)parseColorString(decObj.value(QLatin1String("activeBorderColor")).toString(),
                               next.decorationStyle.activeBorderColor);
    }
    if (decObj.contains(QLatin1String("inactiveBorderColor"))) {
        (void)parseColorString(decObj.value(QLatin1String("inactiveBorderColor")).toString(),
                               next.decorationStyle.inactiveBorderColor);
    }
    if (decObj.contains(QLatin1String("shadowEnabled"))) {
        next.decorationStyle.shadowEnabled = decObj.value(QLatin1String("shadowEnabled")).toBool(true);
    }
    if (decObj.contains(QLatin1String("shadowRadius"))) {
        next.decorationStyle.shadowRadius =
            std::clamp<std::int32_t>(decObj.value(QLatin1String("shadowRadius")).toInt(16), 0, 128);
    }
    if (decObj.contains(QLatin1String("shadowOffsetX"))) {
        next.decorationStyle.shadowOffsetX =
            std::clamp<std::int32_t>(decObj.value(QLatin1String("shadowOffsetX")).toInt(0), -64, 64);
    }
    if (decObj.contains(QLatin1String("shadowOffsetY"))) {
        next.decorationStyle.shadowOffsetY =
            std::clamp<std::int32_t>(decObj.value(QLatin1String("shadowOffsetY")).toInt(4), -64, 64);
    }
    if (decObj.contains(QLatin1String("shadowColor"))) {
        (void)parseColorString(decObj.value(QLatin1String("shadowColor")).toString(), next.decorationStyle.shadowColor);
    }
    if (decObj.value(QLatin1String("tabIndicator")).isObject()) {
        next.hasTabIndicatorConfig = true;
        const QJsonObject tiObj = decObj.value(QLatin1String("tabIndicator")).toObject();
        if (tiObj.contains(QLatin1String("enabled"))) {
            next.tabIndicator.enabled = tiObj.value(QLatin1String("enabled")).toBool(true);
        }
        if (tiObj.contains(QLatin1String("style"))) {
            const QString s = tiObj.value(QLatin1String("style")).toString().trimmed().toLower();
            if (s == QLatin1String("chips")) {
                next.tabIndicator.style = TabIndicatorStyle::Chips;
            } else if (s == QLatin1String("bar")) {
                next.tabIndicator.style = TabIndicatorStyle::Bar;
            }
        }
        if (tiObj.contains(QLatin1String("edge"))) {
            const QString e = tiObj.value(QLatin1String("edge")).toString().trimmed().toLower();
            if (e == QLatin1String("top")) {
                next.tabIndicator.edge = TabIndicatorEdge::Top;
            } else if (e == QLatin1String("left")) {
                next.tabIndicator.edge = TabIndicatorEdge::Left;
            }
        }
        if (tiObj.contains(QLatin1String("fraction"))) {
            const double v = tiObj.value(QLatin1String("fraction")).toDouble(0.5);
            if (std::isfinite(v)) {
                next.tabIndicator.fraction = static_cast<float>(std::clamp(v, 0.05, 1.0));
            }
        }
        if (tiObj.contains(QLatin1String("spacingPx"))) {
            next.tabIndicator.spacingPx =
                std::clamp<std::int32_t>(tiObj.value(QLatin1String("spacingPx")).toInt(4), 0, 64);
        }
        if (tiObj.contains(QLatin1String("barThicknessPx"))) {
            next.tabIndicator.barThicknessPx =
                std::clamp<std::int32_t>(tiObj.value(QLatin1String("barThicknessPx")).toInt(4), 1, 64);
        }
        if (tiObj.contains(QLatin1String("chipThicknessPx"))) {
            next.tabIndicator.chipThicknessPx =
                std::clamp<std::int32_t>(tiObj.value(QLatin1String("chipThicknessPx")).toInt(28), 1, 64);
        }
        if (tiObj.contains(QLatin1String("chipRadiusPx"))) {
            next.tabIndicator.chipRadiusPx =
                static_cast<std::uint16_t>(std::clamp<int>(tiObj.value(QLatin1String("chipRadiusPx")).toInt(6), 0, 64));
        }
    }

    auto parseClampedInt = [](const QJsonValue& val, std::int32_t minVal, std::int32_t maxVal,
                              std::int32_t& outVal) -> bool {
        if (!val.isDouble()) {
            return false;
        }
        const double d = val.toDouble(std::numeric_limits<double>::quiet_NaN());
        if (!std::isfinite(d)) {
            return false;
        }
        const double clamped = std::clamp(d, static_cast<double>(minVal), static_cast<double>(maxVal));
        outVal = static_cast<std::int32_t>(std::lround(clamped));
        return true;
    };

    // 2. Input, keyboard, libinput devices & cursor.
    const QJsonObject inputObj = root.value(QLatin1String("input")).toObject();
    if (inputObj.contains(QLatin1String("focusPolicy"))) {
        FocusPolicy fp = FocusPolicy::Click;
        const QByteArray raw = inputObj.value(QLatin1String("focusPolicy")).toString().toUtf8();
        if (parseFocusPolicy(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), fp)) {
            next.focusPolicy = fp;
            next.focus.policy = fp;
        }
    }
    if (inputObj.contains(QLatin1String("raiseOnClick"))) {
        next.raiseOnClick = inputObj.value(QLatin1String("raiseOnClick")).toBool(true);
        next.focus.raiseOnClick = next.raiseOnClick;
    }
    if (inputObj.contains(QLatin1String("raiseOnFocus"))) {
        next.raiseOnFocus = inputObj.value(QLatin1String("raiseOnFocus")).toBool(false);
        next.focus.raiseOnFocus = next.raiseOnFocus;
    }
    if (inputObj.contains(QLatin1String("warpMouseToFocus"))) {
        next.focus.warpMouseToFocus = inputObj.value(QLatin1String("warpMouseToFocus")).toBool(false);
    }
    if (inputObj.contains(QLatin1String("focusFollowsMouseDelayMs"))) {
        std::int32_t parsedDelay = 0;
        if (parseClampedInt(inputObj.value(QLatin1String("focusFollowsMouseDelayMs")), 0, 2000, parsedDelay)) {
            next.focus.focusFollowsMouseDelayMs = static_cast<std::uint32_t>(parsedDelay);
        }
    }
    if (inputObj.contains(QLatin1String("focusFollowsMouseMaxScrollAmount"))) {
        const double rawMaxScroll = inputObj.value(QLatin1String("focusFollowsMouseMaxScrollAmount")).toDouble(0.0);
        if (std::isfinite(rawMaxScroll)) {
            next.focus.focusFollowsMouseMaxScrollAmount = std::clamp(rawMaxScroll, 0.0, 1000.0);
        }
    }
    if (inputObj.contains(QLatin1String("middleClickPaste"))) {
        next.focus.middleClickPaste = inputObj.value(QLatin1String("middleClickPaste")).toBool(true);
    }
    if (inputObj.contains(QLatin1String("focusStealingPrevention"))) {
        FocusStealingPrevention fsp = FocusStealingPrevention::Low;
        const QByteArray raw = inputObj.value(QLatin1String("focusStealingPrevention")).toString().toUtf8();
        if (parseFocusStealingPrevention(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())),
                                         fsp)) {
            next.focus.focusStealingPrevention = fsp;
        }
    }
    if (inputObj.value(QLatin1String("xkbRules")).isString()) {
        next.keyboard.rules = inputObj.value(QLatin1String("xkbRules")).toString().trimmed().toStdString();
    }
    if (inputObj.value(QLatin1String("xkbModel")).isString()) {
        next.keyboard.model = inputObj.value(QLatin1String("xkbModel")).toString().trimmed().toStdString();
    }
    if (inputObj.value(QLatin1String("xkbLayout")).isString()) {
        next.keyboard.layout = inputObj.value(QLatin1String("xkbLayout")).toString().trimmed().toStdString();
    }
    if (inputObj.value(QLatin1String("xkbVariant")).isString()) {
        next.keyboard.variant = inputObj.value(QLatin1String("xkbVariant")).toString().trimmed().toStdString();
    }
    if (inputObj.value(QLatin1String("xkbOptions")).isString()) {
        next.keyboard.options = inputObj.value(QLatin1String("xkbOptions")).toString().trimmed().toStdString();
    }
    if (inputObj.contains(QLatin1String("repeatRate"))) {
        (void)parseClampedInt(inputObj.value(QLatin1String("repeatRate")), 0, 200, next.keyboard.repeatRate);
    }
    if (inputObj.contains(QLatin1String("repeatDelayMs"))) {
        (void)parseClampedInt(inputObj.value(QLatin1String("repeatDelayMs")), 100, 5000, next.keyboard.repeatDelayMs);
    }
    if (inputObj.contains(QLatin1String("numlockOnStartup"))) {
        next.keyboard.numlockOnStartup = inputObj.value(QLatin1String("numlockOnStartup")).toBool(false);
    }
    if (inputObj.value(QLatin1String("layoutToggleShortcut")).isString()) {
        next.keyboard.layoutToggleShortcut =
            inputObj.value(QLatin1String("layoutToggleShortcut")).toString().trimmed().toStdString();
    }
    if (inputObj.value(QLatin1String("composeKey")).isString()) {
        next.keyboard.composeKey = inputObj.value(QLatin1String("composeKey")).toString().trimmed().toStdString();
    }
    if (inputObj.contains(QLatin1String("perWindowLayout"))) {
        next.keyboard.perWindowLayout = inputObj.value(QLatin1String("perWindowLayout")).toBool(false);
    }

    auto parseCalibrationArray = [](const QJsonValue& val, std::array<float, 6>& outMatrix) -> bool {
        if (!val.isArray()) {
            return false;
        }
        const QJsonArray arr = val.toArray();
        if (arr.size() != 6) {
            return false;
        }
        std::array<float, 6> parsed{};
        for (int i = 0; i < 6; ++i) {
            const double d = arr.at(i).toDouble(std::numeric_limits<double>::quiet_NaN());
            if (!std::isfinite(d)) {
                return false;
            }
            parsed[static_cast<std::size_t>(i)] = static_cast<float>(d);
        }
        outMatrix = parsed;
        return true;
    };

    if (inputObj.value(QLatin1String("mouse")).isObject()) {
        const QJsonObject mo = inputObj.value(QLatin1String("mouse")).toObject();
        auto& m = next.inputDevices.mouse;
        if (mo.contains(QLatin1String("accelSpeed"))) {
            const double v = mo.value(QLatin1String("accelSpeed")).toDouble(0.0);
            if (std::isfinite(v)) {
                m.accelSpeed = std::clamp(v, -1.0, 1.0);
            }
        }
        if (mo.contains(QLatin1String("accelProfile"))) {
            const QByteArray raw = mo.value(QLatin1String("accelProfile")).toString().toUtf8();
            AccelProfile ap = AccelProfile::Adaptive;
            if (parseAccelProfile(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), ap)) {
                m.accelProfile = ap;
            }
        }
        if (mo.contains(QLatin1String("naturalScroll"))) {
            m.naturalScroll = mo.value(QLatin1String("naturalScroll")).toBool(false);
        }
        if (mo.contains(QLatin1String("leftHanded"))) {
            m.leftHanded = mo.value(QLatin1String("leftHanded")).toBool(false);
        }
        if (mo.contains(QLatin1String("middleEmulation"))) {
            m.middleEmulation = mo.value(QLatin1String("middleEmulation")).toBool(false);
        }
        if (mo.contains(QLatin1String("scrollFactor"))) {
            const double v = mo.value(QLatin1String("scrollFactor")).toDouble(1.0);
            if (std::isfinite(v)) {
                m.scrollFactor = std::clamp(v, 0.1, 10.0);
            }
        }
        if (mo.contains(QLatin1String("scrollMethod"))) {
            const QByteArray raw = mo.value(QLatin1String("scrollMethod")).toString().toUtf8();
            ScrollMethod sm = ScrollMethod::None;
            if (parseScrollMethod(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), sm)) {
                m.scrollMethod = sm;
            }
        }
        if (mo.contains(QLatin1String("scrollButton"))) {
            std::int32_t btn = 0;
            if (parseClampedInt(mo.value(QLatin1String("scrollButton")), 0, 767, btn)) {
                m.scrollButton = static_cast<std::uint32_t>(btn);
            }
        }
        if (mo.contains(QLatin1String("scrollButtonLock"))) {
            m.scrollButtonLock = mo.value(QLatin1String("scrollButtonLock")).toBool(false);
        }
    }

    if (inputObj.value(QLatin1String("touchpad")).isObject()) {
        const QJsonObject tpObj = inputObj.value(QLatin1String("touchpad")).toObject();
        auto& tp = next.inputDevices.touchpad;
        if (tpObj.contains(QLatin1String("tapToClick"))) {
            tp.tapToClick = tpObj.value(QLatin1String("tapToClick")).toBool(true);
        }
        if (tpObj.contains(QLatin1String("tapAndDrag"))) {
            tp.tapAndDrag = tpObj.value(QLatin1String("tapAndDrag")).toBool(true);
        }
        if (tpObj.contains(QLatin1String("tapDragLock"))) {
            tp.tapDragLock = tpObj.value(QLatin1String("tapDragLock")).toBool(false);
        }
        if (tpObj.contains(QLatin1String("tapButtonMap"))) {
            const QByteArray raw = tpObj.value(QLatin1String("tapButtonMap")).toString().toUtf8();
            TapButtonMap tbm = TapButtonMap::Lrm;
            if (parseTapButtonMap(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), tbm)) {
                tp.tapButtonMap = tbm;
            }
        }
        if (tpObj.contains(QLatin1String("naturalScroll"))) {
            tp.naturalScroll = tpObj.value(QLatin1String("naturalScroll")).toBool(false);
        }
        if (tpObj.contains(QLatin1String("disableWhileTyping"))) {
            tp.disableWhileTyping = tpObj.value(QLatin1String("disableWhileTyping")).toBool(true);
        }
        if (tpObj.contains(QLatin1String("leftHanded"))) {
            tp.leftHanded = tpObj.value(QLatin1String("leftHanded")).toBool(false);
        }
        if (tpObj.contains(QLatin1String("middleEmulation"))) {
            tp.middleEmulation = tpObj.value(QLatin1String("middleEmulation")).toBool(false);
        }
        if (tpObj.contains(QLatin1String("scrollMethod"))) {
            const QByteArray raw = tpObj.value(QLatin1String("scrollMethod")).toString().toUtf8();
            ScrollMethod sm = ScrollMethod::TwoFinger;
            if (parseScrollMethod(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), sm)) {
                tp.scrollMethod = sm;
            }
        }
        if (tpObj.contains(QLatin1String("clickMethod"))) {
            const QByteArray raw = tpObj.value(QLatin1String("clickMethod")).toString().toUtf8();
            ClickMethod cm = ClickMethod::ButtonAreas;
            if (parseClickMethod(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), cm)) {
                tp.clickMethod = cm;
            }
        }
        if (tpObj.contains(QLatin1String("accelProfile"))) {
            const QByteArray raw = tpObj.value(QLatin1String("accelProfile")).toString().toUtf8();
            AccelProfile ap = AccelProfile::Adaptive;
            if (parseAccelProfile(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), ap)) {
                tp.accelProfile = ap;
            }
        }
        if (tpObj.contains(QLatin1String("accelSpeed"))) {
            const double v = tpObj.value(QLatin1String("accelSpeed")).toDouble(0.0);
            if (std::isfinite(v)) {
                tp.accelSpeed = std::clamp(v, -1.0, 1.0);
            }
        }
        if (tpObj.contains(QLatin1String("scrollFactor"))) {
            const double v = tpObj.value(QLatin1String("scrollFactor")).toDouble(1.0);
            if (std::isfinite(v)) {
                tp.scrollFactor = std::clamp(v, 0.1, 10.0);
            }
        }
        if (tpObj.contains(QLatin1String("sendEventsMode"))) {
            const QByteArray raw = tpObj.value(QLatin1String("sendEventsMode")).toString().toUtf8();
            SendEventsMode sem = SendEventsMode::Enabled;
            if (parseSendEventsMode(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), sem)) {
                tp.sendEventsMode = sem;
            }
        }
    }

    if (inputObj.value(QLatin1String("trackpoint")).isObject()) {
        const QJsonObject trkObj = inputObj.value(QLatin1String("trackpoint")).toObject();
        auto& trk = next.inputDevices.trackpoint;
        if (trkObj.contains(QLatin1String("accelSpeed"))) {
            const double v = trkObj.value(QLatin1String("accelSpeed")).toDouble(0.0);
            if (std::isfinite(v)) {
                trk.accelSpeed = std::clamp(v, -1.0, 1.0);
            }
        }
        if (trkObj.contains(QLatin1String("accelProfile"))) {
            const QByteArray raw = trkObj.value(QLatin1String("accelProfile")).toString().toUtf8();
            AccelProfile ap = AccelProfile::Adaptive;
            if (parseAccelProfile(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), ap)) {
                trk.accelProfile = ap;
            }
        }
        if (trkObj.contains(QLatin1String("naturalScroll"))) {
            trk.naturalScroll = trkObj.value(QLatin1String("naturalScroll")).toBool(false);
        }
        if (trkObj.contains(QLatin1String("scrollFactor"))) {
            const double v = trkObj.value(QLatin1String("scrollFactor")).toDouble(1.0);
            if (std::isfinite(v)) {
                trk.scrollFactor = std::clamp(v, 0.1, 10.0);
            }
        }
        if (trkObj.contains(QLatin1String("scrollButton"))) {
            std::int32_t btn = 274;
            if (parseClampedInt(trkObj.value(QLatin1String("scrollButton")), 0, 767, btn)) {
                trk.scrollButton = static_cast<std::uint32_t>(btn);
            }
        }
        if (trkObj.contains(QLatin1String("scrollButtonLock"))) {
            trk.scrollButtonLock = trkObj.value(QLatin1String("scrollButtonLock")).toBool(false);
        }
    }

    if (inputObj.value(QLatin1String("tablet")).isObject()) {
        const QJsonObject tabObj = inputObj.value(QLatin1String("tablet")).toObject();
        auto& tab = next.inputDevices.tablet;
        if (tabObj.value(QLatin1String("outputName")).isString()) {
            tab.outputName = tabObj.value(QLatin1String("outputName")).toString().trimmed().toStdString();
        }
        if (tabObj.contains(QLatin1String("leftHanded"))) {
            tab.leftHanded = tabObj.value(QLatin1String("leftHanded")).toBool(false);
        }
        if (tabObj.contains(QLatin1String("rotationDegrees"))) {
            const QJsonValue rv = tabObj.value(QLatin1String("rotationDegrees"));
            const double d = rv.toDouble(std::numeric_limits<double>::quiet_NaN());
            if (rv.isDouble() && std::isfinite(d) && std::trunc(d) == d) {
                if (d == 0.0 || d == 90.0 || d == 180.0 || d == 270.0) {
                    tab.rotationDegrees = static_cast<std::int32_t>(d);
                }
            }
        }
        if (tabObj.contains(QLatin1String("calibrationMatrix"))) {
            tab.hasCalibrationMatrix =
                parseCalibrationArray(tabObj.value(QLatin1String("calibrationMatrix")), tab.calibrationMatrix);
        }
        if (tabObj.contains(QLatin1String("regionX"))) {
            const double v = tabObj.value(QLatin1String("regionX")).toDouble(0.0);
            if (std::isfinite(v)) {
                tab.regionX = std::clamp(v, 0.0, 0.99);
            }
        }
        if (tabObj.contains(QLatin1String("regionY"))) {
            const double v = tabObj.value(QLatin1String("regionY")).toDouble(0.0);
            if (std::isfinite(v)) {
                tab.regionY = std::clamp(v, 0.0, 0.99);
            }
        }
        if (tabObj.contains(QLatin1String("regionW"))) {
            const double v = tabObj.value(QLatin1String("regionW")).toDouble(1.0);
            if (std::isfinite(v)) {
                tab.regionW = std::clamp(v, 0.01, std::max(0.01, 1.0 - tab.regionX));
            }
        }
        if (tabObj.contains(QLatin1String("regionH"))) {
            const double v = tabObj.value(QLatin1String("regionH")).toDouble(1.0);
            if (std::isfinite(v)) {
                tab.regionH = std::clamp(v, 0.01, std::max(0.01, 1.0 - tab.regionY));
            }
        }
        tab.regionW = std::clamp(tab.regionW, 0.01, std::max(0.01, 1.0 - tab.regionX));
        tab.regionH = std::clamp(tab.regionH, 0.01, std::max(0.01, 1.0 - tab.regionY));
        if (tabObj.contains(QLatin1String("relativeMode"))) {
            tab.relativeMode = tabObj.value(QLatin1String("relativeMode")).toBool(false);
        }
        if (tabObj.contains(QLatin1String("pressureMin"))) {
            const double v = tabObj.value(QLatin1String("pressureMin")).toDouble(0.0);
            if (std::isfinite(v)) {
                tab.pressureMin = static_cast<float>(std::clamp(v, 0.0, 0.95));
            }
        }
        if (tabObj.contains(QLatin1String("pressureMax"))) {
            const double v = tabObj.value(QLatin1String("pressureMax")).toDouble(1.0);
            if (std::isfinite(v)) {
                tab.pressureMax = static_cast<float>(std::clamp(v, static_cast<double>(tab.pressureMin) + 0.05, 1.0));
            }
        }
        if (tab.pressureMax < tab.pressureMin + 0.05f) {
            tab.pressureMax = std::min(1.0f, tab.pressureMin + 0.05f);
        }
        if (tabObj.contains(QLatin1String("pressureGamma"))) {
            const double v = tabObj.value(QLatin1String("pressureGamma")).toDouble(1.0);
            if (std::isfinite(v)) {
                tab.pressureGamma = static_cast<float>(std::clamp(v, 0.25, 4.0));
            }
        }
    }

    if (inputObj.value(QLatin1String("touch")).isObject()) {
        const QJsonObject touchObj = inputObj.value(QLatin1String("touch")).toObject();
        auto& touch = next.inputDevices.touch;
        if (touchObj.value(QLatin1String("outputName")).isString()) {
            touch.outputName = touchObj.value(QLatin1String("outputName")).toString().trimmed().toStdString();
        }
        if (touchObj.contains(QLatin1String("calibrationMatrix"))) {
            touch.hasCalibrationMatrix =
                parseCalibrationArray(touchObj.value(QLatin1String("calibrationMatrix")), touch.calibrationMatrix);
        }
    }

    if (inputObj.value(QLatin1String("devices")).isArray()) {
        const QJsonArray devsArr = inputObj.value(QLatin1String("devices")).toArray();
        for (const QJsonValue& dv : devsArr) {
            if (!dv.isObject()) {
                continue;
            }
            const QJsonObject dObj = dv.toObject();
            InputDeviceOverride ov{};
            if (dObj.value(QLatin1String("matchName")).isString()) {
                ov.matchName = dObj.value(QLatin1String("matchName")).toString().trimmed().toStdString();
            }
            if (dObj.contains(QLatin1String("vendorId"))) {
                const QJsonValue vv = dObj.value(QLatin1String("vendorId"));
                const double d = vv.toDouble(std::numeric_limits<double>::quiet_NaN());
                if (vv.isDouble() && std::isfinite(d) && std::trunc(d) == d && d >= 0.0 && d <= 65535.0) {
                    ov.vendorId = static_cast<std::uint32_t>(d);
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid input.devices vendorId";
                }
            }
            if (dObj.contains(QLatin1String("productId"))) {
                const QJsonValue pv = dObj.value(QLatin1String("productId"));
                const double d = pv.toDouble(std::numeric_limits<double>::quiet_NaN());
                if (pv.isDouble() && std::isfinite(d) && std::trunc(d) == d && d >= 0.0 && d <= 65535.0) {
                    ov.productId = static_cast<std::uint32_t>(d);
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid input.devices productId";
                }
            }
            if (ov.matchName.empty() && !ov.vendorId.has_value() && !ov.productId.has_value()) {
                continue;
            }
            if (dObj.contains(QLatin1String("accelSpeed"))) {
                const QJsonValue val = dObj.value(QLatin1String("accelSpeed"));
                const double v = val.toDouble(std::numeric_limits<double>::quiet_NaN());
                if (val.isDouble() && std::isfinite(v)) {
                    ov.accelSpeed = std::clamp(v, -1.0, 1.0);
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices accelSpeed";
                }
            }
            if (dObj.contains(QLatin1String("accelProfile"))) {
                const QJsonValue val = dObj.value(QLatin1String("accelProfile"));
                const QByteArray raw = val.toString().toUtf8();
                AccelProfile ap = AccelProfile::Adaptive;
                if (val.isString()
                    && parseAccelProfile(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), ap)) {
                    ov.accelProfile = ap;
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid input.devices accelProfile";
                }
            }
            if (dObj.contains(QLatin1String("naturalScroll"))) {
                const QJsonValue val = dObj.value(QLatin1String("naturalScroll"));
                if (val.isBool()) {
                    ov.naturalScroll = val.toBool();
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices naturalScroll";
                }
            }
            if (dObj.contains(QLatin1String("leftHanded"))) {
                const QJsonValue val = dObj.value(QLatin1String("leftHanded"));
                if (val.isBool()) {
                    ov.leftHanded = val.toBool();
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices leftHanded";
                }
            }
            if (dObj.contains(QLatin1String("middleEmulation"))) {
                const QJsonValue val = dObj.value(QLatin1String("middleEmulation"));
                if (val.isBool()) {
                    ov.middleEmulation = val.toBool();
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices middleEmulation";
                }
            }
            if (dObj.contains(QLatin1String("scrollFactor"))) {
                const QJsonValue val = dObj.value(QLatin1String("scrollFactor"));
                const double v = val.toDouble(std::numeric_limits<double>::quiet_NaN());
                if (val.isDouble() && std::isfinite(v)) {
                    ov.scrollFactor = std::clamp(v, 0.1, 10.0);
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices scrollFactor";
                }
            }
            if (dObj.contains(QLatin1String("scrollMethod"))) {
                const QJsonValue val = dObj.value(QLatin1String("scrollMethod"));
                const QByteArray raw = val.toString().toUtf8();
                ScrollMethod sm = ScrollMethod::None;
                if (val.isString()
                    && parseScrollMethod(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), sm)) {
                    ov.scrollMethod = sm;
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid input.devices scrollMethod";
                }
            }
            if (dObj.contains(QLatin1String("scrollButton"))) {
                std::int32_t btn = 0;
                if (parseClampedInt(dObj.value(QLatin1String("scrollButton")), 0, 767, btn)) {
                    ov.scrollButton = static_cast<std::uint32_t>(btn);
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices scrollButton";
                }
            }
            if (dObj.contains(QLatin1String("scrollButtonLock"))) {
                const QJsonValue val = dObj.value(QLatin1String("scrollButtonLock"));
                if (val.isBool()) {
                    ov.scrollButtonLock = val.toBool();
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices scrollButtonLock";
                }
            }
            if (dObj.contains(QLatin1String("tapToClick"))) {
                const QJsonValue val = dObj.value(QLatin1String("tapToClick"));
                if (val.isBool()) {
                    ov.tapToClick = val.toBool();
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices tapToClick";
                }
            }
            if (dObj.contains(QLatin1String("disableWhileTyping"))) {
                const QJsonValue val = dObj.value(QLatin1String("disableWhileTyping"));
                if (val.isBool()) {
                    ov.disableWhileTyping = val.toBool();
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices disableWhileTyping";
                }
            }
            if (dObj.contains(QLatin1String("sendEventsMode"))) {
                const QJsonValue val = dObj.value(QLatin1String("sendEventsMode"));
                const QByteArray raw = val.toString().toUtf8();
                SendEventsMode sem = SendEventsMode::Enabled;
                if (val.isString()
                    && parseSendEventsMode(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())),
                                           sem)) {
                    ov.sendEventsMode = sem;
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid input.devices sendEventsMode";
                }
            }
            if (dObj.contains(QLatin1String("outputName"))) {
                const QJsonValue val = dObj.value(QLatin1String("outputName"));
                if (val.isString()) {
                    ov.outputName = val.toString().trimmed().toStdString();
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring mistyped input.devices outputName";
                }
            }
            next.inputDevices.overrides.push_back(std::move(ov));
        }
    }

    if (root.value(QLatin1String("cursor")).isObject()) {
        const QJsonObject curObj = root.value(QLatin1String("cursor")).toObject();
        if (curObj.value(QLatin1String("theme")).isString()) {
            next.cursor.theme = curObj.value(QLatin1String("theme")).toString().trimmed().toStdString();
        }
        if (curObj.contains(QLatin1String("size"))) {
            (void)parseClampedInt(curObj.value(QLatin1String("size")), 16, 96, next.cursor.size);
        }
        if (curObj.contains(QLatin1String("hideAfterInactiveMs"))) {
            std::int32_t ms = 0;
            if (parseClampedInt(curObj.value(QLatin1String("hideAfterInactiveMs")), 0, 600000, ms)) {
                next.cursor.hideAfterInactiveMs = static_cast<std::uint32_t>(ms);
            }
        }
        if (curObj.contains(QLatin1String("hideWhenTyping"))) {
            next.cursor.hideWhenTyping = curObj.value(QLatin1String("hideWhenTyping")).toBool(false);
        }
        if (curObj.contains(QLatin1String("hardwarePolicy"))) {
            const QByteArray raw = curObj.value(QLatin1String("hardwarePolicy")).toString().toUtf8();
            HardwareCursorPolicy hcp = HardwareCursorPolicy::Auto;
            if (parseHardwareCursorPolicy(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())),
                                          hcp)) {
                next.cursor.hardwarePolicy = hcp;
            }
        }
        if (curObj.contains(QLatin1String("shakeToFind"))) {
            next.cursor.shakeToFind = curObj.value(QLatin1String("shakeToFind")).toBool(false);
        }
    }

    // 3. User command, compositor action, mouse/wheel, submap, and switch binds.
    auto readBoolFlag = [](const QJsonObject& obj, QLatin1String canonical, QLatin1String alias,
                           bool defaultValue) -> bool {
        if (obj.contains(canonical)) {
            const QJsonValue v = obj.value(canonical);
            if (v.isBool()) {
                return v.toBool();
            }
            qCWarning(lcPhosphorConfig) << "Ignoring non-boolean bind flag:" << canonical;
        }
        if (!alias.isEmpty() && obj.contains(alias)) {
            const QJsonValue v = obj.value(alias);
            if (v.isBool()) {
                return v.toBool();
            }
            qCWarning(lcPhosphorConfig) << "Ignoring non-boolean bind flag:" << alias;
        }
        return defaultValue;
    };

    auto parseBindFlags = [&readBoolFlag](const QJsonObject& obj, bool defaultAllowWhenLocked) -> std::uint32_t {
        std::uint32_t flags = BindFlagNone;
        if (readBoolFlag(obj, QLatin1String("allowWhenLocked"), QLatin1String("allow_when_locked"),
                         defaultAllowWhenLocked)) {
            flags |= BindFlagAllowWhenLocked;
        }
        if (readBoolFlag(obj, QLatin1String("repeat"), QLatin1String(""), false)) {
            flags |= BindFlagRepeat;
        }
        if (readBoolFlag(obj, QLatin1String("onRelease"), QLatin1String("on_release"), false)) {
            flags |= BindFlagOnRelease;
        }
        if (readBoolFlag(obj, QLatin1String("inhibitBypass"), QLatin1String("inhibit_bypass"), false)) {
            flags |= BindFlagInhibitBypass;
        }
        return flags;
    };

    auto parseBindPayload = [](const QJsonObject& obj, std::string& outAction,
                               std::vector<std::string>& outCmd) -> bool {
        outAction.clear();
        outCmd.clear();
        if (obj.value(QLatin1String("action")).isString()) {
            const std::string act = obj.value(QLatin1String("action")).toString().trimmed().toStdString();
            if (isValidCompositorAction(act)) {
                outAction = act;
            } else if (!act.empty()) {
                qCWarning(lcPhosphorConfig) << "Ignoring unknown bind action:" << QString::fromStdString(act);
            }
        }
        if (obj.value(QLatin1String("command")).isArray()) {
            for (const QJsonValue& cv : obj.value(QLatin1String("command")).toArray()) {
                const std::string s = cv.toString().toStdString();
                if (!s.empty()) {
                    outCmd.push_back(s);
                }
            }
        } else if (obj.value(QLatin1String("command")).isString()) {
            const QStringList parts = QProcess::splitCommand(obj.value(QLatin1String("command")).toString());
            for (const QString& p : parts) {
                if (!p.isEmpty()) {
                    outCmd.push_back(p.toStdString());
                }
            }
        }
        return !outAction.empty() || !outCmd.empty();
    };

    if (root.value(QLatin1String("binds")).isArray()) {
        const QJsonArray arr = root.value(QLatin1String("binds")).toArray();
        int idx = 0;
        for (const QJsonValue& val : arr) {
            if (!val.isObject()) {
                continue;
            }
            const QJsonObject obj = val.toObject();
            const std::string combo = obj.value(QLatin1String("combo")).toString().trimmed().toStdString();
            BindTriggerKind trigger = BindTriggerKind::Key;
            std::uint32_t mods = 0;
            std::uint32_t keysym = 0;
            std::uint32_t mouseBtn = 0;
            WheelDirection wheel = WheelDirection::None;
            SwitchEventKind swEv = SwitchEventKind::None;
            if (!parseBindTrigger(combo, trigger, mods, keysym, mouseBtn, wheel, swEv)) {
                qCWarning(lcPhosphorConfig) << "Skipping invalid bind combo:" << QString::fromStdString(combo);
                continue;
            }
            std::string submap;
            if (obj.contains(QLatin1String("submap"))) {
                const QJsonValue smVal = obj.value(QLatin1String("submap"));
                if (!smVal.isString()) {
                    qCWarning(lcPhosphorConfig)
                        << "Skipping bind with non-string submap:" << QString::fromStdString(combo);
                    continue;
                }
                const std::string smStr = smVal.toString().trimmed().toStdString();
                if (!isValidSubmapName(smStr)) {
                    qCWarning(lcPhosphorConfig) << "Skipping bind with invalid submap:" << smVal.toString();
                    continue;
                }
                submap = smStr;
            }
            std::string action;
            std::vector<std::string> cmd;
            if (!parseBindPayload(obj, action, cmd)) {
                continue;
            }
            ConfigBindEntry entry;
            entry.id = obj.value(QLatin1String("id")).toString().trimmed().toStdString();
            if (entry.id.empty()) {
                entry.id = "config-bind-" + std::to_string(idx);
            }
            entry.combo = combo;
            entry.trigger = trigger;
            entry.mods = mods;
            entry.keysym = keysym;
            entry.mouseButton = mouseBtn;
            entry.wheelDirection = wheel;
            entry.switchEvent = swEv;
            entry.flags = parseBindFlags(obj, /*defaultAllowWhenLocked=*/false);
            entry.submap = std::move(submap);
            entry.action = std::move(action);
            entry.command = std::move(cmd);
            next.binds.push_back(std::move(entry));
            ++idx;
        }
    }

    if (root.value(QLatin1String("switches")).isArray()) {
        const QJsonArray arr = root.value(QLatin1String("switches")).toArray();
        int idx = 0;
        for (const QJsonValue& val : arr) {
            if (!val.isObject()) {
                continue;
            }
            const QJsonObject obj = val.toObject();
            const std::string swStr = obj.value(QLatin1String("switch")).toString().trimmed().toStdString();
            SwitchEventKind swEv = SwitchEventKind::None;
            if (!parseSwitchEventKind(swStr, swEv)) {
                qCWarning(lcPhosphorConfig) << "Skipping invalid switch event:" << QString::fromStdString(swStr);
                continue;
            }
            std::string action;
            std::vector<std::string> cmd;
            if (!parseBindPayload(obj, action, cmd)) {
                continue;
            }
            ConfigBindEntry entry;
            entry.id = obj.value(QLatin1String("id")).toString().trimmed().toStdString();
            if (entry.id.empty()) {
                entry.id = "config-switch-" + std::to_string(idx);
            }
            entry.combo = switchEventKindName(swEv);
            entry.trigger = BindTriggerKind::Switch;
            entry.switchEvent = swEv;
            entry.flags = parseBindFlags(obj, /*defaultAllowWhenLocked=*/true);
            entry.action = std::move(action);
            entry.command = std::move(cmd);
            next.binds.push_back(std::move(entry));
            ++idx;
        }
    }

    // 4. XWayland.
    const QJsonObject xwObj = root.value(QLatin1String("xwayland")).toObject();
    if (xwObj.contains(QLatin1String("enabled"))) {
        next.xwaylandEnabled = xwObj.value(QLatin1String("enabled")).toBool(true);
    }
    if (xwObj.contains(QLatin1String("scaleMode"))) {
        XwaylandScaleMode sm = XwaylandScaleMode::AppScale;
        const QByteArray raw = xwObj.value(QLatin1String("scaleMode")).toString().toUtf8();
        if (parseXwaylandScaleMode(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), sm)) {
            next.xwaylandScaleMode = sm;
        }
    }

    // 5. Session.
    const QJsonObject sessObj = root.value(QLatin1String("session")).toObject();
    if (sessObj.value(QLatin1String("lockCommand")).isArray()) {
        QStringList lockCmd;
        for (const QJsonValue& cv : sessObj.value(QLatin1String("lockCommand")).toArray()) {
            const QString s = cv.toString();
            if (!s.isEmpty()) {
                lockCmd.append(s);
            }
        }
        if (!lockCmd.isEmpty()) {
            next.lockCommand = lockCmd;
        }
    } else if (sessObj.value(QLatin1String("lockCommand")).isString()) {
        const QStringList parts = QProcess::splitCommand(sessObj.value(QLatin1String("lockCommand")).toString());
        if (!parts.isEmpty() && !parts.first().isEmpty()) {
            next.lockCommand = parts;
        }
    }
    if (sessObj.contains(QLatin1String("lockBeforeSleep"))) {
        next.lockBeforeSleep = sessObj.value(QLatin1String("lockBeforeSleep")).toBool(true);
    }
    if (sessObj.contains(QLatin1String("idleLockTimeoutSec"))) {
        next.idleLockTimeoutSec =
            std::clamp<std::int32_t>(sessObj.value(QLatin1String("idleLockTimeoutSec")).toInt(300), 0, 86400);
    }
    if (sessObj.contains(QLatin1String("idleDpmsTimeoutSec"))) {
        next.idleDpmsTimeoutSec =
            std::clamp<std::int32_t>(sessObj.value(QLatin1String("idleDpmsTimeoutSec")).toInt(600), 0, 86400);
    }

    // 6. Effects (Phase 12).
    const QJsonObject fxObj = root.value(QLatin1String("effects")).toObject();
    if (fxObj.contains(QLatin1String("animationsEnabled"))) {
        next.effects.animationsEnabled = fxObj.value(QLatin1String("animationsEnabled")).toBool(true);
    }
    if (fxObj.contains(QLatin1String("blurEnabled"))) {
        next.effects.blurEnabled = fxObj.value(QLatin1String("blurEnabled")).toBool(true);
    }
    if (fxObj.contains(QLatin1String("blurRadiusPx"))) {
        next.effects.blurRadiusPx =
            static_cast<std::uint16_t>(std::clamp<int>(fxObj.value(QLatin1String("blurRadiusPx")).toInt(12), 0, 64));
    }
    if (fxObj.contains(QLatin1String("blurStrength"))) {
        next.effects.blurStrength =
            static_cast<float>(std::clamp(fxObj.value(QLatin1String("blurStrength")).toDouble(1.0), 0.0, 1.0));
    }
    if (fxObj.contains(QLatin1String("blurNoise"))) {
        next.effects.blurNoise =
            static_cast<float>(std::clamp(fxObj.value(QLatin1String("blurNoise")).toDouble(0.0), 0.0, 0.25));
    }
    if (fxObj.contains(QLatin1String("blurBrightness"))) {
        next.effects.blurBrightness =
            static_cast<float>(std::clamp(fxObj.value(QLatin1String("blurBrightness")).toDouble(1.0), 0.2, 2.0));
    }
    if (fxObj.contains(QLatin1String("blurContrast"))) {
        next.effects.blurContrast =
            static_cast<float>(std::clamp(fxObj.value(QLatin1String("blurContrast")).toDouble(1.0), 0.2, 2.0));
    }
    if (fxObj.contains(QLatin1String("blurSaturation"))) {
        next.effects.blurSaturation =
            static_cast<float>(std::clamp(fxObj.value(QLatin1String("blurSaturation")).toDouble(1.0), 0.0, 2.0));
    }
    if (fxObj.contains(QLatin1String("analyticShadows"))) {
        next.effects.analyticShadows = fxObj.value(QLatin1String("analyticShadows")).toBool(true);
    }
    if (fxObj.contains(QLatin1String("wobblyEnabled"))) {
        next.effects.wobblyEnabled = fxObj.value(QLatin1String("wobblyEnabled")).toBool(false);
    }
    if (fxObj.contains(QLatin1String("wobblyStiffness"))) {
        next.effects.wobblyStiffness =
            static_cast<float>(std::clamp(fxObj.value(QLatin1String("wobblyStiffness")).toDouble(0.15), 0.02, 0.40));
    }
    if (fxObj.contains(QLatin1String("wobblyDrag"))) {
        next.effects.wobblyDrag =
            static_cast<float>(std::clamp(fxObj.value(QLatin1String("wobblyDrag")).toDouble(0.80), 0.50, 0.98));
    }
    if (fxObj.contains(QLatin1String("layoutTransitionMs"))) {
        next.effects.layoutTransitionMs = static_cast<std::uint32_t>(
            std::clamp<int>(fxObj.value(QLatin1String("layoutTransitionMs")).toInt(200), 0, 2000));
    }
    if (fxObj.contains(QLatin1String("workspaceSwitchMs"))) {
        next.effects.workspaceSwitchMs = static_cast<std::uint32_t>(
            std::clamp<int>(fxObj.value(QLatin1String("workspaceSwitchMs")).toInt(250), 0, 2000));
    }
    if (fxObj.contains(QLatin1String("windowAnimMs"))) {
        next.effects.windowAnimMs =
            static_cast<std::uint32_t>(std::clamp<int>(fxObj.value(QLatin1String("windowAnimMs")).toInt(180), 0, 2000));
    }

    // 7. Display (VRR, async tearing, HDR, and SDR brightness policy).
    if (root.contains(QLatin1String("display"))) {
        const QJsonValue dispVal = root.value(QLatin1String("display"));
        if (!dispVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object display configuration section";
        } else {
            const QJsonObject dispObj = dispVal.toObject();
            if (dispObj.contains(QLatin1String("vrr"))) {
                const QJsonValue vrrVal = dispObj.value(QLatin1String("vrr"));
                if (!vrrVal.isString()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-string display.vrr setting";
                } else {
                    const QByteArray raw = vrrVal.toString().toUtf8();
                    VrrMode parsed = VrrMode::Off;
                    if (parseVrrMode(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), parsed)) {
                        next.vrrMode = parsed;
                    } else {
                        qCWarning(lcPhosphorConfig) << "Ignoring invalid display.vrr value:" << vrrVal.toString();
                    }
                }
            }
            if (dispObj.contains(QLatin1String("allowTearing"))) {
                const QJsonValue tearVal = dispObj.value(QLatin1String("allowTearing"));
                if (!tearVal.isBool()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-boolean display.allowTearing setting";
                } else {
                    next.allowTearing = tearVal.toBool();
                }
            }
            if (dispObj.contains(QLatin1String("hdr"))) {
                const QJsonValue hdrVal = dispObj.value(QLatin1String("hdr"));
                if (!hdrVal.isBool()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-boolean display.hdr setting";
                } else {
                    next.hdr = hdrVal.toBool();
                }
            }
            if (dispObj.contains(QLatin1String("sdrBrightnessNits"))) {
                const QJsonValue sdrVal = dispObj.value(QLatin1String("sdrBrightnessNits"));
                if (!sdrVal.isDouble()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-numeric display.sdrBrightnessNits setting";
                } else {
                    const double nits = sdrVal.toDouble(static_cast<double>(kDefaultSdrBrightnessNits));
                    if (!std::isfinite(nits)) {
                        qCWarning(lcPhosphorConfig) << "Ignoring non-finite display.sdrBrightnessNits setting";
                    } else {
                        next.sdrBrightnessNits = std::clamp(nits, static_cast<double>(kMinSdrBrightnessNits),
                                                            static_cast<double>(kMaxSdrBrightnessNits));
                    }
                }
            }
        }
    }

    // 7b. Per-output configuration entries (matched by EDID make/model/serial or connector name).
    if (root.contains(QLatin1String("outputs"))) {
        const QJsonValue outputsVal = root.value(QLatin1String("outputs"));
        if (!outputsVal.isArray()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-array outputs configuration section";
        } else {
            for (const QJsonValue& item : outputsVal.toArray()) {
                if (!item.isObject()) {
                    continue;
                }
                const QJsonObject obj = item.toObject();
                OutputConfigEntry entry;
                entry.name = obj.value(QLatin1String("name")).toString().trimmed();
                entry.make = obj.value(QLatin1String("make")).toString().trimmed();
                entry.model = obj.value(QLatin1String("model")).toString().trimmed();
                entry.serial = obj.value(QLatin1String("serial")).toString().trimmed();
                if (entry.name.isEmpty() && entry.make.isEmpty() && entry.model.isEmpty() && entry.serial.isEmpty()) {
                    continue;
                }
                if (obj.value(QLatin1String("enabled")).isBool()) {
                    entry.enabled = obj.value(QLatin1String("enabled")).toBool();
                }
                if (obj.value(QLatin1String("width")).isDouble() && obj.value(QLatin1String("height")).isDouble()) {
                    const double dw = obj.value(QLatin1String("width")).toDouble();
                    const double dh = obj.value(QLatin1String("height")).toDouble();
                    if (std::isfinite(dw) && std::isfinite(dh) && dw >= 1.0 && dw <= 16384.0 && dh >= 1.0
                        && dh <= 16384.0) {
                        entry.width = static_cast<std::int32_t>(std::lround(dw));
                        entry.height = static_cast<std::int32_t>(std::lround(dh));
                    }
                }
                if (obj.value(QLatin1String("refreshMilliHz")).isDouble()) {
                    const double dr = obj.value(QLatin1String("refreshMilliHz")).toDouble();
                    if (std::isfinite(dr) && dr >= 1.0 && dr <= 1000000.0) {
                        entry.refreshMilliHz = static_cast<std::int32_t>(std::lround(dr));
                    }
                }
                if (obj.value(QLatin1String("x")).isDouble() && obj.value(QLatin1String("y")).isDouble()) {
                    const double dx = obj.value(QLatin1String("x")).toDouble();
                    const double dy = obj.value(QLatin1String("y")).toDouble();
                    if (std::isfinite(dx) && std::isfinite(dy)) {
                        entry.x = static_cast<std::int32_t>(std::lround(std::clamp(dx, -65536.0, 65536.0)));
                        entry.y = static_cast<std::int32_t>(std::lround(std::clamp(dy, -65536.0, 65536.0)));
                    }
                }
                if (obj.value(QLatin1String("scale")).isDouble()) {
                    const double s = obj.value(QLatin1String("scale")).toDouble();
                    if (std::isfinite(s) && s >= 0.1 && s <= 16.0) {
                        entry.scale = s;
                    }
                }
                if (obj.contains(QLatin1String("transform"))) {
                    std::int32_t tr = 0;
                    if (parseOutputTransformValue(obj.value(QLatin1String("transform")), tr)) {
                        entry.transform = tr;
                    }
                }
                if (obj.value(QLatin1String("hdr")).isBool()) {
                    entry.hdr = obj.value(QLatin1String("hdr")).toBool();
                }
                if (obj.value(QLatin1String("sdrBrightnessNits")).isDouble()) {
                    const double nits = obj.value(QLatin1String("sdrBrightnessNits")).toDouble();
                    if (std::isfinite(nits)) {
                        entry.sdrBrightnessNits = std::clamp(nits, static_cast<double>(kMinSdrBrightnessNits),
                                                             static_cast<double>(kMaxSdrBrightnessNits));
                    }
                }
                next.outputs.push_back(std::move(entry));
            }
        }
    }

    if (root.contains(QLatin1String("accessibility"))) {
        const QJsonValue a11yVal = root.value(QLatin1String("accessibility"));
        if (!a11yVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object accessibility section";
        } else {
            const QJsonObject a11yObj = a11yVal.toObject();
            if (a11yObj.contains(QLatin1String("zoom"))) {
                const QJsonValue v = a11yObj.value(QLatin1String("zoom"));
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid accessibility.zoom setting";
                } else {
                    const double clamped = std::clamp(v.toDouble(), static_cast<double>(kMinZoomFactor),
                                                      static_cast<double>(kMaxZoomFactor));
                    next.accessibility.zoomFactor = clampZoomFactor(static_cast<float>(clamped));
                }
            }
            if (a11yObj.contains(QLatin1String("zoomStep"))) {
                const QJsonValue v = a11yObj.value(QLatin1String("zoomStep"));
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid accessibility.zoomStep setting";
                } else {
                    const double clamped =
                        std::clamp(v.toDouble(), kMinZoomStepDouble, static_cast<double>(kMaxZoomStep));
                    next.accessibility.zoomStep = clampZoomStep(static_cast<float>(clamped));
                }
            }
            if (a11yObj.contains(QLatin1String("zoomTracking"))) {
                const QJsonValue v = a11yObj.value(QLatin1String("zoomTracking"));
                if (!v.isString()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-string accessibility.zoomTracking setting";
                } else {
                    const std::string modeStr = v.toString().trimmed().toStdString();
                    if (const auto parsed = parseZoomTrackingMode(modeStr)) {
                        next.accessibility.trackingMode = *parsed;
                    } else {
                        qCWarning(lcPhosphorConfig) << "Ignoring unknown accessibility.zoomTracking setting";
                    }
                }
            }
            if (a11yObj.contains(QLatin1String("followPointer"))) {
                const QJsonValue v = a11yObj.value(QLatin1String("followPointer"));
                if (!v.isBool()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-boolean accessibility.followPointer setting";
                } else {
                    next.accessibility.followPointer = v.toBool();
                }
            }
            if (a11yObj.contains(QLatin1String("invertColors"))) {
                const QJsonValue v = a11yObj.value(QLatin1String("invertColors"));
                if (!v.isBool()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-boolean accessibility.invertColors setting";
                } else {
                    next.accessibility.invertColors = v.toBool();
                }
            }
            if (a11yObj.contains(QLatin1String("grayscale"))) {
                const QJsonValue v = a11yObj.value(QLatin1String("grayscale"));
                if (!v.isBool()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-boolean accessibility.grayscale setting";
                } else {
                    next.accessibility.grayscale = v.toBool();
                }
            }
            if (a11yObj.contains(QLatin1String("reducedMotion"))) {
                const QJsonValue v = a11yObj.value(QLatin1String("reducedMotion"));
                if (!v.isBool()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-boolean accessibility.reducedMotion setting";
                } else {
                    next.accessibility.reducedMotion = v.toBool();
                }
            }
        }
    }

    // 9. Luau scripting plugins (Phase 13d).
    if (root.contains(QLatin1String("plugins"))) {
        const QJsonValue plugVal = root.value(QLatin1String("plugins"));
        if (!plugVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object plugins section";
        } else {
            const QJsonObject plugObj = plugVal.toObject();
            if (plugObj.contains(QLatin1String("enabled"))) {
                const QJsonValue v = plugObj.value(QLatin1String("enabled"));
                if (!v.isBool()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-boolean plugins.enabled setting";
                } else {
                    next.plugins.enabled = v.toBool();
                }
            }
            if (plugObj.contains(QLatin1String("paths"))) {
                const QJsonValue v = plugObj.value(QLatin1String("paths"));
                if (!v.isArray()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-array plugins.paths setting";
                } else {
                    for (const QJsonValue& item : v.toArray()) {
                        if (!item.isString()) {
                            qCWarning(lcPhosphorConfig) << "Ignoring non-string entry in plugins.paths";
                            continue;
                        }
                        const QString trimmed = item.toString().trimmed();
                        if (!trimmed.isEmpty()) {
                            const QString cleaned = QDir::cleanPath(trimmed);
                            if (!cleaned.isEmpty() && !next.plugins.paths.contains(cleaned)) {
                                next.plugins.paths.append(cleaned);
                            }
                        }
                    }
                }
            }
            if (plugObj.contains(QLatin1String("disabled"))) {
                const QJsonValue v = plugObj.value(QLatin1String("disabled"));
                if (!v.isArray()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-array plugins.disabled setting";
                } else {
                    for (const QJsonValue& item : v.toArray()) {
                        if (!item.isString()) {
                            qCWarning(lcPhosphorConfig) << "Ignoring non-string entry in plugins.disabled";
                            continue;
                        }
                        const QString trimmed = item.toString().trimmed();
                        if (!trimmed.isEmpty() && !next.plugins.disabled.contains(trimmed)) {
                            next.plugins.disabled.append(trimmed);
                        }
                    }
                }
            }
            if (plugObj.contains(QLatin1String("timeoutMs"))) {
                const QJsonValue v = plugObj.value(QLatin1String("timeoutMs"));
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid plugins.timeoutMs setting";
                } else {
                    const double clamped = std::clamp(v.toDouble(), static_cast<double>(PluginsConfig::kMinTimeoutMs),
                                                      static_cast<double>(PluginsConfig::kMaxTimeoutMs));
                    next.plugins.timeoutMs = static_cast<std::int32_t>(std::lround(clamped));
                }
            }
            if (plugObj.contains(QLatin1String("memoryCapMiB"))) {
                const QJsonValue v = plugObj.value(QLatin1String("memoryCapMiB"));
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid plugins.memoryCapMiB setting";
                } else {
                    const double clamped =
                        std::clamp(v.toDouble(), static_cast<double>(PluginsConfig::kMinMemoryCapMiB),
                                   static_cast<double>(PluginsConfig::kMaxMemoryCapMiB));
                    next.plugins.memoryCapMiB = static_cast<std::int32_t>(std::lround(clamped));
                }
            }
        }
    }

    // 10. Workspaces (per-output mode and 2D grid dimensions, workspace#128).
    if (root.contains(QLatin1String("workspaces"))) {
        const QJsonValue wsVal = root.value(QLatin1String("workspaces"));
        if (!wsVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object workspaces section";
        } else {
            const QJsonObject wsObj = wsVal.toObject();
            if (wsObj.contains(QLatin1String("mode"))) {
                const QJsonValue v = wsObj.value(QLatin1String("mode"));
                if (!v.isString()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-string workspaces.mode setting";
                } else {
                    const QString modeStr = v.toString().trimmed().toLower();
                    if (modeStr == QLatin1String("global") || modeStr == QLatin1String("global-sync")) {
                        next.workspaces.mode = WorkspaceSwitchMode::GlobalSync;
                    } else if (modeStr == QLatin1String("per-output") || modeStr == QLatin1String("per_output")) {
                        next.workspaces.mode = WorkspaceSwitchMode::PerOutput;
                    } else {
                        qCWarning(lcPhosphorConfig) << "Ignoring unknown workspaces.mode setting";
                    }
                }
            }
            if (wsObj.contains(QLatin1String("rows"))) {
                const QJsonValue v = wsObj.value(QLatin1String("rows"));
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid workspaces.rows setting";
                } else {
                    const double clamped =
                        std::clamp(v.toDouble(), 1.0, static_cast<double>(WorkspaceGridConfig::kMaxGridDimension));
                    next.workspaces.rows = static_cast<std::uint32_t>(std::lround(clamped));
                }
            }
            if (wsObj.contains(QLatin1String("columns"))) {
                const QJsonValue v = wsObj.value(QLatin1String("columns"));
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid workspaces.columns setting";
                } else {
                    const double clamped =
                        std::clamp(v.toDouble(), 0.0, static_cast<double>(WorkspaceGridConfig::kMaxGridDimension));
                    next.workspaces.columns = static_cast<std::uint32_t>(std::lround(clamped));
                }
            }
        }
    }

    m_data = std::move(next);
    m_usingDefaults = false;
    m_hasLoadedValidConfig = true;
    return true;
}

bool PhosphorConfigManager::applyOutputConfig(Compositor& compositor, OutputId outputId) const
{
    if (m_data.outputs.empty() || !outputId.isValid()) {
        return false;
    }
    const OutputHot* const oh = compositor.outputs().hot(outputId);
    const OutputCold* const oc = compositor.outputs().cold(outputId);
    if (!oh || !oc) {
        return false;
    }
    const OutputConfigEntry* const entry =
        findMatchingOutputEntry(m_data.outputs, QString::fromStdString(oc->name), QString::fromStdString(oc->make),
                                QString::fromStdString(oc->model), QString::fromStdString(oc->serial));
    if (!entry) {
        return false;
    }

    const bool nextEnabled = entry->enabled.value_or(oh->enabled);
    const std::int32_t fallbackRefresh = (oh->refreshMilliHz > 0) ? oh->refreshMilliHz : 60000;
    const std::int32_t nextRefresh = entry->refreshMilliHz.value_or(fallbackRefresh);
    const bool enableChanged = entry->enabled.has_value() && (*entry->enabled != oh->enabled);
    const bool modeChanged = nextEnabled && entry->width.has_value() && entry->height.has_value()
        && (*entry->width != oh->pixelWidth || *entry->height != oh->pixelHeight || nextRefresh != oh->refreshMilliHz);

    // Commit KMS modeset / enablement through the active backend only when hardware mode or enablement actually
    // changes.
    if (compositor.backend() && (enableChanged || modeChanged)) {
        OutputConfigProposal prop;
        prop.output = outputId;
        prop.enabled = nextEnabled;
        if (nextEnabled) {
            if (entry->width.has_value() && entry->height.has_value()) {
                prop.hasMode = true;
                prop.width = *entry->width;
                prop.height = *entry->height;
                prop.refreshMilliHz = nextRefresh;
            }
            if (entry->x.has_value() && entry->y.has_value()) {
                prop.hasPosition = true;
                prop.x = *entry->x;
                prop.y = *entry->y;
            }
            if (entry->transform.has_value()) {
                prop.hasTransform = true;
                prop.transform = *entry->transform;
            }
            if (entry->scale.has_value()) {
                prop.hasScale = true;
                prop.scale = *entry->scale;
            }
        }
        const std::vector<OutputConfigProposal> proposals{prop};
        if (!compositor.backend()->applyOutputConfiguration(proposals, /*commit=*/true)) {
            qCWarning(lcPhosphorConfig) << "Backend rejected persisted output configuration for"
                                        << QString::fromStdString(oc->name);
            return false;
        }
    }

    if (entry->enabled.has_value()) {
        (void)compositor.setOutputEnabled(outputId, *entry->enabled);
        if (!*entry->enabled) {
            return true;
        }
    }
    if (entry->width.has_value() && entry->height.has_value()) {
        (void)compositor.setOutputMode(outputId, *entry->width, *entry->height, nextRefresh);
    }
    if (entry->scale.has_value()) {
        (void)compositor.setOutputScale(outputId, *entry->scale);
    }
    if (entry->transform.has_value()) {
        (void)compositor.setOutputTransform(outputId, *entry->transform);
    }
    if (entry->x.has_value() && entry->y.has_value()) {
        (void)compositor.setOutputPosition(outputId, *entry->x, *entry->y);
    }
    if (entry->sdrBrightnessNits.has_value()) {
        (void)compositor.setOutputSdrBrightness(outputId, static_cast<float>(*entry->sdrBrightnessNits));
    }
    if (entry->hdr.has_value()) {
        (void)compositor.setOutputHdr(outputId, *entry->hdr);
    }
    return true;
}

void PhosphorConfigManager::applyTo(Compositor& compositor, XwaylandManager* xwayland, SessionManager* session) const
{
    compositor.setDecorationMode(m_data.decorationMode);
    compositor.setDecorationStyle(m_data.decorationStyle);
    if (m_data.hasTabIndicatorConfig) {
        compositor.setTabIndicatorConfig(m_data.tabIndicator);
    }
    compositor.setEffectsConfig(m_data.effects);
    compositor.setWorkspaceGridConfig(m_data.workspaces);
    compositor.setVrrMode(m_data.vrrMode);
    compositor.setAllowTearing(m_data.allowTearing);
    compositor.setGlobalSdrBrightness(static_cast<float>(m_data.sdrBrightnessNits));
    compositor.setGlobalHdr(m_data.hdr);
    for (const OutputId oid : compositor.outputs().ids()) {
        (void)applyOutputConfig(compositor, oid);
    }
    AccessibilityState nextAccessibility = m_data.accessibility;
    nextAccessibility.centerX = compositor.accessibilityState().centerX;
    nextAccessibility.centerY = compositor.accessibilityState().centerY;
    compositor.setAccessibilityState(nextAccessibility);

    FocusConfig effectiveFocus = m_data.focus;
    effectiveFocus.policy = m_data.focusPolicy;
    effectiveFocus.raiseOnClick = m_data.raiseOnClick;
    effectiveFocus.raiseOnFocus = m_data.raiseOnFocus;
    compositor.setFocusConfig(effectiveFocus);
    compositor.setInputDeviceConfigs(m_data.inputDevices);
    compositor.setCursorConfig(m_data.cursor);

    const KeyboardConfig& currentKb = compositor.input().keyboardConfig();
    if (currentKb.rules != m_data.keyboard.rules || currentKb.model != m_data.keyboard.model
        || currentKb.layout != m_data.keyboard.layout || currentKb.variant != m_data.keyboard.variant
        || currentKb.options != m_data.keyboard.options
        || currentKb.layoutToggleShortcut != m_data.keyboard.layoutToggleShortcut
        || currentKb.composeKey != m_data.keyboard.composeKey
        || currentKb.numlockOnStartup != m_data.keyboard.numlockOnStartup
        || currentKb.perWindowLayout != m_data.keyboard.perWindowLayout) {
        if (!compositor.setKeyboardConfig(m_data.keyboard)) {
            qCWarning(lcPhosphorConfig) << "Failed to apply XKB keyboard config from config file";
        }
    } else {
        compositor.setKeyboardRepeat(m_data.keyboard.repeatRate, m_data.keyboard.repeatDelayMs);
    }

    auto toKeybind = [](const ConfigBindEntry& b) -> Keybind {
        Keybind kb;
        kb.id = b.id;
        kb.trigger = b.trigger;
        kb.mods = b.mods;
        kb.keysym = b.keysym;
        kb.mouseButton = b.mouseButton;
        kb.wheelDirection = b.wheelDirection;
        kb.switchEvent = b.switchEvent;
        kb.flags = b.flags;
        kb.submap = b.submap;
        kb.action = b.action;
        kb.command = b.command;
        kb.isShortcut = false;
        return kb;
    };
    compositor.input().clearUserCommandBinds();
    for (const ConfigBindEntry& b : m_cliBinds) {
        compositor.input().addUserBind(toKeybind(b));
    }
    for (const ConfigBindEntry& b : m_data.binds) {
        compositor.input().addUserBind(toKeybind(b));
    }

    if (xwayland) {
        xwayland->setScaleMode(m_data.xwaylandScaleMode);
    }
    if (session) {
        session->setLockCommand(m_data.lockCommand);
        session->setLockBeforeSleep(m_data.lockBeforeSleep);
        session->setIdleLockTimeoutSec(m_data.idleLockTimeoutSec);
        session->setIdleDpmsTimeoutSec(m_data.idleDpmsTimeoutSec);
        session->setCursorEnvironment(QString::fromStdString(m_data.cursor.theme), m_data.cursor.size);
    }
}

QVariantMap PhosphorConfigManager::toVariantMap() const
{
    QVariantList radiiList;
    for (std::uint16_t r : m_data.decorationStyle.cornerRadii) {
        radiiList.append(static_cast<int>(r));
    }

    QVariantMap tabInd;
    tabInd.insert(QStringLiteral("enabled"), m_data.tabIndicator.enabled);
    tabInd.insert(QStringLiteral("style"),
                  m_data.tabIndicator.style == TabIndicatorStyle::Chips ? QStringLiteral("chips")
                                                                        : QStringLiteral("bar"));
    tabInd.insert(QStringLiteral("edge"),
                  m_data.tabIndicator.edge == TabIndicatorEdge::Top ? QStringLiteral("top") : QStringLiteral("left"));
    tabInd.insert(QStringLiteral("fraction"), static_cast<double>(m_data.tabIndicator.fraction));
    tabInd.insert(QStringLiteral("spacingPx"), m_data.tabIndicator.spacingPx);
    tabInd.insert(QStringLiteral("barThicknessPx"), m_data.tabIndicator.barThicknessPx);
    tabInd.insert(QStringLiteral("chipThicknessPx"), m_data.tabIndicator.chipThicknessPx);
    tabInd.insert(QStringLiteral("chipRadiusPx"), static_cast<int>(m_data.tabIndicator.chipRadiusPx));

    QVariantMap dec;
    dec.insert(QStringLiteral("mode"), QString::fromLatin1(decorationModeName(m_data.decorationMode)));
    dec.insert(QStringLiteral("enabled"), m_data.decorationStyle.enabled);
    dec.insert(QStringLiteral("compact"), m_data.decorationStyle.compact);
    dec.insert(QStringLiteral("titleBarHeight"), m_data.decorationStyle.titleBarHeight);
    dec.insert(QStringLiteral("borderWidth"), m_data.decorationStyle.borderWidth);
    dec.insert(QStringLiteral("inactiveBorderWidth"), m_data.decorationStyle.inactiveBorderWidth);
    dec.insert(QStringLiteral("cornerRadii"), radiiList);
    dec.insert(QStringLiteral("activeTitleColor"), formatColorHex(m_data.decorationStyle.activeTitleColor));
    dec.insert(QStringLiteral("inactiveTitleColor"), formatColorHex(m_data.decorationStyle.inactiveTitleColor));
    dec.insert(QStringLiteral("activeBorderColor"), formatColorHex(m_data.decorationStyle.activeBorderColor));
    dec.insert(QStringLiteral("inactiveBorderColor"), formatColorHex(m_data.decorationStyle.inactiveBorderColor));
    dec.insert(QStringLiteral("shadowEnabled"), m_data.decorationStyle.shadowEnabled);
    dec.insert(QStringLiteral("shadowRadius"), m_data.decorationStyle.shadowRadius);
    dec.insert(QStringLiteral("shadowOffsetX"), m_data.decorationStyle.shadowOffsetX);
    dec.insert(QStringLiteral("shadowOffsetY"), m_data.decorationStyle.shadowOffsetY);
    dec.insert(QStringLiteral("shadowColor"), formatColorHex(m_data.decorationStyle.shadowColor));
    dec.insert(QStringLiteral("borderPack"), m_data.borderPackId);
    dec.insert(QStringLiteral("shadowPack"), m_data.shadowPackId);
    dec.insert(QStringLiteral("surfacePackPaths"), m_data.surfacePackPaths);
    dec.insert(QStringLiteral("loadedSurfacePacks"), m_loadedSurfacePacks);
    dec.insert(QStringLiteral("tabIndicator"), tabInd);

    QVariantMap inp;
    inp.insert(QStringLiteral("focusPolicy"), focusPolicyName(m_data.focusPolicy));
    inp.insert(QStringLiteral("raiseOnClick"), m_data.raiseOnClick);
    inp.insert(QStringLiteral("raiseOnFocus"), m_data.raiseOnFocus);
    inp.insert(QStringLiteral("warpMouseToFocus"), m_data.focus.warpMouseToFocus);
    inp.insert(QStringLiteral("focusFollowsMouseDelayMs"), static_cast<int>(m_data.focus.focusFollowsMouseDelayMs));
    inp.insert(QStringLiteral("focusFollowsMouseMaxScrollAmount"), m_data.focus.focusFollowsMouseMaxScrollAmount);
    inp.insert(QStringLiteral("middleClickPaste"), m_data.focus.middleClickPaste);
    inp.insert(QStringLiteral("focusStealingPrevention"),
               QString::fromLatin1(focusStealingPreventionName(m_data.focus.focusStealingPrevention)));
    inp.insert(QStringLiteral("repeatRate"), m_data.keyboard.repeatRate);
    inp.insert(QStringLiteral("repeatDelayMs"), m_data.keyboard.repeatDelayMs);
    inp.insert(QStringLiteral("xkbRules"), QString::fromStdString(m_data.keyboard.rules));
    inp.insert(QStringLiteral("xkbModel"), QString::fromStdString(m_data.keyboard.model));
    inp.insert(QStringLiteral("xkbLayout"), QString::fromStdString(m_data.keyboard.layout));
    inp.insert(QStringLiteral("xkbVariant"), QString::fromStdString(m_data.keyboard.variant));
    inp.insert(QStringLiteral("xkbOptions"), QString::fromStdString(m_data.keyboard.options));
    inp.insert(QStringLiteral("numlockOnStartup"), m_data.keyboard.numlockOnStartup);
    inp.insert(QStringLiteral("layoutToggleShortcut"), QString::fromStdString(m_data.keyboard.layoutToggleShortcut));
    inp.insert(QStringLiteral("composeKey"), QString::fromStdString(m_data.keyboard.composeKey));
    inp.insert(QStringLiteral("perWindowLayout"), m_data.keyboard.perWindowLayout);

    {
        QVariantMap mo;
        const auto& m = m_data.inputDevices.mouse;
        mo.insert(QStringLiteral("accelSpeed"), m.accelSpeed);
        mo.insert(QStringLiteral("accelProfile"), QString::fromLatin1(accelProfileName(m.accelProfile)));
        mo.insert(QStringLiteral("naturalScroll"), m.naturalScroll);
        mo.insert(QStringLiteral("leftHanded"), m.leftHanded);
        mo.insert(QStringLiteral("middleEmulation"), m.middleEmulation);
        mo.insert(QStringLiteral("scrollFactor"), m.scrollFactor);
        mo.insert(QStringLiteral("scrollMethod"), QString::fromLatin1(scrollMethodName(m.scrollMethod)));
        mo.insert(QStringLiteral("scrollButton"), static_cast<int>(m.scrollButton));
        mo.insert(QStringLiteral("scrollButtonLock"), m.scrollButtonLock);
        inp.insert(QStringLiteral("mouse"), mo);
    }
    {
        QVariantMap tp;
        const auto& t = m_data.inputDevices.touchpad;
        tp.insert(QStringLiteral("tapToClick"), t.tapToClick);
        tp.insert(QStringLiteral("tapAndDrag"), t.tapAndDrag);
        tp.insert(QStringLiteral("tapDragLock"), t.tapDragLock);
        tp.insert(QStringLiteral("tapButtonMap"), QString::fromLatin1(tapButtonMapName(t.tapButtonMap)));
        tp.insert(QStringLiteral("naturalScroll"), t.naturalScroll);
        tp.insert(QStringLiteral("disableWhileTyping"), t.disableWhileTyping);
        tp.insert(QStringLiteral("leftHanded"), t.leftHanded);
        tp.insert(QStringLiteral("middleEmulation"), t.middleEmulation);
        tp.insert(QStringLiteral("scrollMethod"), QString::fromLatin1(scrollMethodName(t.scrollMethod)));
        tp.insert(QStringLiteral("clickMethod"), QString::fromLatin1(clickMethodName(t.clickMethod)));
        tp.insert(QStringLiteral("accelProfile"), QString::fromLatin1(accelProfileName(t.accelProfile)));
        tp.insert(QStringLiteral("accelSpeed"), t.accelSpeed);
        tp.insert(QStringLiteral("scrollFactor"), t.scrollFactor);
        tp.insert(QStringLiteral("sendEventsMode"), QString::fromLatin1(sendEventsModeName(t.sendEventsMode)));
        inp.insert(QStringLiteral("touchpad"), tp);
    }
    {
        QVariantMap trk;
        const auto& t = m_data.inputDevices.trackpoint;
        trk.insert(QStringLiteral("accelSpeed"), t.accelSpeed);
        trk.insert(QStringLiteral("accelProfile"), QString::fromLatin1(accelProfileName(t.accelProfile)));
        trk.insert(QStringLiteral("naturalScroll"), t.naturalScroll);
        trk.insert(QStringLiteral("scrollFactor"), t.scrollFactor);
        trk.insert(QStringLiteral("scrollButton"), static_cast<int>(t.scrollButton));
        trk.insert(QStringLiteral("scrollButtonLock"), t.scrollButtonLock);
        inp.insert(QStringLiteral("trackpoint"), trk);
    }
    {
        QVariantMap tab;
        const auto& t = m_data.inputDevices.tablet;
        tab.insert(QStringLiteral("outputName"), QString::fromStdString(t.outputName));
        tab.insert(QStringLiteral("leftHanded"), t.leftHanded);
        tab.insert(QStringLiteral("rotationDegrees"), t.rotationDegrees);
        tab.insert(QStringLiteral("regionX"), t.regionX);
        tab.insert(QStringLiteral("regionY"), t.regionY);
        tab.insert(QStringLiteral("regionW"), t.regionW);
        tab.insert(QStringLiteral("regionH"), t.regionH);
        tab.insert(QStringLiteral("relativeMode"), t.relativeMode);
        tab.insert(QStringLiteral("pressureMin"), static_cast<double>(t.pressureMin));
        tab.insert(QStringLiteral("pressureMax"), static_cast<double>(t.pressureMax));
        tab.insert(QStringLiteral("pressureGamma"), static_cast<double>(t.pressureGamma));
        if (t.hasCalibrationMatrix) {
            QVariantList mat;
            for (float f : t.calibrationMatrix) {
                mat.append(static_cast<double>(f));
            }
            tab.insert(QStringLiteral("calibrationMatrix"), mat);
        }
        inp.insert(QStringLiteral("tablet"), tab);
    }
    {
        QVariantMap touch;
        const auto& t = m_data.inputDevices.touch;
        touch.insert(QStringLiteral("outputName"), QString::fromStdString(t.outputName));
        if (t.hasCalibrationMatrix) {
            QVariantList mat;
            for (float f : t.calibrationMatrix) {
                mat.append(static_cast<double>(f));
            }
            touch.insert(QStringLiteral("calibrationMatrix"), mat);
        }
        inp.insert(QStringLiteral("touch"), touch);
    }
    {
        QVariantList devList;
        for (const InputDeviceOverride& ov : m_data.inputDevices.overrides) {
            QVariantMap dm;
            if (!ov.matchName.empty()) {
                dm.insert(QStringLiteral("matchName"), QString::fromStdString(ov.matchName));
            }
            if (ov.vendorId.has_value()) {
                dm.insert(QStringLiteral("vendorId"), static_cast<int>(*ov.vendorId));
            }
            if (ov.productId.has_value()) {
                dm.insert(QStringLiteral("productId"), static_cast<int>(*ov.productId));
            }
            if (ov.accelSpeed.has_value()) {
                dm.insert(QStringLiteral("accelSpeed"), *ov.accelSpeed);
            }
            if (ov.accelProfile.has_value()) {
                dm.insert(QStringLiteral("accelProfile"), QString::fromLatin1(accelProfileName(*ov.accelProfile)));
            }
            if (ov.naturalScroll.has_value()) {
                dm.insert(QStringLiteral("naturalScroll"), *ov.naturalScroll);
            }
            if (ov.leftHanded.has_value()) {
                dm.insert(QStringLiteral("leftHanded"), *ov.leftHanded);
            }
            if (ov.middleEmulation.has_value()) {
                dm.insert(QStringLiteral("middleEmulation"), *ov.middleEmulation);
            }
            if (ov.scrollFactor.has_value()) {
                dm.insert(QStringLiteral("scrollFactor"), *ov.scrollFactor);
            }
            if (ov.scrollMethod.has_value()) {
                dm.insert(QStringLiteral("scrollMethod"), QString::fromLatin1(scrollMethodName(*ov.scrollMethod)));
            }
            if (ov.scrollButton.has_value()) {
                dm.insert(QStringLiteral("scrollButton"), static_cast<int>(*ov.scrollButton));
            }
            if (ov.scrollButtonLock.has_value()) {
                dm.insert(QStringLiteral("scrollButtonLock"), *ov.scrollButtonLock);
            }
            if (ov.tapToClick.has_value()) {
                dm.insert(QStringLiteral("tapToClick"), *ov.tapToClick);
            }
            if (ov.disableWhileTyping.has_value()) {
                dm.insert(QStringLiteral("disableWhileTyping"), *ov.disableWhileTyping);
            }
            if (ov.sendEventsMode.has_value()) {
                dm.insert(QStringLiteral("sendEventsMode"),
                          QString::fromLatin1(sendEventsModeName(*ov.sendEventsMode)));
            }
            if (ov.outputName.has_value()) {
                dm.insert(QStringLiteral("outputName"), QString::fromStdString(*ov.outputName));
            }
            devList.append(dm);
        }
        inp.insert(QStringLiteral("devices"), devList);
    }

    QVariantMap cur;
    cur.insert(QStringLiteral("theme"), QString::fromStdString(m_data.cursor.theme));
    cur.insert(QStringLiteral("size"), m_data.cursor.size);
    cur.insert(QStringLiteral("hideAfterInactiveMs"), static_cast<int>(m_data.cursor.hideAfterInactiveMs));
    cur.insert(QStringLiteral("hideWhenTyping"), m_data.cursor.hideWhenTyping);
    cur.insert(QStringLiteral("hardwarePolicy"),
               QString::fromLatin1(hardwareCursorPolicyName(m_data.cursor.hardwarePolicy)));
    cur.insert(QStringLiteral("shakeToFind"), m_data.cursor.shakeToFind);

    QVariantMap xw;
    xw.insert(QStringLiteral("enabled"), m_data.xwaylandEnabled);
    xw.insert(QStringLiteral("scaleMode"), QString::fromLatin1(xwaylandScaleModeName(m_data.xwaylandScaleMode)));

    QVariantMap sess;
    sess.insert(QStringLiteral("lockCommand"), m_data.lockCommand);
    sess.insert(QStringLiteral("lockBeforeSleep"), m_data.lockBeforeSleep);
    sess.insert(QStringLiteral("idleLockTimeoutSec"), m_data.idleLockTimeoutSec);
    sess.insert(QStringLiteral("idleDpmsTimeoutSec"), m_data.idleDpmsTimeoutSec);

    QVariantMap fx;
    fx.insert(QStringLiteral("animationsEnabled"), m_data.effects.animationsEnabled);
    fx.insert(QStringLiteral("blurEnabled"), m_data.effects.blurEnabled);
    fx.insert(QStringLiteral("blurRadiusPx"), static_cast<int>(m_data.effects.blurRadiusPx));
    fx.insert(QStringLiteral("blurStrength"), static_cast<double>(m_data.effects.blurStrength));
    fx.insert(QStringLiteral("blurNoise"), static_cast<double>(m_data.effects.blurNoise));
    fx.insert(QStringLiteral("blurBrightness"), static_cast<double>(m_data.effects.blurBrightness));
    fx.insert(QStringLiteral("blurContrast"), static_cast<double>(m_data.effects.blurContrast));
    fx.insert(QStringLiteral("blurSaturation"), static_cast<double>(m_data.effects.blurSaturation));
    fx.insert(QStringLiteral("analyticShadows"), m_data.effects.analyticShadows);
    fx.insert(QStringLiteral("wobblyEnabled"), m_data.effects.wobblyEnabled);
    fx.insert(QStringLiteral("wobblyStiffness"), static_cast<double>(m_data.effects.wobblyStiffness));
    fx.insert(QStringLiteral("wobblyDrag"), static_cast<double>(m_data.effects.wobblyDrag));
    fx.insert(QStringLiteral("layoutTransitionMs"), static_cast<int>(m_data.effects.layoutTransitionMs));
    fx.insert(QStringLiteral("workspaceSwitchMs"), static_cast<int>(m_data.effects.workspaceSwitchMs));
    fx.insert(QStringLiteral("windowAnimMs"), static_cast<int>(m_data.effects.windowAnimMs));

    QVariantMap disp;
    disp.insert(QStringLiteral("vrr"), QString::fromLatin1(vrrModeName(m_data.vrrMode)));
    disp.insert(QStringLiteral("allowTearing"), m_data.allowTearing);
    disp.insert(QStringLiteral("hdr"), m_data.hdr);
    disp.insert(QStringLiteral("sdrBrightnessNits"), m_data.sdrBrightnessNits);

    QVariantMap a11y;
    a11y.insert(QStringLiteral("zoom"), static_cast<double>(m_data.accessibility.zoomFactor));
    a11y.insert(QStringLiteral("zoomStep"), static_cast<double>(m_data.accessibility.zoomStep));
    a11y.insert(QStringLiteral("zoomTracking"),
                QString::fromLatin1(zoomTrackingModeName(m_data.accessibility.trackingMode)));
    a11y.insert(QStringLiteral("followPointer"), m_data.accessibility.followPointer);
    a11y.insert(QStringLiteral("invertColors"), m_data.accessibility.invertColors);
    a11y.insert(QStringLiteral("grayscale"), m_data.accessibility.grayscale);
    a11y.insert(QStringLiteral("reducedMotion"), m_data.accessibility.reducedMotion);

    QVariantMap plug;
    plug.insert(QStringLiteral("enabled"), m_data.plugins.enabled);
    plug.insert(QStringLiteral("paths"), m_data.plugins.paths);
    plug.insert(QStringLiteral("disabled"), m_data.plugins.disabled);
    plug.insert(QStringLiteral("timeoutMs"), m_data.plugins.timeoutMs);
    plug.insert(QStringLiteral("memoryCapMiB"), m_data.plugins.memoryCapMiB);

    QVariantMap wsMap;
    wsMap.insert(QStringLiteral("mode"),
                 m_data.workspaces.mode == WorkspaceSwitchMode::PerOutput ? QStringLiteral("per-output")
                                                                          : QStringLiteral("global"));
    wsMap.insert(QStringLiteral("rows"), static_cast<int>(m_data.workspaces.rows));
    wsMap.insert(QStringLiteral("columns"), static_cast<int>(m_data.workspaces.columns));

    QVariantList outputsList;
    outputsList.reserve(static_cast<qsizetype>(m_data.outputs.size()));
    for (const OutputConfigEntry& o : m_data.outputs) {
        QVariantMap om;
        if (!o.name.isEmpty()) {
            om.insert(QStringLiteral("name"), o.name);
        }
        if (!o.make.isEmpty()) {
            om.insert(QStringLiteral("make"), o.make);
        }
        if (!o.model.isEmpty()) {
            om.insert(QStringLiteral("model"), o.model);
        }
        if (!o.serial.isEmpty()) {
            om.insert(QStringLiteral("serial"), o.serial);
        }
        if (o.enabled.has_value()) {
            om.insert(QStringLiteral("enabled"), *o.enabled);
        }
        if (o.width.has_value() && o.height.has_value()) {
            om.insert(QStringLiteral("width"), *o.width);
            om.insert(QStringLiteral("height"), *o.height);
        }
        if (o.refreshMilliHz.has_value()) {
            om.insert(QStringLiteral("refreshMilliHz"), *o.refreshMilliHz);
        }
        if (o.x.has_value() && o.y.has_value()) {
            om.insert(QStringLiteral("x"), *o.x);
            om.insert(QStringLiteral("y"), *o.y);
        }
        if (o.scale.has_value()) {
            om.insert(QStringLiteral("scale"), *o.scale);
        }
        if (o.transform.has_value()) {
            om.insert(QStringLiteral("transform"), outputTransformName(*o.transform));
        }
        if (o.hdr.has_value()) {
            om.insert(QStringLiteral("hdr"), *o.hdr);
        }
        if (o.sdrBrightnessNits.has_value()) {
            om.insert(QStringLiteral("sdrBrightnessNits"), *o.sdrBrightnessNits);
        }
        outputsList.append(om);
    }

    QVariantMap root;
    root.insert(QStringLiteral("configPath"), m_configPath);
    root.insert(QStringLiteral("usingDefaults"), m_usingDefaults);
    root.insert(QStringLiteral("lastError"), m_lastError);
    root.insert(QStringLiteral("accessibility"), a11y);
    root.insert(QStringLiteral("cursor"), cur);
    root.insert(QStringLiteral("decorations"), dec);
    root.insert(QStringLiteral("display"), disp);
    root.insert(QStringLiteral("outputs"), outputsList);
    root.insert(QStringLiteral("effects"), fx);
    root.insert(QStringLiteral("input"), inp);
    root.insert(QStringLiteral("plugins"), plug);
    root.insert(QStringLiteral("workspaces"), wsMap);
    root.insert(QStringLiteral("xwayland"), xw);
    root.insert(QStringLiteral("session"), sess);
    root.insert(QStringLiteral("bindCount"), static_cast<int>(m_data.binds.size() + m_cliBinds.size()));
    return root;
}

} // namespace Phosphor
