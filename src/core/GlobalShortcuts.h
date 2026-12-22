// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Input.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Phosphor {

/// Bounds applied to portal global shortcut sessions, entries, and strings.
struct GlobalShortcutLimits
{
    static constexpr std::size_t kMaxSessions = 64;
    static constexpr std::size_t kMaxShortcutsPerSession = 128;
    static constexpr std::size_t kMaxActiveHeld = 32;
    static constexpr std::size_t kMaxSessionIdLen = 256;
    static constexpr std::size_t kMaxAppIdLen = 256;
    static constexpr std::size_t kMaxShortcutIdLen = 256;
    static constexpr std::size_t kMaxDescriptionLen = 512;
    static constexpr std::size_t kMaxTriggerLen = 128;
};

/// Input descriptor for one shortcut passed to GlobalShortcutRegistry::bindShortcuts().
struct GlobalShortcutRequest
{
    std::string id;
    std::string description;
    std::string preferredTrigger;
};

/// Stored state of one portal global shortcut inside a session.
struct GlobalShortcutEntry
{
    std::string id;
    std::string description;
    std::string preferredTrigger;
    std::string triggerDescription; ///< Human-readable bound trigger (empty when unbound)
    std::uint32_t mods = ModNone;
    std::uint32_t keysym = 0; ///< Lowercased xkb_keysym_t (0 when unbound)
    bool bound = false;

    [[nodiscard]] bool operator==(const GlobalShortcutEntry&) const noexcept = default;
};

/// Summary of one active portal global shortcuts session.
struct GlobalShortcutSessionInfo
{
    std::string sessionId;
    std::string appId;
    std::size_t shortcutCount = 0;
    std::size_t boundCount = 0;

    [[nodiscard]] bool operator==(const GlobalShortcutSessionInfo&) const noexcept = default;
};

/// Plain function-pointer observer for portal global shortcut events (no QObject in core).
struct GlobalShortcutObserver
{
    void* userData = nullptr;
    void (*onActivated)(void* userData, std::string_view sessionId, std::string_view shortcutId,
                        std::uint64_t timestampMs) = nullptr;
    void (*onDeactivated)(void* userData, std::string_view sessionId, std::string_view shortcutId,
                          std::uint64_t timestampMs) = nullptr;
    void (*onShortcutsChanged)(void* userData, std::string_view sessionId,
                               const std::vector<GlobalShortcutEntry>& shortcuts) = nullptr;
};

/// Parse an XDG Shortcuts Specification trigger (e.g. "CTRL+ALT+p", "LOGO+SHIFT+F1",
/// "SUPER+m", "ALT+space") or GTK accelerator string (e.g. "<Control><Alt>p",
/// "<Primary><Shift>F1") into canonical ModifierMask and lowercased xkb_keysym_t.
/// Rejects malformed triggers, duplicate or unknown modifiers, modifier-only triggers,
/// and bare typing keys without a non-Shift modifier.
[[nodiscard]] bool parsePortalShortcutTrigger(std::string_view spec, std::uint32_t& outMods,
                                              std::uint32_t& outKeysym) noexcept;

/// Format canonical ModifierMask + lowercased xkb_keysym_t as a human-readable
/// trigger description (e.g. "Ctrl+Alt+P", "Super+Shift+F1", "Alt+Space").
[[nodiscard]] std::string formatPortalShortcutTrigger(std::uint32_t mods, std::uint32_t keysym);

/// Validate a portal session ID (1..kMaxSessionIdLen printable non-whitespace ASCII).
[[nodiscard]] bool isValidGlobalShortcutSessionId(std::string_view sessionId) noexcept;

/// Validate a portal app ID (0..kMaxAppIdLen bytes with no control characters).
[[nodiscard]] bool isValidGlobalShortcutAppId(std::string_view appId) noexcept;

/// Validate a portal shortcut ID (1..kMaxShortcutIdLen bytes, non-blank, no control characters).
[[nodiscard]] bool isValidGlobalShortcutId(std::string_view shortcutId) noexcept;

/// Validate a portal shortcut description (0..kMaxDescriptionLen bytes, no control characters).
[[nodiscard]] bool isValidGlobalShortcutDescription(std::string_view description) noexcept;

/// Validate a raw preferred trigger string (0..kMaxTriggerLen bytes, no control characters).
[[nodiscard]] bool isValidGlobalShortcutTriggerText(std::string_view trigger) noexcept;

/**
 * @brief Qt-free compositor registry for XDG GlobalShortcuts portal sessions.
 *
 * Manages per-session shortcuts and checks conflicts against compositor keybinds
 * and peer sessions. Tracks active presses so held shortcuts emit deactivated on
 * release, rebind, session close, or session lock.
 */
class GlobalShortcutRegistry
{
public:
    using ConflictCheckerFn = bool (*)(void* userData, std::uint32_t mods, std::uint32_t keysym);

    GlobalShortcutRegistry() = default;
    ~GlobalShortcutRegistry() = default;

    GlobalShortcutRegistry(const GlobalShortcutRegistry&) = delete;
    GlobalShortcutRegistry& operator=(const GlobalShortcutRegistry&) = delete;

    void setObserver(const GlobalShortcutObserver& observer) noexcept
    {
        m_observer = observer;
    }

    void setConflictChecker(ConflictCheckerFn fn, void* userData) noexcept
    {
        m_conflictChecker = fn;
        m_conflictCheckerUserData = userData;
    }

    [[nodiscard]] bool createSession(std::string_view sessionId, std::string_view appId);
    [[nodiscard]] bool closeSession(std::string_view sessionId, std::uint64_t timestampMs = 0);
    [[nodiscard]] bool hasSession(std::string_view sessionId) const noexcept;

    /// Replace all shortcuts registered under @p sessionId.
    /// Emits deactivated for any currently held shortcuts in that session before replacing,
    /// then emits shortcutsChanged with the resulting entries.
    [[nodiscard]] bool bindShortcuts(std::string_view sessionId, const std::vector<GlobalShortcutRequest>& requests,
                                     std::uint64_t timestampMs = 0,
                                     std::vector<GlobalShortcutEntry>* outBound = nullptr);

    [[nodiscard]] bool listShortcuts(std::string_view sessionId, std::vector<GlobalShortcutEntry>& outShortcuts) const;

    [[nodiscard]] std::vector<GlobalShortcutSessionInfo> sessions() const;

    [[nodiscard]] std::size_t sessionCount() const noexcept
    {
        return m_sessions.size();
    }

    [[nodiscard]] std::size_t activeHeldCount() const noexcept
    {
        return m_held.size();
    }

    /// Clear every session and emit deactivated for any currently held shortcuts.
    void clearAll(std::uint64_t timestampMs = 0);

    /// Emit deactivated for every currently held shortcut without removing bindings.
    void deactivateAllHeld(std::uint64_t timestampMs = 0);

    /// Unbind any portal shortcuts that now conflict with compositor keybinds,
    /// deactivating held entries and notifying affected sessions.
    void reconcileCompositorConflicts(std::uint64_t timestampMs = 0);

    /// True if handleKeyPress() will match and activate a bound portal shortcut.
    [[nodiscard]] bool canHandleKeyPress(std::uint32_t evdevKeycode, std::uint32_t activeMods, std::uint32_t baseSym,
                                         std::uint32_t stateSym) const noexcept;

    /// Attempt to match and activate a bound portal shortcut on physical key press.
    /// Returns true when matched and activated.
    [[nodiscard]] bool handleKeyPress(std::uint32_t evdevKeycode, std::uint32_t activeMods, std::uint32_t baseSym,
                                      std::uint32_t stateSym, std::uint64_t timestampMs);

    /// Release any held portal shortcut bound to @p evdevKeycode and emit deactivated.
    /// Returns true when at least one held shortcut was deactivated.
    [[nodiscard]] bool handleKeyRelease(std::uint32_t evdevKeycode, std::uint64_t timestampMs);

private:
    struct Session
    {
        std::string sessionId;
        std::string appId;
        std::vector<GlobalShortcutEntry> shortcuts;
    };

    struct HeldShortcut
    {
        std::uint32_t evdevKeycode = 0;
        std::string sessionId;
        std::string shortcutId;
    };

    [[nodiscard]] Session* findSession(std::string_view sessionId) noexcept;
    [[nodiscard]] const Session* findSession(std::string_view sessionId) const noexcept;
    [[nodiscard]] bool hasTriggerConflict(std::uint32_t mods, std::uint32_t keysym,
                                          std::string_view ignoreSessionId = {}) const noexcept;
    [[nodiscard]] std::vector<HeldShortcut> extractSessionHeld(std::string_view sessionId);
    void notifyDeactivated(const std::vector<HeldShortcut>& released, std::uint64_t timestampMs);

    std::vector<Session> m_sessions;
    std::vector<HeldShortcut> m_held;
    GlobalShortcutObserver m_observer{};
    ConflictCheckerFn m_conflictChecker = nullptr;
    void* m_conflictCheckerUserData = nullptr;
};

} // namespace Phosphor
