// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The words of the input and workspace settings: their parsers and their names. The settings pages use them too, so
// this file needs no other part of the compositor.

#include <core/InputWords.h>

#include <core/Input.h>
#include <core/WorkspaceConfig.h>

#include <xkbcommon/xkbcommon.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace Phosphor {

bool parseKeyCombo(std::string_view spec, std::uint32_t& outMods, std::uint32_t& outKeysym) noexcept
{
    outMods = ModNone;
    outKeysym = 0;
    spec = trimAscii(spec);
    if (spec.empty()) {
        return false;
    }

    std::size_t pos = 0;
    std::string_view lastToken;
    while (pos < spec.size()) {
        const std::size_t plus = spec.find('+', pos);
        const std::string_view tok =
            trimAscii(plus == std::string_view::npos ? spec.substr(pos) : spec.substr(pos, plus - pos));
        if (tok.empty()) {
            return false;
        }
        if (plus != std::string_view::npos) {
            if (iequalsAscii(tok, "shift")) {
                outMods |= ModShift;
            } else if (iequalsAscii(tok, "ctrl") || iequalsAscii(tok, "control")) {
                outMods |= ModCtrl;
            } else if (iequalsAscii(tok, "alt") || iequalsAscii(tok, "mod1")) {
                outMods |= ModAlt;
            } else if (iequalsAscii(tok, "super") || iequalsAscii(tok, "meta") || iequalsAscii(tok, "logo")
                       || iequalsAscii(tok, "mod4")) {
                outMods |= ModSuper;
            } else {
                return false;
            }
            pos = plus + 1;
        } else {
            lastToken = tok;
            break;
        }
    }

    if (lastToken.empty() || lastToken.size() >= 64) {
        return false;
    }
    char keyBuf[64]{};
    std::memcpy(keyBuf, lastToken.data(), lastToken.size());
    keyBuf[lastToken.size()] = '\0';
    xkb_keysym_t sym = xkb_keysym_from_name(keyBuf, XKB_KEYSYM_CASE_INSENSITIVE);
    if (sym == XKB_KEY_NoSymbol) {
        if (iequalsAscii(lastToken, "enter")) {
            sym = XKB_KEY_Return;
        } else if (iequalsAscii(lastToken, "esc")) {
            sym = XKB_KEY_Escape;
        } else if (iequalsAscii(lastToken, "space")) {
            sym = XKB_KEY_space;
        } else if (iequalsAscii(lastToken, "tab")) {
            sym = XKB_KEY_Tab;
        } else if (iequalsAscii(lastToken, "backspace")) {
            sym = XKB_KEY_BackSpace;
        } else if (iequalsAscii(lastToken, "del")) {
            sym = XKB_KEY_Delete;
        } else if (iequalsAscii(lastToken, "above_tab")) {
            sym = kKeysymAboveTab;
        } else {
            return false;
        }
    }
    outKeysym = normalizeBindKeysym(static_cast<std::uint32_t>(sym));
    return outKeysym != 0;
}

const char* bindTriggerKindName(BindTriggerKind kind) noexcept
{
    switch (kind) {
    case BindTriggerKind::MouseButton:
        return "mouse";
    case BindTriggerKind::Wheel:
        return "wheel";
    case BindTriggerKind::Switch:
        return "switch";
    case BindTriggerKind::ModifierTap:
        return "modifier-tap";
    case BindTriggerKind::Key:
    default:
        return "key";
    }
}

const char* wheelDirectionName(WheelDirection dir) noexcept
{
    switch (dir) {
    case WheelDirection::Up:
        return "WheelUp";
    case WheelDirection::Down:
        return "WheelDown";
    case WheelDirection::Left:
        return "WheelLeft";
    case WheelDirection::Right:
        return "WheelRight";
    case WheelDirection::None:
    default:
        return "";
    }
}

const char* switchEventKindName(SwitchEventKind ev) noexcept
{
    switch (ev) {
    case SwitchEventKind::LidClose:
        return "lid-close";
    case SwitchEventKind::LidOpen:
        return "lid-open";
    case SwitchEventKind::TabletModeOn:
        return "tablet-mode-on";
    case SwitchEventKind::TabletModeOff:
        return "tablet-mode-off";
    case SwitchEventKind::None:
    default:
        return "";
    }
}

bool parseSwitchEventKind(std::string_view spec, SwitchEventKind& outEvent) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "lid-close") || iequalsAscii(s, "lid_close") || iequalsAscii(s, "lid:on")
        || iequalsAscii(s, "switch:lid-close")) {
        outEvent = SwitchEventKind::LidClose;
        return true;
    }
    if (iequalsAscii(s, "lid-open") || iequalsAscii(s, "lid_open") || iequalsAscii(s, "lid:off")
        || iequalsAscii(s, "switch:lid-open")) {
        outEvent = SwitchEventKind::LidOpen;
        return true;
    }
    if (iequalsAscii(s, "tablet-mode-on") || iequalsAscii(s, "tablet_mode_on") || iequalsAscii(s, "tablet-mode:on")
        || iequalsAscii(s, "switch:tablet-mode-on")) {
        outEvent = SwitchEventKind::TabletModeOn;
        return true;
    }
    if (iequalsAscii(s, "tablet-mode-off") || iequalsAscii(s, "tablet_mode_off") || iequalsAscii(s, "tablet-mode:off")
        || iequalsAscii(s, "switch:tablet-mode-off")) {
        outEvent = SwitchEventKind::TabletModeOff;
        return true;
    }
    return false;
}

std::string formatMouseButtonName(std::uint32_t button)
{
    switch (button) {
    case 272:
        return "MouseLeft";
    case 273:
        return "MouseRight";
    case 274:
        return "MouseMiddle";
    case 275:
        return "MouseSide";
    case 276:
        return "MouseExtra";
    default:
        return "Mouse:" + std::to_string(button);
    }
}

bool parseBindTrigger(std::string_view spec, BindTriggerKind& outKind, std::uint32_t& outMods, std::uint32_t& outKeysym,
                      std::uint32_t& outMouseButton, WheelDirection& outWheel, SwitchEventKind& outSwitch) noexcept
{
    outKind = BindTriggerKind::Key;
    outMods = ModNone;
    outKeysym = 0;
    outMouseButton = 0;
    outWheel = WheelDirection::None;
    outSwitch = SwitchEventKind::None;

    const std::string_view trimmed = trimAscii(spec);
    if (trimmed.empty()) {
        return false;
    }

    SwitchEventKind sw = SwitchEventKind::None;
    if (parseSwitchEventKind(trimmed, sw)) {
        outKind = BindTriggerKind::Switch;
        outSwitch = sw;
        return true;
    }

    // Split optional modifier prefix tokens from final trigger token.
    std::uint32_t mods = ModNone;
    std::size_t pos = 0;
    std::string_view lastToken;
    bool validPrefix = true;
    while (pos < trimmed.size()) {
        const std::size_t plus = trimmed.find('+', pos);
        const std::string_view tok =
            trimAscii(plus == std::string_view::npos ? trimmed.substr(pos) : trimmed.substr(pos, plus - pos));
        if (tok.empty()) {
            return false;
        }
        if (plus != std::string_view::npos) {
            if (iequalsAscii(tok, "shift")) {
                mods |= ModShift;
            } else if (iequalsAscii(tok, "ctrl") || iequalsAscii(tok, "control")) {
                mods |= ModCtrl;
            } else if (iequalsAscii(tok, "alt") || iequalsAscii(tok, "mod1")) {
                mods |= ModAlt;
            } else if (iequalsAscii(tok, "super") || iequalsAscii(tok, "meta") || iequalsAscii(tok, "logo")
                       || iequalsAscii(tok, "mod4")) {
                mods |= ModSuper;
            } else {
                validPrefix = false;
                break;
            }
            pos = plus + 1;
        } else {
            lastToken = tok;
            break;
        }
    }
    if (!validPrefix || lastToken.empty()) {
        return false;
    }

    // Lone modifier tap triggers (e.g. "Super", "Meta", "Alt", "Ctrl", "Shift").
    if (const std::uint32_t tokMod = modifierBitForToken(lastToken); tokMod != ModNone) {
        if (mods != ModNone) {
            return false;
        }
        outKind = BindTriggerKind::ModifierTap;
        outMods = tokMod;
        outKeysym = 0;
        return true;
    }

    // Wheel triggers.
    if (iequalsAscii(lastToken, "wheelup") || iequalsAscii(lastToken, "wheel-up")
        || iequalsAscii(lastToken, "wheel_up")) {
        outKind = BindTriggerKind::Wheel;
        outMods = mods;
        outWheel = WheelDirection::Up;
        return true;
    }
    if (iequalsAscii(lastToken, "wheeldown") || iequalsAscii(lastToken, "wheel-down")
        || iequalsAscii(lastToken, "wheel_down")) {
        outKind = BindTriggerKind::Wheel;
        outMods = mods;
        outWheel = WheelDirection::Down;
        return true;
    }
    if (iequalsAscii(lastToken, "wheelleft") || iequalsAscii(lastToken, "wheel-left")
        || iequalsAscii(lastToken, "wheel_left")) {
        outKind = BindTriggerKind::Wheel;
        outMods = mods;
        outWheel = WheelDirection::Left;
        return true;
    }
    if (iequalsAscii(lastToken, "wheelright") || iequalsAscii(lastToken, "wheel-right")
        || iequalsAscii(lastToken, "wheel_right")) {
        outKind = BindTriggerKind::Wheel;
        outMods = mods;
        outWheel = WheelDirection::Right;
        return true;
    }

    // Mouse button triggers.
    auto matchMouseButton = [](std::string_view tok, std::uint32_t& btnOut) noexcept -> bool {
        if (iequalsAscii(tok, "mouseleft") || iequalsAscii(tok, "mouse-left") || iequalsAscii(tok, "btn_left")) {
            btnOut = 272u;
            return true;
        }
        if (iequalsAscii(tok, "mouseright") || iequalsAscii(tok, "mouse-right") || iequalsAscii(tok, "btn_right")) {
            btnOut = 273u;
            return true;
        }
        if (iequalsAscii(tok, "mousemiddle") || iequalsAscii(tok, "mouse-middle") || iequalsAscii(tok, "btn_middle")) {
            btnOut = 274u;
            return true;
        }
        if (iequalsAscii(tok, "mouseside") || iequalsAscii(tok, "mouseback") || iequalsAscii(tok, "btn_side")) {
            btnOut = 275u;
            return true;
        }
        if (iequalsAscii(tok, "mouseextra") || iequalsAscii(tok, "mouseforward") || iequalsAscii(tok, "btn_extra")) {
            btnOut = 276u;
            return true;
        }
        if (tok.size() > 6 && iequalsAscii(tok.substr(0, 6), "mouse:")) {
            const std::string_view numStr = tok.substr(6);
            if (numStr.empty() || numStr.size() > 4) {
                return false;
            }
            std::uint32_t val = 0;
            for (char ch : numStr) {
                if (ch < '0' || ch > '9') {
                    return false;
                }
                val = val * 10u + static_cast<std::uint32_t>(ch - '0');
            }
            if (val >= 272u && val <= 287u) {
                btnOut = val;
                return true;
            }
        }
        return false;
    };
    std::uint32_t btn = 0;
    if (matchMouseButton(lastToken, btn)) {
        outKind = BindTriggerKind::MouseButton;
        outMods = mods;
        outMouseButton = btn;
        return true;
    }

    // Default: XKB key combo (or specific left/right modifier keysym tap such as "Super_L" / "Super_R").
    if (parseKeyCombo(trimmed, outMods, outKeysym)) {
        if (const std::uint32_t symMod = modifierBitForKeysym(outKeysym); symMod != ModNone) {
            if (outMods != ModNone) {
                return false;
            }
            outKind = BindTriggerKind::ModifierTap;
            outMods = symMod;
            return true;
        }
        outKind = BindTriggerKind::Key;
        return true;
    }
    return false;
}

bool isValidSubmapName(std::string_view submap) noexcept
{
    const std::string_view s = trimAscii(submap);
    if (s.empty()) {
        return true;
    }
    if (s.size() > 64 || iequalsAscii(s, "reset") || iequalsAscii(s, "default")) {
        return false;
    }
    for (char ch : s) {
        if (ch <= 0x20 || ch >= 0x7F) {
            return false;
        }
    }
    return true;
}

bool isValidCompositorAction(std::string_view action) noexcept
{
    const std::string_view s = trimAscii(action);
    if (s.empty() || s.size() > 128) {
        return false;
    }
    const std::size_t sp = s.find(' ');
    const std::string_view verb = (sp == std::string_view::npos) ? s : s.substr(0, sp);
    const std::string_view arg = (sp == std::string_view::npos) ? std::string_view{} : trimAscii(s.substr(sp + 1));

    if (verb.size() > 7 && iequalsAscii(verb.substr(0, 7), "plugin:")) {
        const std::string_view rest = verb.substr(7);
        const std::size_t sep = rest.find(':');
        if (sep == std::string_view::npos || sep == 0 || sep + 1 >= rest.size()) {
            return false;
        }
        auto validPluginToken = [](std::string_view tok) noexcept -> bool {
            if (tok.empty() || tok.size() > 64) {
                return false;
            }
            for (const char ch : tok) {
                const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                    || ch == '-' || ch == '_' || ch == '.';
                if (!ok) {
                    return false;
                }
            }
            return true;
        };
        if (!validPluginToken(rest.substr(0, sep)) || !validPluginToken(rest.substr(sep + 1))) {
            return false;
        }
        for (const char ch : arg) {
            if (ch < 0x20 || ch >= 0x7F) {
                return false;
            }
        }
        return true;
    }

    if (arg.empty()) {
        return iequalsAscii(verb, "close") || iequalsAscii(verb, "maximize") || iequalsAscii(verb, "fullscreen")
            || iequalsAscii(verb, "minimize") || iequalsAscii(verb, "toggle-floating")
            || iequalsAscii(verb, "workspace-next") || iequalsAscii(verb, "workspace-prev")
            || iequalsAscii(verb, "move-to-workspace-next") || iequalsAscii(verb, "move-to-workspace-prev")
            || iequalsAscii(verb, "focus-last") || iequalsAscii(verb, "focus-next") || iequalsAscii(verb, "focus-prev")
            || iequalsAscii(verb, "switch-windows") || iequalsAscii(verb, "switch-windows-prev")
            || iequalsAscii(verb, "switch-app-windows") || iequalsAscii(verb, "switch-app-windows-prev")
            || iequalsAscii(verb, "overview") || iequalsAscii(verb, "lock") || iequalsAscii(verb, "reload-config")
            || iequalsAscii(verb, "zoom-in") || iequalsAscii(verb, "zoom-out") || iequalsAscii(verb, "zoom-reset")
            || iequalsAscii(verb, "layout-next") || iequalsAscii(verb, "layout-mode-next")
            || iequalsAscii(verb, "tab-group-create") || iequalsAscii(verb, "tab-group-next")
            || iequalsAscii(verb, "tab-group-prev") || iequalsAscii(verb, "tab-group-ungroup")
            || iequalsAscii(verb, "tag-clear") || iequalsAscii(verb, "toggle-pip")
            || iequalsAscii(verb, "toggle-private") || iequalsAscii(verb, "focus-left")
            || iequalsAscii(verb, "focus-right") || iequalsAscii(verb, "focus-up") || iequalsAscii(verb, "focus-down")
            || iequalsAscii(verb, "quit") || iequalsAscii(verb, "submap-reset");
    }

    auto parseWorkspaceNumber = [](std::string_view numStr) noexcept -> bool {
        if (numStr.empty() || numStr.size() > 2) {
            return false;
        }
        std::uint32_t v = 0;
        for (char ch : numStr) {
            if (ch < '0' || ch > '9') {
                return false;
            }
            v = v * 10u + static_cast<std::uint32_t>(ch - '0');
        }
        return v >= 1u && v <= 64u;
    };

    if (iequalsAscii(verb, "workspace") || iequalsAscii(verb, "move-to-workspace")) {
        return parseWorkspaceNumber(arg);
    }
    if (iequalsAscii(verb, "layout-mode")) {
        const std::size_t sp2 = arg.find(' ');
        const std::string_view modeTok = (sp2 == std::string_view::npos) ? arg : arg.substr(0, sp2);
        const std::string_view scriptTok =
            (sp2 == std::string_view::npos) ? std::string_view{} : trimAscii(arg.substr(sp2 + 1));
        const bool allowsScript = iequalsAscii(modeTok, "autotile") || iequalsAscii(modeTok, "tiling")
            || iequalsAscii(modeTok, "tile") || iequalsAscii(modeTok, "luau") || iequalsAscii(modeTok, "script");
        WorkspaceLayoutMode mode = WorkspaceLayoutMode::Default;
        if (!parseWorkspaceLayoutMode(modeTok, mode)) {
            return false;
        }
        if (scriptTok.empty()) {
            return true;
        }
        if (!allowsScript || scriptTok.size() > 128 || scriptTok.front() == '/' || scriptTok.back() == '/') {
            return false;
        }
        std::size_t segStart = 0;
        for (std::size_t i = 0; i <= scriptTok.size(); ++i) {
            const bool atSep = (i == scriptTok.size() || scriptTok[i] == '/');
            if (atSep) {
                const std::string_view seg = scriptTok.substr(segStart, i - segStart);
                if (seg.empty() || seg == "." || seg == "..") {
                    return false;
                }
                segStart = i + 1;
                continue;
            }
            const char ch = scriptTok[i];
            const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                || ch == '-' || ch == '_' || ch == '.' || ch == ':';
            if (!ok) {
                return false;
            }
        }
        return true;
    }
    if (iequalsAscii(verb, "tag-view") || iequalsAscii(verb, "tag-toggle")) {
        if (arg.empty() || arg.size() > 48) {
            return false;
        }
        for (const char ch : arg) {
            const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                || ch == '-' || ch == '_' || ch == '.';
            if (!ok) {
                return false;
            }
        }
        return true;
    }
    if (iequalsAscii(verb, "scratchpad")) {
        if (arg.empty() || arg.size() > 64 || arg == "." || arg == "..") {
            return false;
        }
        for (const char ch : arg) {
            const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                || ch == '-' || ch == '_' || ch == '.';
            if (!ok) {
                return false;
            }
        }
        return true;
    }
    if (iequalsAscii(verb, "submap")) {
        if (arg.empty() || arg.size() > 64) {
            return false;
        }
        for (char ch : arg) {
            if (ch <= 0x20 || ch >= 0x7F) {
                return false;
            }
        }
        return true;
    }
    return false;
}

bool parseFocusPolicy(std::string_view spec, FocusPolicy& outPolicy) noexcept
{
    const std::string_view trimmed = trimAscii(spec);
    if (iequalsAscii(trimmed, "click")) {
        outPolicy = FocusPolicy::Click;
        return true;
    }
    if (iequalsAscii(trimmed, "follow-mouse") || iequalsAscii(trimmed, "follow_mouse")
        || iequalsAscii(trimmed, "focus-follows-mouse")) {
        outPolicy = FocusPolicy::FollowMouse;
        return true;
    }
    if (iequalsAscii(trimmed, "sloppy")) {
        outPolicy = FocusPolicy::Sloppy;
        return true;
    }
    return false;
}

bool parseFocusStealingPrevention(std::string_view spec, FocusStealingPrevention& outValue) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "none") || iequalsAscii(s, "off")) {
        outValue = FocusStealingPrevention::None;
        return true;
    }
    if (iequalsAscii(s, "low")) {
        outValue = FocusStealingPrevention::Low;
        return true;
    }
    if (iequalsAscii(s, "medium") || iequalsAscii(s, "normal")) {
        outValue = FocusStealingPrevention::Medium;
        return true;
    }
    if (iequalsAscii(s, "high")) {
        outValue = FocusStealingPrevention::High;
        return true;
    }
    if (iequalsAscii(s, "extreme")) {
        outValue = FocusStealingPrevention::Extreme;
        return true;
    }
    return false;
}

const char* focusStealingPreventionName(FocusStealingPrevention value) noexcept
{
    switch (value) {
    case FocusStealingPrevention::None:
        return "none";
    case FocusStealingPrevention::Low:
        return "low";
    case FocusStealingPrevention::Medium:
        return "medium";
    case FocusStealingPrevention::High:
        return "high";
    case FocusStealingPrevention::Extreme:
        return "extreme";
    }
    return "low";
}

bool parseHardwareCursorPolicy(std::string_view spec, HardwareCursorPolicy& outValue) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "auto") || iequalsAscii(s, "hardware")) {
        outValue = HardwareCursorPolicy::Auto;
        return true;
    }
    if (iequalsAscii(s, "force-software") || iequalsAscii(s, "force_software") || iequalsAscii(s, "software")) {
        outValue = HardwareCursorPolicy::ForceSoftware;
        return true;
    }
    return false;
}

const char* hardwareCursorPolicyName(HardwareCursorPolicy value) noexcept
{
    return value == HardwareCursorPolicy::ForceSoftware ? "software" : "auto";
}

bool parseTapButtonMap(std::string_view spec, TapButtonMap& outValue) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "lrm")) {
        outValue = TapButtonMap::Lrm;
        return true;
    }
    if (iequalsAscii(s, "lmr")) {
        outValue = TapButtonMap::Lmr;
        return true;
    }
    return false;
}

const char* tapButtonMapName(TapButtonMap value) noexcept
{
    return value == TapButtonMap::Lmr ? "lmr" : "lrm";
}

bool parseScrollMethod(std::string_view spec, ScrollMethod& outValue) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "two-finger") || iequalsAscii(s, "two_finger") || iequalsAscii(s, "2fg")) {
        outValue = ScrollMethod::TwoFinger;
        return true;
    }
    if (iequalsAscii(s, "edge")) {
        outValue = ScrollMethod::Edge;
        return true;
    }
    if (iequalsAscii(s, "on-button-down") || iequalsAscii(s, "on_button_down") || iequalsAscii(s, "button")) {
        outValue = ScrollMethod::OnButtonDown;
        return true;
    }
    if (iequalsAscii(s, "none") || iequalsAscii(s, "no-scroll") || iequalsAscii(s, "off")) {
        outValue = ScrollMethod::None;
        return true;
    }
    return false;
}

const char* scrollMethodName(ScrollMethod value) noexcept
{
    switch (value) {
    case ScrollMethod::TwoFinger:
        return "two-finger";
    case ScrollMethod::Edge:
        return "edge";
    case ScrollMethod::OnButtonDown:
        return "on-button-down";
    case ScrollMethod::None:
        return "none";
    }
    return "two-finger";
}

bool parseClickMethod(std::string_view spec, ClickMethod& outValue) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "button-areas") || iequalsAscii(s, "button_areas") || iequalsAscii(s, "areas")) {
        outValue = ClickMethod::ButtonAreas;
        return true;
    }
    if (iequalsAscii(s, "clickfinger") || iequalsAscii(s, "click-finger")) {
        outValue = ClickMethod::Clickfinger;
        return true;
    }
    if (iequalsAscii(s, "none") || iequalsAscii(s, "off")) {
        outValue = ClickMethod::None;
        return true;
    }
    return false;
}

const char* clickMethodName(ClickMethod value) noexcept
{
    switch (value) {
    case ClickMethod::ButtonAreas:
        return "button-areas";
    case ClickMethod::Clickfinger:
        return "clickfinger";
    case ClickMethod::None:
        return "none";
    }
    return "button-areas";
}

bool parseAccelProfile(std::string_view spec, AccelProfile& outValue) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "adaptive")) {
        outValue = AccelProfile::Adaptive;
        return true;
    }
    if (iequalsAscii(s, "flat")) {
        outValue = AccelProfile::Flat;
        return true;
    }
    return false;
}

const char* accelProfileName(AccelProfile value) noexcept
{
    return value == AccelProfile::Flat ? "flat" : "adaptive";
}

bool parseSendEventsMode(std::string_view spec, SendEventsMode& outValue) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "enabled") || iequalsAscii(s, "on")) {
        outValue = SendEventsMode::Enabled;
        return true;
    }
    if (iequalsAscii(s, "disabled") || iequalsAscii(s, "off")) {
        outValue = SendEventsMode::Disabled;
        return true;
    }
    if (iequalsAscii(s, "disabled-on-external-mouse") || iequalsAscii(s, "disabled_on_external_mouse")) {
        outValue = SendEventsMode::DisabledOnExternalMouse;
        return true;
    }
    return false;
}

const char* sendEventsModeName(SendEventsMode value) noexcept
{
    switch (value) {
    case SendEventsMode::Enabled:
        return "enabled";
    case SendEventsMode::Disabled:
        return "disabled";
    case SendEventsMode::DisabledOnExternalMouse:
        return "disabled-on-external-mouse";
    }
    return "enabled";
}

bool parseSwipeGestureAction(std::string_view spec, SwipeGestureAction& outValue) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "none") || iequalsAscii(s, "off")) {
        outValue = SwipeGestureAction::None;
        return true;
    }
    if (iequalsAscii(s, "workspace-switch") || iequalsAscii(s, "workspace_switch") || iequalsAscii(s, "workspace")) {
        outValue = SwipeGestureAction::WorkspaceSwitch;
        return true;
    }
    if (iequalsAscii(s, "overview")) {
        outValue = SwipeGestureAction::Overview;
        return true;
    }
    if (iequalsAscii(s, "scrolling-pan") || iequalsAscii(s, "scrolling_pan") || iequalsAscii(s, "pan")) {
        outValue = SwipeGestureAction::ScrollingPan;
        return true;
    }
    return false;
}

const char* swipeGestureActionName(SwipeGestureAction value) noexcept
{
    switch (value) {
    case SwipeGestureAction::WorkspaceSwitch:
        return "workspace-switch";
    case SwipeGestureAction::Overview:
        return "overview";
    case SwipeGestureAction::ScrollingPan:
        return "scrolling-pan";
    case SwipeGestureAction::None:
    default:
        return "none";
    }
}

bool parseGestureSpec(std::string_view spec, GestureKind& outKind, std::uint32_t& outFingers,
                      GestureDirection& outDirection) noexcept
{
    outKind = GestureKind::Swipe;
    outFingers = 0;
    outDirection = GestureDirection::None;

    const std::string_view s = trimAscii(spec);
    const std::size_t sep1 = s.find(':');
    if (sep1 == std::string_view::npos) {
        return false;
    }
    const std::size_t sep2 = s.find(':', sep1 + 1);
    if (sep2 == std::string_view::npos || s.find(':', sep2 + 1) != std::string_view::npos) {
        return false;
    }
    const std::string_view kindTok = trimAscii(s.substr(0, sep1));
    const std::string_view fingerTok = trimAscii(s.substr(sep1 + 1, sep2 - sep1 - 1));
    const std::string_view dirTok = trimAscii(s.substr(sep2 + 1));

    GestureKind kind = GestureKind::Swipe;
    if (iequalsAscii(kindTok, "swipe")) {
        kind = GestureKind::Swipe;
    } else if (iequalsAscii(kindTok, "pinch")) {
        kind = GestureKind::Pinch;
    } else {
        return false;
    }

    if (fingerTok.size() != 1u || fingerTok[0] < '2' || fingerTok[0] > '5') {
        return false;
    }
    const std::uint32_t fingers = static_cast<std::uint32_t>(fingerTok[0] - '0');

    GestureDirection dir = GestureDirection::None;
    if (kind == GestureKind::Swipe) {
        if (iequalsAscii(dirTok, "left")) {
            dir = GestureDirection::Left;
        } else if (iequalsAscii(dirTok, "right")) {
            dir = GestureDirection::Right;
        } else if (iequalsAscii(dirTok, "up")) {
            dir = GestureDirection::Up;
        } else if (iequalsAscii(dirTok, "down")) {
            dir = GestureDirection::Down;
        } else {
            return false;
        }
    } else {
        if (iequalsAscii(dirTok, "in") || iequalsAscii(dirTok, "inward")) {
            dir = GestureDirection::In;
        } else if (iequalsAscii(dirTok, "out") || iequalsAscii(dirTok, "outward")) {
            dir = GestureDirection::Out;
        } else {
            return false;
        }
    }

    outKind = kind;
    outFingers = fingers;
    outDirection = dir;
    return true;
}

std::string formatGestureSpec(GestureKind kind, std::uint32_t fingers, GestureDirection direction)
{
    const char* kindStr = (kind == GestureKind::Pinch) ? "pinch" : "swipe";
    const char* dirStr = "";
    switch (direction) {
    case GestureDirection::Left:
        dirStr = "left";
        break;
    case GestureDirection::Right:
        dirStr = "right";
        break;
    case GestureDirection::Up:
        dirStr = "up";
        break;
    case GestureDirection::Down:
        dirStr = "down";
        break;
    case GestureDirection::In:
        dirStr = "in";
        break;
    case GestureDirection::Out:
        dirStr = "out";
        break;
    case GestureDirection::None:
    default:
        return {};
    }
    return std::string(kindStr) + ":" + std::to_string(fingers) + ":" + dirStr;
}

bool parseHotCornerAction(std::string_view spec, HotCornerAction& outValue) noexcept
{
    const std::string_view s = trimAscii(spec);
    if (iequalsAscii(s, "none") || iequalsAscii(s, "off")) {
        outValue = HotCornerAction::None;
        return true;
    }
    if (iequalsAscii(s, "overview")) {
        outValue = HotCornerAction::Overview;
        return true;
    }
    if (iequalsAscii(s, "workspace-next") || iequalsAscii(s, "workspace_next")) {
        outValue = HotCornerAction::WorkspaceNext;
        return true;
    }
    if (iequalsAscii(s, "workspace-prev") || iequalsAscii(s, "workspace_prev")) {
        outValue = HotCornerAction::WorkspacePrev;
        return true;
    }
    if (iequalsAscii(s, "lock")) {
        outValue = HotCornerAction::Lock;
        return true;
    }
    if (iequalsAscii(s, "close")) {
        outValue = HotCornerAction::Close;
        return true;
    }
    return false;
}

const char* hotCornerActionName(HotCornerAction value) noexcept
{
    switch (value) {
    case HotCornerAction::Overview:
        return "overview";
    case HotCornerAction::WorkspaceNext:
        return "workspace-next";
    case HotCornerAction::WorkspacePrev:
        return "workspace-prev";
    case HotCornerAction::Lock:
        return "lock";
    case HotCornerAction::Close:
        return "close";
    case HotCornerAction::None:
    default:
        return "none";
    }
}

bool parseWorkspaceLayoutMode(std::string_view name, WorkspaceLayoutMode& outMode) noexcept
{
    while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) {
        name.remove_prefix(1);
    }
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
        name.remove_suffix(1);
    }
    auto eq = [](std::string_view a, std::string_view b) noexcept -> bool {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            if (ca != b[i]) {
                return false;
            }
        }
        return true;
    };
    if (eq(name, "default") || eq(name, "inherit")) {
        outMode = WorkspaceLayoutMode::Default;
        return true;
    }
    if (eq(name, "off") || eq(name, "floating")) {
        outMode = WorkspaceLayoutMode::Off;
        return true;
    }
    if (eq(name, "scroll") || eq(name, "scrolling")) {
        outMode = WorkspaceLayoutMode::Scroll;
        return true;
    }
    if (eq(name, "snap") || eq(name, "snapping") || eq(name, "zones")) {
        outMode = WorkspaceLayoutMode::Snap;
        return true;
    }
    if (eq(name, "autotile") || eq(name, "tiling") || eq(name, "tile")) {
        outMode = WorkspaceLayoutMode::Autotile;
        return true;
    }
    if (eq(name, "luau") || eq(name, "script")) {
        outMode = WorkspaceLayoutMode::Luau;
        return true;
    }
    return false;
}

std::string_view workspaceLayoutModeName(WorkspaceLayoutMode mode) noexcept
{
    switch (mode) {
    case WorkspaceLayoutMode::Scroll:
        return "scroll";
    case WorkspaceLayoutMode::Snap:
        return "snap";
    case WorkspaceLayoutMode::Autotile:
        return "autotile";
    case WorkspaceLayoutMode::Luau:
        return "luau";
    case WorkspaceLayoutMode::Off:
        return "off";
    case WorkspaceLayoutMode::Default:
    default:
        return "default";
    }
}

bool isValidLayoutScriptId(std::string_view scriptId) noexcept
{
    if (scriptId.empty() || scriptId.size() > 128) {
        return false;
    }
    if (scriptId.front() == '/' || scriptId.back() == '/') {
        return false;
    }
    std::size_t segStart = 0;
    for (std::size_t i = 0; i <= scriptId.size(); ++i) {
        const bool atSep = (i == scriptId.size() || scriptId[i] == '/');
        if (atSep) {
            const std::string_view seg = scriptId.substr(segStart, i - segStart);
            if (seg.empty() || seg == "." || seg == "..") {
                return false;
            }
            segStart = i + 1;
            continue;
        }
        const char ch = scriptId[i];
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-'
            || ch == '_' || ch == '.' || ch == ':';
        if (!ok) {
            return false;
        }
    }
    return true;
}

} // namespace Phosphor
