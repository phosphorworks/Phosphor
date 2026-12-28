// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

// The actions that a key, a button, a gesture or `binds.run` can start. The parser, the compositor, `binds.actions` and
// the settings page of the key bindings all read the one table here.

namespace Phosphor {

enum class BindActionVerb : std::uint8_t {
    Close,
    Maximize,
    Fullscreen,
    Minimize,
    ToggleFloating,
    WorkspaceNext,
    WorkspacePrev,
    Workspace,
    MoveToWorkspace,
    MoveToWorkspaceNext,
    MoveToWorkspacePrev,
    FocusLast,
    SwitchWindows,
    SwitchWindowsPrev,
    SwitchAppWindows,
    SwitchAppWindowsPrev,
    FocusNext,
    FocusPrev,
    FocusDesktop,
    Overview,
    LayoutModeNext,
    LayoutMode,
    TabGroupCreate,
    TabGroupNext,
    TabGroupPrev,
    TabGroupUngroup,
    TagClear,
    TagView,
    TagToggle,
    TogglePip,
    TogglePrivate,
    FocusLeft,
    FocusRight,
    FocusUp,
    FocusDown,
    Scratchpad,
    ZoomIn,
    ZoomOut,
    ZoomReset,
    LayoutNext,
    Lock,
    ReloadConfig,
    Submap,
    SubmapReset,
    Quit,
};

/// What follows the name of an action.
enum class BindActionArgument : std::uint8_t {
    None,
    Workspace, ///< A number from 1 to 64
    LayoutMode, ///< A mode, and for the modes of tiling also a script
    Tag,
    Scratchpad,
    Submap,
};

struct BindActionInfo
{
    const char* name;
    BindActionVerb verb;
    BindActionArgument argument;
    const char* description; ///< English. The settings page translates it.
    bool needsWindow; ///< It acts on the active window.
    bool allowedWhenLocked;
};

/// Each action, in the order of the settings page. The actions of plugins ("plugin:ID:ACTION") are not in it.
[[nodiscard]] std::span<const BindActionInfo> bindActions() noexcept;

/// The views point into the parsed text.
struct ParsedBindAction
{
    const BindActionInfo* info = nullptr; ///< Null for the action of a plugin
    std::string_view argument;
    std::string_view plugin;
    std::string_view pluginAction;
};

enum class BindActionError : std::uint8_t {
    Unknown, ///< No action has this name.
    BadArgument, ///< The argument is wrong, missing or too much.
    SessionLocked,
    NoWindow, ///< No window is active.
    NoWorkspace,
    NoTabGroup, ///< The active window is in no tab group.
    NoScratchpad,
    Refused, ///< The settings do not let it happen here.
    Failed,
};

[[nodiscard]] std::expected<ParsedBindAction, BindActionError> parseBindAction(std::string_view action) noexcept;

} // namespace Phosphor
