// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <config/ConfigFileFingerprint.h>
#include <config/ConfigKeys.h>
#include <config/PluginsConfig.h>
#include <core/AccessibilityState.h>
#include <core/Compositor.h>
#include <core/DecorationStyle.h>
#include <core/Effects.h>
#include <core/Input.h>
#include <xwayland/XwaylandTypes.h>

#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Phosphor {

class Compositor;
class SessionManager;
class XwaylandManager;

struct ConfigBindEntry
{
    std::string id;
    std::string combo;
    BindTriggerKind trigger = BindTriggerKind::Key;
    std::uint32_t mods = 0;
    std::uint32_t keysym = 0;
    std::uint32_t mouseButton = 0;
    WheelDirection wheelDirection = WheelDirection::None;
    SwitchEventKind switchEvent = SwitchEventKind::None;
    std::uint32_t flags = BindFlagNone;
    std::string submap;
    std::string action;
    std::vector<std::string> command;
};

struct StartupConfig
{
    QList<QStringList> execOnce;
    QList<QStringList> execOnReload;
    bool xdgAutostart = true;
    QMap<QString, QString> environment;
};

struct PrivacyConfig
{
    QStringList screencastBlockAppIds;
};

struct OutputConfigEntry
{
    QString name;
    QString make;
    QString model;
    QString serial;

    std::optional<bool> enabled;
    std::optional<bool> primary;
    QString mirrorOf;
    std::optional<std::int32_t> width;
    std::optional<std::int32_t> height;
    std::optional<std::int32_t> refreshMilliHz;
    std::optional<std::int32_t> x;
    std::optional<std::int32_t> y;
    std::optional<double> scale;
    std::optional<std::int32_t> transform;
    std::optional<VrrMode> vrr;
    std::optional<bool> directScanout;
    std::optional<bool> vfrIdle;
    std::optional<bool> hdr;
    std::optional<double> sdrBrightnessNits;
    std::optional<double> hdrMinLuminance;
    std::optional<double> hdrMaxLuminance;
    std::optional<bool> nightLight;
    std::vector<OutputModeInfo> customModes;
};

struct DisplayProfileConfig
{
    QString name;
    std::vector<OutputConfigEntry> outputs;
};

struct NewOutputFallbackConfig
{
    bool configured = false;
    QString placement = QStringLiteral("right"); ///< right, left, above, below, mirror-primary
    std::optional<double> scale;
    std::optional<std::int32_t> transform;
    std::optional<VrrMode> vrr;
    std::optional<bool> hdr;
};

struct PhosphorConfigData
{
    DecorationMode decorationMode = DecorationMode::ServerSide;
    DecorationStyle decorationStyle{};
    WindowBehaviorConfig windowBehavior{};
    AppearanceConfig appearance{};
    QString borderPackId = QStringLiteral("border");
    QString shadowPackId = QStringLiteral("shadow");
    QStringList surfacePackPaths;
    QVariantMap packParameterOverrides;

    FocusPolicy focusPolicy = FocusPolicy::Click;
    bool raiseOnClick = true;
    bool raiseOnFocus = false;
    FocusConfig focus{};
    KeyboardConfig keyboard{};
    InputDeviceConfigs inputDevices{};
    CursorConfig cursor{};
    GestureConfig gestures{};
    bool useDefaultBinds = true;
    std::vector<ConfigBindEntry> binds;

    XwaylandScaleMode xwaylandScaleMode = XwaylandScaleMode::AppScale;
    bool xwaylandEnabled = true;

    QStringList lockCommand{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("lock.lock")};
    bool lockBeforeSleep = true;
    std::int32_t idleLockTimeoutSec = 300;
    std::int32_t idleDpmsTimeoutSec = 600;
    StartupConfig startup{};
    PrivacyConfig privacy{};
    RenderCompatibilityConfig render{};
    bool configWatchReload = true;

    EffectsConfig effects{};

    VrrMode vrrMode = VrrMode::Off;
    bool allowTearing = false;
    bool hdr = false;
    double sdrBrightnessNits = static_cast<double>(kDefaultSdrBrightnessNits);
    std::vector<OutputConfigEntry> outputs;
    QString activeDisplayProfile;
    std::vector<DisplayProfileConfig> displayProfiles;
    NewOutputFallbackConfig newOutputFallback{};
    AccessibilityState accessibility{};
    PluginsConfig plugins{};
    WorkspaceConfig workspaces{.dynamic = true, .count = 4};
    std::vector<LayerRule> layerRules;
};

/**
 * @brief Loads, validates, applies, and live-reloads Phosphor's JSON
 *        configuration ($XDG_CONFIG_HOME/phosphor/config.json or --config).
 *
 * Per workspace#6 ("Decisions"): a missing or invalid config file falls back
 * safely to defaults rather than refusing to start or crashing.
 */
class PhosphorConfigManager
{
public:
    explicit PhosphorConfigManager(QString configPath = {});

    [[nodiscard]] static QString defaultConfigPath();

    /// Built-in default Phosphor session keybinds (native overview, Lambent shell, media/brightness OSD).
    [[nodiscard]] static std::vector<ConfigBindEntry> defaultSessionBinds();

    void setConfigPath(const QString& path);
    [[nodiscard]] QString configPath() const
    {
        return m_configPath;
    }

    /// Record CLI-specified user binds so reload() preserves them alongside config binds.
    void setCliBinds(std::vector<ConfigBindEntry> cliBinds);

    /// When @p off is true, reload() turns the idle lock and idle DPMS timers off unless the config file sets them.
    /// Test mode uses this: a headless test session has no input that can wake a locked or powered-off output.
    void setIdleTimersOffByDefault(bool off) noexcept
    {
        m_idleTimersOffByDefault = off;
    }

    /// When @p skip is true, reload() never opens a configuration file and applies defaults only.
    void setSkipFileLoad(bool skip) noexcept
    {
        m_skipFileLoad = skip;
    }

    /// When @p disabled is true, default session keybinds are never loaded and useDefaultBinds stays false.
    void setDefaultBindsDisabled(bool disabled) noexcept
    {
        m_defaultBindsDisabled = disabled;
        if (m_defaultBindsDisabled) {
            m_data.useDefaultBinds = false;
            m_data.binds.clear();
        }
    }

    /// When @p disabled is true, default compositor swipe gestures and DnD edge workspace switching start disabled.
    void setDefaultGesturesDisabled(bool disabled) noexcept
    {
        m_defaultGesturesDisabled = disabled;
        if (m_defaultGesturesDisabled) {
            m_data.gestures.swipe3Horizontal = SwipeGestureAction::None;
            m_data.gestures.swipe3Vertical = SwipeGestureAction::None;
            m_data.gestures.swipe4Horizontal = SwipeGestureAction::None;
            m_data.gestures.swipe4Vertical = SwipeGestureAction::None;
            m_data.gestures.dndEdgeWorkspaceSwitch = false;
        }
    }

    /// Load or reload the JSON file. Returns true when parsed cleanly (or file absent -> defaults).
    /// A wrong value of one setting does not count. The value from before stays, or the default at the first load.
    /// Returns false when the file exists but failed validation/parsing (defaults stay active).
    bool reload();

    /// Apply the active configuration to compositor, optional XWayland, and optional SessionManager.
    void applyTo(Compositor& compositor, XwaylandManager* xwayland = nullptr, SessionManager* session = nullptr) const;

    /// Apply any matching per-output configuration entry from `outputs` to @p outputId.
    /// Returns true if a matching entry was found and applied.
    bool applyOutputConfig(Compositor& compositor, OutputId outputId) const;
    /// Replace the values of @p stored that an entry of the configuration has for this output.
    void applyToStoredOutput(Compositor& compositor, OutputId outputId, StoredOutputEntry& stored) const;

    /// The fingerprint of the config file from just before the last reload() read it. The file differs from it when
    /// somebody wrote the file during or after that load.
    [[nodiscard]] const ConfigFileFingerprint& loadedFingerprint() const noexcept
    {
        return m_loadedFingerprint;
    }

    [[nodiscard]] const PhosphorConfigData& data() const noexcept
    {
        return m_data;
    }
    /// Checks @p content as the next reload does. The content of the last load gives the result of that load, because
    /// a second check would compare it with itself.
    [[nodiscard]] CheckedConfig check(const QJsonObject& content) const;
    [[nodiscard]] bool usingDefaults() const noexcept
    {
        return m_usingDefaults;
    }
    [[nodiscard]] QString lastError() const
    {
        return m_lastError;
    }
    [[nodiscard]] QStringList loadedSurfacePacks() const
    {
        return m_loadedSurfacePacks;
    }

    /// Serialize active config state for the `config.list` IPC verb.
    [[nodiscard]] QVariantMap toVariantMap() const;

    /// Validate a config JSON file (defaults to m_configPath) and return structured diagnostics.
    [[nodiscard]] QVariantMap validateFile(const QString& path = {}) const;

    /// Validate raw config JSON bytes and return structured diagnostics.
    [[nodiscard]] static QVariantMap validateJsonBytes(const QByteArray& bytes, const QString& sourceLabel = {});

    /// Return a structured JSON Schema describing all supported Phosphor config sections.
    [[nodiscard]] static QVariantMap configSchema();

private:
    /// The entry of the active display profile, or else of the outputs, that fits this output.
    [[nodiscard]] const OutputConfigEntry* outputEntryFor(const Compositor& compositor, OutputId outputId) const;
    /// Make each output with an entry that mirrors @p source follow it. The source can come back after the mirror.
    void linkMirrorsOf(Compositor& compositor, OutputId source) const;
    bool applyOutputConfigInternal(Compositor& compositor, OutputId outputId, bool applyMirror) const;

    QString m_configPath;
    ConfigFileFingerprint m_loadedFingerprint;
    PhosphorConfigData m_data{};
    /// The content of the file that m_data comes from. There is none for the defaults.
    std::optional<QJsonObject> m_loadedContent;
    /// What the check of it gave. A wrong value of the next load gives way to the one in this root. `useDefaultBinds`
    /// is always in it, as it counts now.
    CheckedConfig m_checked;
    std::vector<ConfigBindEntry> m_cliBinds;
    QStringList m_loadedSurfacePacks;
    bool m_usingDefaults = true;
    bool m_hasLoadedValidConfig = false;
    bool m_idleTimersOffByDefault = false;
    bool m_skipFileLoad = false;
    bool m_defaultBindsDisabled = false;
    bool m_defaultGesturesDisabled = false;
    QString m_lastError;
    mutable std::set<std::pair<std::uintptr_t, std::uint64_t>> m_fallbackPlacedOutputs;
};

} // namespace Phosphor
