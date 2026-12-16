// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <core/AccessibilityState.h>
#include <core/Compositor.h>
#include <core/DecorationStyle.h>
#include <core/Effects.h>
#include <core/Input.h>
#include <xwayland/XwaylandTypes.h>

#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <string>
#include <vector>

namespace Phosphor {

class Compositor;
class SessionManager;
class XwaylandManager;

struct ConfigBindEntry
{
    std::string id;
    std::string combo;
    std::uint32_t mods = 0;
    std::uint32_t keysym = 0;
    std::vector<std::string> command;
};

struct PluginsConfig
{
    static constexpr std::int32_t kMinTimeoutMs = 10;
    static constexpr std::int32_t kMaxTimeoutMs = 5000;
    static constexpr std::int32_t kDefaultTimeoutMs = 100;
    static constexpr std::int32_t kMinMemoryCapMiB = 1;
    static constexpr std::int32_t kMaxMemoryCapMiB = 256;
    static constexpr std::int32_t kDefaultMemoryCapMiB = 16;

    bool enabled = true;
    QStringList paths;
    QStringList disabled;
    std::int32_t timeoutMs = kDefaultTimeoutMs;
    std::int32_t memoryCapMiB = kDefaultMemoryCapMiB;
};

struct PhosphorConfigData
{
    DecorationMode decorationMode = DecorationMode::ServerSide;
    DecorationStyle decorationStyle{};
    QString borderPackId = QStringLiteral("border");
    QString shadowPackId = QStringLiteral("shadow");
    QStringList surfacePackPaths;
    QVariantMap packParameterOverrides;

    FocusPolicy focusPolicy = FocusPolicy::Click;
    bool raiseOnClick = true;
    bool raiseOnFocus = false;
    KeyboardConfig keyboard{};
    std::vector<ConfigBindEntry> binds;

    XwaylandScaleMode xwaylandScaleMode = XwaylandScaleMode::AppScale;
    bool xwaylandEnabled = true;

    QStringList lockCommand{QStringLiteral("lambent-lock")};
    bool lockBeforeSleep = true;
    std::int32_t idleLockTimeoutSec = 300;
    std::int32_t idleDpmsTimeoutSec = 600;

    EffectsConfig effects{[]() {
        EffectsConfig cfg{};
        cfg.animationsEnabled = true;
        return cfg;
    }()};

    VrrMode vrrMode = VrrMode::Off;
    bool allowTearing = false;
    bool hdr = false;
    double sdrBrightnessNits = static_cast<double>(kDefaultSdrBrightnessNits);
    AccessibilityState accessibility{};
    PluginsConfig plugins{};
    WorkspaceGridConfig workspaces{};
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

    void setConfigPath(const QString& path);
    [[nodiscard]] QString configPath() const
    {
        return m_configPath;
    }

    /// Record CLI-specified user binds so reload() preserves them alongside config binds.
    void setCliBinds(std::vector<ConfigBindEntry> cliBinds);

    /// Load or reload the JSON file. Returns true when parsed cleanly (or file absent -> defaults).
    /// Returns false when the file exists but failed validation/parsing (defaults stay active).
    bool reload();

    /// Apply the active configuration to compositor, optional XWayland, and optional SessionManager.
    void applyTo(Compositor& compositor, XwaylandManager* xwayland = nullptr, SessionManager* session = nullptr) const;

    [[nodiscard]] const PhosphorConfigData& data() const noexcept
    {
        return m_data;
    }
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

private:
    QString m_configPath;
    PhosphorConfigData m_data{};
    std::vector<ConfigBindEntry> m_cliBinds;
    QStringList m_loadedSurfacePacks;
    bool m_usingDefaults = true;
    bool m_hasLoadedValidConfig = false;
    QString m_lastError;
};

} // namespace Phosphor
