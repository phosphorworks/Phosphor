// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Phosphor {

/// Identity fields for one connected monitor, used to build a stable monitor-set key.
struct OutputIdentity
{
    std::string name;
    std::string make;
    std::string model;
    std::string serial;
};

/// Saved configuration for one output inside a monitor-set profile.
struct StoredOutputEntry
{
    std::string name;
    bool enabled = true;
    std::int32_t width = 1920;
    std::int32_t height = 1080;
    std::int32_t refreshMilliHz = 60000;
    std::int32_t x = 0;
    std::int32_t y = 0;
    double scale = 1.0;
    std::int32_t transform = 0;
    bool adaptiveSync = false;
};

/// Stored output configuration for one exact set of connected monitors.
struct StoredOutputProfile
{
    std::string monitorSetKey;
    std::vector<StoredOutputEntry> outputs;
};

/**
 * @brief Qt-free persistent store of per-monitor-set output configurations.
 *
 * Keyed by sorted monitor identities so docking/undocking or switching monitor
 * arrangements restores each set's saved mode, position, scale, transform,
 * enabled state, and adaptive sync preference.
 */
class OutputConfigStore
{
public:
    OutputConfigStore() = default;

    /// Build a deterministic key identifying a set of connected outputs.
    [[nodiscard]] static std::string makeMonitorSetKey(const std::vector<OutputIdentity>& identities);

    /// Default path under $XDG_CONFIG_HOME/phosphor/outputs.json (or ~/.config/...).
    [[nodiscard]] static std::filesystem::path defaultConfigPath();

    void setPath(std::filesystem::path path);
    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return m_path;
    }

    /// Load profiles from disk. Missing file returns true with an empty store.
    [[nodiscard]] bool load();

    /// Save all profiles atomically (temp file + rename, mode 0600).
    [[nodiscard]] bool save() const;

    void setProfile(StoredOutputProfile profile);
    [[nodiscard]] const StoredOutputProfile* findProfile(std::string_view monitorSetKey) const noexcept;
    void clear() noexcept
    {
        m_profiles.clear();
    }

    [[nodiscard]] std::size_t profileCount() const noexcept
    {
        return m_profiles.size();
    }

private:
    struct TransparentStringHash
    {
        using is_transparent = void;

        [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept
        {
            return std::hash<std::string_view>{}(sv);
        }
    };

    std::filesystem::path m_path;
    std::unordered_map<std::string, StoredOutputProfile, TransparentStringHash, std::equal_to<>> m_profiles;
};

} // namespace Phosphor
