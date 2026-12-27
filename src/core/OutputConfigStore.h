// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/VrrMode.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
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

/// Saved configuration for one output inside a monitor-set profile. After load(), a scale of 0 and a transform of -1
/// mean that the file has no such value, and the output keeps the one that it has. With a mode of 0, the output uses
/// its preferred mode.
struct StoredOutputEntry
{
    std::string name;
    bool enabled = true;
    std::int32_t width = 1920;
    std::int32_t height = 1080;
    std::int32_t refreshMilliHz = 60000;
    /// False when the file has no position, or when the output follows the one that it mirrors. Phosphor sets none
    /// then.
    bool hasPosition = true;
    /// The name of the output that this one mirrors, or empty.
    std::string mirrorOf;
    /// Not in the file. The host makes this output a mirror, so no stored link can end this one.
    bool isMirrorOfHost = false;
    /// Not in the file. The host turns every connected output off, and this one stays on.
    bool isKeptOn = false;
    std::int32_t x = 0;
    std::int32_t y = 0;
    double scale = 1.0;
    std::int32_t transform = 0; ///< -1 when the file has no value that an output can have
    bool adaptiveSync = false;
    /// What the user kept for this output with outputs.configure. Without a value, the output takes the one of the
    /// host.
    /// An inner value of nothing takes the VRR mode of all outputs.
    std::optional<std::optional<VrrMode>> vrr = std::nullopt;
    std::optional<bool> hdr = std::nullopt;
    std::optional<float> sdrBrightnessNits = std::nullopt;
    bool primary = false;

    [[nodiscard]] bool operator==(const StoredOutputEntry&) const = default;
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
 *
 * The file is `{"version": 1, "monitorSets": {KEY: {"outputs": [...]}}}`. load() accepts other members of the document
 * and of each set, but save() does not write them.
 */
class OutputConfigStore
{
public:
    OutputConfigStore() = default;

    /// Build a deterministic key identifying a set of connected outputs.
    [[nodiscard]] static std::string makeMonitorSetKey(const std::vector<OutputIdentity>& identities);

    /// The file outputs.json beside the session store, in the state directory of Phosphor. The values are state. The
    /// user writes no entry there, and Phosphor writes none to the configuration file.
    [[nodiscard]] static std::filesystem::path defaultStatePath();

    void setPath(std::filesystem::path path);
    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return m_path;
    }

    /// Load profiles from disk. Missing file returns true with an empty store.
    [[nodiscard]] bool load();

    /// Save all profiles atomically (temp file + rename, mode 0600).
    [[nodiscard]] bool save() const;

    /// Put @p profile in the file. The other sets keep what the file has, because another process can have changed
    /// them. A lock file beside it keeps two processes apart. When the file cannot be written, the store and the file
    /// keep what they had, and the result is false.
    [[nodiscard]] bool saveProfile(StoredOutputProfile profile);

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
