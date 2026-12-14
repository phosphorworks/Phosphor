// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Input.h>

#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

extern char** environ;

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

std::string_view trimAscii(std::string_view s) noexcept
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

std::vector<pid_t>& spawnedChildPids()
{
    static std::vector<pid_t> pids;
    return pids;
}

[[nodiscard]] int createSealedKeymapFd(const char* data, std::size_t size) noexcept
{
    if (!data || size == 0) {
        return -1;
    }
    int fd = ::memfd_create("phosphor-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        char tmpl[] = "/tmp/phosphor-keymap-XXXXXX";
        fd = ::mkostemp(tmpl, O_CLOEXEC);
        if (fd < 0) {
            return -1;
        }
        ::unlink(tmpl);
    }

    std::size_t written = 0;
    while (written < size) {
        const ssize_t rc = ::write(fd, data + written, size - written);
        if (rc <= 0) {
            if (rc < 0 && errno == EINTR) {
                continue;
            }
            ::close(fd);
            return -1;
        }
        written += static_cast<std::size_t>(rc);
    }

    if (::lseek(fd, 0, SEEK_SET) < 0) {
        ::close(fd);
        return -1;
    }
    (void)::fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    return fd;
}

[[nodiscard]] std::uint32_t normalizeBindKeysym(std::uint32_t sym) noexcept
{
    return static_cast<std::uint32_t>(xkb_keysym_to_lower(static_cast<xkb_keysym_t>(sym)));
}

} // namespace

XkbKeymapState::~XkbKeymapState()
{
    shutdown();
}

void XkbKeymapState::closeKeymapFd() noexcept
{
    if (m_keymapFd >= 0) {
        ::close(m_keymapFd);
        m_keymapFd = -1;
    }
    m_keymapSize = 0;
}

void XkbKeymapState::shutdown()
{
    closeKeymapFd();
    if (m_state) {
        xkb_state_unref(m_state);
        m_state = nullptr;
    }
    if (m_keymap) {
        xkb_keymap_unref(m_keymap);
        m_keymap = nullptr;
    }
    if (m_context) {
        xkb_context_unref(m_context);
        m_context = nullptr;
    }
    m_shiftIdx = 0xFFFFFFFFu;
    m_ctrlIdx = 0xFFFFFFFFu;
    m_altIdx = 0xFFFFFFFFu;
    m_superIdx = 0xFFFFFFFFu;
    m_wireState = XkbModifierWireState{};
}

bool XkbKeymapState::init(const KeyboardConfig& config)
{
    if (!m_context) {
        m_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!m_context) {
            return false;
        }
    }

    xkb_rule_names names{};
    names.rules = config.rules.empty() ? nullptr : config.rules.c_str();
    names.model = config.model.empty() ? nullptr : config.model.c_str();
    names.layout = config.layout.empty() ? nullptr : config.layout.c_str();
    names.variant = config.variant.empty() ? nullptr : config.variant.c_str();
    names.options = config.options.empty() ? nullptr : config.options.c_str();

    xkb_keymap* keymap = xkb_keymap_new_from_names(m_context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) {
        // Fall back to system default keymap if user layout config is invalid.
        keymap = xkb_keymap_new_from_names(m_context, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (!keymap) {
            return false;
        }
    }
    return installKeymap(keymap);
}

bool XkbKeymapState::setKeymapFromString(std::string_view keymapText)
{
    if (keymapText.empty()) {
        return false;
    }
    if (!m_context) {
        m_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!m_context) {
            return false;
        }
    }
    // Strip trailing NUL bytes when passing buffer to xkb_keymap_new_from_buffer.
    std::size_t len = keymapText.size();
    while (len > 0 && keymapText[len - 1] == '\0') {
        --len;
    }
    if (len == 0) {
        return false;
    }
    xkb_keymap* keymap = xkb_keymap_new_from_buffer(m_context, keymapText.data(), len, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                    XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) {
        return false;
    }
    return installKeymap(keymap);
}

bool XkbKeymapState::installKeymap(xkb_keymap* keymap)
{
    if (!keymap) {
        return false;
    }
    xkb_state* newState = xkb_state_new(keymap);
    if (!newState) {
        xkb_keymap_unref(keymap);
        return false;
    }

    char* str = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!str) {
        xkb_state_unref(newState);
        xkb_keymap_unref(keymap);
        return false;
    }
    const std::size_t byteSize = std::strlen(str) + 1; // Include NUL terminator per Wayland spec.
    const int fd = createSealedKeymapFd(str, byteSize);
    std::free(str);
    if (fd < 0) {
        xkb_state_unref(newState);
        xkb_keymap_unref(keymap);
        return false;
    }

    closeKeymapFd();
    if (m_state) {
        xkb_state_unref(m_state);
    }
    if (m_keymap) {
        xkb_keymap_unref(m_keymap);
    }
    m_keymap = keymap;
    m_state = newState;
    m_keymapFd = fd;
    m_keymapSize = static_cast<std::uint32_t>(byteSize);
    refreshModifierIndices();
    (void)refreshWireState();
    return true;
}

void XkbKeymapState::refreshModifierIndices() noexcept
{
    if (!m_keymap) {
        return;
    }
    m_shiftIdx = xkb_keymap_mod_get_index(m_keymap, XKB_MOD_NAME_SHIFT);
    m_ctrlIdx = xkb_keymap_mod_get_index(m_keymap, XKB_MOD_NAME_CTRL);
    m_altIdx = xkb_keymap_mod_get_index(m_keymap, XKB_MOD_NAME_ALT);
    m_superIdx = xkb_keymap_mod_get_index(m_keymap, XKB_MOD_NAME_LOGO);
}

bool XkbKeymapState::refreshWireState() noexcept
{
    if (!m_state) {
        return false;
    }
    const XkbModifierWireState next{
        xkb_state_serialize_mods(m_state, XKB_STATE_MODS_DEPRESSED),
        xkb_state_serialize_mods(m_state, XKB_STATE_MODS_LATCHED),
        xkb_state_serialize_mods(m_state, XKB_STATE_MODS_LOCKED),
        xkb_state_serialize_layout(m_state, XKB_STATE_LAYOUT_EFFECTIVE),
    };
    const bool changed = !(next == m_wireState);
    m_wireState = next;
    return changed;
}

bool XkbKeymapState::updateKey(std::uint32_t evdevKeycode, bool pressed) noexcept
{
    if (!m_state) {
        return false;
    }
    const xkb_keycode_t xkbCode = evdevKeycode + 8u;
    (void)xkb_state_update_key(m_state, xkbCode, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    return refreshWireState();
}

bool XkbKeymapState::updateMask(std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked,
                                std::uint32_t group) noexcept
{
    if (!m_state) {
        return false;
    }
    (void)xkb_state_update_mask(m_state, depressed, latched, locked, 0, 0, group);
    return refreshWireState();
}

std::uint32_t XkbKeymapState::activeModifiers() const noexcept
{
    if (!m_state) {
        return ModNone;
    }
    std::uint32_t mods = ModNone;
    const auto active = [&](std::uint32_t idx) noexcept {
        return idx != XKB_MOD_INVALID && xkb_state_mod_index_is_active(m_state, idx, XKB_STATE_MODS_EFFECTIVE) > 0;
    };
    if (active(m_shiftIdx)) {
        mods |= ModShift;
    }
    if (active(m_ctrlIdx)) {
        mods |= ModCtrl;
    }
    if (active(m_altIdx)) {
        mods |= ModAlt;
    }
    if (active(m_superIdx)) {
        mods |= ModSuper;
    }
    return mods;
}

void XkbKeymapState::lookupMatchKeysyms(std::uint32_t evdevKeycode, std::uint32_t& outBaseSym,
                                        std::uint32_t& outStateSym) const noexcept
{
    outBaseSym = 0;
    outStateSym = 0;
    if (!m_keymap || !m_state) {
        return;
    }
    const xkb_keycode_t xkbCode = evdevKeycode + 8u;
    outStateSym = normalizeBindKeysym(static_cast<std::uint32_t>(xkb_state_key_get_one_sym(m_state, xkbCode)));
    const xkb_layout_index_t layout = xkb_state_key_get_layout(m_state, xkbCode);
    const xkb_keysym_t* syms = nullptr;
    const int nsyms = xkb_keymap_key_get_syms_by_level(m_keymap, xkbCode, layout, 0, &syms);
    if (nsyms > 0 && syms) {
        outBaseSym = normalizeBindKeysym(static_cast<std::uint32_t>(syms[0]));
    } else {
        outBaseSym = outStateSym;
    }
}

std::size_t XkbKeymapState::lookupKeyUtf8(std::uint32_t evdevKeycode, std::uint32_t& outKeysym, char* buf,
                                          std::size_t bufSize) const noexcept
{
    outKeysym = 0;
    if (buf && bufSize > 0) {
        buf[0] = '\0';
    }
    if (!m_state) {
        return 0;
    }
    const xkb_keycode_t xkbCode = evdevKeycode + 8u;
    outKeysym = static_cast<std::uint32_t>(xkb_state_key_get_one_sym(m_state, xkbCode));
    if (!buf || bufSize == 0) {
        return 0;
    }
    const int n = xkb_state_key_get_utf8(m_state, xkbCode, buf, bufSize);
    if (n <= 0) {
        buf[0] = '\0';
        return 0;
    }
    const std::size_t written = std::min<std::size_t>(static_cast<std::size_t>(n), bufSize - 1);
    buf[written] = '\0';
    return written;
}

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
        } else {
            return false;
        }
    }
    outKeysym = normalizeBindKeysym(static_cast<std::uint32_t>(sym));
    return outKeysym != 0;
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

InputManager::InputManager()
{
    m_pressedKeys.reserve(MaxPressedKeys);
    m_suppressedKeys.reserve(MaxSuppressedKeys);
    m_pressedButtons.reserve(MaxPressedButtons);
    m_binds.reserve(64);
}

bool InputManager::init(const KeyboardConfig& config)
{
    m_keyboardConfig = config;
    if (m_keyboardConfig.repeatRate < 0) {
        m_keyboardConfig.repeatRate = 0;
    }
    if (m_keyboardConfig.repeatDelayMs < 0) {
        m_keyboardConfig.repeatDelayMs = 0;
    }
    return m_keymap.init(m_keyboardConfig);
}

void InputManager::shutdown()
{
    reapSpawnedChildren();
    m_keymap.shutdown();
    m_pointerX = 0.0;
    m_pointerY = 0.0;
    m_pointerFocus = SurfaceId{};
    m_keyboardFocus = SurfaceId{};
    m_activeView = ViewId{};
    m_cursorState = PointerCursorState{};
    m_pressedKeys.clear();
    m_suppressedKeys.clear();
    m_pressedButtons.clear();
}

bool InputManager::setKeyboardConfig(const KeyboardConfig& config)
{
    KeyboardConfig sanitized = config;
    if (sanitized.repeatRate < 0) {
        sanitized.repeatRate = 0;
    }
    if (sanitized.repeatDelayMs < 0) {
        sanitized.repeatDelayMs = 0;
    }
    if (!m_keymap.init(sanitized)) {
        return false;
    }
    m_keyboardConfig = std::move(sanitized);
    return true;
}

void InputManager::setKeyboardRepeat(std::int32_t rate, std::int32_t delayMs) noexcept
{
    m_keyboardConfig.repeatRate = std::max<std::int32_t>(0, rate);
    m_keyboardConfig.repeatDelayMs = std::max<std::int32_t>(0, delayMs);
}

bool InputManager::isKeySuppressed(std::uint32_t keycode) const noexcept
{
    return std::find(m_suppressedKeys.begin(), m_suppressedKeys.end(), keycode) != m_suppressedKeys.end();
}

bool InputManager::trackKeyState(std::uint32_t keycode, bool pressed)
{
    auto it = std::find(m_pressedKeys.begin(), m_pressedKeys.end(), keycode);
    if (pressed) {
        if (it != m_pressedKeys.end() || m_pressedKeys.size() >= MaxPressedKeys) {
            return false;
        }
        m_pressedKeys.push_back(keycode);
        return true;
    }
    if (it == m_pressedKeys.end()) {
        return false;
    }
    m_pressedKeys.erase(it);
    return true;
}

bool InputManager::trackButtonState(std::uint32_t button, bool pressed)
{
    auto it = std::find(m_pressedButtons.begin(), m_pressedButtons.end(), button);
    if (pressed) {
        if (it != m_pressedButtons.end() || m_pressedButtons.size() >= MaxPressedButtons) {
            return false;
        }
        m_pressedButtons.push_back(button);
        return true;
    }
    if (it == m_pressedButtons.end()) {
        return false;
    }
    m_pressedButtons.erase(it);
    return true;
}

void InputManager::registerShortcutBind(std::string id, std::uint32_t mods, std::uint32_t keysym)
{
    if (id.empty()) {
        return;
    }
    const std::uint32_t normSym = normalizeBindKeysym(keysym);
    if (normSym == 0) {
        unregisterShortcutBind(id);
        return;
    }
    for (auto& b : m_binds) {
        if (b.isShortcut && b.id == id) {
            b.mods = mods;
            b.keysym = normSym;
            return;
        }
    }
    Keybind entry{};
    entry.id = std::move(id);
    entry.mods = mods;
    entry.keysym = normSym;
    entry.isShortcut = true;
    m_binds.push_back(std::move(entry));
}

void InputManager::unregisterShortcutBind(std::string_view id)
{
    m_binds.erase(std::remove_if(m_binds.begin(), m_binds.end(),
                                 [id](const Keybind& b) {
                                     return b.isShortcut && b.id == id;
                                 }),
                  m_binds.end());
}

void InputManager::addUserCommandBind(std::string id, std::uint32_t mods, std::uint32_t keysym,
                                      std::vector<std::string> command)
{
    const std::uint32_t normSym = normalizeBindKeysym(keysym);
    if (normSym == 0 || command.empty() || command[0].empty()) {
        return;
    }
    Keybind entry{};
    entry.id = std::move(id);
    entry.mods = mods;
    entry.keysym = normSym;
    entry.command = std::move(command);
    entry.isShortcut = false;
    m_binds.push_back(std::move(entry));
}

void InputManager::clearUserCommandBinds()
{
    m_binds.erase(std::remove_if(m_binds.begin(), m_binds.end(),
                                 [](const Keybind& b) {
                                     return !b.isShortcut;
                                 }),
                  m_binds.end());
}

bool InputManager::interceptKey(std::uint32_t evdevKeycode, bool pressed, bool shortcutsInhibited)
{
    if (!pressed) {
        auto it = std::find(m_suppressedKeys.begin(), m_suppressedKeys.end(), evdevKeycode);
        if (it != m_suppressedKeys.end()) {
            m_suppressedKeys.erase(it);
            return true;
        }
        return false;
    }

    if (shortcutsInhibited || m_binds.empty()) {
        return false;
    }

    const std::uint32_t activeMods = m_keymap.activeModifiers();
    std::uint32_t baseSym = 0;
    std::uint32_t stateSym = 0;
    m_keymap.lookupMatchKeysyms(evdevKeycode, baseSym, stateSym);
    if (baseSym == 0 && stateSym == 0) {
        return false;
    }

    for (std::size_t i = 0; i < m_binds.size(); ++i) {
        const Keybind& b = m_binds[i];
        if (b.keysym == 0 || b.mods != activeMods) {
            continue;
        }
        if (b.keysym != baseSym && b.keysym != stateSym) {
            continue;
        }

        if (std::find(m_suppressedKeys.begin(), m_suppressedKeys.end(), evdevKeycode) == m_suppressedKeys.end()
            && m_suppressedKeys.size() < MaxSuppressedKeys) {
            m_suppressedKeys.push_back(evdevKeycode);
        }
        if (b.isShortcut) {
            if (m_shortcutCb) {
                if (b.id.size() < 128) {
                    char idBuf[128];
                    std::memcpy(idBuf, b.id.data(), b.id.size());
                    m_shortcutCb(m_shortcutUserData, std::string_view(idBuf, b.id.size()));
                } else {
                    const std::string triggeredId = b.id;
                    m_shortcutCb(m_shortcutUserData, triggeredId);
                }
            }
        } else {
            const std::vector<std::string> cmd = b.command;
            if (m_commandRunner) {
                m_commandRunner(m_commandRunnerUserData, cmd);
            } else {
                (void)spawnDetachedCommand(cmd);
            }
        }
        return true;
    }

    return false;
}

void InputManager::reapSpawnedChildren() noexcept
{
    auto& pids = spawnedChildPids();
    for (auto it = pids.begin(); it != pids.end();) {
        const pid_t wr = ::waitpid(*it, nullptr, WNOHANG);
        if (wr > 0 || (wr < 0 && errno == ECHILD)) {
            it = pids.erase(it);
        } else {
            ++it;
        }
    }
}

bool InputManager::spawnDetachedCommand(const std::vector<std::string>& command)
{
    if (command.empty() || command[0].empty()) {
        return false;
    }
    reapSpawnedChildren();

    std::vector<char*> argv;
    argv.reserve(command.size() + 1);
    for (const std::string& arg : command) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    posix_spawnattr_t attr;
    if (::posix_spawnattr_init(&attr) != 0) {
        return false;
    }
    (void)::posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);

    pid_t pid = 0;
    const int rc = ::posix_spawnp(&pid, argv[0], nullptr, &attr, argv.data(), environ);
    (void)::posix_spawnattr_destroy(&attr);
    if (rc == 0 && pid > 0) {
        spawnedChildPids().push_back(pid);
    }
    return rc == 0;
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

std::array<float, 6> computeTabletCalibrationMatrix(const TabletConfig& config) noexcept
{
    if (config.hasCalibrationMatrix) {
        return config.calibrationMatrix;
    }
    int rot = ((config.rotationDegrees % 360) + 360) % 360;
    if (config.leftHanded) {
        rot = (rot + 180) % 360;
    }
    switch (rot) {
    case 90:
        return {0.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f};
    case 180:
        return {-1.0f, 0.0f, 1.0f, 0.0f, -1.0f, 1.0f};
    case 270:
        return {0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f};
    case 0:
    default:
        return {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    }
}

void mapTabletNormalizedToGlobal(const TabletConfig& config, double normX, double normY, const RectI& targetBounds,
                                 double& outGlobalX, double& outGlobalY) noexcept
{
    const double cx = std::isfinite(normX) ? std::clamp(normX, 0.0, 1.0) : 0.0;
    const double cy = std::isfinite(normY) ? std::clamp(normY, 0.0, 1.0) : 0.0;

    // Apply calibration matrix in normalized [0, 1] tablet space.
    std::array<float, 6> m = computeTabletCalibrationMatrix(config);
    for (const float coeff : m) {
        if (!std::isfinite(coeff)) {
            m = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
            break;
        }
    }
    double mx = static_cast<double>(m[0]) * cx + static_cast<double>(m[1]) * cy + static_cast<double>(m[2]);
    double my = static_cast<double>(m[3]) * cx + static_cast<double>(m[4]) * cy + static_cast<double>(m[5]);
    mx = std::isfinite(mx) ? std::clamp(mx, 0.0, 1.0) : 0.0;
    my = std::isfinite(my) ? std::clamp(my, 0.0, 1.0) : 0.0;

    // Map configured tablet active sub-region [regionX, regionX + regionW] onto [0, 1].
    constexpr double kMinRegionSpan = 1e-4;
    const double rx = std::isfinite(config.regionX) ? std::clamp(config.regionX, 0.0, 1.0 - kMinRegionSpan) : 0.0;
    const double ry = std::isfinite(config.regionY) ? std::clamp(config.regionY, 0.0, 1.0 - kMinRegionSpan) : 0.0;
    const double maxW = std::max(kMinRegionSpan, 1.0 - rx);
    const double maxH = std::max(kMinRegionSpan, 1.0 - ry);
    const double rw = std::isfinite(config.regionW) ? std::clamp(config.regionW, kMinRegionSpan, maxW) : maxW;
    const double rh = std::isfinite(config.regionH) ? std::clamp(config.regionH, kMinRegionSpan, maxH) : maxH;

    const double u = std::clamp((mx - rx) / rw, 0.0, 1.0);
    const double v = std::clamp((my - ry) / rh, 0.0, 1.0);

    if (targetBounds.isEmpty()) {
        outGlobalX = u;
        outGlobalY = v;
        return;
    }
    outGlobalX = static_cast<double>(targetBounds.x) + u * static_cast<double>(targetBounds.width);
    outGlobalY = static_cast<double>(targetBounds.y) + v * static_cast<double>(targetBounds.height);
}

void InputManager::setTouchpadConfig(const TouchpadConfig& config) noexcept
{
    m_touchpadConfig = config;
    if (!std::isfinite(m_touchpadConfig.accelSpeed)) {
        m_touchpadConfig.accelSpeed = 0.0;
    } else {
        m_touchpadConfig.accelSpeed = std::clamp(m_touchpadConfig.accelSpeed, -1.0, 1.0);
    }
}

void InputManager::setTabletConfig(const TabletConfig& config)
{
    m_tabletConfig = config;
    m_tabletConfig.regionX = std::isfinite(config.regionX) ? std::clamp(config.regionX, 0.0, 0.999) : 0.0;
    m_tabletConfig.regionY = std::isfinite(config.regionY) ? std::clamp(config.regionY, 0.0, 0.999) : 0.0;
    m_tabletConfig.regionW =
        std::isfinite(config.regionW) ? std::clamp(config.regionW, 1e-4, 1.0 - m_tabletConfig.regionX) : 1.0;
    m_tabletConfig.regionH =
        std::isfinite(config.regionH) ? std::clamp(config.regionH, 1e-4, 1.0 - m_tabletConfig.regionY) : 1.0;
}

} // namespace Phosphor
