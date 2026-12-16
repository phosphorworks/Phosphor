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

namespace Phosphor {

Q_LOGGING_CATEGORY(lcPhosphorConfig, "phosphor.config", QtInfoMsg)

namespace {

[[nodiscard]] bool parseColorString(const QString& text, std::array<float, 4>& outPremul)
{
    const QColor c(text);
    if (!c.isValid()) {
        return false;
    }
    const float a = static_cast<float>(c.alphaF());
    outPremul = {
        static_cast<float>(c.redF()) * a,
        static_cast<float>(c.greenF()) * a,
        static_cast<float>(c.blueF()) * a,
        a,
    };
    return true;
}

[[nodiscard]] QString formatColorHex(const std::array<float, 4>& premul)
{
    const float a = std::clamp(premul[3], 0.0f, 1.0f);
    const float r = (a > 1e-4f) ? std::clamp(premul[0] / a, 0.0f, 1.0f) : 0.0f;
    const float g = (a > 1e-4f) ? std::clamp(premul[1] / a, 0.0f, 1.0f) : 0.0f;
    const float b = (a > 1e-4f) ? std::clamp(premul[2] / a, 0.0f, 1.0f) : 0.0f;
    QColor c;
    c.setRgbF(r, g, b, a);
    return c.name(QColor::HexArgb);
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
    if (decObj.contains(QLatin1String("titleBarHeight"))) {
        next.decorationStyle.titleBarHeight =
            std::clamp<std::int32_t>(decObj.value(QLatin1String("titleBarHeight")).toInt(28), 0, 128);
    }
    if (decObj.contains(QLatin1String("borderWidth"))) {
        next.decorationStyle.borderWidth =
            std::clamp<std::int32_t>(decObj.value(QLatin1String("borderWidth")).toInt(2), 0, 32);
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

    // 2. Input & keyboard.
    const QJsonObject inputObj = root.value(QLatin1String("input")).toObject();
    if (inputObj.contains(QLatin1String("focusPolicy"))) {
        FocusPolicy fp = FocusPolicy::Click;
        const QByteArray raw = inputObj.value(QLatin1String("focusPolicy")).toString().toUtf8();
        if (parseFocusPolicy(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), fp)) {
            next.focusPolicy = fp;
        }
    }
    if (inputObj.contains(QLatin1String("raiseOnClick"))) {
        next.raiseOnClick = inputObj.value(QLatin1String("raiseOnClick")).toBool(true);
    }
    if (inputObj.contains(QLatin1String("raiseOnFocus"))) {
        next.raiseOnFocus = inputObj.value(QLatin1String("raiseOnFocus")).toBool(false);
    }
    if (inputObj.contains(QLatin1String("xkbLayout"))) {
        next.keyboard.layout = inputObj.value(QLatin1String("xkbLayout")).toString().toStdString();
    }
    if (inputObj.contains(QLatin1String("xkbVariant"))) {
        next.keyboard.variant = inputObj.value(QLatin1String("xkbVariant")).toString().toStdString();
    }
    if (inputObj.contains(QLatin1String("xkbOptions"))) {
        next.keyboard.options = inputObj.value(QLatin1String("xkbOptions")).toString().toStdString();
    }
    if (inputObj.contains(QLatin1String("repeatRate"))) {
        next.keyboard.repeatRate =
            std::clamp<std::int32_t>(inputObj.value(QLatin1String("repeatRate")).toInt(25), 0, 200);
    }
    if (inputObj.contains(QLatin1String("repeatDelayMs"))) {
        next.keyboard.repeatDelayMs =
            std::clamp<std::int32_t>(inputObj.value(QLatin1String("repeatDelayMs")).toInt(600), 100, 5000);
    }

    // 3. User command binds.
    if (root.value(QLatin1String("binds")).isArray()) {
        const QJsonArray arr = root.value(QLatin1String("binds")).toArray();
        int idx = 0;
        for (const QJsonValue& val : arr) {
            if (!val.isObject()) {
                continue;
            }
            const QJsonObject obj = val.toObject();
            const std::string combo = obj.value(QLatin1String("combo")).toString().toStdString();
            std::uint32_t mods = 0;
            std::uint32_t keysym = 0;
            if (!parseKeyCombo(combo, mods, keysym)) {
                qCWarning(lcPhosphorConfig) << "Skipping invalid bind combo:" << QString::fromStdString(combo);
                continue;
            }
            std::vector<std::string> cmd;
            if (obj.value(QLatin1String("command")).isArray()) {
                for (const QJsonValue& cv : obj.value(QLatin1String("command")).toArray()) {
                    const std::string s = cv.toString().toStdString();
                    if (!s.empty()) {
                        cmd.push_back(s);
                    }
                }
            } else if (obj.value(QLatin1String("command")).isString()) {
                const QStringList parts = QProcess::splitCommand(obj.value(QLatin1String("command")).toString());
                for (const QString& p : parts) {
                    if (!p.isEmpty()) {
                        cmd.push_back(p.toStdString());
                    }
                }
            }
            if (cmd.empty()) {
                continue;
            }
            ConfigBindEntry entry;
            entry.id = obj.value(QLatin1String("id")).toString().toStdString();
            if (entry.id.empty()) {
                entry.id = "config-bind-" + std::to_string(idx);
            }
            entry.combo = combo;
            entry.mods = mods;
            entry.keysym = keysym;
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

void PhosphorConfigManager::applyTo(Compositor& compositor, XwaylandManager* xwayland, SessionManager* session) const
{
    compositor.setDecorationMode(m_data.decorationMode);
    compositor.setDecorationStyle(m_data.decorationStyle);
    compositor.setEffectsConfig(m_data.effects);
    compositor.setWorkspaceGridConfig(m_data.workspaces);
    compositor.setVrrMode(m_data.vrrMode);
    compositor.setAllowTearing(m_data.allowTearing);
    compositor.setGlobalSdrBrightness(static_cast<float>(m_data.sdrBrightnessNits));
    compositor.setGlobalHdr(m_data.hdr);
    AccessibilityState nextAccessibility = m_data.accessibility;
    nextAccessibility.centerX = compositor.accessibilityState().centerX;
    nextAccessibility.centerY = compositor.accessibilityState().centerY;
    compositor.setAccessibilityState(nextAccessibility);

    compositor.input().setFocusPolicy(m_data.focusPolicy);
    compositor.input().setRaiseOnClick(m_data.raiseOnClick);
    compositor.input().setRaiseOnFocus(m_data.raiseOnFocus);

    const KeyboardConfig& currentKb = compositor.input().keyboardConfig();
    if (currentKb.layout != m_data.keyboard.layout || currentKb.variant != m_data.keyboard.variant
        || currentKb.options != m_data.keyboard.options) {
        if (!compositor.setKeyboardConfig(m_data.keyboard)) {
            qCWarning(lcPhosphorConfig) << "Failed to apply XKB keyboard config from config file";
        }
    } else {
        compositor.setKeyboardRepeat(m_data.keyboard.repeatRate, m_data.keyboard.repeatDelayMs);
    }

    compositor.input().clearUserCommandBinds();
    for (const ConfigBindEntry& b : m_cliBinds) {
        compositor.input().addUserCommandBind(b.id, b.mods, b.keysym, b.command);
    }
    for (const ConfigBindEntry& b : m_data.binds) {
        compositor.input().addUserCommandBind(b.id, b.mods, b.keysym, b.command);
    }

    if (xwayland) {
        xwayland->setScaleMode(m_data.xwaylandScaleMode);
    }
    if (session) {
        session->setLockCommand(m_data.lockCommand);
        session->setLockBeforeSleep(m_data.lockBeforeSleep);
    }
}

QVariantMap PhosphorConfigManager::toVariantMap() const
{
    QVariantList radiiList;
    for (std::uint16_t r : m_data.decorationStyle.cornerRadii) {
        radiiList.append(static_cast<int>(r));
    }

    QVariantMap dec;
    dec.insert(QStringLiteral("mode"), QString::fromLatin1(decorationModeName(m_data.decorationMode)));
    dec.insert(QStringLiteral("enabled"), m_data.decorationStyle.enabled);
    dec.insert(QStringLiteral("titleBarHeight"), m_data.decorationStyle.titleBarHeight);
    dec.insert(QStringLiteral("borderWidth"), m_data.decorationStyle.borderWidth);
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
    dec.insert(QStringLiteral("loadedSurfacePacks"), m_loadedSurfacePacks);

    QVariantMap inp;
    inp.insert(QStringLiteral("focusPolicy"), focusPolicyName(m_data.focusPolicy));
    inp.insert(QStringLiteral("raiseOnClick"), m_data.raiseOnClick);
    inp.insert(QStringLiteral("raiseOnFocus"), m_data.raiseOnFocus);
    inp.insert(QStringLiteral("repeatRate"), m_data.keyboard.repeatRate);
    inp.insert(QStringLiteral("repeatDelayMs"), m_data.keyboard.repeatDelayMs);
    inp.insert(QStringLiteral("xkbLayout"), QString::fromStdString(m_data.keyboard.layout));
    inp.insert(QStringLiteral("xkbVariant"), QString::fromStdString(m_data.keyboard.variant));
    inp.insert(QStringLiteral("xkbOptions"), QString::fromStdString(m_data.keyboard.options));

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

    QVariantMap root;
    root.insert(QStringLiteral("configPath"), m_configPath);
    root.insert(QStringLiteral("usingDefaults"), m_usingDefaults);
    root.insert(QStringLiteral("lastError"), m_lastError);
    root.insert(QStringLiteral("accessibility"), a11y);
    root.insert(QStringLiteral("decorations"), dec);
    root.insert(QStringLiteral("display"), disp);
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
