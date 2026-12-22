// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/GlobalShortcuts.h>

#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <utility>

namespace Phosphor {

namespace {

[[nodiscard]] bool iequalsAscii(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string_view trimSpaces(std::string_view s) noexcept
{
    while (!s.empty() && s.front() == ' ') {
        s.remove_prefix(1);
    }
    while (!s.empty() && s.back() == ' ') {
        s.remove_suffix(1);
    }
    return s;
}

[[nodiscard]] bool hasControlChars(std::string_view s) noexcept
{
    for (const char ch : s) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20u || byte == 0x7Fu) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::uint32_t portalModifierBit(std::string_view token, bool allowPrimary) noexcept
{
    if (iequalsAscii(token, "shift")) {
        return ModShift;
    }
    if (iequalsAscii(token, "ctrl") || iequalsAscii(token, "control")
        || (allowPrimary && iequalsAscii(token, "primary"))) {
        return ModCtrl;
    }
    if (iequalsAscii(token, "alt") || iequalsAscii(token, "mod1")) {
        return ModAlt;
    }
    if (iequalsAscii(token, "super") || iequalsAscii(token, "meta") || iequalsAscii(token, "logo")
        || iequalsAscii(token, "mod4")) {
        return ModSuper;
    }
    return ModNone;
}

[[nodiscard]] bool isModifierOrLockKeysym(std::uint32_t sym) noexcept
{
    switch (sym) {
    case XKB_KEY_Shift_L:
    case XKB_KEY_Shift_R:
    case XKB_KEY_Control_L:
    case XKB_KEY_Control_R:
    case XKB_KEY_Caps_Lock:
    case XKB_KEY_Shift_Lock:
    case XKB_KEY_Meta_L:
    case XKB_KEY_Meta_R:
    case XKB_KEY_Alt_L:
    case XKB_KEY_Alt_R:
    case XKB_KEY_Super_L:
    case XKB_KEY_Super_R:
    case XKB_KEY_Hyper_L:
    case XKB_KEY_Hyper_R:
    case XKB_KEY_Num_Lock:
    case XKB_KEY_Scroll_Lock:
    case XKB_KEY_Mode_switch:
    case XKB_KEY_ISO_Level3_Shift:
    case XKB_KEY_ISO_Level3_Latch:
    case XKB_KEY_ISO_Level3_Lock:
    case XKB_KEY_ISO_Level5_Shift:
    case XKB_KEY_ISO_Level5_Latch:
    case XKB_KEY_ISO_Level5_Lock:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] bool isAllowedWithoutNonShiftModifier(std::uint32_t sym) noexcept
{
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F35) {
        return true;
    }
    if (sym >= 0x1008FF00u && sym <= 0x1008FFFFu) {
        return true;
    }
    return sym == XKB_KEY_Print || sym == XKB_KEY_Pause;
}

[[nodiscard]] std::uint32_t parsePortalKeysym(std::string_view keyToken) noexcept
{
    if (keyToken.empty() || keyToken.size() >= 64) {
        return 0;
    }
    if (portalModifierBit(keyToken, /*allowPrimary=*/true) != ModNone) {
        return 0;
    }

    char buf[64]{};
    std::memcpy(buf, keyToken.data(), keyToken.size());
    buf[keyToken.size()] = '\0';

    xkb_keysym_t sym = xkb_keysym_from_name(buf, XKB_KEYSYM_NO_FLAGS);
    if (sym == XKB_KEY_NoSymbol) {
        sym = xkb_keysym_from_name(buf, XKB_KEYSYM_CASE_INSENSITIVE);
    }
    if (sym == XKB_KEY_NoSymbol) {
        if (iequalsAscii(keyToken, "enter")) {
            sym = XKB_KEY_Return;
        } else if (iequalsAscii(keyToken, "esc")) {
            sym = XKB_KEY_Escape;
        } else if (iequalsAscii(keyToken, "space")) {
            sym = XKB_KEY_space;
        } else if (iequalsAscii(keyToken, "tab")) {
            sym = XKB_KEY_Tab;
        } else if (iequalsAscii(keyToken, "backspace")) {
            sym = XKB_KEY_BackSpace;
        } else if (iequalsAscii(keyToken, "del")) {
            sym = XKB_KEY_Delete;
        } else if (iequalsAscii(keyToken, "ins")) {
            sym = XKB_KEY_Insert;
        } else if (iequalsAscii(keyToken, "pageup") || iequalsAscii(keyToken, "pgup")) {
            sym = XKB_KEY_Page_Up;
        } else if (iequalsAscii(keyToken, "pagedown") || iequalsAscii(keyToken, "pgdn")) {
            sym = XKB_KEY_Page_Down;
        } else {
            return 0;
        }
    }
    if (sym == XKB_KEY_NoSymbol || sym == XKB_KEY_VoidSymbol || sym == 0) {
        return 0;
    }
    const std::uint32_t lower = static_cast<std::uint32_t>(xkb_keysym_to_lower(sym));
    if (lower == 0 || isModifierOrLockKeysym(lower)) {
        return 0;
    }
    return lower;
}

} // namespace

bool isValidGlobalShortcutSessionId(std::string_view sessionId) noexcept
{
    if (sessionId.empty() || sessionId.size() > GlobalShortcutLimits::kMaxSessionIdLen) {
        return false;
    }
    for (const char ch : sessionId) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20u || byte >= 0x7Fu) {
            return false;
        }
    }
    return true;
}

bool isValidGlobalShortcutAppId(std::string_view appId) noexcept
{
    return appId.size() <= GlobalShortcutLimits::kMaxAppIdLen && !hasControlChars(appId);
}

bool isValidGlobalShortcutId(std::string_view shortcutId) noexcept
{
    if (shortcutId.empty() || shortcutId.size() > GlobalShortcutLimits::kMaxShortcutIdLen
        || hasControlChars(shortcutId)) {
        return false;
    }
    for (const char ch : shortcutId) {
        if (static_cast<unsigned char>(ch) > 0x20u) {
            return true;
        }
    }
    return false;
}

bool isValidGlobalShortcutDescription(std::string_view description) noexcept
{
    return description.size() <= GlobalShortcutLimits::kMaxDescriptionLen && !hasControlChars(description);
}

bool isValidGlobalShortcutTriggerText(std::string_view trigger) noexcept
{
    return trigger.size() <= GlobalShortcutLimits::kMaxTriggerLen && !hasControlChars(trigger);
}

bool parsePortalShortcutTrigger(std::string_view spec, std::uint32_t& outMods, std::uint32_t& outKeysym) noexcept
{
    outMods = ModNone;
    outKeysym = 0;

    if (spec.empty() || spec.size() > GlobalShortcutLimits::kMaxTriggerLen) {
        return false;
    }
    for (const char ch : spec) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20u || byte >= 0x7Fu) {
            return false;
        }
    }

    const std::string_view trimmed = trimSpaces(spec);
    if (trimmed.empty()) {
        return false;
    }

    std::uint32_t mods = ModNone;
    std::string_view keyToken;

    if (trimmed.front() == '<') {
        // GTK accelerator syntax: "<Control><Alt>p", "<Primary><Shift>F1".
        if (trimmed.find('+') != std::string_view::npos) {
            return false;
        }
        std::string_view rest = trimmed;
        while (!rest.empty() && rest.front() == '<') {
            const std::size_t close = rest.find('>');
            if (close == std::string_view::npos || close <= 1) {
                return false;
            }
            const std::string_view tok = rest.substr(1, close - 1);
            if (tok.find('<') != std::string_view::npos || tok.find(' ') != std::string_view::npos) {
                return false;
            }
            const std::uint32_t bit = portalModifierBit(tok, /*allowPrimary=*/true);
            if (bit == ModNone || (mods & bit) != 0) {
                return false;
            }
            mods |= bit;
            rest.remove_prefix(close + 1);
        }
        if (rest.empty() || rest.find('<') != std::string_view::npos || rest.find('>') != std::string_view::npos
            || rest.find(' ') != std::string_view::npos) {
            return false;
        }
        keyToken = rest;
    } else {
        // XDG Shortcuts Specification syntax: "CTRL+ALT+p", "LOGO+SHIFT+F1", "ALT+space".
        if (trimmed.find('<') != std::string_view::npos || trimmed.find('>') != std::string_view::npos) {
            return false;
        }
        std::size_t pos = 0;
        while (pos < trimmed.size()) {
            const std::size_t plus = trimmed.find('+', pos);
            if (plus != std::string_view::npos) {
                const std::string_view tok = trimSpaces(trimmed.substr(pos, plus - pos));
                if (tok.empty()) {
                    return false;
                }
                const std::uint32_t bit = portalModifierBit(tok, /*allowPrimary=*/false);
                if (bit == ModNone || (mods & bit) != 0) {
                    return false;
                }
                mods |= bit;
                pos = plus + 1;
                if (pos == trimmed.size()) {
                    return false;
                }
            } else {
                keyToken = trimSpaces(trimmed.substr(pos));
                if (keyToken.empty() || keyToken.find(' ') != std::string_view::npos) {
                    return false;
                }
                break;
            }
        }
    }

    const std::uint32_t sym = parsePortalKeysym(keyToken);
    if (sym == 0) {
        return false;
    }

    const bool hasNonShiftMod = (mods & (ModCtrl | ModAlt | ModSuper)) != 0;
    if (!hasNonShiftMod && !isAllowedWithoutNonShiftModifier(sym)) {
        return false;
    }

    outMods = mods;
    outKeysym = sym;
    return true;
}

std::string formatPortalShortcutTrigger(std::uint32_t mods, std::uint32_t keysym)
{
    if (keysym == 0) {
        return {};
    }

    std::string out;
    auto appendMod = [&](std::uint32_t bit, std::string_view name) {
        if ((mods & bit) != 0) {
            if (!out.empty()) {
                out.push_back('+');
            }
            out.append(name.data(), name.size());
        }
    };
    appendMod(ModSuper, "Super");
    appendMod(ModCtrl, "Ctrl");
    appendMod(ModAlt, "Alt");
    appendMod(ModShift, "Shift");

    std::string keyName;
    if (keysym >= XKB_KEY_a && keysym <= XKB_KEY_z) {
        keyName.push_back(static_cast<char>('A' + (keysym - XKB_KEY_a)));
    } else if (keysym == XKB_KEY_space) {
        keyName = "Space";
    } else {
        char buf[64]{};
        const int len = xkb_keysym_get_name(static_cast<xkb_keysym_t>(keysym), buf, sizeof(buf));
        if (len > 0 && static_cast<std::size_t>(len) < sizeof(buf)) {
            keyName.assign(buf, static_cast<std::size_t>(len));
        } else {
            return {};
        }
    }

    if (!out.empty()) {
        out.push_back('+');
    }
    out.append(keyName);
    return out;
}

GlobalShortcutRegistry::Session* GlobalShortcutRegistry::findSession(std::string_view sessionId) noexcept
{
    for (Session& session : m_sessions) {
        if (session.sessionId == sessionId) {
            return &session;
        }
    }
    return nullptr;
}

const GlobalShortcutRegistry::Session* GlobalShortcutRegistry::findSession(std::string_view sessionId) const noexcept
{
    for (const Session& session : m_sessions) {
        if (session.sessionId == sessionId) {
            return &session;
        }
    }
    return nullptr;
}

bool GlobalShortcutRegistry::hasTriggerConflict(std::uint32_t mods, std::uint32_t keysym,
                                                std::string_view ignoreSessionId) const noexcept
{
    if (keysym == 0) {
        return true;
    }
    if (m_conflictChecker && m_conflictChecker(m_conflictCheckerUserData, mods, keysym)) {
        return true;
    }
    for (const Session& session : m_sessions) {
        if (!ignoreSessionId.empty() && session.sessionId == ignoreSessionId) {
            continue;
        }
        for (const GlobalShortcutEntry& entry : session.shortcuts) {
            if (entry.bound && entry.mods == mods && entry.keysym == keysym) {
                return true;
            }
        }
    }
    return false;
}

void GlobalShortcutRegistry::notifyDeactivated(const std::vector<HeldShortcut>& released, std::uint64_t timestampMs)
{
    for (const HeldShortcut& item : released) {
        if (!m_observer.onDeactivated) {
            break;
        }
        m_observer.onDeactivated(m_observer.userData, item.sessionId, item.shortcutId, timestampMs);
    }
}

std::vector<GlobalShortcutRegistry::HeldShortcut> GlobalShortcutRegistry::extractSessionHeld(std::string_view sessionId)
{
    std::vector<HeldShortcut> released;
    for (auto it = m_held.begin(); it != m_held.end();) {
        if (it->sessionId == sessionId) {
            released.push_back(std::move(*it));
            it = m_held.erase(it);
        } else {
            ++it;
        }
    }
    return released;
}

bool GlobalShortcutRegistry::createSession(std::string_view sessionId, std::string_view appId)
{
    if (!isValidGlobalShortcutSessionId(sessionId) || !isValidGlobalShortcutAppId(appId)) {
        return false;
    }
    if (findSession(sessionId) != nullptr || m_sessions.size() >= GlobalShortcutLimits::kMaxSessions) {
        return false;
    }
    Session session;
    session.sessionId.assign(sessionId.data(), sessionId.size());
    session.appId.assign(appId.data(), appId.size());
    m_sessions.push_back(std::move(session));
    return true;
}

bool GlobalShortcutRegistry::closeSession(std::string_view sessionId, std::uint64_t timestampMs)
{
    auto it = std::find_if(m_sessions.begin(), m_sessions.end(), [sessionId](const Session& s) {
        return s.sessionId == sessionId;
    });
    if (it == m_sessions.end()) {
        return false;
    }
    const std::string sessionIdCopy = it->sessionId;
    m_sessions.erase(it);
    const std::vector<HeldShortcut> released = extractSessionHeld(sessionIdCopy);
    notifyDeactivated(released, timestampMs);
    return true;
}

bool GlobalShortcutRegistry::hasSession(std::string_view sessionId) const noexcept
{
    return findSession(sessionId) != nullptr;
}

bool GlobalShortcutRegistry::bindShortcuts(std::string_view sessionId,
                                           const std::vector<GlobalShortcutRequest>& requests,
                                           std::uint64_t timestampMs, std::vector<GlobalShortcutEntry>* outBound)
{
    if (findSession(sessionId) == nullptr || requests.size() > GlobalShortcutLimits::kMaxShortcutsPerSession) {
        return false;
    }

    // Validate all request entries atomically before modifying session state.
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const GlobalShortcutRequest& req = requests[i];
        if (!isValidGlobalShortcutId(req.id) || !isValidGlobalShortcutDescription(req.description)
            || !isValidGlobalShortcutTriggerText(req.preferredTrigger)) {
            return false;
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (requests[j].id == req.id) {
                return false;
            }
        }
    }

    const std::string sessionIdCopy(sessionId);

    std::vector<GlobalShortcutEntry> nextEntries;
    nextEntries.reserve(requests.size());
    for (const GlobalShortcutRequest& req : requests) {
        GlobalShortcutEntry entry;
        entry.id = req.id;
        entry.description = req.description;
        entry.preferredTrigger = req.preferredTrigger;

        if (!req.preferredTrigger.empty()) {
            std::uint32_t mods = ModNone;
            std::uint32_t sym = 0;
            if (parsePortalShortcutTrigger(req.preferredTrigger, mods, sym)) {
                bool conflict = hasTriggerConflict(mods, sym, sessionIdCopy);
                if (!conflict) {
                    for (const GlobalShortcutEntry& existing : nextEntries) {
                        if (existing.bound && existing.mods == mods && existing.keysym == sym) {
                            conflict = true;
                            break;
                        }
                    }
                }
                if (!conflict) {
                    const std::string formatted = formatPortalShortcutTrigger(mods, sym);
                    if (!formatted.empty()) {
                        entry.mods = mods;
                        entry.keysym = sym;
                        entry.triggerDescription = formatted;
                        entry.bound = true;
                    }
                }
            }
        }
        nextEntries.push_back(std::move(entry));
    }

    // Extract held shortcuts and commit the replacement table before firing callbacks.
    const std::vector<HeldShortcut> released = extractSessionHeld(sessionIdCopy);
    Session* const session = findSession(sessionIdCopy);
    if (!session) {
        return false;
    }
    session->shortcuts = std::move(nextEntries);

    const std::vector<GlobalShortcutEntry> snapshot = session->shortcuts;
    if (outBound) {
        *outBound = snapshot;
    }
    notifyDeactivated(released, timestampMs);
    if (m_observer.onShortcutsChanged) {
        m_observer.onShortcutsChanged(m_observer.userData, sessionIdCopy, snapshot);
    }
    return true;
}

bool GlobalShortcutRegistry::listShortcuts(std::string_view sessionId,
                                           std::vector<GlobalShortcutEntry>& outShortcuts) const
{
    const Session* const session = findSession(sessionId);
    if (!session) {
        outShortcuts.clear();
        return false;
    }
    outShortcuts = session->shortcuts;
    return true;
}

std::vector<GlobalShortcutSessionInfo> GlobalShortcutRegistry::sessions() const
{
    std::vector<GlobalShortcutSessionInfo> result;
    result.reserve(m_sessions.size());
    for (const Session& session : m_sessions) {
        GlobalShortcutSessionInfo info;
        info.sessionId = session.sessionId;
        info.appId = session.appId;
        info.shortcutCount = session.shortcuts.size();
        for (const GlobalShortcutEntry& entry : session.shortcuts) {
            if (entry.bound) {
                ++info.boundCount;
            }
        }
        result.push_back(std::move(info));
    }
    return result;
}

void GlobalShortcutRegistry::clearAll(std::uint64_t timestampMs)
{
    std::vector<HeldShortcut> released = std::move(m_held);
    m_held.clear();
    m_sessions.clear();
    notifyDeactivated(released, timestampMs);
}

void GlobalShortcutRegistry::deactivateAllHeld(std::uint64_t timestampMs)
{
    if (m_held.empty()) {
        return;
    }
    std::vector<HeldShortcut> released = std::move(m_held);
    m_held.clear();
    notifyDeactivated(released, timestampMs);
}

void GlobalShortcutRegistry::reconcileCompositorConflicts(std::uint64_t timestampMs)
{
    if (!m_conflictChecker || m_sessions.empty()) {
        return;
    }

    std::vector<HeldShortcut> released;
    std::vector<std::pair<std::string, std::vector<GlobalShortcutEntry>>> changedSessions;

    for (Session& session : m_sessions) {
        bool sessionChanged = false;
        for (GlobalShortcutEntry& entry : session.shortcuts) {
            if (!entry.bound) {
                continue;
            }
            if (m_conflictChecker(m_conflictCheckerUserData, entry.mods, entry.keysym)) {
                entry.bound = false;
                entry.mods = ModNone;
                entry.keysym = 0;
                entry.triggerDescription.clear();
                sessionChanged = true;

                for (auto it = m_held.begin(); it != m_held.end();) {
                    if (it->sessionId == session.sessionId && it->shortcutId == entry.id) {
                        released.push_back(std::move(*it));
                        it = m_held.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
        if (sessionChanged) {
            changedSessions.emplace_back(session.sessionId, session.shortcuts);
        }
    }

    notifyDeactivated(released, timestampMs);
    for (const auto& [sid, entries] : changedSessions) {
        if (!m_observer.onShortcutsChanged) {
            break;
        }
        m_observer.onShortcutsChanged(m_observer.userData, sid, entries);
    }
}

bool GlobalShortcutRegistry::canHandleKeyPress(std::uint32_t evdevKeycode, std::uint32_t activeMods,
                                               std::uint32_t baseSym, std::uint32_t stateSym) const noexcept
{
    if (baseSym == 0 && stateSym == 0) {
        return false;
    }
    for (const HeldShortcut& h : m_held) {
        if (h.evdevKeycode == evdevKeycode) {
            return false;
        }
    }
    if (m_held.size() >= GlobalShortcutLimits::kMaxActiveHeld) {
        return false;
    }
    for (const Session& session : m_sessions) {
        for (const GlobalShortcutEntry& entry : session.shortcuts) {
            if (!entry.bound || entry.keysym == 0 || entry.mods != activeMods) {
                continue;
            }
            if (entry.keysym == baseSym || entry.keysym == stateSym) {
                return true;
            }
        }
    }
    return false;
}

bool GlobalShortcutRegistry::handleKeyPress(std::uint32_t evdevKeycode, std::uint32_t activeMods, std::uint32_t baseSym,
                                            std::uint32_t stateSym, std::uint64_t timestampMs)
{
    if (baseSym == 0 && stateSym == 0) {
        return false;
    }
    for (const HeldShortcut& h : m_held) {
        if (h.evdevKeycode == evdevKeycode) {
            return false;
        }
    }
    if (m_held.size() >= GlobalShortcutLimits::kMaxActiveHeld) {
        return false;
    }

    for (const Session& session : m_sessions) {
        for (const GlobalShortcutEntry& entry : session.shortcuts) {
            if (!entry.bound || entry.keysym == 0 || entry.mods != activeMods) {
                continue;
            }
            if (entry.keysym != baseSym && entry.keysym != stateSym) {
                continue;
            }

            std::string sessionIdCopy = session.sessionId;
            std::string shortcutIdCopy = entry.id;
            m_held.push_back(HeldShortcut{evdevKeycode, sessionIdCopy, shortcutIdCopy});
            if (m_observer.onActivated) {
                m_observer.onActivated(m_observer.userData, sessionIdCopy, shortcutIdCopy, timestampMs);
            }
            return true;
        }
    }
    return false;
}

bool GlobalShortcutRegistry::handleKeyRelease(std::uint32_t evdevKeycode, std::uint64_t timestampMs)
{
    std::vector<HeldShortcut> released;
    for (auto it = m_held.begin(); it != m_held.end();) {
        if (it->evdevKeycode == evdevKeycode) {
            released.push_back(std::move(*it));
            it = m_held.erase(it);
        } else {
            ++it;
        }
    }
    if (released.empty()) {
        return false;
    }
    notifyDeactivated(released, timestampMs);
    return true;
}

} // namespace Phosphor
