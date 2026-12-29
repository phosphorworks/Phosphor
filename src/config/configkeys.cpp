// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <config/ConfigKeys.h>

#include <backend/VrrMode.h>
#include <config/PluginsConfig.h>
#include <core/AccessibilityState.h>
#include <core/ColorState.h>
#include <core/DecorationStyle.h>
#include <core/Input.h>
#include <core/WorkspaceConfig.h>
#include <xwayland/XwaylandTypes.h>

#include <QColor>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QStringList>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace Phosphor {

namespace {

template<typename E>
bool parses(bool (*parse)(std::string_view, E&), const QByteArray& word)
{
    E value{};
    return parse(std::string_view(word.constData(), static_cast<std::size_t>(word.size())), value);
}

template<auto Parse>
bool isWord(const QJsonValue& value)
{
    return value.isString() && parses(Parse, value.toString().toUtf8());
}

/// For the words that reload() reads without the case and the spaces around them
template<auto Parse>
bool isLowerWord(const QJsonValue& value)
{
    return value.isString() && parses(Parse, value.toString().trimmed().toLower().toUtf8());
}

bool isZoomTracking(const QJsonValue& value)
{
    return value.isString() && parseZoomTrackingMode(value.toString().trimmed().toStdString());
}

bool isPlacement(const QJsonValue& value)
{
    const QString word = value.toString().trimmed().toLower();
    return word == QLatin1String("right") || word == QLatin1String("left") || word == QLatin1String("above")
        || word == QLatin1String("below") || word == QLatin1String("mirror-primary");
}

bool isWorkspaceMode(const QJsonValue& value)
{
    const QString word = value.toString().trimmed().toLower();
    return word == QLatin1String("global") || word == QLatin1String("global-sync")
        || word == QLatin1String("per-output") || word == QLatin1String("per_output");
}

bool isTransform(const QJsonValue& value)
{
    std::int32_t transform = 0;
    return parseOutputTransformValue(value, transform);
}

bool isColor(const QJsonValue& value)
{
    return value.isString() && QColor(value.toString()).isValid();
}

bool isObject(const QJsonValue& value)
{
    return value.isObject();
}

bool isList(const QJsonValue& value)
{
    return value.isArray();
}

bool isWholeNumberIn(const QJsonValue& value, double min, double max)
{
    const double number = value.toDouble();
    return value.isDouble() && std::trunc(number) == number && number >= min && number <= max;
}

/// Whether @p value is a list with @p isItem for each of its values
template<typename IsItem>
bool isListOf(const QJsonValue& value, IsItem isItem)
{
    if (!value.isArray()) {
        return false;
    }
    const QJsonArray items = value.toArray();
    return std::ranges::all_of(items, [&isItem](const QJsonValue& item) {
        return std::invoke(isItem, item);
    });
}

bool isCornerRadii(const QJsonValue& value)
{
    return value.toArray().size() == 4 && isListOf(value, [](const QJsonValue& radius) {
               return isWholeNumberIn(radius, 0, 64);
           });
}

bool isCalibration(const QJsonValue& value)
{
    return value.toArray().size() == 6 && isListOf(value, [](const QJsonValue& item) {
               if (!item.isDouble()) {
                   return false;
               }
               const double d = item.toDouble();
               return std::isfinite(d) && std::abs(d) <= static_cast<double>(std::numeric_limits<float>::max());
           });
}

bool isRightAngle(const QJsonValue& value)
{
    return isWholeNumberIn(value, 0, 270) && value.toInt() % 90 == 0;
}

bool isButtonList(const QJsonValue& value)
{
    return value.toArray().size() <= 5 && isListOf(value, &isLowerWord<&parseSsdButton>);
}

bool isTextList(const QJsonValue& value)
{
    return isListOf(value, &QJsonValue::isString);
}

bool isShortText(const QJsonValue& value)
{
    return value.isString() && value.toString().trimmed().size() <= 128;
}

bool isShortName(const QJsonValue& value)
{
    return isShortText(value) && !value.toString().trimmed().isEmpty();
}

bool isProfileName(const QJsonValue& value)
{
    return isShortName(value) && value.toString().trimmed().size() <= 64;
}

bool isAppIdList(const QJsonValue& value)
{
    return isListOf(value, &isShortName);
}

/// Also an empty one, because an entry with an action needs no command
bool isCommandText(const QJsonValue& value)
{
    return value.isString() || isTextList(value);
}

bool isActionText(const QJsonValue& value)
{
    const std::string action = value.toString().trimmed().toStdString();
    return value.isString() && (action.empty() || isValidCompositorAction(action));
}

bool isSubmapName(const QJsonValue& value)
{
    return value.isString() && isValidSubmapName(value.toString().trimmed().toStdString());
}

bool isModeList(const QJsonValue& value)
{
    return isListOf(value, [](const QJsonValue& mode) {
        const QJsonObject keys = mode.toObject();
        const auto isIn = [&keys](QLatin1StringView key, double min, double max, double otherwise) {
            const double number = keys.contains(key) ? keys.value(key).toDouble() : otherwise;
            return number >= min && number <= max;
        };
        return isIn(QLatin1StringView("width"), 320, 16384, 0) && isIn(QLatin1StringView("height"), 200, 16384, 0)
            && isIn(QLatin1StringView("refreshMilliHz"), 1000, 1000000, 60000);
    });
}

bool isCommandList(const QJsonValue& value)
{
    return isListOf(value, &isCommand);
}

bool isWorkspaceNames(const QJsonValue& value)
{
    QStringList seen;
    return value.toArray().size() <= static_cast<qsizetype>(WorkspaceConfig::kMaxCount)
        && isListOf(value, [&seen](const QJsonValue& item) {
               const QString name = item.toString().trimmed();
               if (name.isEmpty() || name.toUtf8().size() > static_cast<qsizetype>(WorkspaceConfig::kMaxNameBytes)
                   || seen.contains(name)) {
                   return false;
               }
               seen.append(name);
               return true;
           });
}

template<std::size_t N>
constexpr ConfigKey boolean(const char (&path)[N])
{
    return {.path = QLatin1StringView(path), .type = ConfigKey::Type::Bool};
}

template<std::size_t N>
constexpr ConfigKey text(const char (&path)[N])
{
    return {.path = QLatin1StringView(path), .type = ConfigKey::Type::Text};
}

template<std::size_t N>
constexpr ConfigKey wholeNumber(const char (&path)[N], double min, double max)
{
    return {.path = QLatin1StringView(path), .type = ConfigKey::Type::WholeNumber, .min = min, .max = max};
}

template<std::size_t N>
constexpr ConfigKey number(const char (&path)[N], double min, double max)
{
    return {.path = QLatin1StringView(path), .type = ConfigKey::Type::Number, .min = min, .max = max};
}

template<std::size_t N, std::size_t M>
constexpr ConfigKey word(const char (&path)[N], const char (&words)[M], bool (*isGood)(const QJsonValue&))
{
    return {.path = QLatin1StringView(path),
            .type = ConfigKey::Type::Word,
            .words = QLatin1StringView(words),
            .isGood = isGood};
}

template<std::size_t N, std::size_t M>
constexpr ConfigKey other(const char (&path)[N], const char (&form)[M], bool (*isGood)(const QJsonValue&))
{
    return {.path = QLatin1StringView(path),
            .type = ConfigKey::Type::Other,
            .isGood = isGood,
            .form = QLatin1StringView(form)};
}

constexpr ConfigKey Keys[] = {
    word("decorations.mode", "server, client, auto", &isWord<&parseDecorationMode>),
    boolean("decorations.enabled"),
    boolean("decorations.compact"),
    wholeNumber("decorations.titleBarHeight", 0, 128),
    wholeNumber("decorations.borderWidth", 0, 32),
    wholeNumber("decorations.inactiveBorderWidth", 0, 32),
    wholeNumber("decorations.cornerRadius", 0, 64),
    other("decorations.cornerRadii", "a list of 4 whole numbers from 0 to 64", &isCornerRadii),
    other("decorations.activeTitleColor", "a color", &isColor),
    other("decorations.inactiveTitleColor", "a color", &isColor),
    other("decorations.activeBorderColor", "a color", &isColor),
    other("decorations.inactiveBorderColor", "a color", &isColor),
    other("decorations.shadowColor", "a color", &isColor),
    boolean("decorations.shadowEnabled"),
    boolean("decorations.themeFollowsPalette"),
    wholeNumber("decorations.shadowRadius", 0, 128),
    wholeNumber("decorations.shadowOffsetX", -64, 64),
    wholeNumber("decorations.shadowOffsetY", -64, 64),
    other("decorations.leftButtons", "a list of up to 5 of these: minimize, maximize, close, pin, shade",
          &isButtonList),
    other("decorations.rightButtons", "a list of up to 5 of these: minimize, maximize, close, pin, shade",
          &isButtonList),
    text("decorations.decorationTheme"),
    text("decorations.borderPack"),
    text("decorations.shadowPack"),
    other("decorations.surfacePackPaths", "a list of texts", &isTextList),
    other("decorations.themeSearchPaths", "a list of texts", &isTextList),
    other("decorations.packParameters", "an object", &isObject),
    word("windows.titlebarDoubleClick", "none, maximize, shade, minimize, close, pin, lower, fullscreen",
         &isLowerWord<&parseTitlebarAction>),
    word("windows.titlebarMiddleClick", "none, maximize, shade, minimize, close, pin, lower, fullscreen",
         &isLowerWord<&parseTitlebarAction>),
    word("windows.titlebarWheelUp", "none, maximize, shade, minimize, close, pin, lower, fullscreen",
         &isLowerWord<&parseTitlebarAction>),
    word("windows.titlebarWheelDown", "none, maximize, shade, minimize, close, pin, lower, fullscreen",
         &isLowerWord<&parseTitlebarAction>),
    word("windows.floatingPlacement", "cascade, smart, centered, under-cursor",
         &isLowerWord<&parseFloatingPlacementPolicy>),
    wholeNumber("windows.resizeBorderPx", 0, 32),
    wholeNumber("windows.snapResistancePx", 0, 64),
    number("windows.inactiveDimStrength", 0, 0.85),
    wholeNumber("windows.inactiveDimDurationMs", 0, 2000),
    word("input.focusPolicy", "click, follow-mouse, sloppy", &isWord<&parseFocusPolicy>),
    boolean("input.raiseOnClick"),
    boolean("input.raiseOnFocus"),
    boolean("input.warpMouseToFocus"),
    boolean("input.middleClickPaste"),
    boolean("input.numlockOnStartup"),
    boolean("input.perWindowLayout"),
    wholeNumber("input.focusFollowsMouseDelayMs", 0, 2000),
    number("input.focusFollowsMouseMaxScrollAmount", 0, 1000),
    word("input.focusStealingPrevention", "none, low, medium, high, extreme", &isWord<&parseFocusStealingPrevention>),
    text("input.xkbRules"),
    text("input.xkbModel"),
    text("input.xkbLayout"),
    text("input.xkbVariant"),
    text("input.xkbOptions"),
    text("input.layoutToggleShortcut"),
    text("input.composeKey"),
    wholeNumber("input.repeatRate", 0, 200),
    wholeNumber("input.repeatDelayMs", 100, 5000),
    number("input.mouse.accelSpeed", -1, 1),
    word("input.mouse.accelProfile", "adaptive, flat", &isWord<&parseAccelProfile>),
    number("input.mouse.scrollFactor", 0.1, 10),
    boolean("input.mouse.naturalScroll"),
    number("input.touchpad.accelSpeed", -1, 1),
    word("input.touchpad.accelProfile", "adaptive, flat", &isWord<&parseAccelProfile>),
    number("input.touchpad.scrollFactor", 0.1, 10),
    boolean("input.touchpad.naturalScroll"),
    number("input.trackpoint.accelSpeed", -1, 1),
    word("input.trackpoint.accelProfile", "adaptive, flat", &isWord<&parseAccelProfile>),
    number("input.trackpoint.scrollFactor", 0.1, 10),
    boolean("input.trackpoint.naturalScroll"),
    word("input.mouse.scrollMethod", "two-finger, edge, on-button-down, none", &isWord<&parseScrollMethod>),
    boolean("input.mouse.leftHanded"),
    boolean("input.mouse.middleEmulation"),
    word("input.touchpad.scrollMethod", "two-finger, edge, on-button-down, none", &isWord<&parseScrollMethod>),
    boolean("input.touchpad.leftHanded"),
    boolean("input.touchpad.middleEmulation"),
    wholeNumber("input.mouse.scrollButton", 0, 767),
    boolean("input.mouse.scrollButtonLock"),
    wholeNumber("input.trackpoint.scrollButton", 0, 767),
    boolean("input.trackpoint.scrollButtonLock"),
    boolean("input.touchpad.tapToClick"),
    boolean("input.touchpad.tapAndDrag"),
    boolean("input.touchpad.tapDragLock"),
    boolean("input.touchpad.disableWhileTyping"),
    word("input.touchpad.tapButtonMap", "lrm, lmr", &isWord<&parseTapButtonMap>),
    word("input.touchpad.clickMethod", "button-areas, clickfinger, none", &isWord<&parseClickMethod>),
    word("input.touchpad.sendEventsMode", "enabled, disabled, disabled-on-external-mouse",
         &isWord<&parseSendEventsMode>),
    text("input.tablet.outputName"),
    boolean("input.tablet.leftHanded"),
    boolean("input.tablet.relativeMode"),
    other("input.tablet.rotationDegrees", "0, 90, 180 or 270", &isRightAngle),
    other("input.tablet.calibrationMatrix", "a list of 6 numbers", &isCalibration),
    number("input.tablet.regionX", 0, 0.99),
    number("input.tablet.regionY", 0, 0.99),
    number("input.tablet.regionW", 0.01, 1),
    number("input.tablet.regionH", 0.01, 1),
    number("input.tablet.pressureMin", 0, 0.95),
    number("input.tablet.pressureMax", 0.05, 1),
    number("input.tablet.pressureGamma", 0.25, 4),
    text("input.touch.outputName"),
    other("input.touch.calibrationMatrix", "a list of 6 numbers", &isCalibration),
    other("input.devices", "a list", &isList),
    text("cursor.theme"),
    wholeNumber("cursor.size", 16, 96),
    wholeNumber("cursor.hideAfterInactiveMs", 0, 600000),
    boolean("cursor.hideWhenTyping"),
    boolean("cursor.shakeToFind"),
    word("cursor.hardwarePolicy", "auto, software", &isWord<&parseHardwareCursorPolicy>),
    other("binds", "a list", &isList),
    other("switches", "a list", &isList),
    other("layerRules", "a list", &isList),
    other("outputs", "a list", &isList),
    other("displayProfiles", "a list", &isList),
    boolean("useDefaultBinds"),
    boolean("configWatchReload"),
    text("activeDisplayProfile"),
    word("gestures.swipe3Horizontal", "none, workspace-switch, overview, scrolling-pan",
         &isWord<&parseSwipeGestureAction>),
    word("gestures.swipe3Vertical", "none, workspace-switch, overview, scrolling-pan",
         &isWord<&parseSwipeGestureAction>),
    word("gestures.swipe4Horizontal", "none, workspace-switch, overview, scrolling-pan",
         &isWord<&parseSwipeGestureAction>),
    word("gestures.swipe4Vertical", "none, workspace-switch, overview, scrolling-pan",
         &isWord<&parseSwipeGestureAction>),
    wholeNumber("gestures.swipeDistancePx", 40, 400),
    number("gestures.pinchThreshold", 0.05, 0.8),
    boolean("gestures.invertHorizontal"),
    boolean("gestures.invertVertical"),
    boolean("gestures.dndEdgeWorkspaceSwitch"),
    wholeNumber("gestures.dndEdgeDelayMs", 100, 2000),
    wholeNumber("gestures.hotCornerDelayMs", 0, 2000),
    wholeNumber("gestures.hotCornerCooldownMs", 0, 5000),
    wholeNumber("gestures.hotCornerBarrierPx", 0, 64),
    other("gestures.bindings", "a list", &isList),
    word("gestures.hotCorners.topLeft", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.hotCorners.topRight", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.hotCorners.bottomLeft", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.hotCorners.bottomRight", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.topLeft", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.topRight", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.bottomLeft", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.bottomRight", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.screenEdges.edgeTop", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.screenEdges.edgeBottom", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.screenEdges.edgeLeft", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.screenEdges.edgeRight", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.edgeTop", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.edgeBottom", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.edgeLeft", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.edgeRight", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.screenEdges.top", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.screenEdges.bottom", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.screenEdges.left", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    word("gestures.screenEdges.right", "none, overview, workspace-next, workspace-prev, lock, close",
         &isWord<&parseHotCornerAction>),
    boolean("xwayland.enabled"),
    word("xwayland.scaleMode", "app, compositor, unscaled", &isWord<&parseXwaylandScaleMode>),
    other("session.lockCommand", "a command as text or a list of texts", &isCommand),
    boolean("session.lockBeforeSleep"),
    wholeNumber("session.idleLockTimeoutSec", 0, 86400),
    wholeNumber("session.idleDpmsTimeoutSec", 0, 86400),
    other("startup.execOnce", "a list of commands. Each one is text or a list of texts", &isCommandList),
    other("startup.exec_once", "a list of commands. Each one is text or a list of texts", &isCommandList),
    other("startup.execOnReload", "a list of commands. Each one is text or a list of texts", &isCommandList),
    other("startup.exec", "a list of commands. Each one is text or a list of texts", &isCommandList),
    boolean("startup.xdgAutostart"),
    other("startup.environment", "an object of variables", &isObject),
    other("startup.env", "an object of variables", &isObject),
    other("privacy.screencastBlockAppIds", "a list of texts of 1 to 128 characters", &isAppIdList),
    other("privacy.blockOutFromScreencast", "a list of texts of 1 to 128 characters", &isAppIdList),
    text("render.primaryGpu"),
    boolean("render.directScanout"),
    boolean("render.explicitSync"),
    boolean("render.vfrIdle"),
    boolean("effects.blurEnabled"),
    boolean("effects.analyticShadows"),
    boolean("effects.wobblyEnabled"),
    wholeNumber("effects.blurRadiusPx", 0, 64),
    number("effects.blurStrength", 0, 1),
    number("effects.blurNoise", 0, 0.25),
    number("effects.blurBrightness", 0.2, 2),
    number("effects.blurContrast", 0.2, 2),
    number("effects.blurSaturation", 0, 2),
    number("effects.wobblyStiffness", 0.02, 0.4),
    number("effects.wobblyDrag", 0.5, 0.98),
    wholeNumber("effects.layoutTransitionMs", 0, 2000),
    wholeNumber("effects.workspaceSwitchMs", 0, 2000),
    wholeNumber("effects.windowAnimMs", 0, 2000),
    word("display.vrr", "off, fullscreen, on, on-demand", &isWord<&parseVrrMode>),
    boolean("display.allowTearing"),
    boolean("display.hdr"),
    number("display.sdrBrightnessNits", kMinSdrBrightnessNits, kMaxSdrBrightnessNits),
    word("display.newOutputFallback.placement", "right, left, above, below, mirror-primary", &isPlacement),
    number("display.newOutputFallback.scale", 0.1, 16),
    word("display.newOutputFallback.transform", "normal, 90, 180, 270, flipped, flipped-90, flipped-180, flipped-270",
         &isTransform),
    word("display.newOutputFallback.vrr", "off, fullscreen, on, on-demand", &isWord<&parseVrrMode>),
    boolean("display.newOutputFallback.hdr"),
    number("accessibility.zoom", kMinZoomFactor, kMaxZoomFactor),
    number("accessibility.zoomStep", kMinZoomStepDouble, kMaxZoomStep),
    word("accessibility.zoomTracking", "centered, proportional, push", &isZoomTracking),
    boolean("accessibility.followPointer"),
    boolean("accessibility.invertColors"),
    boolean("accessibility.grayscale"),
    boolean("accessibility.reducedMotion"),
    boolean("plugins.enabled"),
    other("plugins.paths", "a list of texts", &isTextList),
    other("plugins.disabled", "a list of texts", &isTextList),
    wholeNumber("plugins.timeoutMs", PluginsConfig::kMinTimeoutMs, PluginsConfig::kMaxTimeoutMs),
    wholeNumber("plugins.memoryCapMiB", PluginsConfig::kMinMemoryCapMiB, PluginsConfig::kMaxMemoryCapMiB),
    word("workspaces.mode", "global, per-output", &isWorkspaceMode),
    boolean("workspaces.dynamic"),
    boolean("workspaces.wrap"),
    wholeNumber("workspaces.count", 1, WorkspaceConfig::kMaxCount),
    other("workspaces.names", "a list of up to 32 different names of 1 to 128 bytes", &isWorkspaceNames),
    other("appearance.fixedWidthFont", "text of up to 128 characters", &isShortText),
    wholeNumber("appearance.fixedWidthFontSize", 6, 36),
    other("appearance.iconTheme", "text of 1 to 128 characters", &isShortName),
    word("appearance.subpixelRendering", "rgb, bgr, grayscale, off", &isWord<&parseSubpixelRendering>),
    word("appearance.fontHinting", "none, slight, medium, full", &isWord<&parseFontHinting>),
    word("appearance.portalColorScheme", "follow, dark, light", &isWord<&parsePortalColorScheme>),
};

/// The ways to write one setting. reload() takes the first one that is there.
constexpr std::array<QLatin1StringView, 3> Spellings[] = {
    {QLatin1StringView("startup.execOnce"), QLatin1StringView("startup.exec_once")},
    {QLatin1StringView("startup.execOnReload"), QLatin1StringView("startup.exec")},
    {QLatin1StringView("startup.environment"), QLatin1StringView("startup.env")},
    {QLatin1StringView("privacy.screencastBlockAppIds"), QLatin1StringView("privacy.blockOutFromScreencast")},
    {QLatin1StringView("gestures.hotCorners.topLeft"), QLatin1StringView("gestures.topLeft")},
    {QLatin1StringView("gestures.hotCorners.topRight"), QLatin1StringView("gestures.topRight")},
    {QLatin1StringView("gestures.hotCorners.bottomLeft"), QLatin1StringView("gestures.bottomLeft")},
    {QLatin1StringView("gestures.hotCorners.bottomRight"), QLatin1StringView("gestures.bottomRight")},
    {QLatin1StringView("gestures.screenEdges.top"), QLatin1StringView("gestures.screenEdges.edgeTop"),
     QLatin1StringView("gestures.edgeTop")},
    {QLatin1StringView("gestures.screenEdges.bottom"), QLatin1StringView("gestures.screenEdges.edgeBottom"),
     QLatin1StringView("gestures.edgeBottom")},
    {QLatin1StringView("gestures.screenEdges.left"), QLatin1StringView("gestures.screenEdges.edgeLeft"),
     QLatin1StringView("gestures.edgeLeft")},
    {QLatin1StringView("gestures.screenEdges.right"), QLatin1StringView("gestures.screenEdges.edgeRight"),
     QLatin1StringView("gestures.edgeRight")},
};

constexpr ConfigKey BindKeys[] = {
    text("combo"),
    boolean("disabled"),
    other("submap", "the name of a submap", &isSubmapName),
    text("id"),
    other("action", "a known action", &isActionText),
    other("command", "text or a list of texts", &isCommandText),
    boolean("allowWhenLocked"),
    boolean("allow_when_locked"),
    boolean("repeat"),
    boolean("onRelease"),
    boolean("on_release"),
    boolean("inhibitBypass"),
    boolean("inhibit_bypass"),
};

constexpr ConfigKey SwitchKeys[] = {
    word("switch", "lid-close, lid-open, tablet-mode-on, tablet-mode-off", &isWord<&parseSwitchEventKind>),
    text("id"),
    other("action", "a known action", &isActionText),
    other("command", "text or a list of texts", &isCommandText),
    boolean("allowWhenLocked"),
    boolean("allow_when_locked"),
    boolean("repeat"),
    boolean("onRelease"),
    boolean("on_release"),
    boolean("inhibitBypass"),
    boolean("inhibit_bypass"),
};

constexpr ConfigKey GestureKeys[] = {
    text("gesture"),
    text("id"),
    other("action", "a known action", &isActionText),
    other("command", "text or a list of texts", &isCommandText),
};

constexpr ConfigKey LayerRuleKeys[] = {
    other("namespace", "text of 1 to 128 characters", &isShortName),
    boolean("overviewBackdrop"),
    boolean("hideInOverview"),
};

constexpr ConfigKey OutputKeys[] = {
    text("name"),
    text("make"),
    text("model"),
    text("serial"),
    boolean("enabled"),
    boolean("primary"),
    text("mirrorOf"),
    wholeNumber("width", 1, 16384),
    wholeNumber("height", 1, 16384),
    wholeNumber("refreshMilliHz", 1, 1000000),
    wholeNumber("x", -65536, 65536),
    wholeNumber("y", -65536, 65536),
    number("scale", 0.1, 16),
    word("transform", "normal, 90, 180, 270, flipped, flipped-90, flipped-180, flipped-270", &isTransform),
    word("vrr", "off, fullscreen, on, on-demand", &isWord<&parseVrrMode>),
    boolean("directScanout"),
    boolean("vfrIdle"),
    boolean("hdr"),
    number("sdrBrightnessNits", kMinSdrBrightnessNits, kMaxSdrBrightnessNits),
    number("hdrMinLuminance", 0, 100),
    number("hdrMaxLuminance", 0, 10000),
    boolean("nightLight"),
    other("customModes",
          "a list of modes, each with a width from 320, a height from 200 and a refreshMilliHz from 1000", &isModeList),
};

constexpr ConfigKey DeviceKeys[] = {
    text("matchName"),
    wholeNumber("vendorId", 0, 65535),
    wholeNumber("productId", 0, 65535),
    number("accelSpeed", -1, 1),
    word("accelProfile", "adaptive, flat", &isWord<&parseAccelProfile>),
    boolean("naturalScroll"),
    boolean("leftHanded"),
    boolean("middleEmulation"),
    number("scrollFactor", 0.1, 10),
    word("scrollMethod", "two-finger, edge, on-button-down, none", &isWord<&parseScrollMethod>),
    wholeNumber("scrollButton", 0, 767),
    boolean("scrollButtonLock"),
    boolean("tapToClick"),
    boolean("disableWhileTyping"),
    word("sendEventsMode", "enabled, disabled, disabled-on-external-mouse", &isWord<&parseSendEventsMode>),
    text("outputName"),
    other("calibrationMatrix", "a list of 6 numbers", &isCalibration),
};

constexpr ConfigKey ProfileKeys[] = {
    other("name", "text of 1 to 64 characters", &isProfileName),
    other("outputs", "a list", &isList),
};

QString textOf(const QJsonObject& entry, QLatin1StringView key)
{
    return entry.value(key).toString().trimmed();
}

/// What triggers a key binding, in one form for each way to write it. It is empty when the combination is wrong.
QString triggerOf(const QJsonObject& entry)
{
    BindTriggerKind trigger = BindTriggerKind::Key;
    std::uint32_t mods = 0;
    std::uint32_t keysym = 0;
    std::uint32_t button = 0;
    WheelDirection wheel = WheelDirection::None;
    SwitchEventKind event = SwitchEventKind::None;
    const std::string combo = textOf(entry, QLatin1StringView("combo")).toStdString();
    if (combo.empty() || !parseBindTrigger(combo, trigger, mods, keysym, button, wheel, event)) {
        return {};
    }
    return QStringLiteral("%1 %2 %3 %4 %5 %6 %7")
        .arg(static_cast<int>(trigger))
        .arg(mods)
        .arg(keysym)
        .arg(button)
        .arg(static_cast<int>(wheel))
        .arg(static_cast<int>(event))
        .arg(textOf(entry, QLatin1StringView("submap")));
}

QString payloadMistake(const QJsonObject& entry)
{
    const QJsonValue command = entry.value(QLatin1StringView("command"));
    const bool hasCommand = command.isArray() ? std::ranges::any_of(command.toArray(),
                                                                    [](const QJsonValue& part) {
                                                                        return !part.toString().isEmpty();
                                                                    })
                                              : !QProcess::splitCommand(command.toString()).isEmpty();
    return hasCommand || !textOf(entry, QLatin1StringView("action")).isEmpty()
        ? QString()
        : QStringLiteral("action or command is missing");
}

QString bindMistake(const QJsonObject& entry)
{
    const bool isDisabled = entry.value(QLatin1StringView("disabled")).toBool();
    if (textOf(entry, QLatin1StringView("combo")).isEmpty()) {
        if (!isDisabled || textOf(entry, QLatin1StringView("id")).isEmpty()) {
            return QStringLiteral("combo is missing");
        }
    } else if (triggerOf(entry).isEmpty()) {
        return QStringLiteral("combo is not a key combination");
    }
    return isDisabled ? QString() : payloadMistake(entry);
}

QString gestureMistake(const QJsonObject& entry)
{
    GestureKind kind = GestureKind::Swipe;
    std::uint32_t fingers = 0;
    GestureDirection direction = GestureDirection::None;
    return parseGestureSpec(textOf(entry, QLatin1StringView("gesture")).toStdString(), kind, fingers, direction)
        ? payloadMistake(entry)
        : QStringLiteral("gesture must have the form swipe:3:left or pinch:2:in");
}

QString switchMistake(const QJsonObject& entry)
{
    return entry.contains(QLatin1StringView("switch")) ? payloadMistake(entry) : QStringLiteral("switch is missing");
}

QString layerRuleMistake(const QJsonObject& entry)
{
    return entry.contains(QLatin1StringView("namespace")) ? QString() : QStringLiteral("namespace is missing");
}

QString profileMistake(const QJsonObject& entry)
{
    return entry.contains(QLatin1StringView("name")) ? QString() : QStringLiteral("name is missing");
}

QString outputMistake(const QJsonObject& entry)
{
    const auto isNamedBy = [&entry](const char* key) {
        return !textOf(entry, QLatin1StringView(key)).isEmpty();
    };
    return isNamedBy("name") || isNamedBy("make") || isNamedBy("model") || isNamedBy("serial")
        ? QString()
        : QStringLiteral("name is missing");
}

QString deviceMistake(const QJsonObject& entry)
{
    return !textOf(entry, QLatin1StringView("matchName")).isEmpty() || entry.contains(QLatin1StringView("vendorId"))
            || entry.contains(QLatin1StringView("productId"))
        ? QString()
        : QStringLiteral("matchName is missing");
}

/// The text of @p keys in one, without the case. It is empty when all of them are.
QString joined(const QJsonObject& entry, std::initializer_list<const char*> keys)
{
    QStringList texts;
    for (const char* const key : keys) {
        const QJsonValue value = entry.value(QLatin1StringView(key));
        texts.append(value.isDouble() ? QString::number(value.toDouble()) : value.toString().trimmed().toLower());
    }
    return texts.join(QString()).isEmpty() ? QString() : texts.join(QChar(u'\n'));
}

/// A list whose entries have keys of their own
struct ConfigList
{
    QLatin1StringView path;
    /// What an entry is: "key binding"
    QLatin1StringView noun;
    std::span<const ConfigKey> keys;
    /// Why an entry is wrong when each of its values alone is good
    QString (*mistake)(const QJsonObject& entry);
    /// What tells the entry from the others. It is empty when the entry does not say.
    QString (*identity)(const QJsonObject& entry);
    /// The names of an entry for the user, the best one first
    std::array<const char*, 4> names;
    /// The keys that together tell the entry from the others, when an entry needs only some of them
    std::array<const char*, 4> partialNames{};
    /// Whether the first name alone also finds the version from before
    bool isNameEnough = false;
};

constexpr ConfigList OutputList{QLatin1StringView("outputs"),
                                QLatin1StringView("output"),
                                OutputKeys,
                                &outputMistake,
                                [](const QJsonObject& entry) {
                                    return joined(entry, {"name", "make", "model", "serial"});
                                },
                                {"name", "model", "make", "serial"},
                                {"name", "make", "model", "serial"},
                                true};

constexpr ConfigList Lists[] = {
    {QLatin1StringView("binds"), QLatin1StringView("key binding"), BindKeys, &bindMistake, &triggerOf, {"combo", "id"}},
    {QLatin1StringView("switches"),
     QLatin1StringView("switch binding"),
     SwitchKeys,
     &switchMistake,
     [](const QJsonObject& entry) {
         SwitchEventKind event = SwitchEventKind::None;
         return parseSwitchEventKind(textOf(entry, QLatin1StringView("switch")).toStdString(), event)
             ? QString::number(static_cast<int>(event))
             : QString();
     },
     {"switch", "id"}},
    {QLatin1StringView("gestures.bindings"),
     QLatin1StringView("gesture binding"),
     GestureKeys,
     &gestureMistake,
     [](const QJsonObject& entry) {
         GestureKind kind = GestureKind::Swipe;
         std::uint32_t fingers = 0;
         GestureDirection direction = GestureDirection::None;
         return parseGestureSpec(textOf(entry, QLatin1StringView("gesture")).toStdString(), kind, fingers, direction)
             ? QStringLiteral("%1 %2 %3").arg(static_cast<int>(kind)).arg(fingers).arg(static_cast<int>(direction))
             : QString();
     },
     {"gesture", "id"}},
    {QLatin1StringView("layerRules"),
     QLatin1StringView("layer rule"),
     LayerRuleKeys,
     &layerRuleMistake,
     [](const QJsonObject& entry) {
         return joined(entry, {"namespace"});
     },
     {"namespace"}},
    OutputList,
    {QLatin1StringView("displayProfiles"),
     QLatin1StringView("display profile"),
     ProfileKeys,
     &profileMistake,
     [](const QJsonObject& entry) {
         return joined(entry, {"name"});
     },
     {"name"}},
    {QLatin1StringView("input.devices"),
     QLatin1StringView("input device"),
     DeviceKeys,
     &deviceMistake,
     [](const QJsonObject& entry) {
         return joined(entry, {"matchName", "vendorId", "productId"});
     },
     {"matchName"},
     {"matchName", "vendorId", "productId"}},
};

/// The entry for the user: `the key binding "Super+X"`, or `the key binding 3` when it has no name
QString labelOf(const ConfigList& list, const QJsonValue& entry, qsizetype index)
{
    for (const char* const key : list.names) {
        const QString name = key ? textOf(entry.toObject(), QLatin1StringView(key)) : QString();
        if (!name.isEmpty()) {
            return QStringLiteral("the %1 \"%2\"").arg(list.noun, name);
        }
    }
    return QStringLiteral("the %1 %2").arg(list.noun).arg(index + 1);
}

QString entryMistake(const ConfigList& list, const QJsonValue& value)
{
    if (!value.isObject()) {
        return QStringLiteral("the entry must be an object of settings");
    }
    const QJsonObject entry = value.toObject();
    const bool isDisabledBind =
        list.path == QLatin1StringView("binds") && entry.value(QLatin1StringView("disabled")).toBool();
    for (const ConfigKey& key : list.keys) {
        // A key binding that is off does nothing, so it does not matter what it would do.
        if (isDisabledBind && (key.path == QLatin1StringView("action") || key.path == QLatin1StringView("command"))) {
            continue;
        }
        const QJsonValue ofKey = entry.value(key.path);
        if (key.path == QLatin1StringView("action") && ofKey.isString() && !isActionText(ofKey)) {
            return QStringLiteral("action is unknown");
        }
        const QString reason = ofKey.isUndefined() ? QString() : wrongValueReason(key, ofKey);
        if (!reason.isEmpty()) {
            return reason;
        }
    }
    return list.mistake(entry);
}

bool isWrongName(const ConfigList& list, const QJsonObject& entry, QLatin1StringView name)
{
    const auto key = std::ranges::find(list.keys, name, &ConfigKey::path);
    const QJsonValue value = entry.value(name);
    return key != list.keys.end() && !value.isUndefined() && !wrongValueReason(*key, value).isEmpty();
}

/// The identity of @p entry. It is empty when one of its names has a wrong value, because that one says nothing.
QString identityOf(const ConfigList& list, const QJsonObject& entry)
{
    const bool isUnsure = std::ranges::any_of(list.partialNames, [&](const char* name) {
        return name && isWrongName(list, entry, QLatin1StringView(name));
    });
    return isUnsure ? QString() : list.identity(entry);
}

/// How many names @p entry and @p other share, when one of them has every name of the other one. A monitor whose entry
/// got a model is an example. It is 0 when a name differs. A name with a wrong value says nothing.
int sharedNames(const ConfigList& list, const QJsonObject& entry, const QJsonObject& other)
{
    int shared = 0;
    bool hasMore = false;
    bool hasLess = false;
    for (const char* const name : list.partialNames) {
        if (!name || isWrongName(list, entry, QLatin1StringView(name))) {
            continue;
        }
        const QString text = joined(entry, {name});
        const QString otherText = joined(other, {name});
        if (!text.isEmpty() && !otherText.isEmpty() && text != otherText) {
            return 0;
        }
        shared += !text.isEmpty() && !otherText.isEmpty() ? 1 : 0;
        hasMore = hasMore || (!text.isEmpty() && otherText.isEmpty());
        hasLess = hasLess || (text.isEmpty() && !otherText.isEmpty());
    }
    return hasMore && hasLess ? 0 : shared;
}

/// For each of @p entries, its place in @p used, or -1 when it has no version there. No two entries have the same one.
QList<qsizetype> placesBefore(const ConfigList& list, const QJsonArray& entries, const QJsonArray& used)
{
    QList<qsizetype> places(entries.size(), -1);
    const auto match = [&](const auto& nameOf) {
        QStringList before;
        for (const QJsonValue& entry : used) {
            before.append(nameOf(entry.toObject()));
        }
        for (qsizetype i = 0; i < entries.size(); ++i) {
            const QString name = places.at(i) < 0 ? nameOf(entries.at(i).toObject()) : QString();
            for (qsizetype j = 0; !name.isEmpty() && j < before.size(); ++j) {
                if (before.at(j) == name && !places.contains(j)) {
                    places[i] = j;
                    break;
                }
            }
        }
    };
    // The entries that did not change come first. Several entries can have the same trigger, for example a switch.
    match([](const QJsonObject& entry) {
        return QString::fromUtf8(QJsonDocument(entry).toJson(QJsonDocument::Compact));
    });
    // Nothing refuses two entries with the same ID.
    match([&list](const QJsonObject& entry) {
        const QString id = textOf(entry, QLatin1StringView("id"));
        const QString identity = identityOf(list, entry);
        return id.isEmpty() || identity.isEmpty() ? QString() : id + QChar(u'\n') + identity;
    });
    match([](const QJsonObject& entry) {
        return textOf(entry, QLatin1StringView("id"));
    });
    // The identity leaves out the case, and two display profiles can differ only in it.
    match([&list](const QJsonObject& entry) {
        QStringList texts(identityOf(list, entry));
        for (const char* const name : list.names) {
            texts.append(name ? textOf(entry, QLatin1StringView(name)) : QString());
        }
        return texts.constFirst().isEmpty() ? QString() : texts.join(QChar(u'\n'));
    });
    match([&list](const QJsonObject& entry) {
        return identityOf(list, entry);
    });
    // The pairs that share the most names come first, so that a general entry does not take the version of another one.
    for (int count = static_cast<int>(list.partialNames.size()); count > 0; --count) {
        for (qsizetype i = 0; i < entries.size(); ++i) {
            for (qsizetype j = 0; places.at(i) < 0 && j < used.size(); ++j) {
                if (!places.contains(j)
                    && sharedNames(list, entries.at(i).toObject(), used.at(j).toObject()) == count) {
                    places[i] = j;
                }
            }
        }
    }
    if (list.isNameEnough) {
        match([&list](const QJsonObject& entry) {
            return textOf(entry, QLatin1StringView(list.names.front())).toLower();
        });
    }
    return places;
}

/// The good entries of @p entries. @p place says where the list is, for the path and for the user.
QJsonArray checkedEntries(const ConfigList& list, const QJsonArray& entries, const QJsonArray& used,
                          const QString& path, const QString& place, QList<ConfigMistake>& mistakes)
{
    const QList<qsizetype> places = placesBefore(list, entries, used);
    QJsonArray checked;
    for (qsizetype i = 0; i < entries.size(); ++i) {
        const QJsonValue entry = entries.at(i);
        const QJsonValue before = places.at(i) < 0 ? QJsonValue(QJsonValue::Undefined) : used.at(places.at(i));
        const QString entryPath = QStringLiteral("%1[%2]").arg(path).arg(i);
        const QString label = labelOf(list, entry, i);
        const QString reason = entryMistake(list, entry);
        const QLatin1StringView outputs = OutputList.path;
        if (reason.isEmpty() && list.path == QLatin1StringView("displayProfiles")
            && entry.toObject().contains(outputs)) {
            QJsonObject profile = entry.toObject();
            profile.insert(outputs,
                           checkedEntries(OutputList, profile.value(outputs).toArray(),
                                          before.toObject().value(outputs).toArray(), entryPath + u'.' + outputs,
                                          QStringLiteral(" of ") + label, mistakes));
            checked.append(profile);
            continue;
        }
        if (reason.isEmpty()) {
            checked.append(entry);
            continue;
        }
        if (!before.isUndefined()) {
            checked.append(before);
        }
        mistakes.append({entryPath, QStringLiteral("in %1%2, %3").arg(label, place, reason),
                         before.isUndefined() ? ConfigMistake::Remedy::LeavesOut : ConfigMistake::Remedy::KeepsEntry});
    }
    return checked;
}

QJsonValue valueAt(const QJsonObject& root, const QStringList& path)
{
    QJsonValue value = root;
    for (const QString& name : path) {
        value = value.isObject() ? value.toObject().value(name) : QJsonValue(QJsonValue::Undefined);
    }
    return value;
}

/// Sets the value at @p path, below objects that are there. An undefined value removes the key.
void setValueAt(QJsonObject& object, const QStringList& path, const QJsonValue& value)
{
    if (path.size() > 1) {
        QJsonObject inner = object.value(path.first()).toObject();
        setValueAt(inner, path.sliced(1), value);
        object.insert(path.first(), inner);
    } else if (value.isUndefined()) {
        object.remove(path.first());
    } else {
        object.insert(path.first(), value);
    }
}

/// The value of @p path in @p used, also when it has another spelling there
QJsonValue valueInUse(const QJsonObject& used, const QString& path,
                      const std::function<bool(const QString& name, const QJsonValue& value)>& isAccepted = {})
{
    const auto spellings = std::ranges::find_if(Spellings, [&path](const auto& names) {
        return std::ranges::contains(names, path);
    });
    if (spellings == std::end(Spellings)) {
        return valueAt(used, path.split(u'.'));
    }
    qsizetype depth = 0;
    for (const QLatin1StringView name : *spellings) {
        const QStringList names = QString(name).split(u'.');
        // reload() does not read "gestures.topLeft" when "gestures.hotCorners" is there.
        if (name.isEmpty() || names.size() < depth) {
            break;
        }
        const QJsonValue section = valueAt(used, names.first(names.size() - 1));
        if (section.isObject()) {
            depth = names.size();
        }
        if (const QJsonValue value = section.toObject().value(names.last());
            !value.isUndefined() && (!isAccepted || isAccepted(name, value))) {
            return value;
        }
    }
    return QJsonValue::Undefined;
}

/// Each variable of the environment counts alone, as the entries of a list do.
void checkEnvironment(QJsonObject& root, const QJsonObject& used, const QString& path, QList<ConfigMistake>& mistakes)
{
    const QStringList names = path.split(u'.');
    const QJsonValue value = valueAt(root, names);
    if (!value.isObject()) {
        return;
    }
    const QJsonObject before = valueInUse(used, path).toObject();
    const QJsonObject variables = value.toObject();
    QJsonObject checked = variables;
    for (auto it = variables.begin(); it != variables.end(); ++it) {
        const bool isAllowed = isValidEnvironmentName(it.key().trimmed());
        QString reason;
        if (!isAllowed) {
            reason = QStringLiteral("the name is not allowed");
        } else if (!it.value().isString()) {
            reason = QStringLiteral("the value must be text");
        } else if (it.value().toString().contains(QChar(u'\0'))) {
            reason = QStringLiteral("the value has a null character");
        } else {
            continue;
        }
        // reload() trims the names, and the last one of the same names counts.
        QJsonValue valueBefore(QJsonValue::Undefined);
        for (auto other = before.begin(); other != before.end(); ++other) {
            if (other.key().trimmed() == it.key().trimmed()) {
                valueBefore = other.value();
            }
        }
        bool hasGoodTwin = false;
        for (auto other = variables.begin(); other != variables.end(); ++other) {
            hasGoodTwin = hasGoodTwin
                || (other.key().trimmed() == it.key().trimmed() && other.value().isString()
                    && !other.value().toString().contains(QChar(u'\0')));
        }
        // A refused name never counts, also when @p used has it.
        const bool hasBefore = isAllowed && !hasGoodTwin && !valueBefore.isUndefined();
        if (hasBefore) {
            checked.insert(it.key(), valueBefore);
        } else {
            checked.remove(it.key());
        }
        mistakes.append({path + u'.' + it.key(),
                         QStringLiteral("in the environment variable \"%1\", %2").arg(it.key(), reason),
                         hasBefore ? ConfigMistake::Remedy::KeepsEntry : ConfigMistake::Remedy::LeavesOut});
    }
    setValueAt(root, names, checked);
}

} // namespace

bool isCommand(const QJsonValue& value)
{
    if (value.isString()) {
        const QStringList parts = QProcess::splitCommand(value.toString());
        return !parts.isEmpty() && !parts.first().isEmpty();
    }
    return isTextList(value) && !value.toArray().first().toString().isEmpty();
}

QString listEntryMistake(QLatin1StringView path, const QJsonValue& entry)
{
    const auto list = std::ranges::find(Lists, path, &ConfigList::path);
    return list == std::end(Lists) ? QString() : entryMistake(*list, entry);
}

QString listEntryIdentity(QLatin1StringView path, const QJsonValue& entry)
{
    const auto list = std::ranges::find(Lists, path, &ConfigList::path);
    return list == std::end(Lists) ? QString() : list->identity(entry.toObject());
}

QJsonObject withOneSpelling(const QJsonObject& root, const std::function<bool(const QString& path)>& isIncluded)
{
    const auto isGood = [](const QString& name, const QJsonValue& value) {
        const auto key = std::ranges::find(Keys, name, &ConfigKey::path);
        return key == std::end(Keys) || wrongValueReason(*key, value).isEmpty();
    };
    QJsonObject result = root;
    for (const auto& names : Spellings) {
        const QString path(names.front());
        if (isIncluded && !isIncluded(path)) {
            continue;
        }
        bool hasOther = false;
        for (const QLatin1StringView name : std::span(names).subspan(1)) {
            const QStringList place = QString(name).split(u'.');
            if (!name.isEmpty() && !valueAt(root, place).isUndefined()) {
                setValueAt(result, place, QJsonValue::Undefined);
                hasOther = true;
            }
        }
        if (!hasOther) {
            continue;
        }
        QJsonValue value = valueInUse(root, path, isGood);
        if (value.isUndefined()) {
            value = valueInUse(root, path);
        }
        const QStringList place = path.split(u'.');
        if (!value.isUndefined() || !valueAt(result, place).isUndefined()) {
            setValueAt(result, place, value);
        }
    }
    return result;
}

std::span<const ConfigKey> configKeys()
{
    return Keys;
}

bool isEntryList(const ConfigKey& key)
{
    return std::ranges::contains(Lists, key.path, &ConfigList::path);
}

QString firstSpelling(const QString& path)
{
    const auto spellings = std::ranges::find_if(Spellings, [&path](const auto& names) {
        return std::ranges::contains(names, path);
    });
    return spellings == std::end(Spellings) ? path : QString(spellings->front());
}

std::expected<const ConfigKey*, QString> findConfigKey(const QString& path)
{
    if (const QString first = firstSpelling(path); first != path) {
        return std::unexpected(QStringLiteral("%1 is another name of %2. Use %2").arg(path, first));
    }
    if (const auto key = std::ranges::find(Keys, path, &ConfigKey::path); key != std::end(Keys)) {
        return key;
    }
    if (path == QLatin1StringView("idle") || path.startsWith(QLatin1StringView("idle."))) {
        return std::unexpected(QStringLiteral("There is no setting %1. The idle times of Phosphor are "
                                              "session.idleLockTimeoutSec and session.idleDpmsTimeoutSec")
                                   .arg(path));
    }
    // The nearest section that exists. Without one, these are the names at the root.
    QString section = path + u'.';
    const auto isInSection = [&section](const ConfigKey& key) {
        return key.path.startsWith(section);
    };
    while (!section.isEmpty() && std::ranges::none_of(Keys, isInSection)) {
        section.truncate(section.lastIndexOf(u'.', -2) + 1);
    }
    QStringList names;
    for (const ConfigKey& key : Keys) {
        if (isInSection(key) && firstSpelling(key.path) == key.path) {
            const QString name = QString(key.path).sliced(section.size()).section(u'.', 0, 0);
            if (!names.contains(section + name)) {
                names.append(section + name);
            }
        }
    }
    return std::unexpected(
        QStringLiteral("There is no setting %1. These are possible: %2").arg(path, names.join(QStringLiteral(", "))));
}

QJsonValue configValue(const QJsonObject& root, const ConfigKey& key)
{
    const QJsonValue value = valueInUse(root, key.path, [](const QString& name, const QJsonValue& value) {
        const auto spelled = std::ranges::find(Keys, name, &ConfigKey::path);
        return spelled == std::end(Keys) || wrongValueReason(*spelled, value).isEmpty();
    });
    return value.isUndefined() || !wrongValueReason(key, value).isEmpty() ? QJsonValue(QJsonValue::Undefined) : value;
}

std::expected<QJsonObject, QString> withConfigValue(const QJsonObject& root, const ConfigKey& key,
                                                    const QJsonValue& value)
{
    const QStringList path = QString(key.path).split(u'.');
    for (qsizetype depth = 1; depth < path.size(); ++depth) {
        const QJsonValue section = valueAt(root, path.first(depth));
        if (!section.isUndefined() && !section.isObject()) {
            return std::unexpected(
                QStringLiteral("%1 must be an object of settings").arg(path.first(depth).join(u'.')));
        }
    }
    // One hot corner in the new form hides all of them in the old form, so they change together.
    const QString group = path.first(std::min<qsizetype>(path.size(), 2)).join(u'.');
    QJsonObject result = withOneSpelling(root, [&group](const QString& name) {
        return name == group || name.startsWith(group + u'.');
    });
    if (!value.isUndefined()) {
        setValueAt(result, path, value);
        return result;
    }
    // A section that gets empty goes away too. An empty `display.newOutputFallback` is a rule of its own.
    for (qsizetype depth = path.size(); depth > 0; --depth) {
        const QJsonValue present = valueAt(result, path.first(depth));
        if (present.isUndefined() || (depth < path.size() && !present.toObject().isEmpty())) {
            break;
        }
        setValueAt(result, path.first(depth), QJsonValue::Undefined);
    }
    return result;
}

QString wrongValueReason(const ConfigKey& key, const QJsonValue& value)
{
    const QString path(key.path);
    switch (key.type) {
    case ConfigKey::Type::Bool:
        return value.isBool() ? QString() : QStringLiteral("%1 must be true or false").arg(path);
    case ConfigKey::Type::Text:
        return value.isString() ? QString() : QStringLiteral("%1 must be text").arg(path);
    case ConfigKey::Type::WholeNumber:
        return isWholeNumberIn(value, key.min, key.max) ? QString()
                                                        : QStringLiteral("%1 must be a whole number from %2 to %3")
                                                              .arg(path)
                                                              .arg(key.min, 0, 'f', 0)
                                                              .arg(key.max, 0, 'f', 0);
    case ConfigKey::Type::Number:
        return value.isDouble() && value.toDouble() >= key.min && value.toDouble() <= key.max
            ? QString()
            : QStringLiteral("%1 must be a number from %2 to %3").arg(path).arg(key.min).arg(key.max);
    case ConfigKey::Type::Word:
        return key.isGood(value) ? QString() : QStringLiteral("%1 must be one of: %2").arg(path, key.words);
    case ConfigKey::Type::Other:
        return key.isGood(value) ? QString() : QStringLiteral("%1 must be %2").arg(path, key.form);
    }
    return {};
}

CheckedConfig checkConfig(const QJsonObject& root, const QJsonObject& used)
{
    CheckedConfig checked{.root = root, .mistakes = {}};
    // Without a wrong value, a good one in another spelling counts. Else the value from before does.
    const auto otherSpelling = [](const QJsonObject& without, const ConfigKey& key) {
        const QJsonValue other = valueInUse(without, key.path);
        return other.isUndefined() || !wrongValueReason(key, other).isEmpty() ? QJsonValue(QJsonValue::Undefined)
                                                                              : other;
    };
    for (const ConfigKey& key : Keys) {
        const QStringList path = QString(key.path).split(u'.');
        for (qsizetype depth = 1; depth < path.size(); ++depth) {
            const QStringList section = path.first(depth);
            const QJsonValue value = valueAt(checked.root, section);
            if (!value.isUndefined() && !value.isObject()) {
                const QString name = section.join(u'.');
                checked.mistakes.append({name, QStringLiteral("%1 must be an object of settings").arg(name)});
                setValueAt(checked.root, section, QJsonValue::Undefined);
                const QJsonObject outside = checked.root;
                const QJsonValue before = valueAt(used, section);
                setValueAt(checked.root, section, before);
                for (const ConfigKey& inner : Keys) {
                    if (!inner.path.startsWith(name + u'.')) {
                        continue;
                    }
                    QJsonValue ofInner = otherSpelling(outside, inner);
                    if (ofInner.isUndefined() && !before.isObject()) {
                        ofInner = valueInUse(used, inner.path);
                    }
                    if (!ofInner.isUndefined()) {
                        setValueAt(checked.root, QString(inner.path).split(u'.'), ofInner);
                    }
                }
            }
        }
        const QJsonValue value = valueAt(checked.root, path);
        const QString reason = value.isUndefined() ? QString() : wrongValueReason(key, value);
        if (!reason.isEmpty()) {
            checked.mistakes.append({key.path, reason});
            setValueAt(checked.root, path, QJsonValue::Undefined);
            if (otherSpelling(checked.root, key).isUndefined()) {
                const QJsonValue before = valueInUse(used, key.path);
                setValueAt(checked.root, path, before);
                // Another spelling can hide this one, and the value would then only look as if it counts.
                if (valueInUse(checked.root, key.path) != before) {
                    setValueAt(checked.root, path, QJsonValue::Undefined);
                }
            }
        }
    }
    for (const ConfigList& list : Lists) {
        const QStringList path = QString(list.path).split(u'.');
        if (const QJsonValue entries = valueAt(checked.root, path); entries.isArray()) {
            setValueAt(checked.root, path,
                       checkedEntries(list, entries.toArray(), valueAt(used, path).toArray(), list.path, QString(),
                                      checked.mistakes));
        }
    }
    for (const QLatin1StringView path : {QLatin1StringView("startup.environment"), QLatin1StringView("startup.env")}) {
        checkEnvironment(checked.root, used, path, checked.mistakes);
    }
    return checked;
}

namespace {

void addUnknownKeys(const QJsonObject& object, std::span<const ConfigKey> keys, const QString& prefix,
                    const QString& shownPrefix, QStringList& unknown)
{
    for (auto it = object.begin(); it != object.end(); ++it) {
        const QString path = prefix + it.key();
        const bool isKey = std::ranges::contains(keys, path, &ConfigKey::path);
        const QString section = path + u'.';
        const bool isSection = !isKey && std::ranges::any_of(keys, [&section](const ConfigKey& key) {
            return key.path.startsWith(section);
        });
        if (isSection) {
            addUnknownKeys(it.value().toObject(), keys, section, shownPrefix + it.key() + u'.', unknown);
        } else if (!isKey) {
            unknown.append(shownPrefix + it.key());
        }
    }
}

void addUnknownEntryKeys(const ConfigList& list, const QJsonArray& entries, const QString& path, QStringList& unknown)
{
    for (qsizetype i = 0; i < entries.size(); ++i) {
        const QJsonObject entry = entries.at(i).toObject();
        const QString prefix = QStringLiteral("%1[%2].").arg(path).arg(i);
        addUnknownKeys(entry, list.keys, QString(), prefix, unknown);
        if (list.path == QLatin1StringView("displayProfiles")) {
            addUnknownEntryKeys(OutputList, entry.value(OutputList.path).toArray(), prefix + OutputList.path, unknown);
        }
    }
}

} // namespace

QStringList unknownConfigKeys(const QJsonObject& root)
{
    QStringList unknown;
    addUnknownKeys(root, Keys, QString(), QString(), unknown);
    for (const ConfigList& list : Lists) {
        addUnknownEntryKeys(list, valueAt(root, QString(list.path).split(u'.')).toArray(), list.path, unknown);
    }
    return unknown;
}

QString settingMistake(const ConfigKey& key, const QJsonValue& value, const QJsonValue& present)
{
    const auto rootWith = [&key](const QJsonValue& of) {
        QJsonObject root;
        setValueAt(root, QString(key.path).split(u'.'), of);
        return root;
    };
    const QJsonObject root = rootWith(value);
    if (const QList<ConfigMistake> mistakes = checkConfig(root, {}).mistakes; !mistakes.isEmpty()) {
        return mistakes.first().reason;
    }
    const auto nameOf = [](const QString& path) {
        return path.sliced(path.lastIndexOf(QLatin1StringView("].")) + 2);
    };
    QStringList known;
    for (const QString& path : unknownConfigKeys(rootWith(present))) {
        known.append(nameOf(path));
    }
    for (const QString& path : unknownConfigKeys(root)) {
        if (!known.contains(nameOf(path))) {
            return QStringLiteral("%1 is no setting").arg(path);
        }
    }
    return {};
}

namespace {

QVariantMap schemaOf(const ConfigKey& key)
{
    const QLatin1StringView type("type");
    switch (key.type) {
    case ConfigKey::Type::Bool:
        return {{type, QStringLiteral("boolean")}};
    case ConfigKey::Type::Text:
        return {{type, QStringLiteral("string")}};
    case ConfigKey::Type::WholeNumber:
    case ConfigKey::Type::Number:
        return {{type, key.type == ConfigKey::Type::Number ? QStringLiteral("number") : QStringLiteral("integer")},
                {QStringLiteral("minimum"), key.min},
                {QStringLiteral("maximum"), key.max}};
    case ConfigKey::Type::Word: {
        const QStringList words = QString(key.words).split(QStringLiteral(", "));
        if (key.isGood != &isTransform) {
            return {{type, QStringLiteral("string")}, {QStringLiteral("enum"), words}};
        }
        // Each transform also has a number.
        QVariantList values(words.begin(), words.end());
        for (int number = 0; number < words.size(); ++number) {
            values.append(number);
        }
        return {{type, QStringList{QStringLiteral("string"), QStringLiteral("integer")}},
                {QStringLiteral("enum"), values}};
    }
    case ConfigKey::Type::Other: {
        QVariantMap schema{{QStringLiteral("description"), QStringLiteral("Must be %1.").arg(key.form)}};
        if (key.form.startsWith(QLatin1StringView("a list"))) {
            schema.insert(type, QStringLiteral("array"));
        } else if (key.form.startsWith(QLatin1StringView("an object"))) {
            schema.insert(type, QStringLiteral("object"));
        }
        return schema;
    }
    }
    return {};
}

QVariantMap propertiesOf(std::span<const ConfigKey> keys, const QString& prefix)
{
    QVariantMap properties;
    for (const ConfigKey& key : keys) {
        if (!key.path.startsWith(prefix)) {
            continue;
        }
        const QString rest = QString(key.path).sliced(prefix.size());
        const QString name = rest.section(u'.', 0, 0);
        if (name == rest) {
            properties.insert(name, schemaOf(key));
        } else if (!properties.contains(name)) {
            properties.insert(name,
                              QVariantMap{{QStringLiteral("type"), QStringLiteral("object")},
                                          {QStringLiteral("properties"), propertiesOf(keys, prefix + name + u'.')}});
        }
    }
    return properties;
}

QVariantMap listSchema(const ConfigList& list)
{
    QVariantMap properties = propertiesOf(list.keys, QString());
    if (list.path == QLatin1StringView("displayProfiles")) {
        properties.insert(OutputList.path, listSchema(OutputList));
    }
    return {
        {QStringLiteral("type"), QStringLiteral("array")},
        {QStringLiteral("items"),
         QVariantMap{{QStringLiteral("type"), QStringLiteral("object")}, {QStringLiteral("properties"), properties}}}};
}

} // namespace

QVariantMap configKeysSchema()
{
    QVariantMap properties = propertiesOf(Keys, QString());
    for (const ConfigList& list : Lists) {
        const QStringList path = QString(list.path).split(u'.');
        if (path.size() == 1) {
            properties.insert(path.first(), listSchema(list));
            continue;
        }
        // Each list below a section is directly in it.
        QVariantMap section = properties.value(path.first()).toMap();
        QVariantMap inner = section.value(QStringLiteral("properties")).toMap();
        inner.insert(path.last(), listSchema(list));
        section.insert(QStringLiteral("properties"), inner);
        properties.insert(path.first(), section);
    }
    return properties;
}

bool isValidEnvironmentName(const QString& name) noexcept
{
    if (name.isEmpty() || name.size() > 128) {
        return false;
    }
    for (qsizetype i = 0; i < name.size(); ++i) {
        const ushort uc = name.at(i).unicode();
        const bool isAlpha = (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') || uc == '_';
        const bool isDigit = (uc >= '0' && uc <= '9');
        if (i == 0 ? !isAlpha : (!isAlpha && !isDigit)) {
            return false;
        }
    }
    // Protect core session transport, compositor-managed, and loader/shell-hijack keys.
    if (name.startsWith(QLatin1String("LD_"))) {
        return false;
    }
    static constexpr QLatin1String kReservedKeys[] = {
        QLatin1String("WAYLAND_DISPLAY"),
        QLatin1String("PHOSPHOR_SOCKET"),
        QLatin1String("PHOSPHOR_PLACEMENT_SOCKET"),
        QLatin1String("XDG_SESSION_TYPE"),
        QLatin1String("DISPLAY"),
        QLatin1String("XAUTHORITY"),
        QLatin1String("XDG_CURRENT_DESKTOP"),
        QLatin1String("XDG_RUNTIME_DIR"),
        QLatin1String("XDG_SESSION_ID"),
        QLatin1String("DBUS_SESSION_BUS_ADDRESS"),
        QLatin1String("QT_QPA_PLATFORM"),
        QLatin1String("XCURSOR_THEME"),
        QLatin1String("XCURSOR_SIZE"),
        QLatin1String("GCONV_PATH"),
        QLatin1String("HOSTALIASES"),
        QLatin1String("BASH_ENV"),
        QLatin1String("ENV"),
        QLatin1String("IFS"),
    };
    for (const QLatin1String reserved : kReservedKeys) {
        if (name == reserved) {
            return false;
        }
    }
    return true;
}

bool parseOutputTransformValue(const QJsonValue& val, std::int32_t& outTransform)
{
    if (val.isDouble()) {
        if (!isWholeNumberIn(val, 0, 7)) {
            return false;
        }
        outTransform = val.toInt();
        return true;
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

bool isKeyCombination(const QString& combo)
{
    return !triggerOf({{QLatin1StringView("combo"), combo}}).isEmpty();
}

ConfigReport configReport(const QJsonObject& root)
{
    const auto lineOf = [](const QString& path, const QString& severity, const QString& message) {
        return QVariantMap{{QStringLiteral("path"), path},
                           {QStringLiteral("severity"), severity},
                           {QStringLiteral("message"), message}};
    };
    ConfigReport report;
    for (const QString& key : unknownConfigKeys(root)) {
        report.warnings.append(lineOf(key, QStringLiteral("warning"), QStringLiteral("Unknown setting.")));
    }
    for (const ConfigMistake& mistake : checkConfig(root, {}).mistakes) {
        report.errors.append(lineOf(mistake.path, QStringLiteral("error"), mistake.reason + QLatin1Char('.')));
    }
    return report;
}

} // namespace Phosphor
