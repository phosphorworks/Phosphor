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
#include <QFileInfo>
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

/// The command that calls @p function of Lambent, or runs @p otherwise when that call did not go out: there is no
/// Lambent, or one from before the function. After any other error or a timeout the change can be made already, so a
/// second command could make it twice. An old lambentctl has no exit code of its own for a missing connection.
std::vector<std::string> lambentOr(const std::string& function, const std::string& otherwise)
{
    return {"sh", "-c",
            "e=$(lambentctl call " + function
                + " 2>&1 >/dev/null); c=$?; case \"$c:$e\" in 0:*) ;; "
                  "3:*|126:*|127:*|*\"call: connect to \"*|1:*\"call: NO_SUCH_TARGET\"*|1:*\"call: NO_SUCH_FN\"*) exec "
                + otherwise + ";; *) printf '%s\\n' \"$e\" >&2; exit \"$c\";; esac"};
}

} // namespace

PhosphorConfigManager::PhosphorConfigManager(QString configPath)
    : m_configPath(configPath.isEmpty() ? defaultConfigPath() : std::move(configPath))
{
    m_data.binds = defaultSessionBinds();
}

std::vector<ConfigBindEntry> PhosphorConfigManager::defaultSessionBinds()
{
    std::vector<ConfigBindEntry> defaults;
    defaults.reserve(13);

    auto addDefault = [&](std::string id, std::string combo, std::string action, std::vector<std::string> command,
                          std::uint32_t flags = BindFlagNone) {
        ConfigBindEntry entry;
        entry.id = std::move(id);
        entry.combo = std::move(combo);
        if (!parseBindTrigger(entry.combo, entry.trigger, entry.mods, entry.keysym, entry.mouseButton,
                              entry.wheelDirection, entry.switchEvent)) {
            return;
        }
        entry.flags = flags;
        if (entry.trigger == BindTriggerKind::ModifierTap) {
            entry.flags &= ~BindFlagRepeat;
            entry.flags |= BindFlagOnRelease;
        }
        entry.action = std::move(action);
        entry.command = std::move(command);
        defaults.push_back(std::move(entry));
    };

    // Native compositor overview on lone Super tap.
    addDefault("default-overview", "Super", "overview", {});

    // Lambent shell triggers over lambentctl IPC.
    addDefault("default-launcher", "Super+space", {}, {"lambentctl", "call", "launcher.toggle"});
    addDefault("default-dashboard", "Super+d", {}, {"lambentctl", "call", "dashboard.toggle"});
    addDefault("default-lock", "Super+l", {}, {"lambentctl", "call", "lock.lock"});
    addDefault("default-control-center", "Super+c", {}, {"lambentctl", "call", "panels.toggle", "quick-settings"});
    addDefault("default-power", "Super+Shift+e", {}, {"lambentctl", "call", "panels.toggle", "power"});
    addDefault("default-cheatsheet", "Super+slash", {}, {"lambentctl", "call", "cheatsheet.toggle"});

    // Workspaces. The step keys are those of the shared placement defaults.
    for (int number = 1; number <= 9; ++number) {
        const std::string digit = std::to_string(number);
        addDefault("default-workspace-" + digit, "Super+" + digit, "workspace " + digit, {});
        addDefault("default-move-to-workspace-" + digit, "Super+Shift+" + digit, "move-to-workspace " + digit, {});
    }
    addDefault("default-workspace-prev", "Super+Ctrl+Up", "workspace-prev", {});
    addDefault("default-workspace-next", "Super+Ctrl+Down", "workspace-next", {});
    addDefault("default-move-to-workspace-prev", "Super+Ctrl+Alt+Page_Up", "move-to-workspace-prev", {});
    addDefault("default-move-to-workspace-next", "Super+Ctrl+Alt+Page_Down", "move-to-workspace-next", {});

    // Windows. A fast Alt+Tab changes between the last two windows, and a held Alt shows the switcher.
    addDefault("default-close", "Alt+F4", "close", {});
    addDefault("default-maximize", "Super+Page_Up", "maximize", {});
    addDefault("default-minimize", "Super+Page_Down", "minimize", {});
    addDefault("default-switch-windows", "Alt+Tab", "switch-windows", {}, BindFlagRepeat);
    addDefault("default-switch-windows-prev", "Alt+Shift+Tab", "switch-windows-prev", {}, BindFlagRepeat);
    addDefault("default-switch-app-windows", "Alt+Above_Tab", "switch-app-windows", {}, BindFlagRepeat);
    addDefault("default-switch-app-windows-prev", "Alt+Shift+Above_Tab", "switch-app-windows-prev", {}, BindFlagRepeat);
    addDefault("default-focus-next", "Super+Tab", "focus-next", {});
    addDefault("default-focus-prev", "Super+Shift+Tab", "focus-prev", {});
    addDefault("default-terminal", "Super+Return", {},
               {"sh", "-c",
                "if command -v xdg-terminal-exec >/dev/null; then exec xdg-terminal-exec; else exec afterglow; fi"});

    // Media and brightness keys. Lambent changes the value and shows it.
    addDefault("default-volume-up", "XF86AudioRaiseVolume", {},
               lambentOr("audio.changeVolume --arg delta=5", "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ 5%+"),
               BindFlagAllowWhenLocked | BindFlagRepeat);
    addDefault("default-volume-down", "XF86AudioLowerVolume", {},
               lambentOr("audio.changeVolume --arg delta=-5", "wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%-"),
               BindFlagAllowWhenLocked | BindFlagRepeat);
    addDefault("default-volume-mute", "XF86AudioMute", {},
               lambentOr("audio.toggleMuted", "wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle"), BindFlagAllowWhenLocked);
    addDefault("default-mic-mute", "XF86AudioMicMute", {},
               lambentOr("audio.toggleInputMuted", "wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle"),
               BindFlagAllowWhenLocked);
    addDefault("default-brightness-up", "XF86MonBrightnessUp", {},
               lambentOr("brightness.change --arg delta=5", "brightnessctl set +5% -q"),
               BindFlagAllowWhenLocked | BindFlagRepeat);
    addDefault("default-brightness-down", "XF86MonBrightnessDown", {},
               lambentOr("brightness.change --arg delta=-5", "brightnessctl set 5%- -q"),
               BindFlagAllowWhenLocked | BindFlagRepeat);

    return defaults;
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
    // Before the read. A write that comes later then gives a different fingerprint, and the watcher sees it.
    m_loadedFingerprint = ConfigFileFingerprint::read(m_configPath);
    m_lastError.clear();
    PhosphorConfigData next{};
    if (m_idleTimersOffByDefault) {
        next.idleLockTimeoutSec = 0;
        next.idleDpmsTimeoutSec = 0;
    }

    QFile file(m_configPath);
    if (!file.exists()) {
        next.decorationStyle = DecorationStyle::phosphorPreset();
        next.binds = defaultSessionBinds();
        m_loadedSurfacePacks.clear();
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
        next.decorationStyle = DecorationStyle::phosphorPreset();
        next.binds = defaultSessionBinds();
        m_loadedSurfacePacks.clear();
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
        next.decorationStyle = DecorationStyle::phosphorPreset();
        next.binds = defaultSessionBinds();
        m_loadedSurfacePacks.clear();
        m_data = std::move(next);
        m_usingDefaults = true;
        return false;
    }

    const QJsonObject root = doc.object();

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

    // 1. Decorations & surface packs (formal "phosphor" default preset underneath optional surface pack overrides).
    const QJsonObject decObj = root.value(QLatin1String("decorations")).toObject();
    bool hasExplicitBorderPack = false;
    bool hasExplicitShadowPack = false;
    if (decObj.value(QLatin1String("borderPack")).isString()) {
        const QString bp = decObj.value(QLatin1String("borderPack")).toString().trimmed();
        next.borderPackId = bp;
        hasExplicitBorderPack = !bp.isEmpty();
    }
    if (decObj.value(QLatin1String("shadowPack")).isString()) {
        const QString sp = decObj.value(QLatin1String("shadowPack")).toString().trimmed();
        next.shadowPackId = sp;
        hasExplicitShadowPack = !sp.isEmpty();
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

    const bool hasPathsOrParams = !next.surfacePackPaths.isEmpty() || !next.packParameterOverrides.isEmpty();
    const bool hasExplicitSurfacePackTheme = hasExplicitBorderPack || hasExplicitShadowPack || hasPathsOrParams;
    if (hasExplicitSurfacePackTheme) {
        const QString resolvedBorderPack = (hasExplicitBorderPack || hasPathsOrParams) ? next.borderPackId : QString();
        const QString resolvedShadowPack = (hasExplicitShadowPack || hasPathsOrParams) ? next.shadowPackId : QString();
        const auto packRes = resolveDecorationStyleFromSurfacePacks(next.surfacePackPaths, resolvedBorderPack,
                                                                    resolvedShadowPack, next.packParameterOverrides);
        next.decorationStyle = packRes.style;
        m_loadedSurfacePacks = packRes.loadedPacks;
    } else {
        next.decorationStyle = DecorationStyle::phosphorPreset();
        m_loadedSurfacePacks.clear();
    }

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
        (void)parseClampedInt(decObj.value(QLatin1String("titleBarHeight")), 0, 128,
                              next.decorationStyle.titleBarHeight);
    }
    if (decObj.contains(QLatin1String("borderWidth"))) {
        (void)parseClampedInt(decObj.value(QLatin1String("borderWidth")), 0, 32, next.decorationStyle.borderWidth);
    }
    if (decObj.contains(QLatin1String("inactiveBorderWidth"))) {
        (void)parseClampedInt(decObj.value(QLatin1String("inactiveBorderWidth")), 0, 32,
                              next.decorationStyle.inactiveBorderWidth);
    }
    if (decObj.contains(QLatin1String("cornerRadius"))) {
        std::int32_t parsedRad = 0;
        if (parseClampedInt(decObj.value(QLatin1String("cornerRadius")), 0, 64, parsedRad)) {
            const auto r = static_cast<std::uint16_t>(parsedRad);
            next.decorationStyle.cornerRadii = {r, r, r, r};
        }
    }
    if (decObj.value(QLatin1String("cornerRadii")).isArray()) {
        const QJsonArray arr = decObj.value(QLatin1String("cornerRadii")).toArray();
        if (arr.size() == 4) {
            for (int i = 0; i < 4; ++i) {
                std::int32_t parsedCorner = 0;
                if (parseClampedInt(arr[i], 0, 64, parsedCorner)) {
                    next.decorationStyle.cornerRadii[static_cast<std::size_t>(i)] =
                        static_cast<std::uint16_t>(parsedCorner);
                }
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
    if (decObj.value(QLatin1String("shadowEnabled")).isBool()) {
        next.decorationStyle.shadowEnabled = decObj.value(QLatin1String("shadowEnabled")).toBool();
    }
    if (decObj.contains(QLatin1String("shadowRadius"))) {
        (void)parseClampedInt(decObj.value(QLatin1String("shadowRadius")), 0, 128, next.decorationStyle.shadowRadius);
    }
    if (decObj.contains(QLatin1String("shadowOffsetX"))) {
        (void)parseClampedInt(decObj.value(QLatin1String("shadowOffsetX")), -64, 64,
                              next.decorationStyle.shadowOffsetX);
    }
    if (decObj.contains(QLatin1String("shadowOffsetY"))) {
        (void)parseClampedInt(decObj.value(QLatin1String("shadowOffsetY")), -64, 64,
                              next.decorationStyle.shadowOffsetY);
    }
    if (decObj.contains(QLatin1String("shadowColor"))) {
        (void)parseColorString(decObj.value(QLatin1String("shadowColor")).toString(), next.decorationStyle.shadowColor);
    }
    auto parseButtonList = [](const QJsonValue& val, std::array<SsdButton, 5>& outArr, std::uint8_t& outCount) {
        if (!val.isArray()) {
            return;
        }
        outArr = {SsdButton::None, SsdButton::None, SsdButton::None, SsdButton::None, SsdButton::None};
        outCount = 0;
        for (const QJsonValue& item : val.toArray()) {
            if (!item.isString() || outCount >= 5u) {
                continue;
            }
            const QByteArray raw = item.toString().trimmed().toLower().toUtf8();
            SsdButton btn = SsdButton::None;
            if (parseSsdButton(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), btn)) {
                outArr[outCount++] = btn;
            }
        }
    };
    if (decObj.contains(QLatin1String("leftButtons"))) {
        parseButtonList(decObj.value(QLatin1String("leftButtons")), next.decorationStyle.leftButtons,
                        next.decorationStyle.leftButtonCount);
    }
    if (decObj.contains(QLatin1String("rightButtons"))) {
        parseButtonList(decObj.value(QLatin1String("rightButtons")), next.decorationStyle.rightButtons,
                        next.decorationStyle.rightButtonCount);
    }
    if (decObj.value(QLatin1String("decorationTheme")).isString()) {
        next.decorationStyle.decorationTheme =
            decObj.value(QLatin1String("decorationTheme")).toString().trimmed().toStdString();
    }
    if (decObj.value(QLatin1String("themeFollowsPalette")).isBool()) {
        next.decorationStyle.themeFollowsPalette = decObj.value(QLatin1String("themeFollowsPalette")).toBool();
    }
    if (decObj.value(QLatin1String("themeSearchPaths")).isArray()) {
        for (const QJsonValue& item : decObj.value(QLatin1String("themeSearchPaths")).toArray()) {
            if (item.isString()) {
                const QString cleaned = QDir::cleanPath(item.toString().trimmed());
                if (!cleaned.isEmpty()) {
                    const std::string stdPath = cleaned.toStdString();
                    if (std::find(next.decorationStyle.themeSearchPaths.begin(),
                                  next.decorationStyle.themeSearchPaths.end(), stdPath)
                        == next.decorationStyle.themeSearchPaths.end()) {
                        next.decorationStyle.themeSearchPaths.push_back(stdPath);
                    }
                }
            }
        }
    }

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
            if (parseClampedInt(curObj.value(QLatin1String("size")), 16, 96, next.cursor.size)) {
                next.cursor.sizeExplicit = true;
            }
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

    const bool hasBindsArray = root.value(QLatin1String("binds")).isArray();
    bool explicitUseDefaults = false;
    if (root.contains(QLatin1String("useDefaultBinds"))) {
        if (root.value(QLatin1String("useDefaultBinds")).isBool()) {
            explicitUseDefaults = true;
        } else {
            qCWarning(lcPhosphorConfig) << "Ignoring non-boolean useDefaultBinds value";
        }
    }
    next.useDefaultBinds = explicitUseDefaults ? root.value(QLatin1String("useDefaultBinds")).toBool() : !hasBindsArray;
    if (next.useDefaultBinds) {
        next.binds = defaultSessionBinds();
    }

    auto sameTriggerOrId = [](const ConfigBindEntry& a, const ConfigBindEntry& b) noexcept -> bool {
        if (!a.id.empty() && a.id == b.id) {
            return true;
        }
        return a.trigger == b.trigger && a.mods == b.mods && a.keysym == b.keysym && a.mouseButton == b.mouseButton
            && a.wheelDirection == b.wheelDirection && a.switchEvent == b.switchEvent && a.submap == b.submap;
    };

    if (hasBindsArray) {
        const QJsonArray arr = root.value(QLatin1String("binds")).toArray();
        int idx = 0;
        for (const QJsonValue& val : arr) {
            if (!val.isObject()) {
                continue;
            }
            const QJsonObject obj = val.toObject();
            const bool disabled =
                obj.value(QLatin1String("disabled")).isBool() && obj.value(QLatin1String("disabled")).toBool();
            const std::string rawId = obj.value(QLatin1String("id")).toString().trimmed().toStdString();
            const std::string combo = obj.value(QLatin1String("combo")).toString().trimmed().toStdString();
            BindTriggerKind trigger = BindTriggerKind::Key;
            std::uint32_t mods = 0;
            std::uint32_t keysym = 0;
            std::uint32_t mouseBtn = 0;
            WheelDirection wheel = WheelDirection::None;
            SwitchEventKind swEv = SwitchEventKind::None;
            const bool hasCombo = !combo.empty();
            if (hasCombo) {
                if (!parseBindTrigger(combo, trigger, mods, keysym, mouseBtn, wheel, swEv)) {
                    qCWarning(lcPhosphorConfig) << "Skipping invalid bind combo:" << QString::fromStdString(combo);
                    continue;
                }
            } else if (!disabled || rawId.empty()) {
                qCWarning(lcPhosphorConfig) << "Skipping bind without valid combo:" << QString::fromStdString(combo);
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
            if (disabled) {
                if (next.useDefaultBinds) {
                    for (auto it = next.binds.begin(); it != next.binds.end();) {
                        const bool idMatch = !rawId.empty() && it->id == rawId;
                        const bool triggerMatch = hasCombo && it->trigger == trigger && it->mods == mods
                            && it->keysym == keysym && it->mouseButton == mouseBtn && it->wheelDirection == wheel
                            && it->switchEvent == swEv && it->submap == submap;
                        if (idMatch || triggerMatch) {
                            it = next.binds.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                ++idx;
                continue;
            }
            std::string action;
            std::vector<std::string> cmd;
            if (!parseBindPayload(obj, action, cmd)) {
                continue;
            }
            ConfigBindEntry entry;
            entry.id = rawId;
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
            if (entry.trigger == BindTriggerKind::ModifierTap) {
                entry.flags &= ~BindFlagRepeat;
                entry.flags |= BindFlagOnRelease;
            }
            entry.submap = std::move(submap);
            entry.action = std::move(action);
            entry.command = std::move(cmd);
            if (next.useDefaultBinds) {
                std::size_t firstMatchIdx = std::string::npos;
                for (std::size_t i = 0; i < next.binds.size();) {
                    if (sameTriggerOrId(next.binds[i], entry)) {
                        if (firstMatchIdx == std::string::npos) {
                            firstMatchIdx = i;
                            ++i;
                        } else {
                            next.binds.erase(next.binds.begin() + static_cast<std::ptrdiff_t>(i));
                        }
                    } else {
                        ++i;
                    }
                }
                if (firstMatchIdx != std::string::npos) {
                    next.binds[firstMatchIdx] = std::move(entry);
                } else {
                    next.binds.push_back(std::move(entry));
                }
            } else {
                next.binds.push_back(std::move(entry));
            }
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
        next.idleLockTimeoutSec = std::clamp<std::int32_t>(
            sessObj.value(QLatin1String("idleLockTimeoutSec")).toInt(next.idleLockTimeoutSec), 0, 86400);
    }
    if (sessObj.contains(QLatin1String("idleDpmsTimeoutSec"))) {
        next.idleDpmsTimeoutSec = std::clamp<std::int32_t>(
            sessObj.value(QLatin1String("idleDpmsTimeoutSec")).toInt(next.idleDpmsTimeoutSec), 0, 86400);
    }

    // 6. Effects (Phase 12).
    const QJsonObject fxObj = root.value(QLatin1String("effects")).toObject();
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
            static_cast<std::uint32_t>(std::clamp<int>(fxObj.value(QLatin1String("windowAnimMs")).toInt(160), 0, 2000));
    }

    // 6b. Layer-shell overview rules (workspace#151).
    if (root.contains(QLatin1String("layerRules"))) {
        const QJsonValue lrVal = root.value(QLatin1String("layerRules"));
        if (!lrVal.isArray()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-array layerRules configuration section";
        } else {
            for (const QJsonValue& item : lrVal.toArray()) {
                if (!item.isObject()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-object layerRules entry";
                    continue;
                }
                const QJsonObject obj = item.toObject();
                const QJsonValue nsVal = obj.value(QLatin1String("namespace"));
                if (!nsVal.isString()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring layerRules entry with missing or non-string namespace";
                    continue;
                }
                const QString trimmed = nsVal.toString().trimmed();
                if (trimmed.isEmpty() || trimmed.size() > 128) {
                    qCWarning(lcPhosphorConfig) << "Ignoring layerRules entry with empty or oversized namespace";
                    continue;
                }
                LayerRule rule;
                rule.namespacePattern = trimmed.toStdString();
                if (obj.contains(QLatin1String("overviewBackdrop"))) {
                    const QJsonValue bdVal = obj.value(QLatin1String("overviewBackdrop"));
                    if (bdVal.isBool()) {
                        rule.overviewBackdrop = bdVal.toBool();
                    } else {
                        qCWarning(lcPhosphorConfig)
                            << "Ignoring non-boolean layerRules.overviewBackdrop for namespace:" << trimmed;
                    }
                }
                if (obj.contains(QLatin1String("hideInOverview"))) {
                    const QJsonValue hideVal = obj.value(QLatin1String("hideInOverview"));
                    if (hideVal.isBool()) {
                        rule.hideInOverview = hideVal.toBool();
                    } else {
                        qCWarning(lcPhosphorConfig)
                            << "Ignoring non-boolean layerRules.hideInOverview for namespace:" << trimmed;
                    }
                }
                next.layerRules.push_back(std::move(rule));
            }
        }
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
            if (dispObj.value(QLatin1String("newOutputFallback")).isObject()) {
                const QJsonObject fbObj = dispObj.value(QLatin1String("newOutputFallback")).toObject();
                next.newOutputFallback.configured = true;
                if (fbObj.value(QLatin1String("placement")).isString()) {
                    const QString pl = fbObj.value(QLatin1String("placement")).toString().trimmed().toLower();
                    if (pl == QLatin1String("right") || pl == QLatin1String("left") || pl == QLatin1String("above")
                        || pl == QLatin1String("below") || pl == QLatin1String("mirror-primary")) {
                        next.newOutputFallback.placement = pl;
                    }
                }
                if (fbObj.value(QLatin1String("scale")).isDouble()) {
                    const double s = fbObj.value(QLatin1String("scale")).toDouble();
                    if (std::isfinite(s) && s >= 0.1 && s <= 16.0) {
                        next.newOutputFallback.scale = s;
                    }
                }
                if (fbObj.contains(QLatin1String("transform"))) {
                    std::int32_t tr = 0;
                    if (parseOutputTransformValue(fbObj.value(QLatin1String("transform")), tr)) {
                        next.newOutputFallback.transform = tr;
                    }
                }
                if (fbObj.value(QLatin1String("vrr")).isString()) {
                    const QByteArray raw = fbObj.value(QLatin1String("vrr")).toString().toUtf8();
                    VrrMode parsed = VrrMode::Off;
                    if (parseVrrMode(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), parsed)) {
                        next.newOutputFallback.vrr = parsed;
                    }
                }
                if (fbObj.value(QLatin1String("hdr")).isBool()) {
                    next.newOutputFallback.hdr = fbObj.value(QLatin1String("hdr")).toBool();
                }
            }
        }
    }

    auto parseOutputEntryObj = [](const QJsonObject& obj, OutputConfigEntry& entry) -> bool {
        entry.name = obj.value(QLatin1String("name")).toString().trimmed();
        entry.make = obj.value(QLatin1String("make")).toString().trimmed();
        entry.model = obj.value(QLatin1String("model")).toString().trimmed();
        entry.serial = obj.value(QLatin1String("serial")).toString().trimmed();
        if (entry.name.isEmpty() && entry.make.isEmpty() && entry.model.isEmpty() && entry.serial.isEmpty()) {
            return false;
        }
        if (obj.value(QLatin1String("enabled")).isBool()) {
            entry.enabled = obj.value(QLatin1String("enabled")).toBool();
        }
        if (obj.value(QLatin1String("primary")).isBool()) {
            entry.primary = obj.value(QLatin1String("primary")).toBool();
        }
        if (obj.value(QLatin1String("mirrorOf")).isString()) {
            entry.mirrorOf = obj.value(QLatin1String("mirrorOf")).toString().trimmed();
        }
        if (obj.value(QLatin1String("width")).isDouble() && obj.value(QLatin1String("height")).isDouble()) {
            const double dw = obj.value(QLatin1String("width")).toDouble();
            const double dh = obj.value(QLatin1String("height")).toDouble();
            if (std::isfinite(dw) && std::isfinite(dh) && dw >= 1.0 && dw <= 16384.0 && dh >= 1.0 && dh <= 16384.0) {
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
        if (obj.value(QLatin1String("vrr")).isString()) {
            const QByteArray raw = obj.value(QLatin1String("vrr")).toString().toUtf8();
            VrrMode parsed = VrrMode::Off;
            if (parseVrrMode(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), parsed)) {
                entry.vrr = parsed;
            }
        }
        if (obj.value(QLatin1String("directScanout")).isBool()) {
            entry.directScanout = obj.value(QLatin1String("directScanout")).toBool();
        }
        if (obj.value(QLatin1String("vfrIdle")).isBool()) {
            entry.vfrIdle = obj.value(QLatin1String("vfrIdle")).toBool();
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
        if (obj.value(QLatin1String("hdrMinLuminance")).isDouble()) {
            const double v = obj.value(QLatin1String("hdrMinLuminance")).toDouble();
            if (std::isfinite(v) && v >= 0.0 && v <= 100.0) {
                entry.hdrMinLuminance = v;
            }
        }
        if (obj.value(QLatin1String("hdrMaxLuminance")).isDouble()) {
            const double v = obj.value(QLatin1String("hdrMaxLuminance")).toDouble();
            if (std::isfinite(v) && v >= 0.0 && v <= 10000.0) {
                entry.hdrMaxLuminance = v;
            }
        }
        if (obj.value(QLatin1String("nightLight")).isBool()) {
            entry.nightLight = obj.value(QLatin1String("nightLight")).toBool();
        }
        if (obj.value(QLatin1String("customModes")).isArray()) {
            for (const QJsonValue& mv : obj.value(QLatin1String("customModes")).toArray()) {
                if (!mv.isObject()) {
                    continue;
                }
                const QJsonObject mo = mv.toObject();
                const double mw = mo.value(QLatin1String("width")).toDouble(0.0);
                const double mh = mo.value(QLatin1String("height")).toDouble(0.0);
                const double mr = mo.value(QLatin1String("refreshMilliHz")).toDouble(60000.0);
                if (std::isfinite(mw) && std::isfinite(mh) && std::isfinite(mr) && mw >= 320.0 && mw <= 16384.0
                    && mh >= 200.0 && mh <= 16384.0 && mr >= 1000.0 && mr <= 1000000.0) {
                    entry.customModes.push_back(OutputModeInfo{static_cast<std::int32_t>(std::lround(mw)),
                                                               static_cast<std::int32_t>(std::lround(mh)),
                                                               static_cast<std::int32_t>(std::lround(mr)), false});
                }
            }
        }
        return true;
    };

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
                OutputConfigEntry entry;
                if (parseOutputEntryObj(item.toObject(), entry)) {
                    next.outputs.push_back(std::move(entry));
                }
            }
        }
    }

    // 7c. Named display profiles (Tier 2D).
    if (root.value(QLatin1String("activeDisplayProfile")).isString()) {
        next.activeDisplayProfile = root.value(QLatin1String("activeDisplayProfile")).toString().trimmed();
    }
    if (root.value(QLatin1String("displayProfiles")).isArray()) {
        for (const QJsonValue& pv : root.value(QLatin1String("displayProfiles")).toArray()) {
            if (!pv.isObject()) {
                continue;
            }
            const QJsonObject pObj = pv.toObject();
            DisplayProfileConfig prof;
            prof.name = pObj.value(QLatin1String("name")).toString().trimmed();
            if (prof.name.isEmpty() || prof.name.size() > 64) {
                continue;
            }
            if (pObj.value(QLatin1String("outputs")).isArray()) {
                for (const QJsonValue& ov : pObj.value(QLatin1String("outputs")).toArray()) {
                    if (!ov.isObject()) {
                        continue;
                    }
                    OutputConfigEntry entry;
                    if (parseOutputEntryObj(ov.toObject(), entry)) {
                        prof.outputs.push_back(std::move(entry));
                    }
                }
            }
            next.displayProfiles.push_back(std::move(prof));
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

    // 10. Workspaces (one row, dynamic or a fixed count, workspace#128).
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
            const auto readBool = [&wsObj](QLatin1String key, bool& out) {
                const QJsonValue v = wsObj.value(key);
                if (v.isBool()) {
                    out = v.toBool();
                } else if (!v.isUndefined()) {
                    qCWarning(lcPhosphorConfig) << "Ignoring non-boolean workspaces setting" << key;
                }
            };
            readBool(QLatin1String("dynamic"), next.workspaces.dynamic);
            readBool(QLatin1String("wrap"), next.workspaces.wrap);
            if (const QJsonValue v = wsObj.value(QLatin1String("count")); v.isDouble() && std::isfinite(v.toDouble())) {
                next.workspaces.count = static_cast<std::uint32_t>(
                    std::lround(std::clamp(v.toDouble(), 1.0, static_cast<double>(WorkspaceConfig::kMaxCount))));
            } else if (!v.isUndefined()) {
                qCWarning(lcPhosphorConfig) << "Ignoring invalid workspaces.count setting";
            }
            if (const QJsonValue v = wsObj.value(QLatin1String("names")); v.isArray()) {
                std::vector<std::string>& names = next.workspaces.names;
                names.clear();
                for (const QJsonValue& entry : v.toArray()) {
                    std::string name = entry.toString().trimmed().toStdString();
                    if (name.empty() || name.size() > WorkspaceConfig::kMaxNameBytes
                        || names.size() >= WorkspaceConfig::kMaxCount
                        || std::find(names.begin(), names.end(), name) != names.end()) {
                        qCWarning(lcPhosphorConfig) << "Ignoring an empty, long, repeated or extra workspace name";
                        continue;
                    }
                    names.push_back(std::move(name));
                }
            } else if (!v.isUndefined()) {
                qCWarning(lcPhosphorConfig) << "Ignoring non-array workspaces.names setting";
            }
        }
    }

    // 11. Gestures and screen hot corners (Tier 2C).
    if (root.contains(QLatin1String("gestures"))) {
        const QJsonValue gestVal = root.value(QLatin1String("gestures"));
        if (!gestVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object gestures section";
        } else {
            const QJsonObject gObj = gestVal.toObject();
            auto parseSwipeField = [&](QLatin1String key, SwipeGestureAction& dst) {
                if (gObj.value(key).isString()) {
                    const QByteArray raw = gObj.value(key).toString().toUtf8();
                    SwipeGestureAction parsed = SwipeGestureAction::None;
                    if (parseSwipeGestureAction(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())),
                                                parsed)) {
                        dst = parsed;
                    } else {
                        qCWarning(lcPhosphorConfig) << "Ignoring invalid gestures." << key;
                    }
                }
            };
            auto parseCornerField = [&](const QJsonObject& src, QLatin1String key, HotCornerAction& dst) {
                if (src.value(key).isString()) {
                    const QByteArray raw = src.value(key).toString().toUtf8();
                    HotCornerAction parsed = HotCornerAction::None;
                    if (parseHotCornerAction(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())),
                                             parsed)) {
                        dst = parsed;
                    } else {
                        qCWarning(lcPhosphorConfig) << "Ignoring invalid hot-corner action for" << key;
                    }
                }
            };
            parseSwipeField(QLatin1String("swipe3Horizontal"), next.gestures.swipe3Horizontal);
            parseSwipeField(QLatin1String("swipe3Vertical"), next.gestures.swipe3Vertical);
            parseSwipeField(QLatin1String("swipe4Horizontal"), next.gestures.swipe4Horizontal);
            parseSwipeField(QLatin1String("swipe4Vertical"), next.gestures.swipe4Vertical);
            if (gObj.contains(QLatin1String("swipeDistancePx"))) {
                (void)parseClampedInt(gObj.value(QLatin1String("swipeDistancePx")), 40, 400,
                                      next.gestures.swipeDistancePx);
            }
            if (gObj.contains(QLatin1String("pinchThreshold"))) {
                const QJsonValue pv = gObj.value(QLatin1String("pinchThreshold"));
                if (pv.isDouble() && std::isfinite(pv.toDouble())) {
                    next.gestures.pinchThreshold = std::clamp(pv.toDouble(), 0.05, 0.80);
                }
            }
            if (gObj.value(QLatin1String("invertHorizontal")).isBool()) {
                next.gestures.invertHorizontal = gObj.value(QLatin1String("invertHorizontal")).toBool();
            }
            if (gObj.value(QLatin1String("invertVertical")).isBool()) {
                next.gestures.invertVertical = gObj.value(QLatin1String("invertVertical")).toBool();
            }
            if (gObj.value(QLatin1String("bindings")).isArray()) {
                const QJsonArray barr = gObj.value(QLatin1String("bindings")).toArray();
                int bIdx = 0;
                for (const QJsonValue& bv : barr) {
                    if (!bv.isObject()) {
                        continue;
                    }
                    const QJsonObject bObj = bv.toObject();
                    const std::string specStr = bObj.value(QLatin1String("gesture")).toString().trimmed().toStdString();
                    GestureKind gk = GestureKind::Swipe;
                    std::uint32_t fingers = 0;
                    GestureDirection gdir = GestureDirection::None;
                    if (!parseGestureSpec(specStr, gk, fingers, gdir)) {
                        qCWarning(lcPhosphorConfig)
                            << "Skipping invalid gestures.bindings entry:" << QString::fromStdString(specStr);
                        continue;
                    }
                    std::string act;
                    std::vector<std::string> cmd;
                    if (!parseBindPayload(bObj, act, cmd)) {
                        continue;
                    }
                    CompositorGestureBind gb;
                    gb.id = bObj.value(QLatin1String("id")).toString().trimmed().toStdString();
                    if (gb.id.empty()) {
                        gb.id = "gesture-bind-" + std::to_string(bIdx);
                    }
                    gb.kind = gk;
                    gb.fingers = fingers;
                    gb.direction = gdir;
                    gb.action = std::move(act);
                    gb.command = std::move(cmd);
                    next.gestures.bindings.push_back(std::move(gb));
                    ++bIdx;
                }
            }
            if (gObj.value(QLatin1String("dndEdgeWorkspaceSwitch")).isBool()) {
                next.gestures.dndEdgeWorkspaceSwitch = gObj.value(QLatin1String("dndEdgeWorkspaceSwitch")).toBool();
            }
            if (gObj.contains(QLatin1String("dndEdgeDelayMs"))) {
                std::int32_t d = 450;
                if (parseClampedInt(gObj.value(QLatin1String("dndEdgeDelayMs")), 100, 2000, d)) {
                    next.gestures.dndEdgeDelayMs = static_cast<std::uint32_t>(d);
                }
            }
            const QJsonObject cornersObj = gObj.value(QLatin1String("hotCorners")).isObject()
                ? gObj.value(QLatin1String("hotCorners")).toObject()
                : gObj;
            parseCornerField(cornersObj, QLatin1String("topLeft"), next.gestures.topLeft);
            parseCornerField(cornersObj, QLatin1String("topRight"), next.gestures.topRight);
            parseCornerField(cornersObj, QLatin1String("bottomLeft"), next.gestures.bottomLeft);
            parseCornerField(cornersObj, QLatin1String("bottomRight"), next.gestures.bottomRight);
            const QJsonObject edgesObj = gObj.value(QLatin1String("screenEdges")).isObject()
                ? gObj.value(QLatin1String("screenEdges")).toObject()
                : gObj;
            parseCornerField(edgesObj, QLatin1String("edgeTop"), next.gestures.edgeTop);
            parseCornerField(edgesObj, QLatin1String("edgeBottom"), next.gestures.edgeBottom);
            parseCornerField(edgesObj, QLatin1String("edgeLeft"), next.gestures.edgeLeft);
            parseCornerField(edgesObj, QLatin1String("edgeRight"), next.gestures.edgeRight);
            if (gObj.value(QLatin1String("screenEdges")).isObject()) {
                parseCornerField(edgesObj, QLatin1String("top"), next.gestures.edgeTop);
                parseCornerField(edgesObj, QLatin1String("bottom"), next.gestures.edgeBottom);
                parseCornerField(edgesObj, QLatin1String("left"), next.gestures.edgeLeft);
                parseCornerField(edgesObj, QLatin1String("right"), next.gestures.edgeRight);
            }
            if (gObj.contains(QLatin1String("hotCornerDelayMs"))) {
                std::int32_t d = 150;
                if (parseClampedInt(gObj.value(QLatin1String("hotCornerDelayMs")), 0, 2000, d)) {
                    next.gestures.hotCornerDelayMs = static_cast<std::uint32_t>(d);
                }
            }
            if (gObj.contains(QLatin1String("hotCornerCooldownMs"))) {
                std::int32_t c = 0;
                if (parseClampedInt(gObj.value(QLatin1String("hotCornerCooldownMs")), 0, 5000, c)) {
                    next.gestures.hotCornerCooldownMs = static_cast<std::uint32_t>(c);
                }
            }
            if (gObj.contains(QLatin1String("hotCornerBarrierPx"))) {
                (void)parseClampedInt(gObj.value(QLatin1String("hotCornerBarrierPx")), 0, 64,
                                      next.gestures.hotCornerBarrierPx);
            }
        }
    }

    // 12. Startup commands and environment (Tier 2C).
    if (root.contains(QLatin1String("startup"))) {
        const QJsonValue stVal = root.value(QLatin1String("startup"));
        if (!stVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object startup section";
        } else {
            const QJsonObject stObj = stVal.toObject();
            auto parseCommandList = [](const QJsonValue& listVal, QList<QStringList>& outList) {
                if (!listVal.isArray()) {
                    return;
                }
                for (const QJsonValue& item : listVal.toArray()) {
                    QStringList argv;
                    if (item.isArray()) {
                        for (const QJsonValue& tok : item.toArray()) {
                            const QString s = tok.toString();
                            if (!s.isEmpty()) {
                                argv.append(s);
                            }
                        }
                    } else if (item.isString()) {
                        for (const QString& tok : QProcess::splitCommand(item.toString())) {
                            if (!tok.isEmpty()) {
                                argv.append(tok);
                            }
                        }
                    }
                    if (!argv.isEmpty()) {
                        outList.append(std::move(argv));
                    }
                }
            };
            parseCommandList(stObj.contains(QLatin1String("execOnce")) ? stObj.value(QLatin1String("execOnce"))
                                                                       : stObj.value(QLatin1String("exec_once")),
                             next.startup.execOnce);
            parseCommandList(stObj.contains(QLatin1String("execOnReload")) ? stObj.value(QLatin1String("execOnReload"))
                                                                           : stObj.value(QLatin1String("exec")),
                             next.startup.execOnReload);
            if (stObj.value(QLatin1String("xdgAutostart")).isBool()) {
                next.startup.xdgAutostart = stObj.value(QLatin1String("xdgAutostart")).toBool();
            }
            const QJsonValue envVal = stObj.contains(QLatin1String("environment"))
                ? stObj.value(QLatin1String("environment"))
                : stObj.value(QLatin1String("env"));
            if (envVal.isObject()) {
                const QJsonObject envObj = envVal.toObject();
                for (auto it = envObj.constBegin(); it != envObj.constEnd(); ++it) {
                    const QString key = it.key().trimmed();
                    if (!SessionManager::isValidUserEnvironmentName(key)) {
                        qCWarning(lcPhosphorConfig) << "Ignoring invalid startup.environment variable name:" << key;
                        continue;
                    }
                    if (!it.value().isString()) {
                        qCWarning(lcPhosphorConfig) << "Ignoring non-string startup.environment value for:" << key;
                        continue;
                    }
                    const QString val = it.value().toString();
                    if (val.contains(QChar(u'\0'))) {
                        qCWarning(lcPhosphorConfig) << "Ignoring NUL-containing startup.environment value for:" << key;
                        continue;
                    }
                    next.startup.environment.insert(key, val);
                }
            }
        }
    }

    // 13. Screencast privacy rules (Tier 2C).
    if (root.contains(QLatin1String("privacy"))) {
        const QJsonValue privVal = root.value(QLatin1String("privacy"));
        if (!privVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object privacy section";
        } else {
            const QJsonObject privObj = privVal.toObject();
            const QJsonValue blkVal = privObj.contains(QLatin1String("screencastBlockAppIds"))
                ? privObj.value(QLatin1String("screencastBlockAppIds"))
                : privObj.value(QLatin1String("blockOutFromScreencast"));
            if (blkVal.isArray()) {
                for (const QJsonValue& item : blkVal.toArray()) {
                    if (item.isString()) {
                        const QString trimmed = item.toString().trimmed();
                        if (!trimmed.isEmpty() && trimmed.size() <= 128
                            && !next.privacy.screencastBlockAppIds.contains(trimmed)) {
                            next.privacy.screencastBlockAppIds.append(trimmed);
                        }
                    }
                }
            }
        }
    }

    // 14. GPU and rendering compatibility settings (Tier 2C).
    if (root.contains(QLatin1String("render"))) {
        const QJsonValue renVal = root.value(QLatin1String("render"));
        if (!renVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object render section";
        } else {
            const QJsonObject rObj = renVal.toObject();
            if (rObj.value(QLatin1String("primaryGpu")).isString()) {
                next.render.primaryGpu = rObj.value(QLatin1String("primaryGpu")).toString().trimmed().toStdString();
            }
            if (rObj.value(QLatin1String("directScanout")).isBool()) {
                next.render.directScanout = rObj.value(QLatin1String("directScanout")).toBool();
            }
            if (rObj.value(QLatin1String("explicitSync")).isBool()) {
                next.render.explicitSync = rObj.value(QLatin1String("explicitSync")).toBool();
            }
            if (rObj.value(QLatin1String("vfrIdle")).isBool()) {
                next.render.vfrIdle = rObj.value(QLatin1String("vfrIdle")).toBool();
            }
        }
    }
    // 15. Window behavior and titlebar actions (Tier 2D).
    if (root.contains(QLatin1String("windows"))) {
        const QJsonValue winVal = root.value(QLatin1String("windows"));
        if (!winVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object windows section";
        } else {
            const QJsonObject wObj = winVal.toObject();
            auto parseTbAct = [&](QLatin1String key, TitlebarAction& dst) {
                if (wObj.value(key).isString()) {
                    const QByteArray raw = wObj.value(key).toString().trimmed().toLower().toUtf8();
                    TitlebarAction parsed = TitlebarAction::None;
                    if (parseTitlebarAction(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())),
                                            parsed)) {
                        dst = parsed;
                    }
                }
            };
            parseTbAct(QLatin1String("titlebarDoubleClick"), next.windowBehavior.titlebarDoubleClick);
            parseTbAct(QLatin1String("titlebarMiddleClick"), next.windowBehavior.titlebarMiddleClick);
            parseTbAct(QLatin1String("titlebarWheelUp"), next.windowBehavior.titlebarWheelUp);
            parseTbAct(QLatin1String("titlebarWheelDown"), next.windowBehavior.titlebarWheelDown);
            if (wObj.value(QLatin1String("floatingPlacement")).isString()) {
                const QByteArray raw =
                    wObj.value(QLatin1String("floatingPlacement")).toString().trimmed().toLower().toUtf8();
                FloatingPlacementPolicy fp = FloatingPlacementPolicy::Cascade;
                if (parseFloatingPlacementPolicy(
                        std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), fp)) {
                    next.windowBehavior.floatingPlacement = fp;
                }
            }
            if (wObj.contains(QLatin1String("resizeBorderPx"))) {
                (void)parseClampedInt(wObj.value(QLatin1String("resizeBorderPx")), 0, 32,
                                      next.windowBehavior.resizeBorderPx);
            }
            if (wObj.contains(QLatin1String("snapResistancePx"))) {
                (void)parseClampedInt(wObj.value(QLatin1String("snapResistancePx")), 0, 64,
                                      next.windowBehavior.snapResistancePx);
            }
            if (wObj.value(QLatin1String("inactiveDimStrength")).isDouble()) {
                const double d = wObj.value(QLatin1String("inactiveDimStrength")).toDouble();
                if (std::isfinite(d)) {
                    next.windowBehavior.inactiveDimStrength = static_cast<float>(std::clamp(d, 0.0, 0.85));
                }
            }
            if (wObj.contains(QLatin1String("inactiveDimDurationMs"))) {
                std::int32_t ms = 160;
                if (parseClampedInt(wObj.value(QLatin1String("inactiveDimDurationMs")), 0, 2000, ms)) {
                    next.windowBehavior.inactiveDimDurationMs = static_cast<std::uint32_t>(ms);
                }
            }
        }
    }

    // 16. Appearance: the fixed-width font, font rendering, icon theme and portal scheme (workspace#119 comment 2).
    if (root.contains(QLatin1String("appearance"))) {
        const QJsonValue appVal = root.value(QLatin1String("appearance"));
        if (!appVal.isObject()) {
            qCWarning(lcPhosphorConfig) << "Ignoring non-object appearance section";
        } else {
            const QJsonObject aObj = appVal.toObject();
            if (aObj.value(QLatin1String("fixedWidthFont")).isString()) {
                const QString f = aObj.value(QLatin1String("fixedWidthFont")).toString().trimmed();
                if (f.size() <= 128) {
                    next.appearance.fixedWidthFont = f.toStdString();
                }
            }
            if (aObj.contains(QLatin1String("fixedWidthFontSize"))) {
                (void)parseClampedInt(aObj.value(QLatin1String("fixedWidthFontSize")), 6, 36,
                                      next.appearance.fixedWidthFontSize);
            }
            if (aObj.value(QLatin1String("subpixelRendering")).isString()) {
                const QByteArray raw = aObj.value(QLatin1String("subpixelRendering")).toString().toUtf8();
                SubpixelRendering parsed = SubpixelRendering::Rgb;
                if (parseSubpixelRendering(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())),
                                           parsed)) {
                    next.appearance.subpixelRendering = parsed;
                }
            }
            if (aObj.value(QLatin1String("fontHinting")).isString()) {
                const QByteArray raw = aObj.value(QLatin1String("fontHinting")).toString().toUtf8();
                FontHinting parsed = FontHinting::Slight;
                if (parseFontHinting(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())), parsed)) {
                    next.appearance.fontHinting = parsed;
                }
            }
            if (aObj.value(QLatin1String("iconTheme")).isString()) {
                const QString icon = aObj.value(QLatin1String("iconTheme")).toString().trimmed();
                if (!icon.isEmpty() && icon.size() <= 128) {
                    next.appearance.iconTheme = icon.toStdString();
                }
            }
            if (aObj.value(QLatin1String("portalColorScheme")).isString()) {
                const QByteArray raw = aObj.value(QLatin1String("portalColorScheme")).toString().toUtf8();
                PortalColorScheme parsed = PortalColorScheme::Follow;
                if (parsePortalColorScheme(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())),
                                           parsed)) {
                    next.appearance.portalColorScheme = parsed;
                }
            }
        }
    }

    if (root.value(QLatin1String("configWatchReload")).isBool()) {
        next.configWatchReload = root.value(QLatin1String("configWatchReload")).toBool();
    }

    m_data = std::move(next);
    m_usingDefaults = false;
    m_hasLoadedValidConfig = true;
    return true;
}

const OutputConfigEntry* PhosphorConfigManager::outputEntryFor(const Compositor& compositor, OutputId outputId) const
{
    const OutputCold* const oc = compositor.outputs().cold(outputId);
    if (!oc) {
        return nullptr;
    }
    const std::vector<OutputConfigEntry>* entries = &m_data.outputs;
    if (!m_data.activeDisplayProfile.isEmpty()) {
        for (const DisplayProfileConfig& prof : m_data.displayProfiles) {
            if (prof.name == m_data.activeDisplayProfile) {
                entries = &prof.outputs;
                break;
            }
        }
    }
    return findMatchingOutputEntry(*entries, QString::fromStdString(oc->name), QString::fromStdString(oc->make),
                                   QString::fromStdString(oc->model), QString::fromStdString(oc->serial));
}

void PhosphorConfigManager::applyToStoredOutput(Compositor& compositor, OutputId outputId,
                                                StoredOutputEntry& stored) const
{
    const OutputHot* const hot = compositor.outputs().hot(outputId);
    const OutputConfigEntry* const entry = outputEntryFor(compositor, outputId);
    if (!hot || !entry) {
        return;
    }
    stored.enabled = entry->enabled.value_or(stored.enabled);
    if (entry->width && entry->height) {
        // The configured mode can be one of the custom modes. applyOutputConfig() reports the ones that do not fit.
        for (const OutputModeInfo& mode : entry->customModes) {
            (void)compositor.addCustomOutputMode(outputId, mode.width, mode.height, mode.refreshMilliHz);
        }
        // An entry with a size only leaves the refresh rate to the user.
        const bool hasStoredRate =
            stored.width == *entry->width && stored.height == *entry->height && stored.refreshMilliHz > 0;
        const std::int32_t presentRate = hot->refreshMilliHz > 0 ? hot->refreshMilliHz : 60000;
        const OutputModeInfo mode = compositor.outputModeFor(
            outputId, *entry->width, *entry->height,
            entry->refreshMilliHz.value_or(hasStoredRate ? stored.refreshMilliHz : presentRate));
        stored.width = mode.width;
        stored.height = mode.height;
        stored.refreshMilliHz = mode.refreshMilliHz;
    }
    if (entry->x && entry->y) {
        stored.hasPosition = true;
        stored.x = *entry->x;
        stored.y = *entry->y;
        stored.mirrorOf.clear();
    }
    if (const OutputId source = compositor.outputByName(entry->mirrorOf.toStdString());
        source.isValid() && source != outputId) {
        stored.hasPosition = false; // The output follows the one that it mirrors.
        stored.mirrorOf = entry->mirrorOf.toStdString();
        stored.isMirrorOfHost = true;
    }
    stored.scale = entry->scale.value_or(stored.scale);
    stored.transform = entry->transform.value_or(stored.transform);
    if (entry->vrr) {
        stored.adaptiveSync = false; // The VRR mode of the entry decides.
    }
}

bool PhosphorConfigManager::applyOutputConfig(Compositor& compositor, OutputId outputId) const
{
    const bool applied = applyOutputConfigInternal(compositor, outputId, /*applyMirror=*/true);
    linkMirrorsOf(compositor, outputId);
    return applied;
}

void PhosphorConfigManager::linkMirrorsOf(Compositor& compositor, OutputId source) const
{
    const OutputCold* const cold = compositor.outputs().cold(source);
    if (!cold) {
        return;
    }
    const QString sourceName = QString::fromStdString(cold->name);
    for (const OutputId id : compositor.outputs().ids()) {
        const OutputConfigEntry* const entry = outputEntryFor(compositor, id);
        if (id != source && entry && entry->enabled.value_or(true) && entry->mirrorOf == sourceName) {
            (void)compositor.setOutputMirror(id, source);
        }
    }
}

bool PhosphorConfigManager::applyOutputConfigInternal(Compositor& compositor, OutputId outputId, bool applyMirror) const
{
    if (!outputId.isValid()) {
        return false;
    }
    // The enable, the mode and the scale of one entry are one configuration.
    const OutputChangeScope changes(compositor);
    const OutputHot* const oh = compositor.outputs().hot(outputId);
    const OutputCold* const oc = compositor.outputs().cold(outputId);
    if (!oh || !oc) {
        return false;
    }
    const OutputConfigEntry* const entry = outputEntryFor(compositor, outputId);
    if (!entry) {
        compositor.setOutputConfigurationDue(outputId, false); // The entry that was refused is gone.
        // Apply new-output fallback rule if configured (placement only once per output so reloads never leapfrog).
        const NewOutputFallbackConfig& fb = m_data.newOutputFallback;
        if (!fb.configured) {
            return false;
        }
        bool appliedFallback = false;
        // An output that has its stored values keeps them through a reload. A step over the value of the rule would
        // move the windows that do not fit for that moment.
        const std::optional<StoredOutputEntry> stored = compositor.storedOutputEntry(outputId);
        const bool hasStoredScale = stored && std::abs(stored->scale - oh->fractionalScale) < 1e-4;
        const bool hasStoredTransform = stored && stored->transform == oh->transform;
        if (fb.scale.has_value() && !hasStoredScale) {
            (void)compositor.setOutputScale(outputId, *fb.scale);
            appliedFallback = true;
        }
        if (fb.transform.has_value() && !hasStoredTransform) {
            (void)compositor.setOutputTransform(outputId, *fb.transform);
            appliedFallback = true;
        }
        if (fb.vrr.has_value()) {
            (void)compositor.setOutputVrrMode(outputId, *fb.vrr);
            appliedFallback = true;
        }
        if (fb.hdr.has_value()) {
            (void)compositor.setOutputHdr(outputId, *fb.hdr);
            appliedFallback = true;
        }
        const auto placedKey = std::make_pair(reinterpret_cast<std::uintptr_t>(&compositor), outputId.raw);
        if (!m_fallbackPlacedOutputs.contains(placedKey)) {
            if (fb.placement == QLatin1String("mirror-primary")) {
                const OutputId prim = compositor.primaryOutput();
                if (prim.isValid() && prim != outputId) {
                    (void)compositor.setOutputMirror(outputId, prim);
                    m_fallbackPlacedOutputs.insert(placedKey);
                    appliedFallback = true;
                }
            } else if (fb.placement == QLatin1String("right") || fb.placement == QLatin1String("left")
                       || fb.placement == QLatin1String("above") || fb.placement == QLatin1String("below")) {
                bool hasOther = false;
                std::int32_t minX = std::numeric_limits<std::int32_t>::max();
                std::int32_t minY = std::numeric_limits<std::int32_t>::max();
                std::int32_t maxRight = std::numeric_limits<std::int32_t>::min();
                std::int32_t maxBottom = std::numeric_limits<std::int32_t>::min();
                for (const OutputId oid : compositor.outputs().ids()) {
                    if (oid == outputId) {
                        continue;
                    }
                    if (const OutputHot* const other = compositor.outputs().hot(oid); other && other->enabled) {
                        hasOther = true;
                        minX = std::min(minX, other->logicalGeometry.x);
                        minY = std::min(minY, other->logicalGeometry.y);
                        maxRight = std::max(maxRight, other->logicalGeometry.x + other->logicalGeometry.width);
                        maxBottom = std::max(maxBottom, other->logicalGeometry.y + other->logicalGeometry.height);
                    }
                }
                if (hasOther) {
                    const OutputHot* const curHot = compositor.outputs().hot(outputId);
                    const std::int32_t curW = curHot ? std::max(1, curHot->logicalGeometry.width) : 1920;
                    const std::int32_t curH = curHot ? std::max(1, curHot->logicalGeometry.height) : 1080;
                    std::int32_t targetX = 0;
                    std::int32_t targetY = 0;
                    if (fb.placement == QLatin1String("right")) {
                        targetX = maxRight;
                        targetY = minY;
                    } else if (fb.placement == QLatin1String("left")) {
                        targetX = minX - curW;
                        targetY = minY;
                    } else if (fb.placement == QLatin1String("above")) {
                        targetX = minX;
                        targetY = minY - curH;
                    } else {
                        targetX = minX;
                        targetY = maxBottom;
                    }
                    (void)compositor.setOutputPosition(outputId, targetX, targetY);
                    m_fallbackPlacedOutputs.insert(placedKey);
                    appliedFallback = true;
                }
            }
        }
        return appliedFallback;
    }

    for (const OutputModeInfo& cm : entry->customModes) {
        if (!compositor.addCustomOutputMode(outputId, cm.width, cm.height, cm.refreshMilliHz)) {
            qCWarning(lcPhosphorConfig) << "Output" << QString::fromStdString(oc->name) << "cannot use the custom mode"
                                        << cm.width << "x" << cm.height << "at" << cm.refreshMilliHz << "mHz";
        }
    }

    const bool nextEnabled = entry->enabled.value_or(oh->enabled);
    const std::int32_t fallbackRefresh = (oh->refreshMilliHz > 0) ? oh->refreshMilliHz : 60000;
    const std::int32_t wantedRefresh = entry->refreshMilliHz.value_or(fallbackRefresh);
    // An output that stays off keeps its mode, which must be the one that the hardware has.
    std::optional<OutputModeInfo> nextMode;
    if (nextEnabled && entry->width.has_value() && entry->height.has_value()) {
        nextMode = compositor.outputModeFor(outputId, *entry->width, *entry->height, wantedRefresh);
    }
    const bool enableChanged = entry->enabled.has_value() && (*entry->enabled != oh->enabled);
    const bool modeChanged = nextMode
        && (nextMode->width != oh->pixelWidth || nextMode->height != oh->pixelHeight
            || nextMode->refreshMilliHz != oh->refreshMilliHz);

    // Commit KMS modeset / enablement through the active backend only when hardware mode or enablement actually
    // changes.
    if (compositor.backend() && (enableChanged || modeChanged)) {
        OutputConfigProposal prop;
        prop.output = outputId;
        prop.enabled = nextEnabled;
        if (nextEnabled) {
            if (nextMode) {
                prop.hasMode = true;
                prop.width = nextMode->width;
                prop.height = nextMode->height;
                prop.refreshMilliHz = nextMode->refreshMilliHz;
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
            compositor.setOutputConfigurationDue(outputId, true);
            if (compositor.backend()->canConfigureOutputs()) {
                qCWarning(lcPhosphorConfig)
                    << "Backend rejected persisted output configuration for" << QString::fromStdString(oc->name);
            }
            return false;
        }
    }

    compositor.setOutputConfigurationDue(outputId, false);
    if (nextMode && (nextMode->width != *entry->width || nextMode->height != *entry->height)) {
        qCWarning(lcPhosphorConfig) << "Output" << QString::fromStdString(oc->name) << "has no mode with the size"
                                    << *entry->width << "x" << *entry->height << "of its configuration. It uses"
                                    << nextMode->width << "x" << nextMode->height;
    }

    if (entry->enabled.has_value()) {
        (void)compositor.setOutputEnabled(outputId, *entry->enabled);
        if (!*entry->enabled) {
            return true;
        }
    }
    if (nextMode) {
        (void)compositor.setOutputMode(outputId, nextMode->width, nextMode->height, nextMode->refreshMilliHz);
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
    if (entry->primary.value_or(false)) {
        (void)compositor.setOutputPrimary(outputId);
    }
    if (applyMirror) {
        if (!entry->mirrorOf.isEmpty()) {
            const OutputId mirrorSrc = compositor.outputByName(entry->mirrorOf.toStdString());
            if (mirrorSrc.isValid()) {
                (void)compositor.setOutputMirror(outputId, mirrorSrc);
            }
        } else {
            (void)compositor.setOutputMirror(outputId, OutputId{});
        }
    }
    (void)compositor.setOutputVrrMode(outputId, entry->vrr);
    (void)compositor.setOutputDirectScanout(outputId, entry->directScanout);
    (void)compositor.setOutputVfrOverride(outputId, entry->vfrIdle);
    if (entry->sdrBrightnessNits.has_value()) {
        (void)compositor.setOutputSdrBrightness(outputId, static_cast<float>(*entry->sdrBrightnessNits));
    }
    if (entry->hdr.has_value()) {
        (void)compositor.setOutputHdr(outputId, *entry->hdr);
    }
    // Always apply resolved color management defaults for matched entries so switching profiles resets omitted fields
    // while preserving EDID-probed HDR luminance when hdrMinLuminance/hdrMaxLuminance are omitted.
    const OutputCold* const curOc = compositor.outputs().cold(outputId);
    const float defaultMinLum = curOc ? curOc->edidHdrMinLuminanceNits : 0.0f;
    const float defaultMaxLum = curOc ? curOc->edidHdrMaxLuminanceNits : 0.0f;
    const float minLum = static_cast<float>(entry->hdrMinLuminance.value_or(static_cast<double>(defaultMinLum)));
    const float maxLum = static_cast<float>(entry->hdrMaxLuminance.value_or(static_cast<double>(defaultMaxLum)));
    const bool nl = entry->nightLight.value_or(true);
    (void)compositor.setOutputColorManagement(outputId, minLum, maxLum, nl);
    return true;
}

void PhosphorConfigManager::applyTo(Compositor& compositor, XwaylandManager* xwayland, SessionManager* session) const
{
    compositor.setDecorationMode(m_data.decorationMode);
    compositor.setDecorationStyle(m_data.decorationStyle);
    compositor.setWindowBehaviorConfig(m_data.windowBehavior);
    compositor.setAppearanceConfig(m_data.appearance);
    // The placement settings own the animation switch, so the config must not turn it back on.
    EffectsConfig effects = m_data.effects;
    effects.animationsEnabled = compositor.effectsConfig().animationsEnabled;
    compositor.setEffectsConfig(effects);
    compositor.setLayerRules(m_data.layerRules);
    compositor.setWorkspaceConfig(m_data.workspaces);
    compositor.setVrrMode(m_data.vrrMode);
    compositor.setAllowTearing(m_data.allowTearing);
    compositor.setGlobalSdrBrightness(static_cast<float>(m_data.sdrBrightnessNits));
    compositor.setGlobalHdr(m_data.hdr);

    // Ordered multi-pass output application:
    // 1. Classify matched vs unmatched outputs and clear mirrors on matched outputs first (prevents stale cycles when
    //    swapping mirror direction A->B to B->A).
    {
        // Every output of the configuration and the XWayland scale mode apply as one change.
        const OutputChangeScope outputChanges(compositor);
        if (xwayland) {
            xwayland->setScaleMode(m_data.xwaylandScaleMode);
        }
        std::vector<std::pair<OutputId, const OutputConfigEntry*>> matchedOutputs;
        std::vector<OutputId> unmatchedOutputs;
        for (const OutputId oid : compositor.outputs().ids()) {
            const OutputConfigEntry* const entry = outputEntryFor(compositor, oid);
            if (entry) {
                matchedOutputs.emplace_back(oid, entry);
                (void)compositor.setOutputMirror(oid, OutputId{});
            } else {
                unmatchedOutputs.push_back(oid);
            }
        }
        // 2. Apply matched outputs (mode, position, primary, color, VRR, direct scanout) without applying mirrors yet.
        for (const auto& [oid, _entry] : matchedOutputs) {
            (void)applyOutputConfigInternal(compositor, oid, /*applyMirror=*/false);
        }
        // 3. Apply mirrorOf links on enabled matched outputs now that all source positions are finalized.
        for (const auto& [oid, entry] : matchedOutputs) {
            if (!entry || (entry->enabled.has_value() && !*entry->enabled)) {
                continue;
            }
            if (!entry->mirrorOf.isEmpty()) {
                const OutputId mirrorSrc = compositor.outputByName(entry->mirrorOf.toStdString());
                if (mirrorSrc.isValid()) {
                    (void)compositor.setOutputMirror(oid, mirrorSrc);
                }
            }
        }
        // 4. Apply new-output fallback to unmatched outputs after matched outputs & primary are configured.
        for (const OutputId oid : unmatchedOutputs) {
            (void)applyOutputConfig(compositor, oid);
        }
        // 5. The changes of display tools fill what no entry sets. They win over the rule for new outputs.
        (void)compositor.applyStoredOutputConfigForCurrentSet();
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
    compositor.setGestureConfig(m_data.gestures);
    {
        std::vector<std::string> blocked;
        blocked.reserve(static_cast<std::size_t>(m_data.privacy.screencastBlockAppIds.size()));
        for (const QString& pat : m_data.privacy.screencastBlockAppIds) {
            blocked.push_back(pat.toStdString());
        }
        compositor.setScreencastBlockAppIds(std::move(blocked));
    }
    compositor.setRenderCompatibilityConfig(m_data.render);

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

    // A bind of the file that is still equal to the default is one. The settings page writes the defaults too.
    const std::vector<ConfigBindEntry> defaults = defaultSessionBinds();
    const auto isDefault = [&defaults](const ConfigBindEntry& b) {
        return std::any_of(defaults.begin(), defaults.end(), [&b](const ConfigBindEntry& d) {
            return d.id == b.id && d.trigger == b.trigger && d.mods == b.mods && d.keysym == b.keysym
                && d.flags == b.flags && d.submap == b.submap && d.action == b.action && d.command == b.command;
        });
    };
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
        Keybind bind = toKeybind(b);
        bind.isDefault = isDefault(b);
        compositor.input().addUserBind(std::move(bind));
    }
    compositor.reconcileGlobalShortcutConflicts();

    if (xwayland) {
        xwayland->refreshRootProperties();
    }
    if (session) {
        session->setLockCommand(m_data.lockCommand);
        session->setLockBeforeSleep(m_data.lockBeforeSleep);
        session->setIdleLockTimeoutSec(m_data.idleLockTimeoutSec);
        session->setIdleDpmsTimeoutSec(m_data.idleDpmsTimeoutSec);
        session->setCursorEnvironment(QString::fromStdString(compositor.effectiveCursorTheme()),
                                      compositor.effectiveCursorBaseSize());
        session->syncAppearanceEnvironment();
        session->setExtraEnvironment(m_data.startup.environment);
        session->setStartupCommands(m_data.startup.execOnce, m_data.startup.execOnReload);
        session->setXdgAutostartEnabled(m_data.startup.xdgAutostart);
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
    {
        QStringList leftBtns;
        for (std::uint8_t i = 0; i < std::min<std::uint8_t>(m_data.decorationStyle.leftButtonCount, 5u); ++i) {
            if (m_data.decorationStyle.leftButtons[i] != SsdButton::None) {
                leftBtns.append(QString::fromLatin1(ssdButtonName(m_data.decorationStyle.leftButtons[i])));
            }
        }
        QStringList rightBtns;
        for (std::uint8_t i = 0; i < std::min<std::uint8_t>(m_data.decorationStyle.rightButtonCount, 5u); ++i) {
            if (m_data.decorationStyle.rightButtons[i] != SsdButton::None) {
                rightBtns.append(QString::fromLatin1(ssdButtonName(m_data.decorationStyle.rightButtons[i])));
            }
        }
        dec.insert(QStringLiteral("leftButtons"), leftBtns);
        dec.insert(QStringLiteral("rightButtons"), rightBtns);
        dec.insert(QStringLiteral("decorationTheme"), QString::fromStdString(m_data.decorationStyle.decorationTheme));
        dec.insert(QStringLiteral("themeFollowsPalette"), m_data.decorationStyle.themeFollowsPalette);
        QStringList themePaths;
        themePaths.reserve(static_cast<qsizetype>(m_data.decorationStyle.themeSearchPaths.size()));
        for (const std::string& p : m_data.decorationStyle.themeSearchPaths) {
            themePaths.append(QString::fromStdString(p));
        }
        dec.insert(QStringLiteral("themeSearchPaths"), themePaths);
    }

    QVariantMap winMap;
    winMap.insert(QStringLiteral("titlebarDoubleClick"),
                  QString::fromLatin1(titlebarActionName(m_data.windowBehavior.titlebarDoubleClick)));
    winMap.insert(QStringLiteral("titlebarMiddleClick"),
                  QString::fromLatin1(titlebarActionName(m_data.windowBehavior.titlebarMiddleClick)));
    winMap.insert(QStringLiteral("titlebarWheelUp"),
                  QString::fromLatin1(titlebarActionName(m_data.windowBehavior.titlebarWheelUp)));
    winMap.insert(QStringLiteral("titlebarWheelDown"),
                  QString::fromLatin1(titlebarActionName(m_data.windowBehavior.titlebarWheelDown)));
    winMap.insert(QStringLiteral("floatingPlacement"),
                  QString::fromLatin1(floatingPlacementPolicyName(m_data.windowBehavior.floatingPlacement)));
    winMap.insert(QStringLiteral("resizeBorderPx"), m_data.windowBehavior.resizeBorderPx);
    winMap.insert(QStringLiteral("snapResistancePx"), m_data.windowBehavior.snapResistancePx);
    winMap.insert(QStringLiteral("inactiveDimStrength"),
                  static_cast<double>(m_data.windowBehavior.inactiveDimStrength));
    winMap.insert(QStringLiteral("inactiveDimDurationMs"),
                  static_cast<int>(m_data.windowBehavior.inactiveDimDurationMs));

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
    if (m_data.newOutputFallback.configured) {
        QVariantMap fb;
        fb.insert(QStringLiteral("placement"), m_data.newOutputFallback.placement);
        if (m_data.newOutputFallback.scale.has_value()) {
            fb.insert(QStringLiteral("scale"), *m_data.newOutputFallback.scale);
        }
        if (m_data.newOutputFallback.transform.has_value()) {
            fb.insert(QStringLiteral("transform"), outputTransformName(*m_data.newOutputFallback.transform));
        }
        if (m_data.newOutputFallback.vrr.has_value()) {
            fb.insert(QStringLiteral("vrr"), QString::fromLatin1(vrrModeName(*m_data.newOutputFallback.vrr)));
        }
        if (m_data.newOutputFallback.hdr.has_value()) {
            fb.insert(QStringLiteral("hdr"), *m_data.newOutputFallback.hdr);
        }
        disp.insert(QStringLiteral("newOutputFallback"), fb);
    }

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
    wsMap.insert(QStringLiteral("dynamic"), m_data.workspaces.dynamic);
    wsMap.insert(QStringLiteral("count"), static_cast<int>(m_data.workspaces.count));
    wsMap.insert(QStringLiteral("wrap"), m_data.workspaces.wrap);
    QStringList wsNames;
    for (const std::string& name : m_data.workspaces.names) {
        wsNames.append(QString::fromStdString(name));
    }
    wsMap.insert(QStringLiteral("names"), wsNames);

    auto serializeOutputEntry = [](const OutputConfigEntry& o) -> QVariantMap {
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
        if (o.primary.has_value()) {
            om.insert(QStringLiteral("primary"), *o.primary);
        }
        if (!o.mirrorOf.isEmpty()) {
            om.insert(QStringLiteral("mirrorOf"), o.mirrorOf);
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
        if (o.vrr.has_value()) {
            om.insert(QStringLiteral("vrr"), QString::fromLatin1(vrrModeName(*o.vrr)));
        }
        if (o.directScanout.has_value()) {
            om.insert(QStringLiteral("directScanout"), *o.directScanout);
        }
        if (o.vfrIdle.has_value()) {
            om.insert(QStringLiteral("vfrIdle"), *o.vfrIdle);
        }
        if (o.hdr.has_value()) {
            om.insert(QStringLiteral("hdr"), *o.hdr);
        }
        if (o.sdrBrightnessNits.has_value()) {
            om.insert(QStringLiteral("sdrBrightnessNits"), *o.sdrBrightnessNits);
        }
        if (o.hdrMinLuminance.has_value()) {
            om.insert(QStringLiteral("hdrMinLuminance"), *o.hdrMinLuminance);
        }
        if (o.hdrMaxLuminance.has_value()) {
            om.insert(QStringLiteral("hdrMaxLuminance"), *o.hdrMaxLuminance);
        }
        if (o.nightLight.has_value()) {
            om.insert(QStringLiteral("nightLight"), *o.nightLight);
        }
        if (!o.customModes.empty()) {
            QVariantList modesList;
            modesList.reserve(static_cast<qsizetype>(o.customModes.size()));
            for (const OutputModeInfo& cm : o.customModes) {
                modesList.append(QVariantMap{
                    {QStringLiteral("width"), cm.width},
                    {QStringLiteral("height"), cm.height},
                    {QStringLiteral("refreshMilliHz"), cm.refreshMilliHz},
                });
            }
            om.insert(QStringLiteral("customModes"), modesList);
        }
        return om;
    };

    QVariantList outputsList;
    outputsList.reserve(static_cast<qsizetype>(m_data.outputs.size()));
    for (const OutputConfigEntry& o : m_data.outputs) {
        outputsList.append(serializeOutputEntry(o));
    }

    QVariantList profilesList;
    profilesList.reserve(static_cast<qsizetype>(m_data.displayProfiles.size()));
    for (const DisplayProfileConfig& prof : m_data.displayProfiles) {
        QVariantList profOuts;
        profOuts.reserve(static_cast<qsizetype>(prof.outputs.size()));
        for (const OutputConfigEntry& o : prof.outputs) {
            profOuts.append(serializeOutputEntry(o));
        }
        profilesList.append(QVariantMap{
            {QStringLiteral("name"), prof.name},
            {QStringLiteral("outputs"), profOuts},
        });
    }

    QVariantMap gest;
    gest.insert(QStringLiteral("swipe3Horizontal"),
                QString::fromLatin1(swipeGestureActionName(m_data.gestures.swipe3Horizontal)));
    gest.insert(QStringLiteral("swipe3Vertical"),
                QString::fromLatin1(swipeGestureActionName(m_data.gestures.swipe3Vertical)));
    gest.insert(QStringLiteral("swipe4Horizontal"),
                QString::fromLatin1(swipeGestureActionName(m_data.gestures.swipe4Horizontal)));
    gest.insert(QStringLiteral("swipe4Vertical"),
                QString::fromLatin1(swipeGestureActionName(m_data.gestures.swipe4Vertical)));
    gest.insert(QStringLiteral("swipeDistancePx"), m_data.gestures.swipeDistancePx);
    gest.insert(QStringLiteral("pinchThreshold"), m_data.gestures.pinchThreshold);
    gest.insert(QStringLiteral("invertHorizontal"), m_data.gestures.invertHorizontal);
    gest.insert(QStringLiteral("invertVertical"), m_data.gestures.invertVertical);
    {
        QVariantList gBinds;
        for (const CompositorGestureBind& gb : m_data.gestures.bindings) {
            QVariantMap gm;
            gm.insert(QStringLiteral("id"), QString::fromStdString(gb.id));
            gm.insert(QStringLiteral("gesture"),
                      QString::fromStdString(formatGestureSpec(gb.kind, gb.fingers, gb.direction)));
            if (!gb.action.empty()) {
                gm.insert(QStringLiteral("action"), QString::fromStdString(gb.action));
            }
            if (!gb.command.empty()) {
                QStringList cmd;
                for (const std::string& tok : gb.command) {
                    cmd.append(QString::fromStdString(tok));
                }
                gm.insert(QStringLiteral("command"), cmd);
            }
            gBinds.append(gm);
        }
        gest.insert(QStringLiteral("bindings"), gBinds);
    }
    gest.insert(QStringLiteral("dndEdgeWorkspaceSwitch"), m_data.gestures.dndEdgeWorkspaceSwitch);
    gest.insert(QStringLiteral("dndEdgeDelayMs"), static_cast<int>(m_data.gestures.dndEdgeDelayMs));
    {
        QVariantMap hc;
        hc.insert(QStringLiteral("topLeft"), QString::fromLatin1(hotCornerActionName(m_data.gestures.topLeft)));
        hc.insert(QStringLiteral("topRight"), QString::fromLatin1(hotCornerActionName(m_data.gestures.topRight)));
        hc.insert(QStringLiteral("bottomLeft"), QString::fromLatin1(hotCornerActionName(m_data.gestures.bottomLeft)));
        hc.insert(QStringLiteral("bottomRight"), QString::fromLatin1(hotCornerActionName(m_data.gestures.bottomRight)));
        gest.insert(QStringLiteral("hotCorners"), hc);
    }
    {
        QVariantMap se;
        se.insert(QStringLiteral("top"), QString::fromLatin1(hotCornerActionName(m_data.gestures.edgeTop)));
        se.insert(QStringLiteral("bottom"), QString::fromLatin1(hotCornerActionName(m_data.gestures.edgeBottom)));
        se.insert(QStringLiteral("left"), QString::fromLatin1(hotCornerActionName(m_data.gestures.edgeLeft)));
        se.insert(QStringLiteral("right"), QString::fromLatin1(hotCornerActionName(m_data.gestures.edgeRight)));
        gest.insert(QStringLiteral("screenEdges"), se);
    }
    gest.insert(QStringLiteral("hotCornerDelayMs"), static_cast<int>(m_data.gestures.hotCornerDelayMs));
    gest.insert(QStringLiteral("hotCornerCooldownMs"), static_cast<int>(m_data.gestures.hotCornerCooldownMs));
    gest.insert(QStringLiteral("hotCornerBarrierPx"), m_data.gestures.hotCornerBarrierPx);

    QVariantMap startMap;
    {
        QVariantList onceList;
        for (const QStringList& cmd : m_data.startup.execOnce) {
            onceList.append(cmd);
        }
        startMap.insert(QStringLiteral("execOnce"), onceList);
        QVariantList reloadList;
        for (const QStringList& cmd : m_data.startup.execOnReload) {
            reloadList.append(cmd);
        }
        startMap.insert(QStringLiteral("execOnReload"), reloadList);
        startMap.insert(QStringLiteral("xdgAutostart"), m_data.startup.xdgAutostart);
        QVariantMap envMap;
        for (auto it = m_data.startup.environment.cbegin(); it != m_data.startup.environment.cend(); ++it) {
            envMap.insert(it.key(), it.value());
        }
        startMap.insert(QStringLiteral("environment"), envMap);
    }

    QVariantMap privMap;
    privMap.insert(QStringLiteral("screencastBlockAppIds"), m_data.privacy.screencastBlockAppIds);

    QVariantMap renMap;
    renMap.insert(QStringLiteral("primaryGpu"), QString::fromStdString(m_data.render.primaryGpu));
    renMap.insert(QStringLiteral("directScanout"), m_data.render.directScanout);
    renMap.insert(QStringLiteral("explicitSync"), m_data.render.explicitSync);
    renMap.insert(QStringLiteral("vfrIdle"), m_data.render.vfrIdle);

    QVariantMap appearanceMap;
    appearanceMap.insert(QStringLiteral("fixedWidthFont"), QString::fromStdString(m_data.appearance.fixedWidthFont));
    appearanceMap.insert(QStringLiteral("fixedWidthFontSize"), m_data.appearance.fixedWidthFontSize);
    appearanceMap.insert(QStringLiteral("subpixelRendering"),
                         QString::fromLatin1(subpixelRenderingName(m_data.appearance.subpixelRendering)));
    appearanceMap.insert(QStringLiteral("fontHinting"),
                         QString::fromLatin1(fontHintingName(m_data.appearance.fontHinting)));
    appearanceMap.insert(QStringLiteral("iconTheme"), QString::fromStdString(m_data.appearance.iconTheme));
    appearanceMap.insert(QStringLiteral("portalColorScheme"),
                         QString::fromLatin1(portalColorSchemeName(m_data.appearance.portalColorScheme)));

    QVariantList layerRulesList;
    layerRulesList.reserve(static_cast<qsizetype>(m_data.layerRules.size()));
    for (const LayerRule& rule : m_data.layerRules) {
        QVariantMap item;
        item.insert(QStringLiteral("namespace"), QString::fromStdString(rule.namespacePattern));
        item.insert(QStringLiteral("overviewBackdrop"), rule.overviewBackdrop);
        item.insert(QStringLiteral("hideInOverview"), rule.hideInOverview);
        layerRulesList.append(item);
    }

    QVariantMap root;
    root.insert(QStringLiteral("configPath"), m_configPath);
    root.insert(QStringLiteral("usingDefaults"), m_usingDefaults);
    root.insert(QStringLiteral("lastError"), m_lastError);
    root.insert(QStringLiteral("configWatchReload"), m_data.configWatchReload);
    root.insert(QStringLiteral("accessibility"), a11y);
    root.insert(QStringLiteral("appearance"), appearanceMap);
    root.insert(QStringLiteral("cursor"), cur);
    root.insert(QStringLiteral("decorations"), dec);
    root.insert(QStringLiteral("display"), disp);
    root.insert(QStringLiteral("gestures"), gest);
    root.insert(QStringLiteral("outputs"), outputsList);
    root.insert(QStringLiteral("effects"), fx);
    root.insert(QStringLiteral("layerRules"), layerRulesList);
    root.insert(QStringLiteral("input"), inp);
    root.insert(QStringLiteral("plugins"), plug);
    root.insert(QStringLiteral("privacy"), privMap);
    root.insert(QStringLiteral("render"), renMap);
    root.insert(QStringLiteral("startup"), startMap);
    root.insert(QStringLiteral("windows"), winMap);
    root.insert(QStringLiteral("displayProfiles"), profilesList);
    root.insert(QStringLiteral("activeDisplayProfile"), m_data.activeDisplayProfile);
    root.insert(QStringLiteral("workspaces"), wsMap);
    root.insert(QStringLiteral("xwayland"), xw);
    root.insert(QStringLiteral("session"), sess);
    root.insert(QStringLiteral("useDefaultBinds"), m_data.useDefaultBinds);
    root.insert(QStringLiteral("bindCount"), static_cast<int>(m_data.binds.size() + m_cliBinds.size()));
    return root;
}

QVariantMap PhosphorConfigManager::validateJsonBytes(const QByteArray& bytes, const QString& sourceLabel)
{
    QVariantList errors;
    QVariantList warnings;
    auto addDiag = [](QVariantList& list, const QString& path, const QString& severity, const QString& message) {
        QVariantMap d;
        d.insert(QStringLiteral("path"), path);
        d.insert(QStringLiteral("severity"), severity);
        d.insert(QStringLiteral("message"), message);
        list.append(d);
    };

    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        addDiag(errors, QStringLiteral("$"), QStringLiteral("error"),
                parseErr.error != QJsonParseError::NoError ? parseErr.errorString()
                                                           : QStringLiteral("Root JSON value must be an object."));
        QVariantMap out;
        out.insert(QStringLiteral("valid"), false);
        out.insert(QStringLiteral("path"), sourceLabel);
        out.insert(QStringLiteral("errors"), errors);
        out.insert(QStringLiteral("warnings"), warnings);
        return out;
    }

    const QJsonObject root = doc.object();
    const QStringList knownKeys{
        QStringLiteral("appearance"),      QStringLiteral("decorations"),
        QStringLiteral("windows"),         QStringLiteral("input"),
        QStringLiteral("cursor"),          QStringLiteral("binds"),
        QStringLiteral("useDefaultBinds"), QStringLiteral("switches"),
        QStringLiteral("gestures"),        QStringLiteral("xwayland"),
        QStringLiteral("session"),         QStringLiteral("startup"),
        QStringLiteral("privacy"),         QStringLiteral("render"),
        QStringLiteral("effects"),         QStringLiteral("layerRules"),
        QStringLiteral("display"),         QStringLiteral("outputs"),
        QStringLiteral("displayProfiles"), QStringLiteral("activeDisplayProfile"),
        QStringLiteral("accessibility"),   QStringLiteral("plugins"),
        QStringLiteral("workspaces"),      QStringLiteral("configWatchReload"),
    };
    for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
        if (!knownKeys.contains(it.key())) {
            addDiag(warnings, it.key(), QStringLiteral("warning"),
                    QStringLiteral("Unknown top-level configuration section."));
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
            addDiag(errors, key, QStringLiteral("error"), QStringLiteral("Expected a JSON object."));
        }
    }
    const QStringList arraySections{QStringLiteral("binds"), QStringLiteral("switches"), QStringLiteral("outputs"),
                                    QStringLiteral("displayProfiles"), QStringLiteral("layerRules")};
    for (const QString& key : arraySections) {
        if (root.contains(key) && !root.value(key).isArray()) {
            addDiag(errors, key, QStringLiteral("error"), QStringLiteral("Expected a JSON array."));
        }
    }
    if (root.contains(QLatin1String("activeDisplayProfile"))
        && !root.value(QLatin1String("activeDisplayProfile")).isString()) {
        addDiag(errors, QStringLiteral("activeDisplayProfile"), QStringLiteral("error"),
                QStringLiteral("Expected a profile name string."));
    }
    if (root.contains(QLatin1String("configWatchReload")) && !root.value(QLatin1String("configWatchReload")).isBool()) {
        addDiag(errors, QStringLiteral("configWatchReload"), QStringLiteral("error"),
                QStringLiteral("Expected a boolean value."));
    }
    if (root.contains(QLatin1String("useDefaultBinds")) && !root.value(QLatin1String("useDefaultBinds")).isBool()) {
        addDiag(errors, QStringLiteral("useDefaultBinds"), QStringLiteral("error"),
                QStringLiteral("Expected a boolean value."));
    }

    if (root.value(QLatin1String("layerRules")).isArray()) {
        const QJsonArray arr = root.value(QLatin1String("layerRules")).toArray();
        const QStringList knownRuleKeys{
            QStringLiteral("namespace"),
            QStringLiteral("overviewBackdrop"),
            QStringLiteral("hideInOverview"),
        };
        for (int i = 0; i < arr.size(); ++i) {
            const QString pfx = QStringLiteral("layerRules[%1]").arg(i);
            if (!arr.at(i).isObject()) {
                addDiag(errors, pfx, QStringLiteral("error"), QStringLiteral("Expected a layer rule object."));
                continue;
            }
            const QJsonObject obj = arr.at(i).toObject();
            for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
                if (!knownRuleKeys.contains(it.key())) {
                    addDiag(warnings, pfx + QLatin1Char('.') + it.key(), QStringLiteral("warning"),
                            QStringLiteral("Unknown layerRules property."));
                }
            }
            if (!obj.contains(QLatin1String("namespace")) || !obj.value(QLatin1String("namespace")).isString()) {
                addDiag(errors, pfx + QStringLiteral(".namespace"), QStringLiteral("error"),
                        QStringLiteral("Expected a non-empty namespace pattern string."));
            } else {
                const QString trimmed = obj.value(QLatin1String("namespace")).toString().trimmed();
                if (trimmed.isEmpty() || trimmed.size() > 128) {
                    addDiag(errors, pfx + QStringLiteral(".namespace"), QStringLiteral("error"),
                            QStringLiteral("Namespace pattern must be between 1 and 128 characters."));
                }
            }
            if (obj.contains(QLatin1String("overviewBackdrop"))
                && !obj.value(QLatin1String("overviewBackdrop")).isBool()) {
                addDiag(errors, pfx + QStringLiteral(".overviewBackdrop"), QStringLiteral("error"),
                        QStringLiteral("Expected a boolean value."));
            }
            if (obj.contains(QLatin1String("hideInOverview")) && !obj.value(QLatin1String("hideInOverview")).isBool()) {
                addDiag(errors, pfx + QStringLiteral(".hideInOverview"), QStringLiteral("error"),
                        QStringLiteral("Expected a boolean value."));
            }
        }
    }

    auto validateBindPayload = [&](const QJsonObject& obj, const QString& pfx) {
        bool hasAction = false;
        if (obj.contains(QLatin1String("action"))) {
            const QJsonValue av = obj.value(QLatin1String("action"));
            if (!av.isString()) {
                addDiag(errors, pfx + QStringLiteral(".action"), QStringLiteral("error"),
                        QStringLiteral("Expected a string action name."));
            } else {
                const std::string act = av.toString().trimmed().toStdString();
                if (!act.empty()) {
                    if (isValidCompositorAction(act)) {
                        hasAction = true;
                    } else {
                        addDiag(errors, pfx + QStringLiteral(".action"), QStringLiteral("error"),
                                QStringLiteral("Unknown or invalid compositor action."));
                    }
                }
            }
        }
        bool hasCommand = false;
        if (obj.contains(QLatin1String("command"))) {
            const QJsonValue cv = obj.value(QLatin1String("command"));
            if (cv.isString()) {
                for (const QString& tok : QProcess::splitCommand(cv.toString())) {
                    if (!tok.isEmpty()) {
                        hasCommand = true;
                        break;
                    }
                }
            } else if (cv.isArray()) {
                for (const QJsonValue& item : cv.toArray()) {
                    if (!item.isString()) {
                        addDiag(errors, pfx + QStringLiteral(".command"), QStringLiteral("error"),
                                QStringLiteral("Command array elements must be strings."));
                        break;
                    }
                    if (!item.toString().isEmpty()) {
                        hasCommand = true;
                    }
                }
            } else {
                addDiag(errors, pfx + QStringLiteral(".command"), QStringLiteral("error"),
                        QStringLiteral("Command must be a string or an array of strings."));
            }
        }
        if (!hasAction && !hasCommand) {
            addDiag(errors, pfx, QStringLiteral("error"),
                    QStringLiteral("Bind must specify a valid compositor action or a non-empty command."));
        }
    };

    if (root.value(QLatin1String("binds")).isArray()) {
        const QJsonArray arr = root.value(QLatin1String("binds")).toArray();
        for (int i = 0; i < arr.size(); ++i) {
            const QString pfx = QStringLiteral("binds[%1]").arg(i);
            if (!arr.at(i).isObject()) {
                addDiag(errors, pfx, QStringLiteral("error"), QStringLiteral("Expected a bind object."));
                continue;
            }
            const QJsonObject obj = arr.at(i).toObject();
            bool disabled = false;
            if (obj.contains(QLatin1String("disabled"))) {
                const QJsonValue dv = obj.value(QLatin1String("disabled"));
                if (!dv.isBool()) {
                    addDiag(errors, pfx + QStringLiteral(".disabled"), QStringLiteral("error"),
                            QStringLiteral("Expected a boolean value."));
                } else {
                    disabled = dv.toBool();
                }
            }
            const std::string rawId = obj.value(QLatin1String("id")).toString().trimmed().toStdString();
            const std::string combo = obj.value(QLatin1String("combo")).toString().trimmed().toStdString();
            BindTriggerKind tr = BindTriggerKind::Key;
            std::uint32_t m = 0;
            std::uint32_t sym = 0;
            std::uint32_t btn = 0;
            WheelDirection wh = WheelDirection::None;
            SwitchEventKind sw = SwitchEventKind::None;
            if (!combo.empty()) {
                if (!parseBindTrigger(combo, tr, m, sym, btn, wh, sw)) {
                    addDiag(errors, pfx + QStringLiteral(".combo"), QStringLiteral("error"),
                            QStringLiteral("Invalid bind trigger combination."));
                }
            } else if (!disabled) {
                addDiag(errors, pfx + QStringLiteral(".combo"), QStringLiteral("error"),
                        QStringLiteral("Invalid bind trigger combination."));
            } else if (rawId.empty()) {
                addDiag(errors, pfx, QStringLiteral("error"),
                        QStringLiteral("Disabled bind must specify a valid combo or id."));
            }
            if (obj.contains(QLatin1String("submap"))) {
                const QJsonValue smv = obj.value(QLatin1String("submap"));
                if (!smv.isString() || !isValidSubmapName(smv.toString().trimmed().toStdString())) {
                    addDiag(errors, pfx + QStringLiteral(".submap"), QStringLiteral("error"),
                            QStringLiteral("Invalid submap name."));
                }
            }
            if (!disabled) {
                validateBindPayload(obj, pfx);
            }
        }
    }

    if (root.value(QLatin1String("switches")).isArray()) {
        const QJsonArray arr = root.value(QLatin1String("switches")).toArray();
        for (int i = 0; i < arr.size(); ++i) {
            const QString pfx = QStringLiteral("switches[%1]").arg(i);
            if (!arr.at(i).isObject()) {
                addDiag(errors, pfx, QStringLiteral("error"), QStringLiteral("Expected a switch object."));
                continue;
            }
            const QJsonObject obj = arr.at(i).toObject();
            SwitchEventKind sw = SwitchEventKind::None;
            if (!parseSwitchEventKind(obj.value(QLatin1String("switch")).toString().trimmed().toStdString(), sw)) {
                addDiag(errors, pfx + QStringLiteral(".switch"), QStringLiteral("error"),
                        QStringLiteral("Unknown hardware switch event."));
            }
            validateBindPayload(obj, pfx);
        }
    }

    if (root.value(QLatin1String("gestures")).isObject()) {
        const QJsonObject gObj = root.value(QLatin1String("gestures")).toObject();
        for (const QLatin1String key : {QLatin1String("swipe3Horizontal"), QLatin1String("swipe3Vertical"),
                                        QLatin1String("swipe4Horizontal"), QLatin1String("swipe4Vertical")}) {
            if (gObj.contains(key)) {
                SwipeGestureAction parsed = SwipeGestureAction::None;
                const QJsonValue v = gObj.value(key);
                if (!v.isString() || !parseSwipeGestureAction(v.toString().toStdString(), parsed)) {
                    addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                            QStringLiteral("Invalid swipe gesture action."));
                }
            }
        }
        for (const QLatin1String key : {QLatin1String("swipeDistancePx"), QLatin1String("pinchThreshold"),
                                        QLatin1String("dndEdgeDelayMs"), QLatin1String("hotCornerDelayMs"),
                                        QLatin1String("hotCornerCooldownMs"), QLatin1String("hotCornerBarrierPx")}) {
            if (gObj.contains(key)) {
                const QJsonValue v = gObj.value(key);
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                            QStringLiteral("Expected a finite number."));
                }
            }
        }
        if (gObj.contains(QLatin1String("bindings"))) {
            const QJsonValue bVal = gObj.value(QLatin1String("bindings"));
            if (!bVal.isArray()) {
                addDiag(errors, QStringLiteral("gestures.bindings"), QStringLiteral("error"),
                        QStringLiteral("Expected a JSON array."));
            } else {
                const QJsonArray bArr = bVal.toArray();
                for (int i = 0; i < bArr.size(); ++i) {
                    const QString pfx = QStringLiteral("gestures.bindings[%1]").arg(i);
                    if (!bArr.at(i).isObject()) {
                        addDiag(errors, pfx, QStringLiteral("error"),
                                QStringLiteral("Expected a gesture bind object."));
                        continue;
                    }
                    const QJsonObject bObj = bArr.at(i).toObject();
                    GestureKind gk = GestureKind::Swipe;
                    std::uint32_t fingers = 0;
                    GestureDirection gdir = GestureDirection::None;
                    const std::string specStr = bObj.value(QLatin1String("gesture")).toString().trimmed().toStdString();
                    if (!parseGestureSpec(specStr, gk, fingers, gdir)) {
                        addDiag(errors, pfx + QStringLiteral(".gesture"), QStringLiteral("error"),
                                QStringLiteral("Invalid gesture trigger specification."));
                    }
                    validateBindPayload(bObj, pfx);
                }
            }
        }
        for (const QLatin1String key : {QLatin1String("invertHorizontal"), QLatin1String("invertVertical"),
                                        QLatin1String("dndEdgeWorkspaceSwitch")}) {
            if (gObj.contains(key) && !gObj.value(key).isBool()) {
                addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                        QStringLiteral("Expected a boolean value."));
            }
        }
        if (gObj.contains(QLatin1String("hotCorners"))) {
            const QJsonValue hcVal = gObj.value(QLatin1String("hotCorners"));
            if (!hcVal.isObject()) {
                addDiag(errors, QStringLiteral("gestures.hotCorners"), QStringLiteral("error"),
                        QStringLiteral("Expected a JSON object."));
            } else {
                const QJsonObject hcObj = hcVal.toObject();
                for (const QLatin1String key : {QLatin1String("topLeft"), QLatin1String("topRight"),
                                                QLatin1String("bottomLeft"), QLatin1String("bottomRight")}) {
                    if (hcObj.contains(key)) {
                        HotCornerAction parsed = HotCornerAction::None;
                        const QJsonValue v = hcObj.value(key);
                        if (!v.isString() || !parseHotCornerAction(v.toString().toStdString(), parsed)) {
                            addDiag(errors, QStringLiteral("gestures.hotCorners.") + key, QStringLiteral("error"),
                                    QStringLiteral("Invalid hot-corner action."));
                        }
                    }
                }
            }
        } else {
            for (const QLatin1String key : {QLatin1String("topLeft"), QLatin1String("topRight"),
                                            QLatin1String("bottomLeft"), QLatin1String("bottomRight")}) {
                if (gObj.contains(key)) {
                    HotCornerAction parsed = HotCornerAction::None;
                    const QJsonValue v = gObj.value(key);
                    if (!v.isString() || !parseHotCornerAction(v.toString().toStdString(), parsed)) {
                        addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                                QStringLiteral("Invalid hot-corner action."));
                    }
                }
            }
        }
        if (gObj.contains(QLatin1String("screenEdges"))) {
            const QJsonValue seVal = gObj.value(QLatin1String("screenEdges"));
            if (!seVal.isObject()) {
                addDiag(errors, QStringLiteral("gestures.screenEdges"), QStringLiteral("error"),
                        QStringLiteral("Expected a JSON object."));
            } else {
                const QJsonObject seObj = seVal.toObject();
                for (const QLatin1String key :
                     {QLatin1String("top"), QLatin1String("bottom"), QLatin1String("left"), QLatin1String("right"),
                      QLatin1String("edgeTop"), QLatin1String("edgeBottom"), QLatin1String("edgeLeft"),
                      QLatin1String("edgeRight")}) {
                    if (seObj.contains(key)) {
                        HotCornerAction parsed = HotCornerAction::None;
                        const QJsonValue v = seObj.value(key);
                        if (!v.isString() || !parseHotCornerAction(v.toString().toStdString(), parsed)) {
                            addDiag(errors, QStringLiteral("gestures.screenEdges.") + key, QStringLiteral("error"),
                                    QStringLiteral("Invalid screen-edge action."));
                        }
                    }
                }
            }
        } else {
            for (const QLatin1String key : {QLatin1String("edgeTop"), QLatin1String("edgeBottom"),
                                            QLatin1String("edgeLeft"), QLatin1String("edgeRight")}) {
                if (gObj.contains(key)) {
                    HotCornerAction parsed = HotCornerAction::None;
                    const QJsonValue v = gObj.value(key);
                    if (!v.isString() || !parseHotCornerAction(v.toString().toStdString(), parsed)) {
                        addDiag(errors, QStringLiteral("gestures.") + key, QStringLiteral("error"),
                                QStringLiteral("Invalid screen-edge action."));
                    }
                }
            }
        }
    }

    if (root.value(QLatin1String("appearance")).isObject()) {
        const QJsonObject aObj = root.value(QLatin1String("appearance")).toObject();
        for (const QLatin1String key : {QLatin1String("fixedWidthFont"), QLatin1String("iconTheme")}) {
            if (aObj.contains(key)) {
                const QJsonValue v = aObj.value(key);
                // An empty font is the bundled one. An icon theme needs a name.
                const bool mayBeEmpty = key != QLatin1String("iconTheme");
                if (!v.isString() || (!mayBeEmpty && v.toString().trimmed().isEmpty())
                    || v.toString().trimmed().size() > 128) {
                    addDiag(errors, QStringLiteral("appearance.") + key, QStringLiteral("error"),
                            QStringLiteral("Expected a string of 1 to 128 characters. A font can be empty."));
                }
            }
        }
        if (aObj.contains(QLatin1String("fixedWidthFontSize"))) {
            const QJsonValue v = aObj.value(QLatin1String("fixedWidthFontSize"));
            if (!v.isDouble() || !std::isfinite(v.toDouble()) || v.toDouble() < 6.0 || v.toDouble() > 36.0) {
                addDiag(errors, QStringLiteral("appearance.fixedWidthFontSize"), QStringLiteral("error"),
                        QStringLiteral("Expected a font size in [6, 36] pt."));
            }
        }
        if (aObj.contains(QLatin1String("subpixelRendering"))) {
            SubpixelRendering sr = SubpixelRendering::Rgb;
            const QJsonValue v = aObj.value(QLatin1String("subpixelRendering"));
            if (!v.isString() || !parseSubpixelRendering(v.toString().toStdString(), sr)) {
                addDiag(errors, QStringLiteral("appearance.subpixelRendering"), QStringLiteral("error"),
                        QStringLiteral("Expected rgb, bgr, grayscale, or off."));
            }
        }
        if (aObj.contains(QLatin1String("fontHinting"))) {
            FontHinting fh = FontHinting::Slight;
            const QJsonValue v = aObj.value(QLatin1String("fontHinting"));
            if (!v.isString() || !parseFontHinting(v.toString().toStdString(), fh)) {
                addDiag(errors, QStringLiteral("appearance.fontHinting"), QStringLiteral("error"),
                        QStringLiteral("Expected none, slight, medium, or full."));
            }
        }
        if (aObj.contains(QLatin1String("portalColorScheme"))) {
            PortalColorScheme pcs = PortalColorScheme::Follow;
            const QJsonValue v = aObj.value(QLatin1String("portalColorScheme"));
            if (!v.isString() || !parsePortalColorScheme(v.toString().toStdString(), pcs)) {
                addDiag(errors, QStringLiteral("appearance.portalColorScheme"), QStringLiteral("error"),
                        QStringLiteral("Expected follow, dark, or light."));
            }
        }
    }

    if (root.value(QLatin1String("startup")).isObject()) {
        const QJsonObject stObj = root.value(QLatin1String("startup")).toObject();
        auto validateCommandList = [&](const QString& key) {
            if (!stObj.contains(key)) {
                return;
            }
            const QJsonValue v = stObj.value(key);
            if (!v.isArray()) {
                addDiag(errors, QStringLiteral("startup.") + key, QStringLiteral("error"),
                        QStringLiteral("Expected an array of commands."));
                return;
            }
            const QJsonArray arr = v.toArray();
            for (int i = 0; i < arr.size(); ++i) {
                const QString itemPath = QStringLiteral("startup.%1[%2]").arg(key).arg(i);
                const QJsonValue item = arr.at(i);
                if (item.isString()) {
                    if (QProcess::splitCommand(item.toString()).isEmpty()) {
                        addDiag(errors, itemPath, QStringLiteral("error"),
                                QStringLiteral("Command entry must not be empty."));
                    }
                } else if (item.isArray()) {
                    const QJsonArray argv = item.toArray();
                    bool hasTok = false;
                    for (const QJsonValue& tok : argv) {
                        if (!tok.isString()) {
                            addDiag(errors, itemPath, QStringLiteral("error"),
                                    QStringLiteral("Command array elements must be strings."));
                            hasTok = true;
                            break;
                        }
                        if (!tok.toString().isEmpty()) {
                            hasTok = true;
                        }
                    }
                    if (!hasTok) {
                        addDiag(errors, itemPath, QStringLiteral("error"),
                                QStringLiteral("Command entry must not be empty."));
                    }
                } else {
                    addDiag(errors, itemPath, QStringLiteral("error"),
                            QStringLiteral("Command entry must be a string or an array of strings."));
                }
            }
        };
        validateCommandList(QStringLiteral("execOnce"));
        validateCommandList(QStringLiteral("exec_once"));
        validateCommandList(QStringLiteral("execOnReload"));
        validateCommandList(QStringLiteral("exec"));
        if (stObj.contains(QLatin1String("xdgAutostart")) && !stObj.value(QLatin1String("xdgAutostart")).isBool()) {
            addDiag(errors, QStringLiteral("startup.xdgAutostart"), QStringLiteral("error"),
                    QStringLiteral("Expected a boolean value."));
        }
        const QString envKey = stObj.contains(QLatin1String("environment"))
            ? QStringLiteral("environment")
            : (stObj.contains(QLatin1String("env")) ? QStringLiteral("env") : QString());
        if (!envKey.isEmpty()) {
            const QJsonValue envVal = stObj.value(envKey);
            if (!envVal.isObject()) {
                addDiag(errors, QStringLiteral("startup.") + envKey, QStringLiteral("error"),
                        QStringLiteral("Expected an object of KEY -> value strings."));
            } else {
                const QJsonObject envObj = envVal.toObject();
                for (auto it = envObj.constBegin(); it != envObj.constEnd(); ++it) {
                    const QString path = QStringLiteral("startup.%1.%2").arg(envKey, it.key());
                    if (!SessionManager::isValidUserEnvironmentName(it.key().trimmed())) {
                        addDiag(errors, path, QStringLiteral("error"),
                                QStringLiteral("Invalid or reserved environment variable name."));
                    }
                    if (!it.value().isString()) {
                        addDiag(errors, path, QStringLiteral("error"),
                                QStringLiteral("Environment value must be a string."));
                    } else if (it.value().toString().contains(QChar(u'\0'))) {
                        addDiag(errors, path, QStringLiteral("error"),
                                QStringLiteral("Environment value must not contain NUL bytes."));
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
                        QStringLiteral("Expected an array of application ID strings."));
            } else {
                const QJsonArray arr = blkVal.toArray();
                for (int i = 0; i < arr.size(); ++i) {
                    const QString itemPath = QStringLiteral("privacy.%1[%2]").arg(blkKey).arg(i);
                    const QJsonValue item = arr.at(i);
                    if (!item.isString()) {
                        addDiag(errors, itemPath, QStringLiteral("error"), QStringLiteral("Expected a string app ID."));
                    } else {
                        const QString trimmed = item.toString().trimmed();
                        if (trimmed.isEmpty() || trimmed.size() > 128) {
                            addDiag(errors, itemPath, QStringLiteral("error"),
                                    QStringLiteral("Application ID must be 1 to 128 characters."));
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
                    QStringLiteral("Expected a DRM device path string."));
        }
        for (const QLatin1String key :
             {QLatin1String("directScanout"), QLatin1String("explicitSync"), QLatin1String("vfrIdle")}) {
            if (rObj.contains(key) && !rObj.value(key).isBool()) {
                addDiag(errors, QStringLiteral("render.") + key, QStringLiteral("error"),
                        QStringLiteral("Expected a boolean value."));
            }
        }
    }

    if (root.value(QLatin1String("windows")).isObject()) {
        const QJsonObject wObj = root.value(QLatin1String("windows")).toObject();
        for (const QLatin1String key : {QLatin1String("titlebarDoubleClick"), QLatin1String("titlebarMiddleClick"),
                                        QLatin1String("titlebarWheelUp"), QLatin1String("titlebarWheelDown")}) {
            if (wObj.contains(key)) {
                TitlebarAction act = TitlebarAction::None;
                const QJsonValue v = wObj.value(key);
                if (!v.isString() || !parseTitlebarAction(v.toString().trimmed().toLower().toStdString(), act)) {
                    addDiag(errors, QStringLiteral("windows.") + key, QStringLiteral("error"),
                            QStringLiteral("Invalid titlebar action."));
                }
            }
        }
        if (wObj.contains(QLatin1String("floatingPlacement"))) {
            FloatingPlacementPolicy fp = FloatingPlacementPolicy::Cascade;
            const QJsonValue v = wObj.value(QLatin1String("floatingPlacement"));
            if (!v.isString() || !parseFloatingPlacementPolicy(v.toString().trimmed().toLower().toStdString(), fp)) {
                addDiag(errors, QStringLiteral("windows.floatingPlacement"), QStringLiteral("error"),
                        QStringLiteral("Invalid floating window placement policy."));
            }
        }
        for (const QLatin1String key : {QLatin1String("resizeBorderPx"), QLatin1String("snapResistancePx"),
                                        QLatin1String("inactiveDimStrength"), QLatin1String("inactiveDimDurationMs")}) {
            if (wObj.contains(key)) {
                const QJsonValue v = wObj.value(key);
                if (!v.isDouble() || !std::isfinite(v.toDouble())) {
                    addDiag(errors, QStringLiteral("windows.") + key, QStringLiteral("error"),
                            QStringLiteral("Expected a finite number."));
                }
            }
        }
    }

    if (root.value(QLatin1String("decorations")).isObject()) {
        const QJsonObject dObj = root.value(QLatin1String("decorations")).toObject();
        for (const QLatin1String key : {QLatin1String("leftButtons"), QLatin1String("rightButtons")}) {
            if (dObj.contains(key)) {
                const QJsonValue v = dObj.value(key);
                if (!v.isArray()) {
                    addDiag(errors, QStringLiteral("decorations.") + key, QStringLiteral("error"),
                            QStringLiteral("Expected an array of titlebar button names."));
                } else {
                    const QJsonArray arr = v.toArray();
                    for (int i = 0; i < arr.size(); ++i) {
                        SsdButton btn = SsdButton::None;
                        const QJsonValue item = arr.at(i);
                        if (!item.isString()
                            || !parseSsdButton(item.toString().trimmed().toLower().toStdString(), btn)) {
                            addDiag(errors, QStringLiteral("decorations.%1[%2]").arg(key).arg(i),
                                    QStringLiteral("error"), QStringLiteral("Invalid titlebar button name."));
                        }
                    }
                }
            }
        }
        if (dObj.contains(QLatin1String("decorationTheme"))
            && !dObj.value(QLatin1String("decorationTheme")).isString()) {
            addDiag(errors, QStringLiteral("decorations.decorationTheme"), QStringLiteral("error"),
                    QStringLiteral("Expected a decoration theme identifier string."));
        }
        if (dObj.contains(QLatin1String("themeFollowsPalette"))
            && !dObj.value(QLatin1String("themeFollowsPalette")).isBool()) {
            addDiag(errors, QStringLiteral("decorations.themeFollowsPalette"), QStringLiteral("error"),
                    QStringLiteral("Expected a boolean value."));
        }
        if (dObj.contains(QLatin1String("themeSearchPaths"))) {
            const QJsonValue v = dObj.value(QLatin1String("themeSearchPaths"));
            if (!v.isArray()) {
                addDiag(errors, QStringLiteral("decorations.themeSearchPaths"), QStringLiteral("error"),
                        QStringLiteral("Expected an array of directory paths."));
            } else {
                const QJsonArray arr = v.toArray();
                for (int i = 0; i < arr.size(); ++i) {
                    if (!arr.at(i).isString()) {
                        addDiag(errors, QStringLiteral("decorations.themeSearchPaths[%1]").arg(i),
                                QStringLiteral("error"), QStringLiteral("Expected a directory path string."));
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
                        QStringLiteral("Expected a JSON object."));
            } else {
                const QJsonObject fbObj = fbVal.toObject();
                if (fbObj.contains(QLatin1String("placement"))) {
                    const QJsonValue pv = fbObj.value(QLatin1String("placement"));
                    const QString pl = pv.toString().trimmed().toLower();
                    if (!pv.isString()
                        || (pl != QLatin1String("right") && pl != QLatin1String("left") && pl != QLatin1String("above")
                            && pl != QLatin1String("below") && pl != QLatin1String("mirror-primary"))) {
                        addDiag(errors, QStringLiteral("display.newOutputFallback.placement"), QStringLiteral("error"),
                                QStringLiteral("Expected right, left, above, below, or mirror-primary."));
                    }
                }
                if (fbObj.contains(QLatin1String("scale"))) {
                    const QJsonValue sv = fbObj.value(QLatin1String("scale"));
                    if (!sv.isDouble() || !std::isfinite(sv.toDouble()) || sv.toDouble() < 0.1
                        || sv.toDouble() > 16.0) {
                        addDiag(errors, QStringLiteral("display.newOutputFallback.scale"), QStringLiteral("error"),
                                QStringLiteral("Expected a finite scale factor in [0.1, 16.0]."));
                    }
                }
                if (fbObj.contains(QLatin1String("transform"))) {
                    std::int32_t tr = 0;
                    if (!parseOutputTransformValue(fbObj.value(QLatin1String("transform")), tr)) {
                        addDiag(errors, QStringLiteral("display.newOutputFallback.transform"), QStringLiteral("error"),
                                QStringLiteral("Invalid output transform."));
                    }
                }
                if (fbObj.contains(QLatin1String("vrr"))) {
                    VrrMode vm = VrrMode::Off;
                    const QJsonValue vv = fbObj.value(QLatin1String("vrr"));
                    if (!vv.isString() || !parseVrrMode(vv.toString().trimmed().toLower().toStdString(), vm)) {
                        addDiag(errors, QStringLiteral("display.newOutputFallback.vrr"), QStringLiteral("error"),
                                QStringLiteral("Invalid VRR mode."));
                    }
                }
                if (fbObj.contains(QLatin1String("hdr")) && !fbObj.value(QLatin1String("hdr")).isBool()) {
                    addDiag(errors, QStringLiteral("display.newOutputFallback.hdr"), QStringLiteral("error"),
                            QStringLiteral("Expected a boolean value."));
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
                addDiag(errors, pPath, QStringLiteral("error"), QStringLiteral("Expected a JSON object."));
                continue;
            }
            const QJsonObject pObj = pv.toObject();
            const QJsonValue nv = pObj.value(QLatin1String("name"));
            if (!nv.isString() || nv.toString().trimmed().isEmpty() || nv.toString().trimmed().size() > 64) {
                addDiag(errors, pPath + QStringLiteral(".name"), QStringLiteral("error"),
                        QStringLiteral("Profile name must be a non-empty string up to 64 characters."));
            }
            if (pObj.contains(QLatin1String("outputs"))) {
                const QJsonValue ov = pObj.value(QLatin1String("outputs"));
                if (!ov.isArray()) {
                    addDiag(errors, pPath + QStringLiteral(".outputs"), QStringLiteral("error"),
                            QStringLiteral("Expected an array of output objects."));
                } else {
                    const QJsonArray oArr = ov.toArray();
                    for (int j = 0; j < oArr.size(); ++j) {
                        if (!oArr.at(j).isObject()) {
                            addDiag(errors, QStringLiteral("%1.outputs[%2]").arg(pPath).arg(j), QStringLiteral("error"),
                                    QStringLiteral("Expected a JSON object."));
                        }
                    }
                }
            }
        }
    }

    QVariantMap out;
    out.insert(QStringLiteral("valid"), errors.isEmpty());
    out.insert(QStringLiteral("path"), sourceLabel);
    out.insert(QStringLiteral("errors"), errors);
    out.insert(QStringLiteral("warnings"), warnings);
    return out;
}

QVariantMap PhosphorConfigManager::validateFile(const QString& path) const
{
    const QString target = path.trimmed().isEmpty() ? m_configPath : path.trimmed();
    const QFileInfo fi(target);
    if (!fi.exists()) {
        QVariantMap out;
        out.insert(QStringLiteral("valid"), true);
        out.insert(QStringLiteral("path"), target);
        out.insert(QStringLiteral("errors"), QVariantList{});
        QVariantMap w;
        w.insert(QStringLiteral("path"), QStringLiteral("$"));
        w.insert(QStringLiteral("severity"), QStringLiteral("warning"));
        w.insert(QStringLiteral("message"), QStringLiteral("Configuration file does not exist yet; defaults apply."));
        out.insert(QStringLiteral("warnings"), QVariantList{w});
        return out;
    }
    if (!fi.isFile()) {
        QVariantMap err;
        err.insert(QStringLiteral("path"), QStringLiteral("$"));
        err.insert(QStringLiteral("severity"), QStringLiteral("error"));
        err.insert(QStringLiteral("message"), QStringLiteral("Configuration path must be a regular file."));
        QVariantMap out;
        out.insert(QStringLiteral("valid"), false);
        out.insert(QStringLiteral("path"), target);
        out.insert(QStringLiteral("errors"), QVariantList{err});
        out.insert(QStringLiteral("warnings"), QVariantList{});
        return out;
    }
    QFile file(target);
    if (!file.open(QIODevice::ReadOnly)) {
        QVariantMap err;
        err.insert(QStringLiteral("path"), QStringLiteral("$"));
        err.insert(QStringLiteral("severity"), QStringLiteral("error"));
        err.insert(QStringLiteral("message"),
                   QStringLiteral("Unable to open configuration file: ") + file.errorString());
        QVariantMap out;
        out.insert(QStringLiteral("valid"), false);
        out.insert(QStringLiteral("path"), target);
        out.insert(QStringLiteral("errors"), QVariantList{err});
        out.insert(QStringLiteral("warnings"), QVariantList{});
        return out;
    }
    constexpr qint64 kMaxConfigBytes = 4 * 1024 * 1024;
    const QByteArray bytes = file.read(kMaxConfigBytes + 1);
    if (bytes.size() > kMaxConfigBytes) {
        QVariantMap err;
        err.insert(QStringLiteral("path"), QStringLiteral("$"));
        err.insert(QStringLiteral("severity"), QStringLiteral("error"));
        err.insert(QStringLiteral("message"),
                   QStringLiteral("Configuration file exceeds maximum supported size (4 MiB)."));
        QVariantMap out;
        out.insert(QStringLiteral("valid"), false);
        out.insert(QStringLiteral("path"), target);
        out.insert(QStringLiteral("errors"), QVariantList{err});
        out.insert(QStringLiteral("warnings"), QVariantList{});
        return out;
    }
    return validateJsonBytes(bytes, target);
}

QVariantMap PhosphorConfigManager::configSchema()
{
    auto prop = [](const QString& type, const QString& description) {
        QVariantMap m;
        m.insert(QStringLiteral("type"), type);
        m.insert(QStringLiteral("description"), description);
        return m;
    };
    QVariantMap props;
    props.insert(
        QStringLiteral("decorations"),
        prop(QStringLiteral("object"),
             QStringLiteral("Window decoration mode, borders, corners, shadows, buttons, and SVG theme packs.")));
    props.insert(QStringLiteral("windows"),
                 prop(QStringLiteral("object"),
                      QStringLiteral("Titlebar click/wheel actions, floating placement, resize border, snap "
                                     "resistance, and inactive dimming.")));
    props.insert(
        QStringLiteral("input"),
        prop(QStringLiteral("object"), QStringLiteral("Focus policy, XKB keyboard, libinput devices, and overrides.")));
    props.insert(QStringLiteral("cursor"),
                 prop(QStringLiteral("object"),
                      QStringLiteral("XCursor theme, size, auto-hide, hardware policy, and shake-to-find.")));
    props.insert(
        QStringLiteral("binds"),
        prop(QStringLiteral("array"),
             QStringLiteral("Key, modifier-tap, mouse, wheel, and switch bindings with actions, flags, and submaps.")));
    props.insert(QStringLiteral("useDefaultBinds"),
                 prop(QStringLiteral("boolean"),
                      QStringLiteral("Include built-in session keybinds alongside configured binds.")));
    props.insert(QStringLiteral("switches"),
                 prop(QStringLiteral("array"), QStringLiteral("Hardware lid and tablet-mode switch bindings.")));
    props.insert(QStringLiteral("gestures"),
                 prop(QStringLiteral("object"),
                      QStringLiteral("Touchpad swipe and pinch bindings, DnD edge switching, and hot corners.")));
    props.insert(QStringLiteral("xwayland"),
                 prop(QStringLiteral("object"), QStringLiteral("Rootless XWayland enablement and scaling mode.")));
    props.insert(
        QStringLiteral("session"),
        prop(QStringLiteral("object"), QStringLiteral("Screen lock command, lock-before-sleep, and idle timeouts.")));
    props.insert(
        QStringLiteral("startup"),
        prop(QStringLiteral("object"),
             QStringLiteral("execOnce, execOnReload, XDG autostart toggle, and session environment variables.")));
    props.insert(QStringLiteral("privacy"),
                 prop(QStringLiteral("object"), QStringLiteral("Screencast app-ID capture blocking rules.")));
    props.insert(QStringLiteral("render"),
                 prop(QStringLiteral("object"),
                      QStringLiteral("Primary GPU selection, direct scanout, explicit sync, and idle VFR.")));
    props.insert(
        QStringLiteral("effects"),
        prop(QStringLiteral("object"), QStringLiteral("Animations, backdrop blur, shadows, and wobbly windows.")));
    {
        QVariantMap ruleProps;
        ruleProps.insert(QStringLiteral("namespace"),
                         prop(QStringLiteral("string"),
                              QStringLiteral("Layer-shell namespace pattern supporting '*' and '?' wildcards.")));
        ruleProps.insert(QStringLiteral("overviewBackdrop"),
                         prop(QStringLiteral("boolean"),
                              QStringLiteral("Render matching layer surfaces behind zoomed overview tiles.")));
        ruleProps.insert(QStringLiteral("hideInOverview"),
                         prop(QStringLiteral("boolean"),
                              QStringLiteral("Hide matching layer surfaces while workspace overview is active.")));
        QVariantMap ruleItem;
        ruleItem.insert(QStringLiteral("type"), QStringLiteral("object"));
        ruleItem.insert(QStringLiteral("properties"), ruleProps);
        ruleItem.insert(QStringLiteral("required"), QStringList{QStringLiteral("namespace")});
        QVariantMap layerRulesProp = prop(
            QStringLiteral("array"),
            QStringLiteral("Per-namespace wlr-layer-shell rules (namespace, overviewBackdrop, and hideInOverview)."));
        layerRulesProp.insert(QStringLiteral("items"), ruleItem);
        props.insert(QStringLiteral("layerRules"), layerRulesProp);
    }
    props.insert(
        QStringLiteral("display"),
        prop(QStringLiteral("object"), QStringLiteral("Global VRR, tearing, HDR, and SDR brightness policy.")));
    props.insert(
        QStringLiteral("outputs"),
        prop(QStringLiteral("array"),
             QStringLiteral("Per-output persisted modes, positions, scales, transforms, VRR, HDR, and night light.")));
    props.insert(QStringLiteral("displayProfiles"),
                 prop(QStringLiteral("array"), QStringLiteral("Named multi-monitor display layout profiles.")));
    props.insert(QStringLiteral("activeDisplayProfile"),
                 prop(QStringLiteral("string"), QStringLiteral("Active named display profile (empty uses outputs).")));
    props.insert(QStringLiteral("appearance"),
                 prop(QStringLiteral("object"),
                      QStringLiteral("Interface and fixed-width fonts, subpixel rendering, hinting, icon theme, and "
                                     "portal color scheme.")));
    props.insert(QStringLiteral("accessibility"),
                 prop(QStringLiteral("object"), QStringLiteral("Screen zoom, invert, grayscale, and reduced motion.")));
    props.insert(QStringLiteral("plugins"),
                 prop(QStringLiteral("object"),
                      QStringLiteral("Luau plugin paths, disabled list, watchdog timeout, and memory cap.")));
    props.insert(QStringLiteral("workspaces"),
                 prop(QStringLiteral("object"),
                      QStringLiteral("One row of workspaces: dynamic or a fixed count, names, and switching.")));
    props.insert(
        QStringLiteral("configWatchReload"),
        prop(QStringLiteral("boolean"), QStringLiteral("Automatically reload config.json on external edits.")));

    QVariantMap schema;
    schema.insert(QStringLiteral("$schema"), QStringLiteral("https://json-schema.org/draft/2020-12/schema"));
    schema.insert(QStringLiteral("title"), QStringLiteral("Phosphor Compositor Configuration"));
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), props);
    return schema;
}

} // namespace Phosphor
