// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/RectRegion.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct xkb_context;
struct xkb_keymap;
struct xkb_state;

namespace Phosphor {

/// Window focus policy (workspace#6 Phase 4).
enum class FocusPolicy : std::uint8_t {
    Click = 0,
    FollowMouse = 1,
    Sloppy = 2,
};

/// Canonical modifier bits used for compositor keybinds and shortcut matching.
enum ModifierMask : std::uint32_t {
    ModNone = 0,
    ModShift = 1u << 0,
    ModCtrl = 1u << 1,
    ModAlt = 1u << 2,
    ModSuper = 1u << 3,
};

/// Keyboard layout and repeat configuration.
struct KeyboardConfig
{
    std::string rules;
    std::string model;
    std::string layout = "us";
    std::string variant;
    std::string options;
    std::int32_t repeatRate = 25;
    std::int32_t repeatDelayMs = 600;
};

/// One compositor keybind or registered global shortcut.
struct Keybind
{
    std::string id;
    std::uint32_t mods = ModNone;
    std::uint32_t keysym = 0; // xkb_keysym_t (lowercased for letters)
    std::vector<std::string> command;
    bool isShortcut = false;
};

/// XKB serialized modifier wire state for wl_keyboard.modifiers.
struct XkbModifierWireState
{
    std::uint32_t depressed = 0;
    std::uint32_t latched = 0;
    std::uint32_t locked = 0;
    std::uint32_t group = 0;

    [[nodiscard]] bool operator==(const XkbModifierWireState& other) const noexcept = default;
};

/// Owns an xkbcommon context/keymap/state and a sealed anonymous memfd for
/// zero-copy wl_keyboard.keymap delivery.
class XkbKeymapState
{
public:
    XkbKeymapState() = default;
    ~XkbKeymapState();

    XkbKeymapState(const XkbKeymapState&) = delete;
    XkbKeymapState& operator=(const XkbKeymapState&) = delete;

    [[nodiscard]] bool init(const KeyboardConfig& config);
    [[nodiscard]] bool setKeymapFromString(std::string_view keymapText);
    void shutdown();

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_keymap != nullptr && m_state != nullptr && m_keymapFd >= 0 && m_keymapSize > 0;
    }

    [[nodiscard]] int keymapFd() const noexcept
    {
        return m_keymapFd;
    }

    [[nodiscard]] std::uint32_t keymapSize() const noexcept
    {
        return m_keymapSize;
    }

    /// Update xkb_state on a Linux evdev keycode press/release.
    /// Returns true if the serialized modifier wire state changed.
    bool updateKey(std::uint32_t evdevKeycode, bool pressed) noexcept;

    /// Apply explicit modifier wire masks (e.g. from a virtual keyboard or host seat).
    /// Returns true if the serialized modifier wire state changed.
    bool updateMask(std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked, std::uint32_t group) noexcept;

    [[nodiscard]] XkbModifierWireState wireState() const noexcept
    {
        return m_wireState;
    }

    /// Canonical ModifierMask (Shift | Ctrl | Alt | Super) currently active.
    [[nodiscard]] std::uint32_t activeModifiers() const noexcept;

    /// Base-level (unshifted) and current-state keysyms for @p evdevKeycode,
    /// case-folded for ASCII/Latin letters so Shift+A matches keysym 'a'.
    void lookupMatchKeysyms(std::uint32_t evdevKeycode, std::uint32_t& outBaseSym,
                            std::uint32_t& outStateSym) const noexcept;

    /// Resolve the current-state keysym and UTF-8 text for @p evdevKeycode into
    /// caller-supplied @p buf. Returns byte length written (excluding NUL).
    [[nodiscard]] std::size_t lookupKeyUtf8(std::uint32_t evdevKeycode, std::uint32_t& outKeysym, char* buf,
                                            std::size_t bufSize) const noexcept;

private:
    bool installKeymap(xkb_keymap* keymap);
    void refreshModifierIndices() noexcept;
    bool refreshWireState() noexcept;
    void closeKeymapFd() noexcept;

    xkb_context* m_context = nullptr;
    xkb_keymap* m_keymap = nullptr;
    xkb_state* m_state = nullptr;
    int m_keymapFd = -1;
    std::uint32_t m_keymapSize = 0;

    std::uint32_t m_shiftIdx = 0xFFFFFFFFu;
    std::uint32_t m_ctrlIdx = 0xFFFFFFFFu;
    std::uint32_t m_altIdx = 0xFFFFFFFFu;
    std::uint32_t m_superIdx = 0xFFFFFFFFu;
    XkbModifierWireState m_wireState{};
};

/// Active pointer cursor state (client surface or wp_cursor_shape_v1 shape).
struct PointerCursorState
{
    SurfaceId surface;
    std::int32_t hotspotX = 0;
    std::int32_t hotspotY = 0;
    std::uint32_t shape = 1; // wp_cursor_shape_device_v1::shape::default
    bool hasSurface = false;
    bool hidden = false;
};

/// Parse a human-readable key combination such as "Super+Return" or "Ctrl+Alt+t"
/// into canonical @p outMods and lowercased xkb_keysym_t @p outKeysym.
[[nodiscard]] bool parseKeyCombo(std::string_view spec, std::uint32_t& outMods, std::uint32_t& outKeysym) noexcept;

/// Parse a focus policy string ("click", "follow-mouse", "sloppy").
[[nodiscard]] bool parseFocusPolicy(std::string_view spec, FocusPolicy& outPolicy) noexcept;

/**
 * @brief Qt-free data-oriented seat input manager (workspace#6 Phase 4).
 *
 * Holds keyboard XKB state, pointer/keyboard focus, focus policy, registered
 * shortcuts and user command binds, pressed key/button tracking, and active
 * shortcut inhibitors. Zero steady-state heap allocations on key/pointer events.
 */
class InputManager
{
public:
    using ShortcutActivatedFn = void (*)(void* userData, std::string_view id);
    using CommandRunnerFn = void (*)(void* userData, const std::vector<std::string>& command);

    InputManager();
    ~InputManager() = default;

    InputManager(const InputManager&) = delete;
    InputManager& operator=(const InputManager&) = delete;

    [[nodiscard]] bool init(const KeyboardConfig& config = {});
    void shutdown();

    [[nodiscard]] bool setKeyboardConfig(const KeyboardConfig& config);
    void setKeyboardRepeat(std::int32_t rate, std::int32_t delayMs) noexcept;
    [[nodiscard]] const KeyboardConfig& keyboardConfig() const noexcept
    {
        return m_keyboardConfig;
    }

    [[nodiscard]] XkbKeymapState& keymap() noexcept
    {
        return m_keymap;
    }

    [[nodiscard]] const XkbKeymapState& keymap() const noexcept
    {
        return m_keymap;
    }

    // ── Focus policy ─────────────────────────────────────────────────────
    void setFocusPolicy(FocusPolicy policy) noexcept
    {
        m_focusPolicy = policy;
    }

    [[nodiscard]] FocusPolicy focusPolicy() const noexcept
    {
        return m_focusPolicy;
    }

    void setRaiseOnClick(bool enabled) noexcept
    {
        m_raiseOnClick = enabled;
    }

    [[nodiscard]] bool raiseOnClick() const noexcept
    {
        return m_raiseOnClick;
    }

    void setRaiseOnFocus(bool enabled) noexcept
    {
        m_raiseOnFocus = enabled;
    }

    [[nodiscard]] bool raiseOnFocus() const noexcept
    {
        return m_raiseOnFocus;
    }

    // ── Pointer & keyboard focus state ───────────────────────────────────
    [[nodiscard]] double pointerX() const noexcept
    {
        return m_pointerX;
    }

    [[nodiscard]] double pointerY() const noexcept
    {
        return m_pointerY;
    }

    void setPointerPosition(double x, double y) noexcept
    {
        m_pointerX = x;
        m_pointerY = y;
    }

    [[nodiscard]] SurfaceId pointerFocus() const noexcept
    {
        return m_pointerFocus;
    }

    void setPointerFocus(SurfaceId surface) noexcept
    {
        m_pointerFocus = surface;
    }

    [[nodiscard]] SurfaceId keyboardFocus() const noexcept
    {
        return m_keyboardFocus;
    }

    void setKeyboardFocus(SurfaceId surface) noexcept
    {
        m_keyboardFocus = surface;
    }

    [[nodiscard]] ViewId activeView() const noexcept
    {
        return m_activeView;
    }

    void setActiveView(ViewId view) noexcept
    {
        m_activeView = view;
    }

    [[nodiscard]] PointerCursorState& cursorState() noexcept
    {
        return m_cursorState;
    }

    [[nodiscard]] const PointerCursorState& cursorState() const noexcept
    {
        return m_cursorState;
    }

    [[nodiscard]] const std::vector<std::uint32_t>& pressedKeys() const noexcept
    {
        return m_pressedKeys;
    }

    [[nodiscard]] bool isKeySuppressed(std::uint32_t keycode) const noexcept;

    [[nodiscard]] const std::vector<std::uint32_t>& pressedButtons() const noexcept
    {
        return m_pressedButtons;
    }

    static constexpr std::size_t MaxPressedKeys = 64;
    static constexpr std::size_t MaxSuppressedKeys = 32;
    static constexpr std::size_t MaxPressedButtons = 16;

    /// Track pressed keycode. Returns true if state actually changed (deduplicates).
    bool trackKeyState(std::uint32_t keycode, bool pressed);
    /// Track pressed pointer button. Returns true if state actually changed.
    bool trackButtonState(std::uint32_t button, bool pressed);

    // ── Shortcuts & user command binds ───────────────────────────────────
    void setShortcutCallback(ShortcutActivatedFn fn, void* userData) noexcept
    {
        m_shortcutCb = fn;
        m_shortcutUserData = userData;
    }

    void setCommandRunner(CommandRunnerFn fn, void* userData) noexcept
    {
        m_commandRunner = fn;
        m_commandRunnerUserData = userData;
    }

    void registerShortcutBind(std::string id, std::uint32_t mods, std::uint32_t keysym);
    void unregisterShortcutBind(std::string_view id);
    void addUserCommandBind(std::string id, std::uint32_t mods, std::uint32_t keysym, std::vector<std::string> command);
    void clearUserCommandBinds();

    [[nodiscard]] const std::vector<Keybind>& binds() const noexcept
    {
        return m_binds;
    }

    /// Check whether @p evdevKeycode (press or release) is intercepted by a
    /// compositor shortcut or user bind. Bypassed when @p shortcutsInhibited is true.
    /// Returns true when the event was consumed and must not reach the focused client.
    [[nodiscard]] bool interceptKey(std::uint32_t evdevKeycode, bool pressed, bool shortcutsInhibited);

    /// Spawn a detached child process for a user command bind (default runner).
    static bool spawnDetachedCommand(const std::vector<std::string>& command);
    /// Non-blockingly reap any finished child processes spawned by spawnDetachedCommand().
    static void reapSpawnedChildren() noexcept;

private:
    KeyboardConfig m_keyboardConfig;
    XkbKeymapState m_keymap;
    FocusPolicy m_focusPolicy = FocusPolicy::Click;
    bool m_raiseOnClick = true;
    bool m_raiseOnFocus = false;

    double m_pointerX = 0.0;
    double m_pointerY = 0.0;
    SurfaceId m_pointerFocus;
    SurfaceId m_keyboardFocus;
    ViewId m_activeView;
    PointerCursorState m_cursorState{};

    std::vector<std::uint32_t> m_pressedKeys;
    std::vector<std::uint32_t> m_suppressedKeys;
    std::vector<std::uint32_t> m_pressedButtons;
    std::vector<Keybind> m_binds;

    ShortcutActivatedFn m_shortcutCb = nullptr;
    void* m_shortcutUserData = nullptr;
    CommandRunnerFn m_commandRunner = nullptr;
    void* m_commandRunnerUserData = nullptr;
};

} // namespace Phosphor
