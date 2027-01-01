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
#include <core/OutputChange.h>
#include <xwayland/XwaylandTypes.h>

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <expected>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace PhosphorConfig {
class JsonBackend;
} // namespace PhosphorConfig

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

    [[nodiscard]] bool operator==(const OutputConfigEntry&) const = default;
};

struct DisplayProfileConfig
{
    QString name;
    std::vector<OutputConfigEntry> outputs;
};

/// A display profile as outputs.profiles tells it
struct DisplayProfileState
{
    QString name;
    bool isActive = false;
    /// Each connected monitor has an entry, and each entry has its monitor.
    bool matches = false;
};

/// What a display profile changes now
struct DisplayProfileChanges
{
    std::vector<OutputChange> changes;
    /// The monitors of the profile that are not connected
    QStringList missing;
};

struct DisplayProfileProblem
{
    enum class Kind : std::uint8_t {
        NoProfile,
        /// The profile does not fit the connected monitors.
        DoesNotFit,
    };
    Kind kind = Kind::NoProfile;
    QString reason;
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

/// One setting, for config.get
struct ConfigSetting
{
    /// The value in use. It is null for a setting that has no value and no default, for example a calibration.
    QJsonValue value;
    /// The value without this setting. It can depend on others: a border pack gives the default width of the border.
    QJsonValue defaultValue;
    /// Whether the file has a good value, and no temporary one replaces it
    bool isSaved = false;
};

struct ConfigChangeError
{
    enum class Kind : std::uint8_t {
        WrongValue,
        /// The file has a mistake, so a save could lose what the user wrote.
        FaultyFile,
        /// The session uses no file.
        NoFile,
        NotWritten,
    };
    Kind kind = Kind::WrongValue;
    QString reason;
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

    [[nodiscard]] ConfigSetting setting(const ConfigKey& key) const;
    /// The value in use of each setting, by its path
    [[nodiscard]] QMap<QString, QJsonValue> settingValues() const;

    /// Changes one setting, in the file too when @p persists is true. An undefined @p value goes back to the default.
    /// A change that is not in the file ends with the next reload(). After an error, nothing changed.
    ///
    /// It does not take the other changes of the file that no reload() read yet. The fingerprint then stays the old
    /// one, so that the watcher reads them. applySetting() brings the change to the compositor.
    ///
    /// @p keyboardInUse can differ from the configuration after an option of the command line. A setting of the keymap
    /// must fit both.
    std::expected<void, ConfigChangeError> changeSetting(const ConfigKey& key, const QJsonValue& value, bool persists,
                                                         const std::optional<KeyboardConfig>& keyboardInUse = {});

    /// Applies only the setting @p path. Values that other functions changed since the last applyTo() stay, for example
    /// the zoom. @p before is the configuration from before changeSetting().
    void applySetting(const QString& path, const PhosphorConfigManager& before, Compositor& compositor,
                      XwaylandManager* xwayland = nullptr, SessionManager* session = nullptr) const;

    /// Apply the active configuration to compositor, optional XWayland, and optional SessionManager. The outputs stay
    /// as they are while a change of them waits for outputs.confirm.
    void applyTo(Compositor& compositor, XwaylandManager* xwayland = nullptr, SessionManager* session = nullptr) const;

    /// Apply the HDR and the SDR brightness for all outputs. applyOutputs() then sets the ones of single outputs.
    void applyValuesForAllOutputs(Compositor& compositor) const;
    /// Apply the entries of all outputs, and the stored values that they leave.
    void applyOutputs(Compositor& compositor) const;
    /// Apply any matching per-output configuration entry from `outputs` to @p outputId.
    /// Returns true if a matching entry was found and applied.
    bool applyOutputConfig(Compositor& compositor, OutputId outputId) const;
    /// Replace the values of @p stored that an entry of the configuration has for this output.
    void applyToStoredOutput(Compositor& compositor, OutputId outputId, StoredOutputEntry& stored) const;
    /// The message for the user when @p outputName stays on although the entries turn every connected output off
    [[nodiscard]] QString allOffMessage(const QString& outputName) const;

    /// Each display profile. Of two with the same name, only the first one counts.
    [[nodiscard]] std::vector<DisplayProfileState> displayProfileStates(const Compositor& compositor) const;
    /// The name of the display profile that counts, or an empty one for the list of outputs
    [[nodiscard]] QString activeProfileName() const;
    /// The entries of the active display profile, or else the list of outputs
    [[nodiscard]] const std::vector<OutputConfigEntry>& outputEntries() const;
    /// The changes that bring the outputs to the display profile @p name, or to the list of outputs with an empty
    /// @p name. They start from the state that the user confirmed, and have each value that a change can have. The
    /// stored values fill what no entry sets.
    [[nodiscard]] std::expected<DisplayProfileChanges, DisplayProfileProblem>
    displayProfileChanges(Compositor& compositor, const QString& name) const;
    /// The list `displayProfiles` of the file with the present state of the outputs as the profile @p name. Without
    /// @p replace, a profile with this name is a wrong value.
    [[nodiscard]] std::expected<QJsonArray, ConfigChangeError>
    displayProfilesWith(const Compositor& compositor, const QString& name, bool replace) const;
    /// False when the session uses no settings file.
    [[nodiscard]] bool usesFile() const noexcept
    {
        return !m_skipFileLoad;
    }

    /// The fingerprint of the config file from just before the last reload() read it. The file differs from it when
    /// somebody wrote the file during or after that load.
    [[nodiscard]] const ConfigFileFingerprint& loadedFingerprint() const noexcept
    {
        return m_loadedFingerprint;
    }
    /// The file has configWatchReload on now, and had it off at the last load. False for a file that is
    /// missing or has a syntax mistake.
    [[nodiscard]] bool fileTurnsWatchOn() const;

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
    /// The values before the file counts
    [[nodiscard]] PhosphorConfigData initialData() const;
    /// Makes m_data from @p root, which has no wrong value.
    void adopt(const QJsonObject& root);
    /// The present content of the settings file. @p file must have its path.
    [[nodiscard]] std::expected<QJsonObject, ConfigChangeError> readFile(PhosphorConfig::JsonBackend& file) const;
    /// The checked file with the temporary values over it
    [[nodiscard]] QJsonObject rootInUse() const;
    [[nodiscard]] QJsonValue valueInUse(const ConfigKey& key, const QJsonObject& root, const QJsonObject& active) const;

    /// Applies only the entries that are not the same in @p before.
    void applyChangedOutputs(Compositor& compositor, const PhosphorConfigManager& before) const;
    /// Takes away the mirror link of @p entry, or that of an entry that is gone.
    void clearMirror(Compositor& compositor, OutputId outputId, const OutputConfigEntry* entry) const;
    void applySdrBrightness(Compositor& compositor) const;
    /// Applies a change of display.hdr alone. An output with a value of its own does not change.
    void applyHdr(Compositor& compositor) const;
    void applyBinds(Compositor& compositor) const;
    /// The value of its entry, the one that the user kept, or that of the rule for new outputs
    [[nodiscard]] std::optional<bool> ownHdrOf(const Compositor& compositor, OutputId outputId) const;
    /// The value of the configuration for one output: that of its entry, or the global one
    [[nodiscard]] float sdrBrightnessFor(const Compositor& compositor, OutputId outputId) const;

    /// The display profile that counts, or null for the list of outputs.
    [[nodiscard]] const DisplayProfileConfig* activeProfile() const;
    /// The output that stays on when the entries turn every connected one off, or an invalid one.
    [[nodiscard]] OutputId outputToKeepOn(const Compositor& compositor) const;
    /// Call it before the entry of an output applies. When that output can stay on, the one that is on against its
    /// entry goes off first, so that it takes no place, no primary role and no bandwidth from the other.
    void updateOutputKeptOn(Compositor& compositor) const;
    /// Another output that is on becomes the primary one when an entry turned the primary one off. It can have gone off
    /// before the other came on. One that the user turned off keeps its role.
    void handOverPrimary(Compositor& compositor) const;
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
    /// The values of changeSetting() that are not in the file, by path. An undefined one is the default.
    QMap<QString, QJsonValue> m_temporary;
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
    /// The outputs that an entry configured, turned off or made a mirror. They get the defaults back without it.
    mutable std::set<std::pair<std::uintptr_t, std::uint64_t>> m_configuredOutputs;
    mutable std::set<std::pair<std::uintptr_t, std::uint64_t>> m_nightLightConfiguredOutputs;
    mutable std::set<std::pair<std::uintptr_t, std::uint64_t>> m_turnedOffOutputs;
    mutable std::set<std::pair<std::uintptr_t, std::uint64_t>> m_mirroredOutputs;
};

} // namespace Phosphor
