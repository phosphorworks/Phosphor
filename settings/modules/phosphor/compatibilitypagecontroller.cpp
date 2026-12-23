// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "compatibilitypagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"
#include "startuppagecontroller.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QUrl>
#include <QVariantMap>

#include <cmath>

namespace Phosphor::ControlModule {

namespace {

QString normalizeLocalPath(const QString& input)
{
    const QString trimmed = input.trimmed();
    if (trimmed.startsWith(QLatin1String("file://"))) {
        return QUrl(trimmed).toLocalFile();
    }
    return trimmed;
}

bool isValidSwipeActionStr(const QString& raw)
{
    const QString s = raw.trimmed().toLower();
    return s == QLatin1String("none") || s == QLatin1String("off") || s == QLatin1String("workspace-switch")
        || s == QLatin1String("workspace_switch") || s == QLatin1String("workspace") || s == QLatin1String("overview")
        || s == QLatin1String("scrolling-pan") || s == QLatin1String("scrolling_pan") || s == QLatin1String("pan");
}

bool isValidHotCornerActionStr(const QString& raw)
{
    const QString s = raw.trimmed().toLower();
    return s == QLatin1String("none") || s == QLatin1String("off") || s == QLatin1String("overview")
        || s == QLatin1String("workspace-next") || s == QLatin1String("workspace_next")
        || s == QLatin1String("workspace-prev") || s == QLatin1String("workspace_prev") || s == QLatin1String("lock")
        || s == QLatin1String("close");
}

void validateJsonObjectOffline(const QJsonObject& root, QVariantList& errors, QVariantList& warnings)
{
    auto addDiag = [](QVariantList& list, const QString& path, const QString& severity, const QString& message) {
        QVariantMap d;
        d.insert(QStringLiteral("path"), path);
        d.insert(QStringLiteral("severity"), severity);
        d.insert(QStringLiteral("message"), message);
        list.append(d);
    };

    const QStringList knownKeys{
        QStringLiteral("appearance"),      QStringLiteral("decorations"),
        QStringLiteral("windows"),         QStringLiteral("input"),
        QStringLiteral("cursor"),          QStringLiteral("binds"),
        QStringLiteral("switches"),        QStringLiteral("gestures"),
        QStringLiteral("xwayland"),        QStringLiteral("session"),
        QStringLiteral("startup"),         QStringLiteral("privacy"),
        QStringLiteral("render"),          QStringLiteral("effects"),
        QStringLiteral("display"),         QStringLiteral("outputs"),
        QStringLiteral("displayProfiles"), QStringLiteral("activeDisplayProfile"),
        QStringLiteral("accessibility"),   QStringLiteral("plugins"),
        QStringLiteral("workspaces"),      QStringLiteral("configWatchReload"),
    };
    for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
        if (!knownKeys.contains(it.key())) {
            addDiag(warnings, it.key(), QStringLiteral("warning"),
                    QCoreApplication::translate("phosphor", "Unknown top-level configuration section."));
        }
    }

    const QStringList objectSections{
        QStringLiteral("appearance"), QStringLiteral("decorations"),   QStringLiteral("windows"),
        QStringLiteral("input"),      QStringLiteral("cursor"),        QStringLiteral("gestures"),
        QStringLiteral("xwayland"),   QStringLiteral("session"),       QStringLiteral("startup"),
        QStringLiteral("privacy"),    QStringLiteral("render"),        QStringLiteral("effects"),
        QStringLiteral("display"),    QStringLiteral("accessibility"), QStringLiteral("plugins"),
        QStringLiteral("workspaces"),
    };
    for (const QString& key : objectSections) {
        if (root.contains(key) && !root.value(key).isObject()) {
            addDiag(errors, key, QStringLiteral("error"),
                    QCoreApplication::translate("phosphor", "Expected a JSON object."));
        }
    }
    const QStringList arraySections{QStringLiteral("binds"), QStringLiteral("switches"), QStringLiteral("outputs"),
                                    QStringLiteral("displayProfiles")};
    for (const QString& key : arraySections) {
        if (root.contains(key) && !root.value(key).isArray()) {
            addDiag(errors, key, QStringLiteral("error"),
                    QCoreApplication::translate("phosphor", "Expected a JSON array."));
        }
    }
    if (root.contains(QLatin1String("activeDisplayProfile"))
        && !root.value(QLatin1String("activeDisplayProfile")).isString()) {
        addDiag(errors, QStringLiteral("activeDisplayProfile"), QStringLiteral("error"),
                QCoreApplication::translate("phosphor", "Expected a string value."));
    }
    if (root.contains(QLatin1String("configWatchReload")) && !root.value(QLatin1String("configWatchReload")).isBool()) {
        addDiag(errors, QStringLiteral("configWatchReload"), QStringLiteral("error"),
                QCoreApplication::translate("phosphor", "Expected a boolean value."));
    }

    if (root.value(QLatin1String("gestures")).isObject()) {
        const QJsonObject gObj = root.value(QLatin1String("gestures")).toObject();
        for (const QLatin1String key : {QLatin1String("swipe3Horizontal"), QLatin1String("swipe3Vertical"),
                                        QLatin1String("swipe4Horizontal"), QLatin1String("swipe4Vertical")}) {
            if (gObj.contains(key)) {
                const QJsonValue v = gObj.value(key);
                if (!v.isString() || !isValidSwipeActionStr(v.toString())) {
                    addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Invalid swipe gesture action."));
                }
            }
        }
        for (const QLatin1String key : {QLatin1String("swipeDistancePx"), QLatin1String("dndEdgeDelayMs"),
                                        QLatin1String("hotCornerDelayMs"), QLatin1String("hotCornerBarrierPx")}) {
            if (gObj.contains(key)) {
                const QJsonValue v = gObj.value(key);
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Expected a finite number."));
                }
            }
        }
        for (const QLatin1String key : {QLatin1String("invertHorizontal"), QLatin1String("invertVertical"),
                                        QLatin1String("dndEdgeWorkspaceSwitch")}) {
            if (gObj.contains(key) && !gObj.value(key).isBool()) {
                addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected a boolean value."));
            }
        }
        if (gObj.contains(QLatin1String("hotCorners"))) {
            const QJsonValue hcVal = gObj.value(QLatin1String("hotCorners"));
            if (!hcVal.isObject()) {
                addDiag(errors, QStringLiteral("gestures.hotCorners"), QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected a JSON object."));
            } else {
                const QJsonObject hcObj = hcVal.toObject();
                for (const QLatin1String key : {QLatin1String("topLeft"), QLatin1String("topRight"),
                                                QLatin1String("bottomLeft"), QLatin1String("bottomRight")}) {
                    if (hcObj.contains(key)) {
                        const QJsonValue v = hcObj.value(key);
                        if (!v.isString() || !isValidHotCornerActionStr(v.toString())) {
                            addDiag(errors, QStringLiteral("gestures.hotCorners.") + key, QStringLiteral("error"),
                                    QCoreApplication::translate("phosphor", "Invalid hot-corner action."));
                        }
                    }
                }
            }
        } else {
            for (const QLatin1String key : {QLatin1String("topLeft"), QLatin1String("topRight"),
                                            QLatin1String("bottomLeft"), QLatin1String("bottomRight")}) {
                if (gObj.contains(key)) {
                    const QJsonValue v = gObj.value(key);
                    if (!v.isString() || !isValidHotCornerActionStr(v.toString())) {
                        addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Invalid hot-corner action."));
                    }
                }
            }
        }
        if (gObj.contains(QLatin1String("screenEdges"))) {
            const QJsonValue seVal = gObj.value(QLatin1String("screenEdges"));
            if (!seVal.isObject()) {
                addDiag(errors, QStringLiteral("gestures.screenEdges"), QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected a JSON object."));
            } else {
                const QJsonObject seObj = seVal.toObject();
                for (const QLatin1String key :
                     {QLatin1String("top"), QLatin1String("bottom"), QLatin1String("left"), QLatin1String("right"),
                      QLatin1String("edgeTop"), QLatin1String("edgeBottom"), QLatin1String("edgeLeft"),
                      QLatin1String("edgeRight")}) {
                    if (seObj.contains(key)) {
                        const QJsonValue v = seObj.value(key);
                        if (!v.isString() || !isValidHotCornerActionStr(v.toString())) {
                            addDiag(errors, QStringLiteral("gestures.screenEdges.") + key, QStringLiteral("error"),
                                    QCoreApplication::translate("phosphor", "Invalid screen-edge action."));
                        }
                    }
                }
            }
        } else {
            for (const QLatin1String key : {QLatin1String("edgeTop"), QLatin1String("edgeBottom"),
                                            QLatin1String("edgeLeft"), QLatin1String("edgeRight")}) {
                if (gObj.contains(key)) {
                    const QJsonValue v = gObj.value(key);
                    if (!v.isString() || !isValidHotCornerActionStr(v.toString())) {
                        addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Invalid screen-edge action."));
                    }
                }
            }
        }
    }

    if (root.value(QLatin1String("appearance")).isObject()) {
        const QJsonObject aObj = root.value(QLatin1String("appearance")).toObject();
        for (const QLatin1String key :
             {QLatin1String("interfaceFont"), QLatin1String("fixedWidthFont"), QLatin1String("iconTheme")}) {
            if (aObj.contains(key)) {
                const QJsonValue v = aObj.value(key);
                // An empty font is the bundled one. An icon theme needs a name.
                const bool mayBeEmpty = key != QLatin1String("iconTheme");
                if (!v.isString() || (!mayBeEmpty && v.toString().trimmed().isEmpty())
                    || v.toString().trimmed().size() > 128) {
                    addDiag(errors, QStringLiteral("appearance.") + key, QStringLiteral("error"),
                            QCoreApplication::translate(
                                "phosphor", "Expected a string of 1 to 128 characters. A font can be empty."));
                }
            }
        }
        for (const QLatin1String key : {QLatin1String("interfaceFontSize"), QLatin1String("fixedWidthFontSize")}) {
            if (aObj.contains(key)) {
                const QJsonValue v = aObj.value(key);
                if (!v.isDouble() || !std::isfinite(v.toDouble()) || v.toDouble() < 6.0 || v.toDouble() > 36.0) {
                    addDiag(errors, QStringLiteral("appearance.") + key, QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Expected a font size in [6, 36] pt."));
                }
            }
        }
        if (aObj.contains(QLatin1String("subpixelRendering"))) {
            const QString s = aObj.value(QLatin1String("subpixelRendering")).toString().trimmed().toLower();
            if (!aObj.value(QLatin1String("subpixelRendering")).isString()
                || (s != QLatin1String("rgb") && s != QLatin1String("bgr") && s != QLatin1String("grayscale")
                    && s != QLatin1String("gray") && s != QLatin1String("off") && s != QLatin1String("none"))) {
                addDiag(errors, QStringLiteral("appearance.subpixelRendering"), QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected rgb, bgr, grayscale, or off."));
            }
        }
        if (aObj.contains(QLatin1String("fontHinting"))) {
            const QString s = aObj.value(QLatin1String("fontHinting")).toString().trimmed().toLower();
            if (!aObj.value(QLatin1String("fontHinting")).isString()
                || (s != QLatin1String("none") && s != QLatin1String("off") && s != QLatin1String("slight")
                    && s != QLatin1String("medium") && s != QLatin1String("full"))) {
                addDiag(errors, QStringLiteral("appearance.fontHinting"), QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected none, slight, medium, or full."));
            }
        }
        if (aObj.contains(QLatin1String("portalColorScheme"))) {
            const QString s = aObj.value(QLatin1String("portalColorScheme")).toString().trimmed().toLower();
            if (!aObj.value(QLatin1String("portalColorScheme")).isString()
                || (s != QLatin1String("follow") && s != QLatin1String("auto") && s != QLatin1String("default")
                    && s != QLatin1String("dark") && s != QLatin1String("prefer-dark") && s != QLatin1String("light")
                    && s != QLatin1String("prefer-light"))) {
                addDiag(errors, QStringLiteral("appearance.portalColorScheme"), QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected follow, dark, or light."));
            }
        }
    }

    if (root.value(QLatin1String("startup")).isObject()) {
        const QJsonObject stObj = root.value(QLatin1String("startup")).toObject();
        auto checkCmdList = [&](const QString& key) {
            if (!stObj.contains(key)) {
                return;
            }
            const QJsonValue v = stObj.value(key);
            if (!v.isArray()) {
                addDiag(errors, QStringLiteral("startup.") + key, QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected an array of commands."));
                return;
            }
            const QJsonArray arr = v.toArray();
            for (int i = 0; i < arr.size(); ++i) {
                const QString itemPath = QStringLiteral("startup.%1[%2]").arg(key).arg(i);
                const QJsonValue item = arr.at(i);
                if (item.isString()) {
                    if (QProcess::splitCommand(item.toString()).isEmpty()) {
                        addDiag(errors, itemPath, QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Command entry must not be empty."));
                    }
                } else if (item.isArray()) {
                    bool hasTok = false;
                    for (const QJsonValue& tok : item.toArray()) {
                        if (!tok.isString()) {
                            addDiag(errors, itemPath, QStringLiteral("error"),
                                    QCoreApplication::translate("phosphor", "Command array elements must be strings."));
                            hasTok = true;
                            break;
                        }
                        if (!tok.toString().isEmpty()) {
                            hasTok = true;
                        }
                    }
                    if (!hasTok) {
                        addDiag(errors, itemPath, QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Command entry must not be empty."));
                    }
                } else {
                    addDiag(errors, itemPath, QStringLiteral("error"),
                            QCoreApplication::translate("phosphor",
                                                        "Command entry must be a string or an array of strings."));
                }
            }
        };
        checkCmdList(QStringLiteral("execOnce"));
        checkCmdList(QStringLiteral("exec_once"));
        checkCmdList(QStringLiteral("execOnReload"));
        checkCmdList(QStringLiteral("exec"));
        if (stObj.contains(QLatin1String("xdgAutostart")) && !stObj.value(QLatin1String("xdgAutostart")).isBool()) {
            addDiag(errors, QStringLiteral("startup.xdgAutostart"), QStringLiteral("error"),
                    QCoreApplication::translate("phosphor", "Expected a boolean value."));
        }
        const QString envKey = stObj.contains(QLatin1String("environment"))
            ? QStringLiteral("environment")
            : (stObj.contains(QLatin1String("env")) ? QStringLiteral("env") : QString());
        if (!envKey.isEmpty()) {
            const QJsonValue envVal = stObj.value(envKey);
            if (!envVal.isObject()) {
                addDiag(errors, QStringLiteral("startup.") + envKey, QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected an object of KEY -> value strings."));
            } else {
                const QJsonObject envObj = envVal.toObject();
                for (auto it = envObj.constBegin(); it != envObj.constEnd(); ++it) {
                    const QString path = QStringLiteral("startup.%1.%2").arg(envKey, it.key());
                    if (!StartupPageController::isValidEnvVarName(it.key().trimmed())) {
                        addDiag(
                            errors, path, QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Invalid or reserved environment variable name."));
                    }
                    if (!it.value().isString()) {
                        addDiag(errors, path, QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Environment value must be a string."));
                    } else if (it.value().toString().contains(QChar(u'\0'))) {
                        addDiag(
                            errors, path, QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Environment value must not contain NUL bytes."));
                    }
                }
            }
        }
    }

    if (root.value(QLatin1String("privacy")).isObject()) {
        const QJsonObject privObj = root.value(QLatin1String("privacy")).toObject();
        const QString blkKey = privObj.contains(QLatin1String("screencastBlockAppIds"))
            ? QStringLiteral("screencastBlockAppIds")
            : (privObj.contains(QLatin1String("blockOutFromScreencast")) ? QStringLiteral("blockOutFromScreencast")
                                                                         : QString());
        if (!blkKey.isEmpty()) {
            const QJsonValue blkVal = privObj.value(blkKey);
            if (!blkVal.isArray()) {
                addDiag(errors, QStringLiteral("privacy.") + blkKey, QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected an array of application ID strings."));
            } else {
                const QJsonArray arr = blkVal.toArray();
                for (int i = 0; i < arr.size(); ++i) {
                    const QString itemPath = QStringLiteral("privacy.%1[%2]").arg(blkKey).arg(i);
                    const QJsonValue item = arr.at(i);
                    if (!item.isString()) {
                        addDiag(errors, itemPath, QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Expected a string app ID."));
                    } else {
                        const QString trimmed = item.toString().trimmed();
                        if (trimmed.isEmpty() || trimmed.size() > 128) {
                            addDiag(
                                errors, itemPath, QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Application ID must be 1 to 128 characters."));
                        }
                    }
                }
            }
        }
    }

    if (root.value(QLatin1String("render")).isObject()) {
        const QJsonObject rObj = root.value(QLatin1String("render")).toObject();
        if (rObj.contains(QLatin1String("primaryGpu")) && !rObj.value(QLatin1String("primaryGpu")).isString()) {
            addDiag(errors, QStringLiteral("render.primaryGpu"), QStringLiteral("error"),
                    QCoreApplication::translate("phosphor", "Expected a DRM device path string."));
        }
        for (const QLatin1String key :
             {QLatin1String("directScanout"), QLatin1String("explicitSync"), QLatin1String("vfrIdle")}) {
            if (rObj.contains(key) && !rObj.value(key).isBool()) {
                addDiag(errors, QStringLiteral("render.") + key, QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected a boolean value."));
            }
        }
    }

    if (root.value(QLatin1String("windows")).isObject()) {
        const QJsonObject wObj = root.value(QLatin1String("windows")).toObject();
        auto isValidTitlebarAction = [](const QString& raw) {
            const QString s = raw.trimmed().toLower();
            return s == QLatin1String("none") || s == QLatin1String("off") || s == QLatin1String("maximize")
                || s == QLatin1String("shade") || s == QLatin1String("minimize") || s == QLatin1String("close")
                || s == QLatin1String("pin") || s == QLatin1String("sticky") || s == QLatin1String("lower")
                || s == QLatin1String("fullscreen") || s == QLatin1String("toggle-fullscreen");
        };
        auto isValidPlacement = [](const QString& raw) {
            const QString s = raw.trimmed().toLower();
            return s == QLatin1String("cascade") || s == QLatin1String("cascading") || s == QLatin1String("smart")
                || s == QLatin1String("minimal-overlap") || s == QLatin1String("centered")
                || s == QLatin1String("center") || s == QLatin1String("under-cursor")
                || s == QLatin1String("under_cursor") || s == QLatin1String("cursor");
        };
        for (const QLatin1String key : {QLatin1String("titlebarDoubleClick"), QLatin1String("titlebarMiddleClick"),
                                        QLatin1String("titlebarWheelUp"), QLatin1String("titlebarWheelDown")}) {
            if (wObj.contains(key)) {
                const QJsonValue v = wObj.value(key);
                if (!v.isString() || !isValidTitlebarAction(v.toString())) {
                    addDiag(errors, QStringLiteral("windows.") + key, QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Invalid titlebar action."));
                }
            }
        }
        if (wObj.contains(QLatin1String("floatingPlacement"))) {
            const QJsonValue v = wObj.value(QLatin1String("floatingPlacement"));
            if (!v.isString() || !isValidPlacement(v.toString())) {
                addDiag(errors, QStringLiteral("windows.floatingPlacement"), QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Invalid floating window placement policy."));
            }
        }
        for (const QLatin1String key : {QLatin1String("resizeBorderPx"), QLatin1String("snapResistancePx"),
                                        QLatin1String("inactiveDimStrength"), QLatin1String("inactiveDimDurationMs")}) {
            if (wObj.contains(key)) {
                const QJsonValue v = wObj.value(key);
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    addDiag(errors, QStringLiteral("windows.") + key, QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Expected a finite number."));
                }
            }
        }
    }

    if (root.value(QLatin1String("decorations")).isObject()) {
        const QJsonObject dObj = root.value(QLatin1String("decorations")).toObject();
        auto isValidBtn = [](const QString& raw) {
            const QString s = raw.trimmed().toLower();
            return s == QLatin1String("minimize") || s == QLatin1String("min") || s == QLatin1String("maximize")
                || s == QLatin1String("max") || s == QLatin1String("close") || s == QLatin1String("pin")
                || s == QLatin1String("sticky") || s == QLatin1String("keep-above") || s == QLatin1String("shade");
        };
        for (const QLatin1String key : {QLatin1String("leftButtons"), QLatin1String("rightButtons")}) {
            if (dObj.contains(key)) {
                const QJsonValue v = dObj.value(key);
                if (!v.isArray()) {
                    addDiag(errors, QStringLiteral("decorations.") + key, QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Expected an array of titlebar button names."));
                } else {
                    const QJsonArray arr = v.toArray();
                    for (int i = 0; i < arr.size(); ++i) {
                        const QJsonValue item = arr.at(i);
                        if (!item.isString() || !isValidBtn(item.toString())) {
                            addDiag(errors, QStringLiteral("decorations.%1[%2]").arg(key).arg(i),
                                    QStringLiteral("error"),
                                    QCoreApplication::translate("phosphor", "Invalid titlebar button name."));
                        }
                    }
                }
            }
        }
        if (dObj.contains(QLatin1String("decorationTheme"))
            && !dObj.value(QLatin1String("decorationTheme")).isString()) {
            addDiag(errors, QStringLiteral("decorations.decorationTheme"), QStringLiteral("error"),
                    QCoreApplication::translate("phosphor", "Expected a decoration theme identifier string."));
        }
        if (dObj.contains(QLatin1String("themeFollowsPalette"))
            && !dObj.value(QLatin1String("themeFollowsPalette")).isBool()) {
            addDiag(errors, QStringLiteral("decorations.themeFollowsPalette"), QStringLiteral("error"),
                    QCoreApplication::translate("phosphor", "Expected a boolean value."));
        }
        if (dObj.contains(QLatin1String("themeSearchPaths"))) {
            const QJsonValue v = dObj.value(QLatin1String("themeSearchPaths"));
            if (!v.isArray()) {
                addDiag(errors, QStringLiteral("decorations.themeSearchPaths"), QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected an array of directory paths."));
            } else {
                const QJsonArray arr = v.toArray();
                for (int i = 0; i < arr.size(); ++i) {
                    if (!arr.at(i).isString()) {
                        addDiag(errors, QStringLiteral("decorations.themeSearchPaths[%1]").arg(i),
                                QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Expected a directory path string."));
                    }
                }
            }
        }
    }

    if (root.value(QLatin1String("display")).isObject()) {
        const QJsonObject dispObj = root.value(QLatin1String("display")).toObject();
        if (dispObj.contains(QLatin1String("newOutputFallback"))) {
            const QJsonValue fbVal = dispObj.value(QLatin1String("newOutputFallback"));
            if (!fbVal.isObject()) {
                addDiag(errors, QStringLiteral("display.newOutputFallback"), QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected a JSON object."));
            } else {
                const QJsonObject fbObj = fbVal.toObject();
                if (fbObj.contains(QLatin1String("placement"))) {
                    const QJsonValue pv = fbObj.value(QLatin1String("placement"));
                    const QString pl = pv.toString().trimmed().toLower();
                    if (!pv.isString()
                        || (pl != QLatin1String("right") && pl != QLatin1String("left") && pl != QLatin1String("above")
                            && pl != QLatin1String("below") && pl != QLatin1String("mirror-primary"))) {
                        addDiag(errors, QStringLiteral("display.newOutputFallback.placement"), QStringLiteral("error"),
                                QCoreApplication::translate("phosphor",
                                                            "Expected right, left, above, below, or mirror-primary."));
                    }
                }
                if (fbObj.contains(QLatin1String("scale"))) {
                    const QJsonValue sv = fbObj.value(QLatin1String("scale"));
                    if (!sv.isDouble() || !std::isfinite(sv.toDouble()) || sv.toDouble() < 0.1
                        || sv.toDouble() > 16.0) {
                        addDiag(
                            errors, QStringLiteral("display.newOutputFallback.scale"), QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Expected a finite scale factor in [0.1, 16.0]."));
                    }
                }
                if (fbObj.contains(QLatin1String("transform"))) {
                    const QJsonValue tv = fbObj.value(QLatin1String("transform"));
                    bool validTr = false;
                    if (tv.isDouble()) {
                        const double d = tv.toDouble();
                        if (std::isfinite(d) && d >= -0.5 && d <= 7.5) {
                            const int n = static_cast<int>(std::lround(d));
                            validTr = (n >= 0 && n <= 7);
                        }
                    } else if (tv.isString()) {
                        const QString lowered = tv.toString().trimmed().toLower();
                        bool okNum = false;
                        const int n = lowered.toInt(&okNum);
                        validTr = (okNum && n >= 0 && n <= 7) || lowered == QLatin1String("normal")
                            || lowered == QLatin1String("90") || lowered == QLatin1String("180")
                            || lowered == QLatin1String("270") || lowered == QLatin1String("flipped")
                            || lowered == QLatin1String("flipped-90") || lowered == QLatin1String("flipped-180")
                            || lowered == QLatin1String("flipped-270");
                    }
                    if (!validTr) {
                        addDiag(errors, QStringLiteral("display.newOutputFallback.transform"), QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Invalid output transform."));
                    }
                }
                if (fbObj.contains(QLatin1String("vrr"))) {
                    const QJsonValue vv = fbObj.value(QLatin1String("vrr"));
                    const QString vs = vv.toString().trimmed().toLower();
                    if (!vv.isString()
                        || (vs != QLatin1String("off") && vs != QLatin1String("fullscreen") && vs != QLatin1String("on")
                            && vs != QLatin1String("on-demand") && vs != QLatin1String("ondemand")
                            && vs != QLatin1String("on_demand"))) {
                        addDiag(errors, QStringLiteral("display.newOutputFallback.vrr"), QStringLiteral("error"),
                                QCoreApplication::translate("phosphor", "Invalid VRR mode."));
                    }
                }
                if (fbObj.contains(QLatin1String("hdr")) && !fbObj.value(QLatin1String("hdr")).isBool()) {
                    addDiag(errors, QStringLiteral("display.newOutputFallback.hdr"), QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Expected a boolean value."));
                }
            }
        }
    }

    if (root.value(QLatin1String("displayProfiles")).isArray()) {
        const QJsonArray profArr = root.value(QLatin1String("displayProfiles")).toArray();
        for (int i = 0; i < profArr.size(); ++i) {
            const QString pPath = QStringLiteral("displayProfiles[%1]").arg(i);
            const QJsonValue pv = profArr.at(i);
            if (!pv.isObject()) {
                addDiag(errors, pPath, QStringLiteral("error"),
                        QCoreApplication::translate("phosphor", "Expected a JSON object."));
                continue;
            }
            const QJsonObject pObj = pv.toObject();
            const QJsonValue nv = pObj.value(QLatin1String("name"));
            if (!nv.isString() || nv.toString().trimmed().isEmpty() || nv.toString().trimmed().size() > 64) {
                addDiag(errors, pPath + QStringLiteral(".name"), QStringLiteral("error"),
                        QCoreApplication::translate("phosphor",
                                                    "Profile name must be a non-empty string up to 64 characters."));
            }
            if (pObj.contains(QLatin1String("outputs"))) {
                const QJsonValue ov = pObj.value(QLatin1String("outputs"));
                if (!ov.isArray()) {
                    addDiag(errors, pPath + QStringLiteral(".outputs"), QStringLiteral("error"),
                            QCoreApplication::translate("phosphor", "Expected an array of output objects."));
                } else {
                    const QJsonArray oArr = ov.toArray();
                    for (int j = 0; j < oArr.size(); ++j) {
                        if (!oArr.at(j).isObject()) {
                            addDiag(errors, QStringLiteral("%1.outputs[%2]").arg(pPath).arg(j), QStringLiteral("error"),
                                    QCoreApplication::translate("phosphor", "Expected a JSON object."));
                        }
                    }
                }
            }
        }
    }
}

} // namespace

CompatibilityPageController::CompatibilityPageController(const QString& id, PhosphorConfigStore* store,
                                                         PhosphorIpcBridge* ipc, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    State initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

QString CompatibilityPageController::primaryGpu() const
{
    return m_staged.primaryGpu;
}

void CompatibilityPageController::setPrimaryGpu(const QString& value)
{
    const QString trimmed = value.trimmed();
    if (m_staged.primaryGpu == trimmed) {
        return;
    }
    m_staged.primaryGpu = trimmed;
    updateDirty();
    Q_EMIT gpuOptionsChanged();
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::directScanout() const noexcept
{
    return m_staged.directScanout;
}

void CompatibilityPageController::setDirectScanout(bool value)
{
    if (m_staged.directScanout == value) {
        return;
    }
    m_staged.directScanout = value;
    updateDirty();
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::explicitSync() const noexcept
{
    return m_staged.explicitSync;
}

void CompatibilityPageController::setExplicitSync(bool value)
{
    if (m_staged.explicitSync == value) {
        return;
    }
    m_staged.explicitSync = value;
    updateDirty();
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::vfrIdle() const noexcept
{
    return m_staged.vfrIdle;
}

void CompatibilityPageController::setVfrIdle(bool value)
{
    if (m_staged.vfrIdle == value) {
        return;
    }
    m_staged.vfrIdle = value;
    updateDirty();
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::configWatchReload() const noexcept
{
    return m_staged.configWatchReload;
}

void CompatibilityPageController::setConfigWatchReload(bool value)
{
    if (m_staged.configWatchReload == value) {
        return;
    }
    m_staged.configWatchReload = value;
    updateDirty();
    Q_EMIT stateChanged();
}

QString CompatibilityPageController::configPath() const
{
    return m_store ? m_store->configPath() : QString();
}

QVariantList CompatibilityPageController::gpuOptions() const
{
    QVariantList out;
    auto addOpt = [&](const QString& text, const QString& value) {
        QVariantMap m;
        m.insert(QStringLiteral("text"), text);
        m.insert(QStringLiteral("value"), value);
        out.append(m);
    };
    addOpt(QCoreApplication::translate("phosphor", "Automatic"), QString());

    const QDir driDir(QStringLiteral("/dev/dri"));
    if (driDir.exists()) {
        const QStringList nodes = driDir.entryList(QStringList{QStringLiteral("card*"), QStringLiteral("renderD*")},
                                                   QDir::System, QDir::Name);
        for (const QString& node : nodes) {
            const QString fullPath = driDir.filePath(node);
            addOpt(fullPath, fullPath);
        }
    }
    if (!m_staged.primaryGpu.isEmpty()) {
        bool present = false;
        for (const QVariant& item : out) {
            if (item.toMap().value(QLatin1String("value")).toString() == m_staged.primaryGpu) {
                present = true;
                break;
            }
        }
        if (!present) {
            addOpt(m_staged.primaryGpu, m_staged.primaryGpu);
        }
    }
    return out;
}

bool CompatibilityPageController::validationValid() const noexcept
{
    return m_validationValid;
}

QString CompatibilityPageController::validationSummary() const
{
    return m_validationSummary;
}

QVariantList CompatibilityPageController::validationDiagnostics() const
{
    return m_validationDiagnostics;
}

void CompatibilityPageController::validateConfig()
{
    const quint64 gen = ++m_validateGen;
    if (m_ipc && m_ipc->isConnected()) {
        const QPointer<CompatibilityPageController> guard(this);
        QJsonArray params;
        if (m_store && !m_store->configPath().isEmpty()) {
            params.append(m_store->configPath());
        }
        m_ipc->call(QStringLiteral("config"), QStringLiteral("validate"), params,
                    [guard, gen](const PhosphorIpc::IpcReply& reply) {
                        if (!guard || gen != guard->m_validateGen) {
                            return;
                        }
                        if (reply.isError() || !reply.result.isObject()) {
                            QVariantMap err;
                            err.insert(QStringLiteral("path"), QStringLiteral("$"));
                            err.insert(QStringLiteral("severity"), QStringLiteral("error"));
                            err.insert(QStringLiteral("message"), reply.errorMessage);
                            guard->applyValidationResult(false, QVariantList{err}, {});
                            return;
                        }
                        const QJsonObject obj = reply.result.toObject();
                        guard->applyValidationResult(obj.value(QLatin1String("valid")).toBool(false),
                                                     obj.value(QLatin1String("errors")).toArray().toVariantList(),
                                                     obj.value(QLatin1String("warnings")).toArray().toVariantList());
                    });
        return;
    }

    // Offline fallback: validate syntax and structured config schema locally.
    QJsonObject root;
    QString err;
    if (!m_store || !m_store->readRoot(root, err)) {
        QVariantMap diag;
        diag.insert(QStringLiteral("path"), QStringLiteral("$"));
        diag.insert(QStringLiteral("severity"), QStringLiteral("error"));
        diag.insert(QStringLiteral("message"),
                    err.isEmpty() ? QCoreApplication::translate("phosphor", "Configuration store is unavailable.")
                                  : err);
        applyValidationResult(false, QVariantList{diag}, {});
        return;
    }
    QVariantList errors;
    QVariantList warnings;
    validateJsonObjectOffline(root, errors, warnings);
    applyValidationResult(errors.isEmpty(), errors, warnings);
}

bool CompatibilityPageController::exportConfigToFile(const QString& destinationPath)
{
    const QString dest = normalizeLocalPath(destinationPath);
    if (dest.isEmpty() || !m_store) {
        Q_EMIT ioActionFinished(false, QCoreApplication::translate("phosphor", "Choose a valid destination file."));
        return false;
    }
    QJsonObject root;
    QString err;
    if (!m_store->readRoot(root, err)) {
        Q_EMIT ioActionFinished(false, err);
        return false;
    }
    QSaveFile out(dest);
    if (!out.open(QIODevice::WriteOnly)) {
        Q_EMIT ioActionFinished(false, out.errorString());
        return false;
    }
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (out.write(payload) != payload.size() || !out.commit()) {
        Q_EMIT ioActionFinished(false, out.errorString());
        return false;
    }
    Q_EMIT ioActionFinished(true, QCoreApplication::translate("phosphor", "Exported configuration."));
    return true;
}

bool CompatibilityPageController::importConfigFromFile(const QString& sourcePath)
{
    const QString src = normalizeLocalPath(sourcePath);
    if (src.isEmpty() || !m_store) {
        Q_EMIT ioActionFinished(false, QCoreApplication::translate("phosphor", "Choose a valid configuration file."));
        return false;
    }
    const QFileInfo fi(src);
    if (!fi.exists() || !fi.isFile()) {
        Q_EMIT ioActionFinished(false,
                                QCoreApplication::translate("phosphor", "Imported path must be a regular file."));
        return false;
    }
    QFile in(src);
    if (!in.open(QIODevice::ReadOnly)) {
        Q_EMIT ioActionFinished(false, in.errorString());
        return false;
    }
    constexpr qint64 kMaxImportBytes = 4 * 1024 * 1024;
    const QByteArray raw = in.read(kMaxImportBytes + 1);
    if (raw.size() > kMaxImportBytes) {
        Q_EMIT ioActionFinished(false, QCoreApplication::translate("phosphor", "Configuration file is too large."));
        return false;
    }
    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        Q_EMIT ioActionFinished(
            false,
            parseErr.error != QJsonParseError::NoError
                ? parseErr.errorString()
                : QCoreApplication::translate("phosphor", "Imported file must contain a JSON object."));
        return false;
    }

    const QJsonObject imported = doc.object();
    QVariantList importErrors;
    QVariantList importWarnings;
    validateJsonObjectOffline(imported, importErrors, importWarnings);
    if (!importErrors.isEmpty()) {
        const QVariantMap firstErr = importErrors.first().toMap();
        const QString errPath = firstErr.value(QLatin1String("path")).toString();
        const QString errMsg = firstErr.value(QLatin1String("message")).toString();
        Q_EMIT ioActionFinished(
            false, QCoreApplication::translate("phosphor", "Invalid configuration at %1: %2").arg(errPath, errMsg));
        return false;
    }

    QString err;
    if (!m_store->replaceRootDirect(imported, QStringLiteral("import"), err)) {
        Q_EMIT ioActionFinished(false, err);
        return false;
    }

    State reloaded;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT ioActionFinished(false, err);
        return false;
    }
    const bool gpuChanged = (m_staged.primaryGpu != reloaded.primaryGpu);
    const bool changed = !(m_staged == reloaded);
    m_saved = reloaded;
    m_staged = m_saved;
    updateDirty();
    if (gpuChanged) {
        Q_EMIT gpuOptionsChanged();
    }
    if (changed) {
        Q_EMIT stateChanged();
    }
    m_store->scheduleReload(false);
    Q_EMIT ioActionFinished(true, QCoreApplication::translate("phosphor", "Imported configuration."));
    return true;
}

bool CompatibilityPageController::isDirty() const
{
    return m_dirty;
}

bool CompatibilityPageController::supportsReset() const
{
    return true;
}

void CompatibilityPageController::apply()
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
    const State target = m_staged;
    const State defaults{};
    const bool ok = m_store->mutateRoot(
        [&target, &defaults](QJsonObject& root) {
            QJsonObject renObj = root.value(QLatin1String("render")).toObject();
            if (target.primaryGpu.isEmpty()) {
                renObj.remove(QLatin1String("primaryGpu"));
            } else {
                renObj.insert(QLatin1String("primaryGpu"), target.primaryGpu);
            }
            if (target.directScanout == defaults.directScanout) {
                renObj.remove(QLatin1String("directScanout"));
            } else {
                renObj.insert(QLatin1String("directScanout"), target.directScanout);
            }
            if (target.explicitSync == defaults.explicitSync) {
                renObj.remove(QLatin1String("explicitSync"));
            } else {
                renObj.insert(QLatin1String("explicitSync"), target.explicitSync);
            }
            if (target.vfrIdle == defaults.vfrIdle) {
                renObj.remove(QLatin1String("vfrIdle"));
            } else {
                renObj.insert(QLatin1String("vfrIdle"), target.vfrIdle);
            }

            if (renObj.isEmpty()) {
                root.remove(QLatin1String("render"));
            } else {
                root.insert(QLatin1String("render"), renObj);
            }

            if (target.configWatchReload == defaults.configWatchReload) {
                root.remove(QLatin1String("configWatchReload"));
            } else {
                root.insert(QLatin1String("configWatchReload"), target.configWatchReload);
            }
        },
        QStringLiteral("render"), err);

    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void CompatibilityPageController::discard()
{
    State reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    const bool gpuChanged = (m_staged.primaryGpu != reloaded.primaryGpu);
    const bool changed = !(m_staged == reloaded);
    m_saved = reloaded;
    m_staged = m_saved;
    updateDirty();
    if (gpuChanged) {
        Q_EMIT gpuOptionsChanged();
    }
    if (changed) {
        Q_EMIT stateChanged();
    }
    Q_EMIT discardResult(true, QString());
}

void CompatibilityPageController::resetToDefaults()
{
    const State defaults{};
    if (m_staged == defaults) {
        return;
    }
    const bool gpuChanged = (m_staged.primaryGpu != defaults.primaryGpu);
    m_staged = defaults;
    updateDirty();
    if (gpuChanged) {
        Q_EMIT gpuOptionsChanged();
    }
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::loadFromStore(State& outState, QString& errorOut) const
{
    outState = State{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const QJsonObject renObj = root.value(QLatin1String("render")).toObject();
    if (renObj.value(QLatin1String("primaryGpu")).isString()) {
        outState.primaryGpu = renObj.value(QLatin1String("primaryGpu")).toString().trimmed();
    }
    if (renObj.value(QLatin1String("directScanout")).isBool()) {
        outState.directScanout = renObj.value(QLatin1String("directScanout")).toBool();
    }
    if (renObj.value(QLatin1String("explicitSync")).isBool()) {
        outState.explicitSync = renObj.value(QLatin1String("explicitSync")).toBool();
    }
    if (renObj.value(QLatin1String("vfrIdle")).isBool()) {
        outState.vfrIdle = renObj.value(QLatin1String("vfrIdle")).toBool();
    }
    if (root.value(QLatin1String("configWatchReload")).isBool()) {
        outState.configWatchReload = root.value(QLatin1String("configWatchReload")).toBool();
    }
    return true;
}

void CompatibilityPageController::applyValidationResult(bool valid, const QVariantList& errors,
                                                        const QVariantList& warnings)
{
    m_validationValid = valid;
    QVariantList all;
    all.reserve(errors.size() + warnings.size());
    for (const QVariant& e : errors) {
        all.append(e);
    }
    for (const QVariant& w : warnings) {
        all.append(w);
    }
    m_validationDiagnostics = all;
    if (valid && warnings.isEmpty()) {
        m_validationSummary = QCoreApplication::translate("phosphor", "Configuration is valid.");
    } else if (valid) {
        m_validationSummary =
            QCoreApplication::translate("phosphor", "Valid with %1 warning(s).").arg(QString::number(warnings.size()));
    } else {
        m_validationSummary = QCoreApplication::translate("phosphor", "Found %1 error(s) and %2 warning(s).")
                                  .arg(QString::number(errors.size()), QString::number(warnings.size()));
    }
    Q_EMIT validationChanged();
}

void CompatibilityPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
