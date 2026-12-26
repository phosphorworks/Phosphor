// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Phosphor {

/// Workspace switching scope across outputs (workspace#128).
enum class WorkspaceSwitchMode : std::uint8_t {
    GlobalSync = 0, ///< One active workspace shared across all outputs.
    PerOutput = 1, ///< Independent active workspace per output.
};

/// Direction of a move of the focus. The workspaces are one row, so they have only Left and Right.
enum class WorkspaceDirection : std::uint8_t {
    Left = 0,
    Right = 1,
    Up = 2,
    Down = 3,
};

/// How the workspaces behave. They are always one row.
struct WorkspaceConfig
{
    static constexpr std::uint32_t kMaxCount = 32;
    static constexpr std::size_t kMaxNameBytes = 128;

    WorkspaceSwitchMode mode = WorkspaceSwitchMode::GlobalSync;
    /// One empty workspace stays at the end of each row, and another empty one goes away when it is not
    /// current. A workspace with a name or a pin stays.
    bool dynamic = false;
    std::uint32_t count = 1; ///< Workspaces that each row has at least when dynamic is false
    bool wrap = false; ///< The step after the last workspace goes to the first one
    /// Workspaces that always exist, in this order at the start of the row. The user gives the names.
    std::vector<std::string> names{};

    [[nodiscard]] bool operator==(const WorkspaceConfig&) const = default;
};

/// Per-workspace placement layout mode (workspace#106).
enum class WorkspaceLayoutMode : std::uint8_t {
    Default = 0, ///< Inherit global/screen placement mode.
    Scroll = 1, ///< Scrolling strip layout.
    Snap = 2, ///< Zone snapping layout.
    Autotile = 3, ///< Automatic tiling layout.
    Luau = 4, ///< Sandboxed Luau layout script.
    Off = 5, ///< No placement: the windows float.
};

[[nodiscard]] std::string_view workspaceLayoutModeName(WorkspaceLayoutMode mode) noexcept;
[[nodiscard]] bool parseWorkspaceLayoutMode(std::string_view name, WorkspaceLayoutMode& outMode) noexcept;
[[nodiscard]] bool isValidLayoutScriptId(std::string_view scriptId) noexcept;

} // namespace Phosphor
