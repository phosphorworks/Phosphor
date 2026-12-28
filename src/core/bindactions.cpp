// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/BindActions.h>

#include <core/Input.h>
#include <core/InputWords.h>
#include <core/WorkspaceConfig.h>

#include <algorithm>
#include <array>
#include <cstddef>

namespace Phosphor {

namespace {

using Verb = BindActionVerb;
using Argument = BindActionArgument;

constexpr auto kNone = Argument::None;

// This library has no Qt. lupdate finds the texts of the settings page by this name.
#define QT_TRANSLATE_NOOP(context, text) text

constexpr std::array kActions{
    BindActionInfo{"close", Verb::Close, kNone, QT_TRANSLATE_NOOP("phosphor", "Close focused window"), true, false},
    BindActionInfo{"maximize", Verb::Maximize, kNone, QT_TRANSLATE_NOOP("phosphor", "Toggle maximize"), true, false},
    BindActionInfo{"fullscreen", Verb::Fullscreen, kNone, QT_TRANSLATE_NOOP("phosphor", "Toggle fullscreen"), true,
                   false},
    BindActionInfo{"minimize", Verb::Minimize, kNone, QT_TRANSLATE_NOOP("phosphor", "Minimize window"), true, false},
    BindActionInfo{"toggle-floating", Verb::ToggleFloating, kNone, QT_TRANSLATE_NOOP("phosphor", "Toggle floating"),
                   true, false},
    BindActionInfo{"workspace-next", Verb::WorkspaceNext, kNone, QT_TRANSLATE_NOOP("phosphor", "Next workspace"), false,
                   false},
    BindActionInfo{"workspace-prev", Verb::WorkspacePrev, kNone, QT_TRANSLATE_NOOP("phosphor", "Previous workspace"),
                   false, false},
    BindActionInfo{"workspace", Verb::Workspace, Argument::Workspace,
                   QT_TRANSLATE_NOOP("phosphor", "Go to a workspace"), false, false},
    BindActionInfo{"move-to-workspace", Verb::MoveToWorkspace, Argument::Workspace,
                   QT_TRANSLATE_NOOP("phosphor", "Move window to a workspace"), true, false},
    BindActionInfo{"move-to-workspace-next", Verb::MoveToWorkspaceNext, kNone,
                   QT_TRANSLATE_NOOP("phosphor", "Move window to next workspace"), true, false},
    BindActionInfo{"move-to-workspace-prev", Verb::MoveToWorkspacePrev, kNone,
                   QT_TRANSLATE_NOOP("phosphor", "Move window to previous workspace"), true, false},
    BindActionInfo{"focus-last", Verb::FocusLast, kNone, QT_TRANSLATE_NOOP("phosphor", "Focus last used window"), false,
                   false},
    BindActionInfo{"switch-windows", Verb::SwitchWindows, kNone, QT_TRANSLATE_NOOP("phosphor", "Switch windows"), false,
                   false},
    BindActionInfo{"switch-windows-prev", Verb::SwitchWindowsPrev, kNone,
                   QT_TRANSLATE_NOOP("phosphor", "Switch windows backward"), false, false},
    BindActionInfo{"switch-app-windows", Verb::SwitchAppWindows, kNone,
                   QT_TRANSLATE_NOOP("phosphor", "Switch windows of the app"), false, false},
    BindActionInfo{"switch-app-windows-prev", Verb::SwitchAppWindowsPrev, kNone,
                   QT_TRANSLATE_NOOP("phosphor", "Switch windows of the app backward"), false, false},
    BindActionInfo{"focus-next", Verb::FocusNext, kNone, QT_TRANSLATE_NOOP("phosphor", "Focus next window"), false,
                   false},
    BindActionInfo{"focus-prev", Verb::FocusPrev, kNone, QT_TRANSLATE_NOOP("phosphor", "Focus previous window"), false,
                   false},
    BindActionInfo{"focus-desktop", Verb::FocusDesktop, kNone, QT_TRANSLATE_NOOP("phosphor", "Focus desktop"), false,
                   false},
    BindActionInfo{"overview", Verb::Overview, kNone, QT_TRANSLATE_NOOP("phosphor", "Toggle overview"), false, false},
    BindActionInfo{"layout-mode-next", Verb::LayoutModeNext, kNone,
                   QT_TRANSLATE_NOOP("phosphor", "Cycle workspace layout mode"), false, false},
    BindActionInfo{"layout-mode", Verb::LayoutMode, Argument::LayoutMode,
                   QT_TRANSLATE_NOOP("phosphor", "Set workspace layout mode"), false, false},
    BindActionInfo{"tab-group-create", Verb::TabGroupCreate, kNone,
                   QT_TRANSLATE_NOOP("phosphor", "Create window tab group"), true, false},
    BindActionInfo{"tab-group-next", Verb::TabGroupNext, kNone, QT_TRANSLATE_NOOP("phosphor", "Next tab in group"),
                   true, false},
    BindActionInfo{"tab-group-prev", Verb::TabGroupPrev, kNone, QT_TRANSLATE_NOOP("phosphor", "Previous tab in group"),
                   true, false},
    BindActionInfo{"tab-group-ungroup", Verb::TabGroupUngroup, kNone,
                   QT_TRANSLATE_NOOP("phosphor", "Ungroup active window"), true, false},
    BindActionInfo{"tag-clear", Verb::TagClear, kNone, QT_TRANSLATE_NOOP("phosphor", "Clear active tag view"), false,
                   false},
    BindActionInfo{"tag-view", Verb::TagView, Argument::Tag, QT_TRANSLATE_NOOP("phosphor", "View one tag"), false,
                   false},
    BindActionInfo{"tag-toggle", Verb::TagToggle, Argument::Tag,
                   QT_TRANSLATE_NOOP("phosphor", "Toggle a tag in the view"), false, false},
    BindActionInfo{"toggle-pip", Verb::TogglePip, kNone, QT_TRANSLATE_NOOP("phosphor", "Toggle live PiP portal"), true,
                   false},
    BindActionInfo{"toggle-private", Verb::TogglePrivate, kNone,
                   QT_TRANSLATE_NOOP("phosphor", "Toggle capture privacy"), true, false},
    BindActionInfo{"focus-left", Verb::FocusLeft, kNone, QT_TRANSLATE_NOOP("phosphor", "Focus window left"), false,
                   false},
    BindActionInfo{"focus-right", Verb::FocusRight, kNone, QT_TRANSLATE_NOOP("phosphor", "Focus window right"), false,
                   false},
    BindActionInfo{"focus-up", Verb::FocusUp, kNone, QT_TRANSLATE_NOOP("phosphor", "Focus window up"), false, false},
    BindActionInfo{"focus-down", Verb::FocusDown, kNone, QT_TRANSLATE_NOOP("phosphor", "Focus window down"), false,
                   false},
    BindActionInfo{"scratchpad", Verb::Scratchpad, Argument::Scratchpad,
                   QT_TRANSLATE_NOOP("phosphor", "Toggle a scratchpad"), false, false},
    BindActionInfo{"zoom-in", Verb::ZoomIn, kNone, QT_TRANSLATE_NOOP("phosphor", "Zoom in"), false, true},
    BindActionInfo{"zoom-out", Verb::ZoomOut, kNone, QT_TRANSLATE_NOOP("phosphor", "Zoom out"), false, true},
    BindActionInfo{"zoom-reset", Verb::ZoomReset, kNone, QT_TRANSLATE_NOOP("phosphor", "Reset zoom"), false, true},
    BindActionInfo{"layout-next", Verb::LayoutNext, kNone, QT_TRANSLATE_NOOP("phosphor", "Next keyboard layout"), false,
                   true},
    BindActionInfo{"lock", Verb::Lock, kNone, QT_TRANSLATE_NOOP("phosphor", "Lock session"), false, true},
    BindActionInfo{"reload-config", Verb::ReloadConfig, kNone, QT_TRANSLATE_NOOP("phosphor", "Reload configuration"),
                   false, false},
    BindActionInfo{"submap", Verb::Submap, Argument::Submap, QT_TRANSLATE_NOOP("phosphor", "Change to a submap"), false,
                   false},
    BindActionInfo{"submap-reset", Verb::SubmapReset, kNone, QT_TRANSLATE_NOOP("phosphor", "Reset active submap"),
                   false, true},
    BindActionInfo{"quit", Verb::Quit, kNone, QT_TRANSLATE_NOOP("phosphor", "Quit compositor"), false, false},
};

#undef QT_TRANSLATE_NOOP

[[nodiscard]] bool isAlphanumeric(char ch) noexcept
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

/// Letters, digits, '-', '_' and '.', at most @p most of them.
[[nodiscard]] bool isToken(std::string_view text, std::size_t most) noexcept
{
    return !text.empty() && text.size() <= most && std::ranges::all_of(text, [](char ch) {
        return isAlphanumeric(ch) || ch == '-' || ch == '_' || ch == '.';
    });
}

[[nodiscard]] bool isWorkspaceNumber(std::string_view text) noexcept
{
    if (text.empty() || text.size() > 2) {
        return false;
    }
    unsigned value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        value = value * 10u + static_cast<unsigned>(ch - '0');
    }
    return value >= 1u && value <= 64u;
}

[[nodiscard]] bool isLayoutMode(std::string_view text) noexcept
{
    const std::size_t space = text.find(' ');
    const std::string_view modeText = text.substr(0, space);
    const std::string_view script =
        space == std::string_view::npos ? std::string_view{} : trimAscii(text.substr(space + 1));
    WorkspaceLayoutMode mode = WorkspaceLayoutMode::Default;
    if (!parseWorkspaceLayoutMode(modeText, mode)) {
        return false;
    }
    if (script.empty()) {
        return true;
    }
    const bool allowsScript = iequalsAscii(modeText, "autotile") || iequalsAscii(modeText, "tiling")
        || iequalsAscii(modeText, "tile") || iequalsAscii(modeText, "luau") || iequalsAscii(modeText, "script");
    return allowsScript && isValidLayoutScriptId(script);
}

[[nodiscard]] bool isArgument(Argument kind, std::string_view text) noexcept
{
    switch (kind) {
    case Argument::None:
        return text.empty();
    case Argument::Workspace:
        return isWorkspaceNumber(text);
    case Argument::LayoutMode:
        return isLayoutMode(text);
    case Argument::Tag:
        return isToken(text, 48);
    case Argument::Scratchpad:
        return isToken(text, 64) && text != "." && text != "..";
    case Argument::Submap:
        return !text.empty() && text.size() <= 64 && std::ranges::all_of(text, [](char ch) {
            return ch > 0x20 && ch < 0x7F;
        });
    }
    return false;
}

} // namespace

std::span<const BindActionInfo> bindActions() noexcept
{
    return kActions;
}

std::expected<ParsedBindAction, BindActionError> parseBindAction(std::string_view action) noexcept
{
    const std::string_view text = trimAscii(action);
    if (text.empty() || text.size() > 128) {
        return std::unexpected(BindActionError::Unknown);
    }
    const std::size_t space = text.find(' ');
    const std::string_view name = text.substr(0, space);
    const std::string_view argument =
        space == std::string_view::npos ? std::string_view{} : trimAscii(text.substr(space + 1));

    constexpr std::string_view kPlugin = "plugin:";
    if (name.size() > kPlugin.size() && iequalsAscii(name.substr(0, kPlugin.size()), kPlugin)) {
        const std::string_view rest = name.substr(kPlugin.size());
        const std::size_t colon = rest.find(':');
        if (colon == std::string_view::npos || !isToken(rest.substr(0, colon), 64)
            || !isToken(rest.substr(colon + 1), 64)) {
            return std::unexpected(BindActionError::Unknown);
        }
        if (!std::ranges::all_of(argument, [](char ch) {
                return ch >= 0x20 && ch < 0x7F;
            })) {
            return std::unexpected(BindActionError::BadArgument);
        }
        return ParsedBindAction{.info = nullptr,
                                .argument = argument,
                                .plugin = rest.substr(0, colon),
                                .pluginAction = rest.substr(colon + 1)};
    }

    const auto* const info = std::ranges::find_if(kActions, [name](const BindActionInfo& entry) {
        return iequalsAscii(name, entry.name);
    });
    if (info == kActions.end()) {
        return std::unexpected(BindActionError::Unknown);
    }
    if (!isArgument(info->argument, argument)) {
        return std::unexpected(BindActionError::BadArgument);
    }
    return ParsedBindAction{.info = info, .argument = argument, .plugin = {}, .pluginAction = {}};
}

bool isValidCompositorAction(std::string_view action) noexcept
{
    return parseBindAction(action).has_value();
}

} // namespace Phosphor
