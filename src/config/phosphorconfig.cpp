// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <config/ConfigKeys.h>
#include <config/PhosphorConfig.h>
#include <config/SurfacePackTheme.h>
#include <core/Compositor.h>
#include <session/SessionManager.h>
#include <xwayland/XwaylandManager.h>

#include <PhosphorConfig/JsonBackend.h>
#include <PhosphorFsLoader/SettingsFile.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QProcess>
#include <QStandardPaths>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <unordered_set>
#include <utility>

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

/// True when @p entry sets only `nightLight` (plus identity keys), so it must not override
/// `newOutputFallback` or clear live output properties such as mirror, VRR, HDR, or scanout.
[[nodiscard]] bool isNightLightOnly(const OutputConfigEntry& entry) noexcept
{
    return entry.nightLight.has_value() && !entry.enabled.has_value() && !entry.primary.has_value()
        && entry.mirrorOf.isEmpty() && !entry.width.has_value() && !entry.height.has_value()
        && !entry.refreshMilliHz.has_value() && !entry.x.has_value() && !entry.y.has_value() && !entry.scale.has_value()
        && !entry.transform.has_value() && !entry.vrr.has_value() && !entry.directScanout.has_value()
        && !entry.vfrIdle.has_value() && !entry.hdr.has_value() && !entry.sdrBrightnessNits.has_value()
        && !entry.hdrMinLuminance.has_value() && !entry.hdrMaxLuminance.has_value() && entry.customModes.empty();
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
    addDefault("default-power", "Super+Escape", {}, {"lambentctl", "call", "panels.toggle", "power"});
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
    addDefault("default-focus-desktop", "Super+Shift+D", "focus-desktop", {});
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
    // The player that the media panel shows. The pause key only pauses: a headset that sends it when it is taken off
    // must not start a paused player. The play key also pauses, because many keyboards have only that key.
    addDefault("default-media-play", "XF86AudioPlay", {}, {"lambentctl", "call", "media.playPause"},
               BindFlagAllowWhenLocked);
    addDefault("default-media-pause", "XF86AudioPause", {}, {"lambentctl", "call", "media.pause"},
               BindFlagAllowWhenLocked);
    addDefault("default-media-next", "XF86AudioNext", {}, {"lambentctl", "call", "media.next"},
               BindFlagAllowWhenLocked);
    addDefault("default-media-previous", "XF86AudioPrev", {}, {"lambentctl", "call", "media.previous"},
               BindFlagAllowWhenLocked);
    addDefault("default-media-stop", "XF86AudioStop", {}, {"lambentctl", "call", "media.stop"},
               BindFlagAllowWhenLocked);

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

CheckedConfig PhosphorConfigManager::check(const QJsonObject& content) const
{
    return content == m_loadedContent ? m_checked : checkConfig(content, m_checked.root);
}

PhosphorConfigData PhosphorConfigManager::initialData() const
{
    PhosphorConfigData data{};
    if (m_idleTimersOffByDefault) {
        data.idleLockTimeoutSec = 0;
        data.idleDpmsTimeoutSec = 0;
    }
    if (m_defaultGesturesDisabled) {
        data.gestures.swipe3Horizontal = SwipeGestureAction::None;
        data.gestures.swipe3Vertical = SwipeGestureAction::None;
        data.gestures.swipe4Horizontal = SwipeGestureAction::None;
        data.gestures.swipe4Vertical = SwipeGestureAction::None;
        data.gestures.dndEdgeWorkspaceSwitch = false;
    }
    return data;
}

bool PhosphorConfigManager::fileTurnsWatchOn() const
{
    if (m_skipFileLoad) {
        return false;
    }
    const ConfigKey& key = **findConfigKey(QStringLiteral("configWatchReload"));
    const auto isOn = [&key](const QJsonObject& root) {
        return configValue(root, key).toBool(PhosphorConfigData{}.configWatchReload);
    };
    // A temporary value can also turn it off. The file says nothing new then. A file that is not there says nothing.
    if (isOn(m_checked.root) || !QFileInfo::exists(m_configPath)) {
        return false;
    }
    PhosphorConfig::JsonBackend file(m_configPath, PhosphorConfig::JsonBackend::Load::Deferred);
    const QString problem = file.reload();
    return problem.isEmpty() && !file.loadFailed() && isOn(check(file.jsonRootSnapshot()).root);
}

bool PhosphorConfigManager::reload()
{
    const auto useDefaults = [this] {
        m_loadedContent.reset();
        m_checked = {.root = {{QStringLiteral("useDefaultBinds"), !m_defaultBindsDisabled}}, .mistakes = {}};
    };
    m_lastError.clear();
    const auto applyDefaults = [&]() {
        PhosphorConfigData next = initialData();
        next.decorationStyle = DecorationStyle::phosphorPreset();
        next.useDefaultBinds = !m_defaultBindsDisabled;
        next.binds = m_defaultBindsDisabled ? std::vector<ConfigBindEntry>{} : defaultSessionBinds();
        m_loadedSurfacePacks.clear();
        m_data = std::move(next);
        useDefaults();
        m_temporary.clear();
        m_usingDefaults = true;
    };

    if (m_skipFileLoad) {
        m_loadedFingerprint = {};
        applyDefaults();
        return true;
    }

    // Before the read. A write that comes later then gives a different fingerprint, and the watcher sees it.
    m_loadedFingerprint = ConfigFileFingerprint::read(m_configPath);

    QFile file(m_configPath);
    if (!file.exists()) {
        applyDefaults();
        return true;
    }

    if (!file.open(QIODevice::ReadOnly)) {
        m_lastError = QStringLiteral("Failed to open config file: %1").arg(file.errorString());
        if (m_hasLoadedValidConfig || !m_temporary.isEmpty()) {
            qCWarning(lcPhosphorConfig) << m_lastError << "- keeping previous valid configuration";
            return false;
        }
        qCWarning(lcPhosphorConfig) << m_lastError << "- falling back to defaults";
        applyDefaults();
        return false;
    }

    const auto settings = PhosphorFsLoader::parseSettings(file.readAll());
    if (!settings) {
        m_lastError = settings.error().line > 0
            ? QStringLiteral("Invalid JSON in config file, line %1: %2")
                  .arg(settings.error().line)
                  .arg(settings.error().reason)
            : QStringLiteral("Invalid JSON in config file: %1").arg(settings.error().reason);
        if (m_hasLoadedValidConfig || !m_temporary.isEmpty()) {
            qCWarning(lcPhosphorConfig) << m_lastError << "- keeping previous valid configuration";
            return false;
        }
        qCWarning(lcPhosphorConfig) << m_lastError << "- falling back to defaults";
        applyDefaults();
        return false;
    }

    m_checked = check(*settings);
    m_loadedContent = *settings;
    for (const ConfigMistake& mistake : std::as_const(m_checked.mistakes)) {
        qCWarning(lcPhosphorConfig).noquote() << m_configPath << mistake.reason;
    }
    m_temporary.clear();
    adopt(rootInUse());
    // Without the key it depends on `binds`, so the rule can give another value for the next file.
    m_checked.root.insert(QStringLiteral("useDefaultBinds"), m_data.useDefaultBinds);
    m_usingDefaults = false;
    m_hasLoadedValidConfig = true;
    return true;
}

QJsonObject PhosphorConfigManager::rootInUse() const
{
    QJsonObject root = m_checked.root;
    const QLatin1StringView useDefaultBinds("useDefaultBinds");
    if (!m_loadedContent || !m_loadedContent->contains(useDefaultBinds)) {
        root.remove(useDefaultBinds); // It depends on `binds`, which can have a temporary value.
    }
    for (const auto& [path, value] : m_temporary.asKeyValueRange()) {
        const auto key = std::ranges::find(configKeys(), path, &ConfigKey::path);
        // The sections of a checked root are objects.
        root = withConfigValue(root, *key, value).value_or(root);
    }
    return root;
}

void PhosphorConfigManager::adopt(const QJsonObject& root)
{
    PhosphorConfigData next = initialData();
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
            const QJsonValue item = arr.at(i);
            if (!item.isDouble()) {
                return false;
            }
            const double d = item.toDouble();
            if (!std::isfinite(d) || std::abs(d) > static_cast<double>(std::numeric_limits<float>::max())) {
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
            if (dObj.contains(QLatin1String("calibrationMatrix"))) {
                std::array<float, 6> mat{};
                if (parseCalibrationArray(dObj.value(QLatin1String("calibrationMatrix")), mat)) {
                    ov.calibrationMatrix = mat;
                } else {
                    qCWarning(lcPhosphorConfig) << "Ignoring invalid input.devices calibrationMatrix";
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
    next.useDefaultBinds = m_defaultBindsDisabled
        ? false
        : (explicitUseDefaults ? root.value(QLatin1String("useDefaultBinds")).toBool() : !hasBindsArray);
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
        std::unordered_set<std::string> ids;
        for (const QJsonValue& val : arr) {
            ids.insert(val.toObject().value(QLatin1String("id")).toString().trimmed().toStdString());
        }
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
            // An entry replaces another one with the same ID, so a made ID is one that no entry has.
            for (int n = idx; entry.id.empty(); ++n) {
                if (const std::string id = "config-bind-" + std::to_string(n); ids.insert(id).second) {
                    entry.id = id;
                }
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
                    if (!isValidEnvironmentName(key)) {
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
}

namespace {

/// A float as the user would write it: 0.85, and not 0.8500000238418579
double withoutFloatNoise(double value)
{
    return QString::number(value, 'g', 6).toDouble();
}

/// Gives @p to the member of @p from that belongs to the setting @p path. @p names and @p members have the same order.
void takeMember(const QString& path, auto& to, const auto& from, std::initializer_list<const char*> names,
                auto... members)
{
    static_assert(sizeof...(members) > 0);
    Q_ASSERT(names.size() == sizeof...(members));
    std::size_t index = 0;
    ((path == QLatin1StringView(names.begin()[index++]) ? void(to.*members = from.*members) : void()), ...);
}

void takeKeyboardSetting(const QString& path, KeyboardConfig& to, const KeyboardConfig& from)
{
    takeMember(path, to, from,
               {"input.xkbRules", "input.xkbModel", "input.xkbLayout", "input.xkbVariant", "input.xkbOptions",
                "input.layoutToggleShortcut", "input.composeKey", "input.numlockOnStartup", "input.perWindowLayout",
                "input.repeatRate", "input.repeatDelayMs"},
               &KeyboardConfig::rules, &KeyboardConfig::model, &KeyboardConfig::layout, &KeyboardConfig::variant,
               &KeyboardConfig::options, &KeyboardConfig::layoutToggleShortcut, &KeyboardConfig::composeKey,
               &KeyboardConfig::numlockOnStartup, &KeyboardConfig::perWindowLayout, &KeyboardConfig::repeatRate,
               &KeyboardConfig::repeatDelayMs);
}

bool isKeymapPart(const ConfigKey& key)
{
    return key.path.startsWith(QLatin1StringView("input.xkb"))
        || key.path == QLatin1StringView("input.layoutToggleShortcut")
        || key.path == QLatin1StringView("input.composeKey");
}

} // namespace

QJsonValue PhosphorConfigManager::valueInUse(const ConfigKey& key, const QJsonObject& root,
                                             const QJsonObject& active) const
{
    const QJsonValue written = configValue(root, key);
    if (isEntryList(key)) {
        return written.isUndefined() ? QJsonValue(QJsonArray()) : written;
    }
    QJsonValue value = active;
    for (const QString& name : QString(key.path).split(u'.')) {
        value = value.toObject().value(name);
    }
    if (value.isUndefined()) {
        return QJsonValue::Null;
    }
    // Another setting can limit a number, for example the place and the size of the region of a tablet.
    const auto numberInUse = [](const QJsonValue& writtenNumber, const QJsonValue& number) {
        const bool isWritten =
            writtenNumber.isDouble() && std::abs(writtenNumber.toDouble() - number.toDouble()) < 1e-6;
        return isWritten ? writtenNumber : QJsonValue(withoutFloatNoise(number.toDouble()));
    };
    if (value.isArray()) {
        QJsonArray list = value.toArray();
        for (qsizetype index = 0; index < list.size(); ++index) {
            if (list.at(index).isDouble()) {
                list[index] = numberInUse(written.toArray().at(index), list.at(index));
            }
        }
        return list;
    }
    return key.type == ConfigKey::Type::Number ? numberInUse(written, value) : value;
}

QMap<QString, QJsonValue> PhosphorConfigManager::settingValues() const
{
    const QJsonObject root = rootInUse();
    const QJsonObject active = QJsonObject::fromVariantMap(toVariantMap());
    QMap<QString, QJsonValue> values;
    for (const ConfigKey& key : configKeys()) {
        if (const QString path(key.path); firstSpelling(path) == path) {
            values.insert(path, valueInUse(key, root, active));
        }
    }
    return values;
}

ConfigSetting PhosphorConfigManager::setting(const ConfigKey& key) const
{
    const QString path(key.path);
    const QJsonObject root = rootInUse();
    PhosphorConfigManager without = *this;
    const QJsonObject rootWithout = withConfigValue(root, key, QJsonValue::Undefined).value_or(root);
    without.adopt(rootWithout);
    return {.value = valueInUse(key, root, QJsonObject::fromVariantMap(toVariantMap())),
            .defaultValue = without.valueInUse(key, rootWithout, QJsonObject::fromVariantMap(without.toVariantMap())),
            .isSaved =
                !m_temporary.contains(path) && m_loadedContent && !configValue(*m_loadedContent, key).isUndefined()};
}

std::expected<QJsonObject, ConfigChangeError> PhosphorConfigManager::readFile(PhosphorConfig::JsonBackend& file) const
{
    using Kind = ConfigChangeError::Kind;
    if (m_skipFileLoad) {
        return std::unexpected(
            ConfigChangeError{.kind = Kind::NoFile, .reason = QStringLiteral("This session uses no settings file")});
    }
    const QString problem = file.reload();
    if (file.loadFailed()) {
        return std::unexpected(ConfigChangeError{
            .kind = Kind::FaultyFile,
            .reason = QStringLiteral("%1 has a mistake: %2")
                          .arg(m_configPath, problem.isEmpty() ? QStringLiteral("it is empty") : problem)});
    }
    return file.jsonRootSnapshot();
}

std::expected<void, ConfigChangeError>
PhosphorConfigManager::changeSetting(const ConfigKey& key, const QJsonValue& value, bool persists,
                                     const std::optional<KeyboardConfig>& keyboardInUse)
{
    using Kind = ConfigChangeError::Kind;
    const auto refused = [](Kind kind, const QString& reason) {
        return std::unexpected(ConfigChangeError{.kind = kind, .reason = reason});
    };
    const QString path(key.path);
    const QJsonObject root = rootInUse();
    if (!value.isUndefined()) {
        if (const QString mistake = settingMistake(key, value, configValue(root, key)); !mistake.isEmpty()) {
            return refused(Kind::WrongValue, mistake);
        }
        if (key.path == QLatin1StringView("decorations.cornerRadius")
            && root.value(QLatin1StringView("decorations")).toObject().contains(QLatin1StringView("cornerRadii"))) {
            return refused(Kind::WrongValue,
                           QStringLiteral("decorations.cornerRadii has a radius for each corner and wins over "
                                          "decorations.cornerRadius. Unset decorations.cornerRadii first"));
        }
    }

    // The change goes to a copy first, so an error changes nothing here.
    PhosphorConfigManager next = *this;
    const QJsonObject loaded = m_loadedContent.value_or(QJsonObject());
    std::optional<PhosphorConfig::JsonBackend> file;
    QJsonObject before;
    QJsonObject after;
    if (persists) {
        file.emplace(m_configPath, PhosphorConfig::JsonBackend::Load::Deferred);
        const auto inFile = readFile(*file);
        if (!inFile) {
            return std::unexpected(inFile.error());
        }
        before = *inFile;
        const auto edited = withConfigValue(before, key, value);
        if (!edited) {
            return refused(Kind::FaultyFile, QStringLiteral("%1 has a mistake: %2").arg(m_configPath, edited.error()));
        }
        // The loaded content can have a mistake that the user corrected since then. The checked one has none.
        const auto content = withConfigValue(loaded, key, value).or_else([&](const QString&) {
            QJsonObject checked = m_checked.root;
            if (!loaded.contains(QLatin1StringView("useDefaultBinds"))) {
                checked.remove(QLatin1StringView("useDefaultBinds")); // reload() added it.
            }
            return withConfigValue(checked, key, value);
        });
        after = *edited;
        next.m_temporary.remove(path);
        next.m_lastError.clear(); // The file is good now.
        if (content && *content != loaded) {
            next.m_checked = checkConfig(*content, m_checked.root);
            next.m_loadedContent = *content;
        }
    } else {
        next.m_temporary.insert(path, value);
    }
    next.adopt(next.rootInUse());
    if (isKeymapPart(key)) {
        // Two wrong settings need two changes. The first one is possible when its own value is good.
        const auto isPossible = [&path](const KeyboardConfig& present, const KeyboardConfig& wanted) {
            KeyboardConfig changed = present;
            KeyboardConfig alone;
            takeKeyboardSetting(path, changed, wanted);
            takeKeyboardSetting(path, alone, wanted);
            return XkbKeymapState::hasKeymapFor(changed)
                || (!XkbKeymapState::hasKeymapFor(present) && XkbKeymapState::hasKeymapFor(alone));
        };
        // The file must also be good without the temporary values.
        const auto savedKeyboard = [](PhosphorConfigManager config) {
            config.m_temporary.clear();
            config.adopt(config.rootInUse());
            return config.m_data.keyboard;
        };
        const KeyboardConfig& wanted = next.m_data.keyboard;
        if (!isPossible(m_data.keyboard, wanted) || !isPossible(keyboardInUse.value_or(m_data.keyboard), wanted)
            || (persists && !isPossible(savedKeyboard(*this), savedKeyboard(next)))) {
            return refused(
                Kind::WrongValue,
                QStringLiteral("There is no keymap with this %1 and the other settings of the keyboard").arg(path));
        }
    }
    next.m_usingDefaults = !next.m_loadedContent && next.m_temporary.isEmpty();

    if (persists) {
        if (after != before) {
            file->replaceRoot(after);
            // The compositor must not stand still while another program saves the file.
            file->setLockTimeout(std::chrono::milliseconds(100));
            if (!file->commit()) {
                file->clearDirty(); // It would try again when it goes away.
                return refused(Kind::NotWritten,
                               file->lockTimedOut()
                                   ? QStringLiteral("Another program uses %1 now. Try again").arg(m_configPath)
                                   : QStringLiteral("Phosphor could not write %1").arg(m_configPath));
            }
        }
        next.m_hasLoadedValidConfig = next.m_hasLoadedValidConfig || next.m_loadedContent;
        // A change that no reload() read yet must still look new to the watcher.
        const ConfigFileFingerprint written = ConfigFileFingerprint::read(m_configPath);
        if (before == loaded && file->reload().isEmpty() && !file->loadFailed() && file->jsonRootSnapshot() == after) {
            next.m_loadedFingerprint = written;
        }
    }
    // The rule for `useDefaultBinds` can have another result with a temporary value of `binds`.
    if (next.m_temporary.isEmpty()) {
        next.m_checked.root.insert(QStringLiteral("useDefaultBinds"), next.m_data.useDefaultBinds);
    }
    *this = std::move(next);
    return {};
}

namespace {

[[nodiscard]] const OutputConfigEntry* entryOf(const std::vector<OutputConfigEntry>& entries,
                                               const Compositor& compositor, OutputId outputId)
{
    const OutputCold* const oc = compositor.outputs().cold(outputId);
    return oc ? findMatchingOutputEntry(entries, QString::fromStdString(oc->name), QString::fromStdString(oc->make),
                                        QString::fromStdString(oc->model), QString::fromStdString(oc->serial))
              : nullptr;
}

/// The names of the monitors in @p entries that are not connected
[[nodiscard]] QStringList missingMonitors(const std::vector<OutputConfigEntry>& entries, const Compositor& compositor)
{
    std::vector<const OutputConfigEntry*> found;
    for (const OutputId id : compositor.outputs().ids()) {
        found.push_back(entryOf(entries, compositor, id));
    }
    QStringList missing;
    for (const OutputConfigEntry& entry : entries) {
        if (!std::ranges::contains(found, &entry)) {
            missing.append(entry.name.isEmpty()
                               ? QStringList{entry.make, entry.model, entry.serial}.join(QLatin1Char(' ')).simplified()
                               : entry.name);
        }
    }
    return missing;
}

} // namespace

const OutputConfigEntry* PhosphorConfigManager::outputEntryFor(const Compositor& compositor, OutputId outputId) const
{
    return entryOf(outputEntries(), compositor, outputId);
}

const DisplayProfileConfig* PhosphorConfigManager::activeProfile() const
{
    if (m_data.activeDisplayProfile.isEmpty()) {
        return nullptr;
    }
    const auto profile =
        std::ranges::find(m_data.displayProfiles, m_data.activeDisplayProfile, &DisplayProfileConfig::name);
    return profile != m_data.displayProfiles.end() ? &*profile : nullptr;
}

QString PhosphorConfigManager::activeProfileName() const
{
    const DisplayProfileConfig* const profile = activeProfile();
    return profile ? profile->name : QString();
}

const std::vector<OutputConfigEntry>& PhosphorConfigManager::outputEntries() const
{
    const DisplayProfileConfig* const profile = activeProfile();
    return profile ? profile->outputs : m_data.outputs;
}

std::vector<DisplayProfileState> PhosphorConfigManager::displayProfileStates(const Compositor& compositor) const
{
    std::vector<DisplayProfileState> states;
    for (const DisplayProfileConfig& profile : m_data.displayProfiles) {
        if (std::ranges::contains(states, profile.name, &DisplayProfileState::name)) {
            continue;
        }
        const bool hasEachMonitor = std::ranges::all_of(compositor.outputs().ids(), [&](OutputId id) {
            return entryOf(profile.outputs, compositor, id) != nullptr;
        });
        states.push_back({.name = profile.name,
                          .isActive = &profile == activeProfile(),
                          .matches = hasEachMonitor && missingMonitors(profile.outputs, compositor).isEmpty()});
    }
    return states;
}

std::expected<DisplayProfileChanges, DisplayProfileProblem>
PhosphorConfigManager::displayProfileChanges(Compositor& compositor, const QString& name) const
{
    using Kind = DisplayProfileProblem::Kind;
    PhosphorConfigManager wanted = *this;
    wanted.m_data.activeDisplayProfile = name;
    const DisplayProfileConfig* const profile = wanted.activeProfile();
    if (!name.isEmpty() && !profile) {
        return std::unexpected(
            DisplayProfileProblem{Kind::NoProfile, QStringLiteral("There is no display profile \"%1\"").arg(name)});
    }
    for (const OutputId id : compositor.outputs().ids()) {
        if (profile && !wanted.outputEntryFor(compositor, id)) {
            return std::unexpected(
                DisplayProfileProblem{Kind::DoesNotFit,
                                      QStringLiteral("The display profile \"%1\" has no entry for %2")
                                          .arg(name, QString::fromStdString(compositor.outputs().cold(id)->name))});
        }
    }
    if (wanted.outputToKeepOn(compositor).isValid()) {
        return std::unexpected(DisplayProfileProblem{
            Kind::DoesNotFit,
            (profile ? QStringLiteral("The display profile \"%1\" turns every connected monitor off").arg(name)
                     : QStringLiteral("The list of outputs turns every connected monitor off"))});
    }

    struct Target
    {
        OutputState present;
        StoredOutputEntry entry;
        const OutputConfigEntry* before = nullptr;
        const OutputConfigEntry* after = nullptr;
    };
    std::vector<Target> targets;
    const StoredOutputProfile* const store =
        compositor.outputConfigStore().findProfile(compositor.currentMonitorSetKey());
    const NewOutputFallbackConfig& fallback = m_data.newOutputFallback;
    for (OutputState& present : compositor.revertedOutputStates()) {
        const OutputId id = present.output;
        Target& target = targets.emplace_back(Target{.present = std::move(present),
                                                     .entry = {},
                                                     .before = outputEntryFor(compositor, id),
                                                     .after = wanted.outputEntryFor(compositor, id)});
        const StoredOutputEntry& now = target.present.entry;
        StoredOutputEntry& entry = target.entry;
        entry = now;
        const auto stored = store ? std::ranges::find(store->outputs, now.name, &StoredOutputEntry::name)
                                  : std::vector<StoredOutputEntry>::const_iterator{};
        if (store && stored != store->outputs.end()) {
            entry = *stored;
            entry.scale = entry.scale > 0.0 ? entry.scale : now.scale;
            entry.transform = entry.transform >= 0 ? entry.transform : now.transform;
        } else {
            // What the entry from before did ends with it.
            entry.enabled = now.enabled || (target.before && !target.before->enabled.value_or(true));
            if ((target.after && !isNightLightOnly(*target.after))
                || (target.before && !target.before->mirrorOf.isEmpty())) {
                entry.mirrorOf.clear();
            }
            if (!target.after || isNightLightOnly(*target.after)) {
                entry.scale = fallback.scale.value_or(entry.scale);
                entry.transform = fallback.transform.value_or(entry.transform);
            }
        }
        if (!entry.hasPosition) {
            const RectI& geometry = compositor.outputs().hot(id)->logicalGeometry;
            entry.x = now.hasPosition ? now.x : geometry.x;
            entry.y = now.hasPosition ? now.y : geometry.y;
        }
        wanted.applyToStoredOutput(compositor, id, entry);
    }
    if (std::ranges::none_of(targets, [](const Target& target) {
            return target.entry.enabled;
        })) {
        // The stored values turn the last one off. It comes on, as after a change of the file.
        for (Target& target : targets) {
            target.entry.enabled = !target.after || target.after->enabled.value_or(true);
        }
    }

    std::vector<StoredOutputEntry> entries;
    for (const Target& target : targets) {
        entries.push_back(target.entry);
    }
    compositor.openMirrorCircles(entries);
    for (std::size_t i = 0; i < targets.size(); ++i) {
        targets[i].entry = std::move(entries[i]);
    }

    // The role goes to an entry first, then to a stored value. The present one keeps it otherwise.
    OutputId primary;
    const auto choosePrimary = [&](const auto& isChosen) {
        for (const Target& target : targets) {
            if (!primary.isValid() && target.entry.enabled && isChosen(target)) {
                primary = target.present.output;
            }
        }
    };
    for (const Target& target : targets) {
        if (target.entry.enabled && target.after && target.after->primary.value_or(false)) {
            primary = target.present.output; // The last one, as after a change of the file
        }
    }
    choosePrimary([](const Target& target) {
        return target.entry.primary;
    });
    choosePrimary([present = compositor.revertedPrimary()](const Target& target) {
        return target.present.output == present;
    });
    choosePrimary([](const Target&) {
        return true;
    });

    DisplayProfileChanges result;
    result.missing = profile ? missingMonitors(profile->outputs, compositor) : QStringList();
    for (const Target& target : targets) {
        const OutputId id = target.present.output;
        const StoredOutputEntry& entry = target.entry;
        OutputChange& change = result.changes.emplace_back();
        change.output = id;
        change.enabled = entry.enabled;
        change.scale = entry.scale;
        change.transform = entry.transform;
        change.primary = id == primary;
        if (const OutputId source = compositor.outputByName(entry.mirrorOf);
            entry.enabled && source.isValid() && source != id) {
            change.mirrorOf = source;
        } else {
            change.position = std::pair{entry.x, entry.y};
        }
        const bool beforeIsFull = target.before && !isNightLightOnly(*target.before);
        const bool afterIsFull = target.after && !isNightLightOnly(*target.after);
        const bool hasEntry = beforeIsFull || afterIsFull;
        change.vrr = entry.vrr.value_or(hasEntry ? std::nullopt : target.present.vrr);
        change.adaptiveSync = entry.adaptiveSync;
        const bool hadBrightness = target.before && target.before->sdrBrightnessNits;
        change.sdrBrightnessNits = entry.sdrBrightnessNits.value_or(
            hadBrightness ? static_cast<float>(m_data.sdrBrightnessNits) : target.present.sdrBrightnessNits);
        if (entry.enabled) {
            // An output that is off can have neither a new mode nor HDR.
            change.mode = compositor.outputModeFor(id, entry.width, entry.height, entry.refreshMilliHz);
            const bool hadHdr = (beforeIsFull ? target.before->hdr : fallback.hdr).has_value();
            change.hdr = entry.hdr.value_or(hadHdr ? m_data.hdr : target.present.hdr)
                && compositor.outputs().hot(id)->hdrCapable;
        }
    }
    return result;
}

namespace {

/// @p entry with the present state of one output. The keys that Phosphor does not know stay. @p globalSdrNits is the
/// SDR brightness of an output without a value of its own.
[[nodiscard]] QJsonObject withOutputState(QJsonObject entry, const Compositor& compositor, OutputId id,
                                          double globalSdrNits)
{
    const OutputHot& hot = *compositor.outputs().hot(id);
    const OutputCold& cold = *compositor.outputs().cold(id);
    // An undefined value takes the key out.
    const auto put = [&entry](const char* key, bool hasValue, const QJsonValue& value) {
        entry.insert(QLatin1StringView(key), hasValue ? value : QJsonValue(QJsonValue::Undefined));
    };
    const auto putText = [&put](const char* key, const std::string& text) {
        put(key, !text.empty(), QString::fromStdString(text));
    };
    putText("name", cold.name);
    putText("make", cold.make);
    putText("model", cold.model);
    // Some monitors of one model all report the same serial number. Then the connector tells them apart.
    const bool isSerialShared = std::ranges::any_of(compositor.outputs().ids(), [&](OutputId other) {
        const OutputCold& twin = *compositor.outputs().cold(other);
        return other != id && twin.make == cold.make && twin.model == cold.model && twin.serial == cold.serial;
    });
    putText("serial", isSerialShared ? std::string() : cold.serial);
    put("enabled", true, hot.enabled);
    put("primary", hot.primary, true);
    // An output with a place of its own can still have the link.
    const OutputCold* const source =
        compositor.followsMirrorSource(id) ? compositor.outputs().cold(hot.mirrorOf) : nullptr;
    putText("mirrorOf", source ? source->name : std::string());
    const bool hasSize = hot.pixelWidth > 0 && hot.pixelHeight > 0;
    put("width", hasSize, hot.pixelWidth);
    put("height", hasSize, hot.pixelHeight);
    put("refreshMilliHz", hasSize && hot.refreshMilliHz > 0, hot.refreshMilliHz);
    put("x", !source, hot.logicalGeometry.x);
    put("y", !source, hot.logicalGeometry.y);
    put("scale", true, hot.fractionalScale);
    put("transform", true, outputTransformName(hot.transform));
    // Adaptive sync of a display tool wins over each mode, and the profile has no other key for it.
    const VrrMode vrr = hot.adaptiveSync ? VrrMode::On : hot.vrrOverride.value_or(VrrMode::Off);
    put("vrr", hot.adaptiveSync || hot.vrrOverride.has_value(), QString::fromLatin1(vrrModeName(vrr)));
    put("directScanout", hot.directScanoutOverride.has_value(), hot.directScanoutOverride.value_or(false));
    put("vfrIdle", hot.vfrIdleOverride.has_value(), hot.vfrIdleOverride.value_or(false));
    put("hdr", hot.hdrCapable, hot.hdrEnabled);
    const double nits = withoutFloatNoise(static_cast<double>(hot.sdrBrightnessNits));
    put("sdrBrightnessNits", hot.hdrCapable || std::abs(nits - globalSdrNits) > 0.01, nits);
    // Without these, the values that the monitor reports count.
    put("hdrMinLuminance", hot.hdrMinLuminanceNits != cold.edidHdrMinLuminanceNits,
        withoutFloatNoise(static_cast<double>(hot.hdrMinLuminanceNits)));
    put("hdrMaxLuminance", hot.hdrMaxLuminanceNits != cold.edidHdrMaxLuminanceNits,
        withoutFloatNoise(static_cast<double>(hot.hdrMaxLuminanceNits)));
    put("nightLight", !hot.nightLightEnabled, false);
    QJsonArray customModes;
    for (const OutputModeInfo& mode : cold.modes) {
        if (mode.isCustom) {
            customModes.append(QJsonObject{{QStringLiteral("width"), mode.width},
                                           {QStringLiteral("height"), mode.height},
                                           {QStringLiteral("refreshMilliHz"), mode.refreshMilliHz}});
        }
    }
    put("customModes", !customModes.isEmpty(), customModes);
    return entry;
}

} // namespace

std::expected<QJsonArray, ConfigChangeError>
PhosphorConfigManager::displayProfilesWith(const Compositor& compositor, const QString& name, bool replace) const
{
    using Kind = ConfigChangeError::Kind;
    // The file can have entries with a mistake, which the configuration in use does not have.
    PhosphorConfig::JsonBackend file(m_configPath, PhosphorConfig::JsonBackend::Load::Deferred);
    const auto content = readFile(file);
    if (!content) {
        return std::unexpected(content.error());
    }
    const QJsonValue written = content->value(QLatin1StringView("displayProfiles"));
    if (!written.isUndefined() && !written.isArray()) {
        return std::unexpected(ConfigChangeError{
            .kind = Kind::FaultyFile,
            .reason = QStringLiteral("%1 has a mistake: displayProfiles must be a list").arg(m_configPath)});
    }
    QJsonArray profiles = written.toArray();
    const auto existing = std::ranges::find_if(std::as_const(profiles), [&name](const QJsonValue& profile) {
        return profile.toObject().value(QLatin1StringView("name")).toString().trimmed() == name;
    });
    const qsizetype index = existing - profiles.cbegin();
    const bool exists = index < profiles.size();
    if (exists && !replace) {
        return std::unexpected(ConfigChangeError{
            .kind = Kind::WrongValue,
            .reason = QStringLiteral("There is a display profile \"%1\". Call with replace to change it").arg(name)});
    }

    QJsonObject profile = exists ? profiles.at(index).toObject() : QJsonObject{{QStringLiteral("name"), name}};
    const QJsonArray oldEntries = profile.value(QLatin1StringView("outputs")).toArray();
    std::vector<OutputConfigEntry> identities;
    for (const QJsonValue& entry : oldEntries) {
        const auto text = [&entry](const char* key) {
            return entry.toObject().value(QLatin1StringView(key)).toString().trimmed();
        };
        OutputConfigEntry& identity = identities.emplace_back();
        identity.name = text("name");
        identity.make = text("make");
        identity.model = text("model");
        identity.serial = text("serial");
    }
    QJsonArray entries;
    for (const OutputId id : compositor.outputs().ids()) {
        const OutputConfigEntry* const old = entryOf(identities, compositor, id);
        entries.append(withOutputState(old ? oldEntries.at(old - identities.data()).toObject() : QJsonObject(),
                                       compositor, id, m_data.sdrBrightnessNits));
    }
    profile.insert(QStringLiteral("outputs"), entries);
    if (exists) {
        profiles.replace(index, profile);
    } else {
        profiles.append(profile);
    }
    return profiles;
}

OutputId PhosphorConfigManager::outputToKeepOn(const Compositor& compositor) const
{
    const auto& ids = compositor.outputs().ids();
    const bool isOneOn = std::ranges::any_of(ids, [&](OutputId id) {
        const OutputConfigEntry* const entry = outputEntryFor(compositor, id);
        return !entry || entry->enabled.value_or(true);
    });
    if (ids.empty() || isOneOn) {
        return {};
    }
    // The present one first, so that the choice does not change while entries apply. No other monitor flickers then.
    const auto isEnabled = [&](OutputId id) {
        const OutputHot* const hot = compositor.outputs().hot(id);
        return hot && hot->enabled;
    };
    const OutputId primary = compositor.primaryOutput();
    for (const OutputId id : {compositor.outputKeptOn(), primary}) {
        if (isEnabled(id)) {
            return id;
        }
    }
    const auto enabled = std::ranges::find_if(ids, isEnabled);
    return enabled != ids.end() ? *enabled : (primary.isValid() ? primary : ids.front());
}

void PhosphorConfigManager::updateOutputKeptOn(Compositor& compositor) const
{
    const OutputId before = compositor.outputKeptOn();
    const OutputId now = outputToKeepOn(compositor);
    if (before == now) {
        return;
    }
    compositor.setOutputKeptOn(now);
    const OutputConfigEntry* const entry = outputEntryFor(compositor, before);
    if (entry && !entry->enabled.value_or(true)) {
        (void)applyOutputConfigInternal(compositor, before, /*applyMirror=*/true);
        handOverPrimary(compositor);
    }
}

void PhosphorConfigManager::handOverPrimary(Compositor& compositor) const
{
    const OutputId primary = compositor.primaryOutput();
    const OutputHot* const hot = compositor.outputs().hot(primary);
    const OutputConfigEntry* const entry = outputEntryFor(compositor, primary);
    if (!hot || hot->enabled || !entry || entry->enabled.value_or(true)) {
        return;
    }
    const auto& ids = compositor.outputs().ids();
    const auto next = std::ranges::find_if(ids, [&compositor](OutputId id) {
        return compositor.outputs().hot(id)->enabled;
    });
    if (next != ids.end()) {
        (void)compositor.setOutputPrimary(*next);
    }
}

QString PhosphorConfigManager::allOffMessage(const QString& outputName) const
{
    const DisplayProfileConfig* const profile = activeProfile();
    const QString list =
        profile ? QStringLiteral("the display profile \"%1\"").arg(profile->name) : QStringLiteral("outputs");
    // A value that is not saved is not in the file.
    const bool isTemporary = std::ranges::any_of(m_temporary.keys(), [](const QString& path) {
        return path == QLatin1StringView("outputs") || path == QLatin1StringView("displayProfiles")
            || path == QLatin1StringView("activeDisplayProfile");
    });
    const QString place = isTemporary ? QString() : QFileInfo(m_configPath).fileName() + QStringLiteral(": ");
    return QStringLiteral("%1%2 turns every connected monitor off. Keeping %3 on.").arg(place, list, outputName);
}

void PhosphorConfigManager::applyToStoredOutput(Compositor& compositor, OutputId outputId,
                                                StoredOutputEntry& stored) const
{
    const OutputHot* const hot = compositor.outputs().hot(outputId);
    const OutputConfigEntry* const entry = outputEntryFor(compositor, outputId);
    // The primary output of the file can be another one.
    stored.primary = stored.primary && std::ranges::none_of(compositor.outputs().ids(), [&](OutputId id) {
                         const OutputConfigEntry* const other = outputEntryFor(compositor, id);
                         return other && other->primary.value_or(false) && other->enabled.value_or(true);
                     });
    const bool hasFullEntry = entry && !isNightLightOnly(*entry);
    if (hot && !hasFullEntry) {
        // The rule for new outputs fills what the user did not keep.
        if (!stored.vrr && m_data.newOutputFallback.vrr) {
            stored.vrr.emplace(m_data.newOutputFallback.vrr);
        }
        if (!stored.hdr) {
            stored.hdr = m_data.newOutputFallback.hdr;
        }
    }
    if (!hot || !hasFullEntry) {
        return;
    }
    const bool staysOn = outputToKeepOn(compositor) == outputId;
    stored.isKeptOn = staysOn;
    stored.enabled = staysOn || entry->enabled.value_or(stored.enabled);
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
        source.isValid() && source != outputId && !staysOn) {
        stored.hasPosition = false; // The output follows the one that it mirrors.
        stored.mirrorOf = entry->mirrorOf.toStdString();
        stored.isMirrorOfHost = true;
    }
    stored.scale = entry->scale.value_or(stored.scale);
    stored.transform = entry->transform.value_or(stored.transform);
    if (entry->vrr) {
        stored.adaptiveSync = false; // The VRR mode of the entry decides.
        stored.vrr.emplace(entry->vrr);
    }
    if (entry->hdr) {
        stored.hdr = entry->hdr;
    }
    if (entry->sdrBrightnessNits) {
        stored.sdrBrightnessNits = static_cast<float>(*entry->sdrBrightnessNits);
    }
}

bool PhosphorConfigManager::applyOutputConfig(Compositor& compositor, OutputId outputId) const
{
    const OutputChangeScope changes(compositor);
    updateOutputKeptOn(compositor);
    const bool applied = applyOutputConfigInternal(compositor, outputId, /*applyMirror=*/true);
    handOverPrimary(compositor);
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

namespace {
[[nodiscard]] std::pair<std::uintptr_t, std::uint64_t> keyOf(const Compositor& compositor, OutputId outputId)
{
    return {reinterpret_cast<std::uintptr_t>(&compositor), outputId.raw};
}
} // namespace

void PhosphorConfigManager::clearMirror(Compositor& compositor, OutputId outputId, const OutputConfigEntry* entry) const
{
    const auto key = keyOf(compositor, outputId);
    const bool hasFullEntry = entry && !isNightLightOnly(*entry);
    if (m_mirroredOutputs.erase(key) > 0 || hasFullEntry) {
        (void)compositor.setOutputMirror(outputId, OutputId{});
    }
    if (entry && !entry->mirrorOf.isEmpty()) {
        m_mirroredOutputs.insert(key);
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
    const bool nightLightOnly = entry && isNightLightOnly(*entry);
    const OutputConfigEntry* const fullEntry = nightLightOnly ? nullptr : entry;
    const auto outputKey = keyOf(compositor, outputId);
    if (fullEntry && !fullEntry->mirrorOf.isEmpty()) {
        m_mirroredOutputs.insert(outputKey); // The link can also come later, when its source arrives.
    }
    if (m_turnedOffOutputs.contains(outputKey) && !(fullEntry && fullEntry->enabled)) {
        // An entry turned the output off, and no entry says so now. A display tool can have turned it off too.
        const std::optional<StoredOutputEntry> stored = compositor.storedOutputEntry(outputId);
        const bool staysOff = stored && !stored->enabled;
        if (IBackend* const backend = compositor.backend(); backend && !oh->enabled && !staysOff) {
            OutputConfigProposal proposal;
            proposal.output = outputId;
            proposal.enabled = true;
            if (!backend->applyOutputConfiguration({proposal}, /*commit=*/true)) {
                compositor.setOutputConfigurationDue(outputId, true);
                if (backend->canConfigureOutputs()) {
                    qCWarning(lcPhosphorConfig) << "Backend cannot turn on" << QString::fromStdString(oc->name);
                }
                return false;
            }
        }
        if (!staysOff) {
            (void)compositor.setOutputEnabled(outputId, true);
        }
        m_turnedOffOutputs.erase(outputKey);
    }
    if (!fullEntry) {
        compositor.setOutputConfigurationDue(outputId, false); // The entry that was refused is gone.
        if (m_configuredOutputs.erase(outputKey) > 0) {
            m_fallbackPlacedOutputs.erase(outputKey); // The entry can have changed the place.
            (void)compositor.setOutputColorManagement(outputId, oc->edidHdrMinLuminanceNits,
                                                      oc->edidHdrMaxLuminanceNits,
                                                      nightLightOnly ? *entry->nightLight : true);
            if (const auto stored = compositor.storedOutputEntry(outputId); !stored || !stored->vrr) {
                (void)compositor.setOutputVrrMode(outputId, std::nullopt);
            }
            (void)compositor.setOutputDirectScanout(outputId, std::nullopt);
            (void)compositor.setOutputVfrOverride(outputId, std::nullopt);
            if (nightLightOnly) {
                m_nightLightConfiguredOutputs.insert(outputKey);
            } else {
                m_nightLightConfiguredOutputs.erase(outputKey);
            }
        } else if (nightLightOnly) {
            (void)compositor.setOutputColorManagement(outputId, oh->hdrMinLuminanceNits, oh->hdrMaxLuminanceNits,
                                                      *entry->nightLight);
            m_nightLightConfiguredOutputs.insert(outputKey);
        } else if (m_nightLightConfiguredOutputs.erase(outputKey) > 0) {
            (void)compositor.setOutputColorManagement(outputId, oh->hdrMinLuminanceNits, oh->hdrMaxLuminanceNits,
                                                      /*nightLightEnabled=*/true);
        }
        // Apply new-output fallback rule if configured (placement only once per output so reloads never leapfrog).
        const NewOutputFallbackConfig& fb = m_data.newOutputFallback;
        if (!fb.configured) {
            return nightLightOnly;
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
        if (fb.vrr.has_value() && !(stored && stored->vrr)) {
            (void)compositor.setOutputVrrMode(outputId, *fb.vrr);
            appliedFallback = true;
        }
        if (fb.hdr.has_value() && !(stored && stored->hdr)) {
            (void)compositor.setOutputHdr(outputId, *fb.hdr);
            appliedFallback = true;
        }
        if (!m_fallbackPlacedOutputs.contains(outputKey)) {
            if (fb.placement == QLatin1String("mirror-primary")) {
                const OutputId prim = compositor.primaryOutput();
                if (prim.isValid() && prim != outputId) {
                    (void)compositor.setOutputMirror(outputId, prim);
                    m_fallbackPlacedOutputs.insert(outputKey);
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
                    m_fallbackPlacedOutputs.insert(outputKey);
                    appliedFallback = true;
                }
            }
        }
        return appliedFallback || nightLightOnly;
    }

    for (const OutputModeInfo& cm : entry->customModes) {
        if (!compositor.addCustomOutputMode(outputId, cm.width, cm.height, cm.refreshMilliHz)) {
            qCWarning(lcPhosphorConfig) << "Output" << QString::fromStdString(oc->name) << "cannot use the custom mode"
                                        << cm.width << "x" << cm.height << "at" << cm.refreshMilliHz << "mHz";
        }
    }

    const bool staysOn = outputToKeepOn(compositor) == outputId;
    const std::optional<bool> wantedEnabled = staysOn ? std::optional(true) : entry->enabled;
    const bool nextEnabled = wantedEnabled.value_or(oh->enabled);
    const std::int32_t fallbackRefresh = (oh->refreshMilliHz > 0) ? oh->refreshMilliHz : 60000;
    const std::int32_t wantedRefresh = entry->refreshMilliHz.value_or(fallbackRefresh);
    // An output that stays off keeps its mode, which must be the one that the hardware has.
    std::optional<OutputModeInfo> nextMode;
    if (nextEnabled && entry->width.has_value() && entry->height.has_value()) {
        nextMode = compositor.outputModeFor(outputId, *entry->width, *entry->height, wantedRefresh);
    }
    const bool enableChanged = wantedEnabled.has_value() && (*wantedEnabled != oh->enabled);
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

    if (wantedEnabled.has_value()) {
        (void)compositor.setOutputEnabled(outputId, *wantedEnabled);
        if (!*wantedEnabled) {
            m_turnedOffOutputs.insert(outputKey);
            if (entry->hdr) {
                (void)compositor.setOutputHdr(outputId, *entry->hdr); // It counts when a tool turns the output on.
            }
            return true;
        }
        m_turnedOffOutputs.erase(outputKey);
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
        if (!entry->mirrorOf.isEmpty() && !staysOn) { // Its source is off.
            const OutputId mirrorSrc = compositor.outputByName(entry->mirrorOf.toStdString());
            if (mirrorSrc.isValid()) {
                (void)compositor.setOutputMirror(outputId, mirrorSrc);
            }
        } else {
            clearMirror(compositor, outputId, entry);
        }
    }
    if (const auto stored = compositor.storedOutputEntry(outputId); entry->vrr || !stored || !stored->vrr) {
        (void)compositor.setOutputVrrMode(outputId, entry->vrr);
    }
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
    m_nightLightConfiguredOutputs.erase(outputKey);
    m_configuredOutputs.insert(outputKey);
    return true;
}

namespace {

FocusConfig focusInUse(const PhosphorConfigData& data)
{
    FocusConfig focus = data.focus;
    focus.policy = data.focusPolicy;
    focus.raiseOnClick = data.raiseOnClick;
    focus.raiseOnFocus = data.raiseOnFocus;
    return focus;
}

std::vector<std::string> blockedAppIds(const PhosphorConfigData& data)
{
    std::vector<std::string> blocked;
    blocked.reserve(static_cast<std::size_t>(data.privacy.screencastBlockAppIds.size()));
    for (const QString& pattern : data.privacy.screencastBlockAppIds) {
        blocked.push_back(pattern.toStdString());
    }
    return blocked;
}

} // namespace

void PhosphorConfigManager::applyOutputs(Compositor& compositor) const
{
    // Ordered multi-pass output application:
    // 1. Classify matched vs unmatched outputs and clear mirrors on matched outputs first (prevents stale cycles when
    //    swapping mirror direction A->B to B->A).
    const OutputChangeScope outputChanges(compositor);
    updateOutputKeptOn(compositor);
    std::vector<std::pair<OutputId, const OutputConfigEntry*>> matchedOutputs;
    std::vector<OutputId> unmatchedOutputs;
    for (const OutputId oid : compositor.outputs().ids()) {
        const OutputConfigEntry* const entry = outputEntryFor(compositor, oid);
        clearMirror(compositor, oid, entry);
        if (entry && !isNightLightOnly(*entry)) {
            matchedOutputs.emplace_back(oid, entry);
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
    handOverPrimary(compositor);
    // 4. Apply new-output fallback to unmatched outputs after matched outputs & primary are configured.
    for (const OutputId oid : unmatchedOutputs) {
        (void)applyOutputConfig(compositor, oid);
    }
    // 5. The changes of display tools fill what no entry sets. They win over the rule for new outputs.
    (void)compositor.applyStoredOutputConfigForCurrentSet();
    handOverPrimary(compositor); // The next one can be on only now.
}

void PhosphorConfigManager::applyBinds(Compositor& compositor) const
{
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
}

std::optional<bool> PhosphorConfigManager::ownHdrOf(const Compositor& compositor, OutputId outputId) const
{
    const OutputConfigEntry* const entry = outputEntryFor(compositor, outputId);
    if (entry && entry->hdr) {
        return entry->hdr;
    }
    if (const auto stored = compositor.storedOutputEntry(outputId); stored && stored->hdr) {
        return stored->hdr; // The user kept it with outputs.configure.
    }
    return (entry && !isNightLightOnly(*entry)) ? std::nullopt : m_data.newOutputFallback.hdr;
}

float PhosphorConfigManager::sdrBrightnessFor(const Compositor& compositor, OutputId outputId) const
{
    const OutputConfigEntry* const entry = outputEntryFor(compositor, outputId);
    if (entry && entry->sdrBrightnessNits) {
        return static_cast<float>(*entry->sdrBrightnessNits);
    }
    const auto stored = compositor.storedOutputEntry(outputId);
    return stored && stored->sdrBrightnessNits ? *stored->sdrBrightnessNits
                                               : static_cast<float>(m_data.sdrBrightnessNits);
}

// An output with a value of its own gets it at once. A step over the global value can set the mode of the monitor
// again.
void PhosphorConfigManager::applySdrBrightness(Compositor& compositor) const
{
    const OutputChangeScope outputChanges(compositor);
    compositor.setGlobalSdrBrightness(static_cast<float>(m_data.sdrBrightnessNits), [&](OutputId id) {
        return sdrBrightnessFor(compositor, id);
    });
}

void PhosphorConfigManager::applyValuesForAllOutputs(Compositor& compositor) const
{
    applySdrBrightness(compositor);
    compositor.setGlobalHdr(m_data.hdr); // applyOutputs() sets the values of single outputs.
}

void PhosphorConfigManager::applyHdr(Compositor& compositor) const
{
    const OutputChangeScope outputChanges(compositor);
    compositor.setGlobalHdr(m_data.hdr, [&](OutputId id) {
        const OutputHot* const hot = compositor.outputs().hot(id);
        return hot && ownHdrOf(compositor, id) ? hot->hdrEnabled : m_data.hdr;
    });
}

void PhosphorConfigManager::applyChangedOutputs(Compositor& compositor, const PhosphorConfigManager& before) const
{
    const OutputChangeScope outputChanges(compositor);
    std::vector<OutputId> changed;
    std::vector<std::pair<OutputId, bool>> hdrAfterOff;
    for (const OutputId id : compositor.outputs().ids()) {
        const OutputConfigEntry* const old = before.outputEntryFor(compositor, id);
        const OutputConfigEntry* const entry = outputEntryFor(compositor, id);
        if (old && entry ? *old == *entry : old == entry) {
            continue;
        }
        changed.push_back(id);
        // What only the old entry set goes back. A swap of two mirrors needs both links gone first.
        if (old && old->sdrBrightnessNits && !(entry && entry->sdrBrightnessNits)) {
            (void)compositor.setOutputSdrBrightness(id, sdrBrightnessFor(compositor, id));
        }
        const bool oldIsFull = old && !isNightLightOnly(*old);
        const bool newIsFull = entry && !isNightLightOnly(*entry);
        // The rule for new outputs counts only without a full entry.
        const bool hadOwnHdr = (oldIsFull ? old->hdr : before.m_data.newOutputFallback.hdr).has_value();
        const bool hdrOwnerChanged =
            oldIsFull || newIsFull || before.m_data.newOutputFallback.hdr != m_data.newOutputFallback.hdr;
        if (hdrOwnerChanged && hadOwnHdr && !(entry && entry->hdr)) {
            const bool hdr = ownHdrOf(compositor, id).value_or(m_data.hdr);
            const auto stored = compositor.storedOutputEntry(id);
            const bool staysOn = entry && entry->enabled ? *entry->enabled : !stored || stored->enabled;
            if (compositor.outputs().hot(id)->enabled && !staysOn) {
                hdrAfterOff.emplace_back(id, hdr); // An output that goes off now must not change HDR before.
            } else {
                (void)compositor.setOutputHdr(id, hdr);
            }
        }
        clearMirror(compositor, id, entry);
    }
    if (changed.empty()) {
        return;
    }
    updateOutputKeptOn(compositor);
    if (const OutputId kept = compositor.outputKeptOn();
        kept.isValid() && !compositor.outputs().hot(kept)->enabled && !std::ranges::contains(changed, kept)) {
        changed.push_back(kept);
    }
    for (const OutputId id : changed) {
        (void)applyOutputConfigInternal(compositor, id, /*applyMirror=*/false);
    }
    // The places of all sources are final now.
    for (const OutputId id : changed) {
        const OutputConfigEntry* const entry = outputEntryFor(compositor, id);
        if (entry && entry->enabled.value_or(true) && !entry->mirrorOf.isEmpty()) {
            if (const OutputId source = compositor.outputByName(entry->mirrorOf.toStdString()); source.isValid()) {
                (void)compositor.setOutputMirror(id, source);
            }
        }
        linkMirrorsOf(compositor, id);
    }
    handOverPrimary(compositor);
    (void)compositor.applyStoredOutputConfigForCurrentSet();
    handOverPrimary(compositor);
    for (const auto& [id, hdr] : hdrAfterOff) {
        (void)compositor.setOutputHdr(id, hdr);
    }
}

void PhosphorConfigManager::applySetting(const QString& path, const PhosphorConfigManager& before,
                                         Compositor& compositor, XwaylandManager* xwayland,
                                         SessionManager* session) const
{
    const auto isIn = [&path](std::initializer_list<QLatin1StringView> places) {
        return std::ranges::any_of(places, [&path](QLatin1StringView place) {
            return path == place || path.startsWith(place + QLatin1StringView("."));
        });
    };
    // A function or an option of the command line can have changed other members since the last applyTo(). Only the
    // member of this setting goes over.
    if (isIn({QLatin1StringView("decorations")})) {
        if (path == QLatin1StringView("decorations.mode")) {
            compositor.setDecorationMode(m_data.decorationMode);
        } else {
            compositor.setDecorationStyle(m_data.decorationStyle);
        }
    } else if (isIn({QLatin1StringView("windows")})) {
        compositor.setWindowBehaviorConfig(m_data.windowBehavior);
    } else if (isIn({QLatin1StringView("appearance")})) {
        compositor.setAppearanceConfig(m_data.appearance);
        if (session) {
            session->syncAppearanceEnvironment();
        }
        if (xwayland) {
            xwayland->refreshRootProperties(); // The X resources have the hinting of the fonts.
        }
    } else if (isIn({QLatin1StringView("effects")})) {
        EffectsConfig effects = compositor.effectsConfig();
        takeMember(path, effects, m_data.effects,
                   {"effects.blurEnabled", "effects.blurRadiusPx", "effects.blurStrength", "effects.blurNoise",
                    "effects.blurBrightness", "effects.blurContrast", "effects.blurSaturation",
                    "effects.analyticShadows", "effects.wobblyEnabled", "effects.wobblyStiffness", "effects.wobblyDrag",
                    "effects.layoutTransitionMs", "effects.workspaceSwitchMs", "effects.windowAnimMs"},
                   &EffectsConfig::blurEnabled, &EffectsConfig::blurRadiusPx, &EffectsConfig::blurStrength,
                   &EffectsConfig::blurNoise, &EffectsConfig::blurBrightness, &EffectsConfig::blurContrast,
                   &EffectsConfig::blurSaturation, &EffectsConfig::analyticShadows, &EffectsConfig::wobblyEnabled,
                   &EffectsConfig::wobblyStiffness, &EffectsConfig::wobblyDrag, &EffectsConfig::layoutTransitionMs,
                   &EffectsConfig::workspaceSwitchMs, &EffectsConfig::windowAnimMs);
        compositor.setEffectsConfig(effects);
    } else if (isIn({QLatin1StringView("layerRules")})) {
        compositor.setLayerRules(m_data.layerRules);
    } else if (isIn({QLatin1StringView("workspaces")})) {
        WorkspaceConfig workspaces = compositor.workspaceConfig();
        takeMember(path, workspaces, m_data.workspaces,
                   {"workspaces.mode", "workspaces.dynamic", "workspaces.count", "workspaces.wrap", "workspaces.names"},
                   &WorkspaceConfig::mode, &WorkspaceConfig::dynamic, &WorkspaceConfig::count, &WorkspaceConfig::wrap,
                   &WorkspaceConfig::names);
        compositor.setWorkspaceConfig(workspaces);
    } else if (isIn({QLatin1StringView("display.vrr")})) {
        compositor.setVrrMode(m_data.vrrMode);
    } else if (isIn({QLatin1StringView("display.allowTearing")})) {
        compositor.setAllowTearing(m_data.allowTearing);
    } else if (path == QLatin1StringView("display.sdrBrightnessNits")) {
        applySdrBrightness(compositor);
    } else if (path == QLatin1StringView("display.hdr")) {
        applyHdr(compositor);
    } else if (isIn({QLatin1StringView("outputs"), QLatin1StringView("displayProfiles"),
                     QLatin1StringView("activeDisplayProfile")})) {
        applyChangedOutputs(compositor, before);
    } else if (isIn({QLatin1StringView("accessibility")})) {
        AccessibilityState accessibility = compositor.accessibilityState();
        takeMember(path, accessibility, m_data.accessibility,
                   {"accessibility.zoom", "accessibility.zoomStep", "accessibility.zoomTracking",
                    "accessibility.followPointer", "accessibility.invertColors", "accessibility.grayscale",
                    "accessibility.reducedMotion"},
                   &AccessibilityState::zoomFactor, &AccessibilityState::zoomStep, &AccessibilityState::trackingMode,
                   &AccessibilityState::followPointer, &AccessibilityState::invertColors,
                   &AccessibilityState::grayscale, &AccessibilityState::reducedMotion);
        compositor.setAccessibilityState(accessibility);
    } else if (isIn({QLatin1StringView("input.mouse"), QLatin1StringView("input.touchpad"),
                     QLatin1StringView("input.trackpoint"), QLatin1StringView("input.tablet"),
                     QLatin1StringView("input.touch"), QLatin1StringView("input.devices")})) {
        compositor.setInputDeviceConfigs(m_data.inputDevices);
    } else if (isIn({QLatin1StringView("input")})) {
        KeyboardConfig keyboard = compositor.input().keyboardConfig();
        const KeyboardConfig current = keyboard;
        takeKeyboardSetting(path, keyboard, m_data.keyboard);
        if (isIn({QLatin1StringView("input.repeatRate"), QLatin1StringView("input.repeatDelayMs")})) {
            compositor.setKeyboardRepeat(keyboard.repeatRate, keyboard.repeatDelayMs);
        } else if (isIn({QLatin1StringView("input.numlockOnStartup"), QLatin1StringView("input.perWindowLayout")})) {
            compositor.input().setKeyboardOptions(keyboard.numlockOnStartup, keyboard.perWindowLayout);
        } else if (keyboard != current && !compositor.setKeyboardConfig(keyboard)) {
            qCWarning(lcPhosphorConfig) << "Failed to apply" << path;
        }
        FocusConfig focus = compositor.input().focusConfig();
        takeMember(path, focus, focusInUse(m_data),
                   {"input.focusPolicy", "input.raiseOnClick", "input.raiseOnFocus", "input.warpMouseToFocus",
                    "input.focusFollowsMouseDelayMs", "input.focusFollowsMouseMaxScrollAmount",
                    "input.middleClickPaste", "input.focusStealingPrevention"},
                   &FocusConfig::policy, &FocusConfig::raiseOnClick, &FocusConfig::raiseOnFocus,
                   &FocusConfig::warpMouseToFocus, &FocusConfig::focusFollowsMouseDelayMs,
                   &FocusConfig::focusFollowsMouseMaxScrollAmount, &FocusConfig::middleClickPaste,
                   &FocusConfig::focusStealingPrevention);
        compositor.setFocusConfig(focus);
    } else if (isIn({QLatin1StringView("cursor")})) {
        compositor.setCursorConfig(m_data.cursor);
        if (session) {
            session->setCursorEnvironment(QString::fromStdString(compositor.effectiveCursorTheme()),
                                          compositor.effectiveCursorBaseSize());
        }
    } else if (isIn({QLatin1StringView("gestures")})) {
        compositor.setGestureConfig(m_data.gestures);
    } else if (isIn({QLatin1StringView("privacy")})) {
        compositor.setScreencastBlockAppIds(blockedAppIds(m_data));
    } else if (isIn({QLatin1StringView("render")})) {
        compositor.setRenderCompatibilityConfig(m_data.render);
    } else if (isIn(
                   {QLatin1StringView("binds"), QLatin1StringView("switches"), QLatin1StringView("useDefaultBinds")})) {
        applyBinds(compositor);
    } else if (xwayland && isIn({QLatin1StringView("xwayland.scaleMode")})) {
        xwayland->setScaleMode(m_data.xwaylandScaleMode);
        xwayland->refreshRootProperties();
    } else if (session && isIn({QLatin1StringView("session.lockCommand")})) {
        session->setLockCommand(m_data.lockCommand);
    } else if (session && isIn({QLatin1StringView("session.lockBeforeSleep")})) {
        session->setLockBeforeSleep(m_data.lockBeforeSleep);
    } else if (session && isIn({QLatin1StringView("session.idleLockTimeoutSec")})) {
        session->setIdleLockTimeoutSec(m_data.idleLockTimeoutSec);
    } else if (session && isIn({QLatin1StringView("session.idleDpmsTimeoutSec")})) {
        session->setIdleDpmsTimeoutSec(m_data.idleDpmsTimeoutSec);
    } else if (session && isIn({QLatin1StringView("startup")})) {
        session->setExtraEnvironment(m_data.startup.environment);
        session->setStartupCommands(m_data.startup.execOnce, m_data.startup.execOnReload);
        session->setXdgAutostartEnabled(m_data.startup.xdgAutostart);
    }
    // The rest counts when it is next used: display.newOutputFallback, xwayland.enabled and configWatchReload. The
    // plugins are not part of the compositor.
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
    // While a change waits for outputs.confirm, the user looks at it. OutputsIpcTarget applies the outputs when the old
    // state is back.
    const bool appliesOutputs = !compositor.hasUnconfirmedOutputChanges();
    if (appliesOutputs) {
        applyValuesForAllOutputs(compositor);
    }

    {
        // The XWayland scale mode and every output of the configuration apply as one change.
        const OutputChangeScope outputChanges(compositor);
        if (xwayland) {
            xwayland->setScaleMode(m_data.xwaylandScaleMode);
        }
        if (appliesOutputs) {
            applyOutputs(compositor);
        }
    }
    AccessibilityState nextAccessibility = m_data.accessibility;
    nextAccessibility.centerX = compositor.accessibilityState().centerX;
    nextAccessibility.centerY = compositor.accessibilityState().centerY;
    compositor.setAccessibilityState(nextAccessibility);

    compositor.setFocusConfig(focusInUse(m_data));
    compositor.setInputDeviceConfigs(m_data.inputDevices);
    compositor.setCursorConfig(m_data.cursor);
    compositor.setGestureConfig(m_data.gestures);
    compositor.setScreencastBlockAppIds(blockedAppIds(m_data));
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

    applyBinds(compositor);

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
    const auto& radii = m_data.decorationStyle.cornerRadii;
    if (std::ranges::count(radii, radii.front()) == std::ssize(radii)) {
        dec.insert(QStringLiteral("cornerRadius"), static_cast<int>(radii.front()));
    }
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
    dec.insert(QStringLiteral("packParameters"), m_data.packParameterOverrides);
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
            if (ov.calibrationMatrix.has_value()) {
                QVariantList mat;
                for (float f : *ov.calibrationMatrix) {
                    mat.append(static_cast<double>(f));
                }
                dm.insert(QStringLiteral("calibrationMatrix"), mat);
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
    const auto settings = PhosphorFsLoader::parseSettings(bytes);
    if (!settings) {
        const PhosphorFsLoader::SettingsFileMistake& mistake = settings.error();
        const QVariantMap line{{QStringLiteral("path"), QStringLiteral("$")},
                               {QStringLiteral("severity"), QStringLiteral("error")},
                               {QStringLiteral("message"),
                                mistake.line > 0 ? QStringLiteral("Line %1: %2.").arg(mistake.line).arg(mistake.reason)
                                                 : mistake.reason + QLatin1Char('.')}};
        return {{QStringLiteral("valid"), false},
                {QStringLiteral("path"), sourceLabel},
                {QStringLiteral("errors"), QVariantList{line}},
                {QStringLiteral("warnings"), QVariantList{}}};
    }

    const ConfigReport report = configReport(*settings);
    return {{QStringLiteral("valid"), report.errors.isEmpty()},
            {QStringLiteral("path"), sourceLabel},
            {QStringLiteral("errors"), report.errors},
            {QStringLiteral("warnings"), report.warnings}};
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
    props.insert(
        QStringLiteral("layerRules"),
        prop(QStringLiteral("array"),
             QStringLiteral("Per-namespace wlr-layer-shell rules (namespace, overviewBackdrop, and hideInOverview).")));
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

    // The type and the keys come from the table that reload() checks with.
    const QVariantMap keys = configKeysSchema();
    for (auto it = keys.begin(); it != keys.end(); ++it) {
        QVariantMap section = props.value(it.key()).toMap();
        section.insert(it.value().toMap());
        props.insert(it.key(), section);
    }

    QVariantMap schema;
    schema.insert(QStringLiteral("$schema"), QStringLiteral("https://json-schema.org/draft/2020-12/schema"));
    schema.insert(QStringLiteral("title"), QStringLiteral("Phosphor Compositor Configuration"));
    schema.insert(QStringLiteral("type"), QStringLiteral("object"));
    schema.insert(QStringLiteral("properties"), props);
    return schema;
}

} // namespace Phosphor
