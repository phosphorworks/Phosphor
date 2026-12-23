// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Input.h>

#include <core/Compositor.h>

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

[[nodiscard]] std::uint32_t modifierBitForToken(std::string_view tok) noexcept
{
    if (iequalsAscii(tok, "shift")) {
        return ModShift;
    }
    if (iequalsAscii(tok, "ctrl") || iequalsAscii(tok, "control")) {
        return ModCtrl;
    }
    if (iequalsAscii(tok, "alt") || iequalsAscii(tok, "mod1")) {
        return ModAlt;
    }
    if (iequalsAscii(tok, "super") || iequalsAscii(tok, "meta") || iequalsAscii(tok, "logo")
        || iequalsAscii(tok, "mod4")) {
        return ModSuper;
    }
    return ModNone;
}

[[nodiscard]] std::uint32_t modifierBitForKeysym(std::uint32_t sym) noexcept
{
    switch (sym) {
    case XKB_KEY_Super_L:
    case XKB_KEY_Super_R:
    case XKB_KEY_Meta_L:
    case XKB_KEY_Meta_R:
        return ModSuper;
    case XKB_KEY_Alt_L:
    case XKB_KEY_Alt_R:
        return ModAlt;
    case XKB_KEY_Control_L:
    case XKB_KEY_Control_R:
        return ModCtrl;
    case XKB_KEY_Shift_L:
    case XKB_KEY_Shift_R:
        return ModShift;
    default:
        return ModNone;
    }
}

[[nodiscard]] bool isSingleModifierBit(std::uint32_t mods) noexcept
{
    return mods == ModShift || mods == ModCtrl || mods == ModAlt || mods == ModSuper;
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
    m_numLockIdx = 0xFFFFFFFFu;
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

    const std::string effectiveOptions = buildEffectiveXkbOptions(config);
    xkb_rule_names names{};
    names.rules = config.rules.empty() ? nullptr : config.rules.c_str();
    names.model = config.model.empty() ? nullptr : config.model.c_str();
    names.layout = config.layout.empty() ? nullptr : config.layout.c_str();
    names.variant = config.variant.empty() ? nullptr : config.variant.c_str();
    names.options = effectiveOptions.empty() ? nullptr : effectiveOptions.c_str();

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
    m_numLockIdx = xkb_keymap_mod_get_index(m_keymap, XKB_MOD_NAME_NUM);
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

bool XkbKeymapState::setNumLock(bool enabled) noexcept
{
    if (!m_state || m_numLockIdx == XKB_MOD_INVALID || m_numLockIdx >= 32u) {
        return false;
    }
    const std::uint32_t bit = 1u << m_numLockIdx;
    const std::uint32_t nextLocked = enabled ? (m_wireState.locked | bit) : (m_wireState.locked & ~bit);
    if (nextLocked == m_wireState.locked) {
        return false;
    }
    return updateMask(m_wireState.depressed, m_wireState.latched, nextLocked, m_wireState.group);
}

bool XkbKeymapState::setActiveGroup(std::uint32_t group) noexcept
{
    if (!m_state || !m_keymap) {
        return false;
    }
    const std::uint32_t count = layoutCount();
    if (count == 0) {
        return false;
    }
    const std::uint32_t clamped = std::min(group, count - 1u);
    if (clamped == m_wireState.group) {
        return false;
    }
    return updateMask(m_wireState.depressed, m_wireState.latched, m_wireState.locked, clamped);
}

std::uint32_t XkbKeymapState::layoutCount() const noexcept
{
    return m_keymap ? static_cast<std::uint32_t>(xkb_keymap_num_layouts(m_keymap)) : 0u;
}

std::string XkbKeymapState::layoutName(std::uint32_t group) const
{
    if (!m_keymap || group >= layoutCount()) {
        return {};
    }
    const char* const name = xkb_keymap_layout_get_name(m_keymap, static_cast<xkb_layout_index_t>(group));
    return name ? std::string(name) : std::string{};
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

InputManager::InputManager()
{
    m_pressedKeys.reserve(MaxPressedKeys);
    m_suppressedKeys.reserve(MaxSuppressedKeys);
    m_pressedButtons.reserve(MaxPressedButtons);
    m_suppressedButtons.reserve(MaxPressedButtons);
    m_pendingReleaseKeys.reserve(MaxSuppressedKeys);
    m_pendingReleaseButtons.reserve(MaxPressedButtons);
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
    m_suppressedButtons.clear();
    m_pendingReleaseKeys.clear();
    m_pendingReleaseButtons.clear();
    m_pendingModifierTap = PendingModifierTap{};
    m_repeatBind = ActiveRepeatBind{};
    m_activeSubmap.clear();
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

bool InputManager::isButtonSuppressed(std::uint32_t button) const noexcept
{
    return std::find(m_suppressedButtons.begin(), m_suppressedButtons.end(), button) != m_suppressedButtons.end();
}

void InputManager::suppressKey(std::uint32_t keycode)
{
    if (std::find(m_suppressedKeys.begin(), m_suppressedKeys.end(), keycode) == m_suppressedKeys.end()
        && m_suppressedKeys.size() < MaxSuppressedKeys) {
        m_suppressedKeys.push_back(keycode);
    }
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
    insertBind(std::move(entry));
}

void InputManager::insertBind(Keybind entry)
{
    const auto rank = [](const Keybind& bind) noexcept {
        return bind.isShortcut ? 1 : bind.isDefault ? 2 : 0;
    };
    const auto at =
        std::upper_bound(m_binds.begin(), m_binds.end(), rank(entry), [&rank](int value, const Keybind& bind) {
            return value < rank(bind);
        });
    m_binds.insert(at, std::move(entry));
}

void InputManager::unregisterShortcutBind(std::string_view id)
{
    m_binds.erase(std::remove_if(m_binds.begin(), m_binds.end(),
                                 [id](const Keybind& b) {
                                     return b.isShortcut && b.id == id;
                                 }),
                  m_binds.end());
}

void InputManager::setActiveSubmap(std::string submap)
{
    const std::string_view trimmed = trimAscii(submap);
    std::string normalized;
    if (!trimmed.empty() && !iequalsAscii(trimmed, "reset") && !iequalsAscii(trimmed, "default")) {
        normalized.assign(trimmed.data(), trimmed.size());
    }
    if (m_activeSubmap == normalized) {
        return;
    }
    m_activeSubmap = std::move(normalized);
    clearKeybindRepeat();
    m_pendingModifierTap = PendingModifierTap{};
    if (m_submapChangedCb) {
        const std::string copy = m_activeSubmap;
        m_submapChangedCb(m_submapChangedUserData, copy);
    }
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
    entry.trigger = BindTriggerKind::Key;
    entry.mods = mods;
    entry.keysym = normSym;
    entry.command = std::move(command);
    entry.isShortcut = false;
    insertBind(std::move(entry));
}

void InputManager::addUserBind(Keybind entry)
{
    entry.isShortcut = false;
    const std::string_view trimmedSubmap = trimAscii(entry.submap);
    if (!isValidSubmapName(trimmedSubmap)) {
        return;
    }
    entry.submap.assign(trimmedSubmap.data(), trimmedSubmap.size());

    const bool hasCommand = !entry.command.empty() && !entry.command[0].empty();
    const bool hasAction = isValidCompositorAction(entry.action);
    if (!hasAction) {
        entry.action.clear();
    }
    if (!hasCommand && !hasAction) {
        return;
    }
    if (entry.trigger == BindTriggerKind::Key) {
        entry.keysym = normalizeBindKeysym(entry.keysym);
        if (entry.keysym == 0) {
            return;
        }
    } else if (entry.trigger == BindTriggerKind::MouseButton) {
        if (entry.mouseButton == 0) {
            return;
        }
    } else if (entry.trigger == BindTriggerKind::Wheel) {
        if (entry.wheelDirection == WheelDirection::None) {
            return;
        }
    } else if (entry.trigger == BindTriggerKind::Switch) {
        if (entry.switchEvent == SwitchEventKind::None) {
            return;
        }
    } else if (entry.trigger == BindTriggerKind::ModifierTap) {
        if (!isSingleModifierBit(entry.mods)) {
            return;
        }
        if (entry.keysym != 0) {
            entry.keysym = normalizeBindKeysym(entry.keysym);
            if (modifierBitForKeysym(entry.keysym) != entry.mods) {
                return;
            }
        }
        entry.flags &= ~BindFlagRepeat;
        entry.flags |= BindFlagOnRelease;
    }
    insertBind(std::move(entry));
}

void InputManager::clearUserCommandBinds()
{
    m_binds.erase(std::remove_if(m_binds.begin(), m_binds.end(),
                                 [](const Keybind& b) {
                                     return !b.isShortcut;
                                 }),
                  m_binds.end());
    clearKeybindRepeat();
    m_pendingModifierTap = PendingModifierTap{};
}

bool InputManager::hasCompositorKeyBind(std::uint32_t mods, std::uint32_t keysym) const noexcept
{
    const std::uint32_t normSym = normalizeBindKeysym(keysym);
    if (normSym == 0) {
        return false;
    }
    // The place of the key above Tab is fixed, and its keysym comes from the layout.
    std::uint32_t aboveTabSym = 0;
    std::uint32_t aboveTabStateSym = 0;
    m_keymap.lookupMatchKeysyms(kEvdevKeyAboveTab, aboveTabSym, aboveTabStateSym);
    const bool isAboveTab = normSym == aboveTabSym || normSym == aboveTabStateSym;
    for (const Keybind& b : m_binds) {
        if (b.trigger == BindTriggerKind::Key && b.submap.empty() && b.mods == mods
            && (b.keysym == normSym || (isAboveTab && b.keysym == kKeysymAboveTab))) {
            return true;
        }
    }
    return false;
}

void InputManager::invokeBindPayload(const std::string& action, const std::vector<std::string>& command)
{
    fireBindPayload(action, command);
}

void InputManager::fireBindPayload(const std::string& action, const std::vector<std::string>& command)
{
    if (!action.empty() && m_actionRunner) {
        const std::string actionCopy = action;
        m_actionRunner(m_actionRunnerUserData, actionCopy);
    }
    if (!command.empty() && !command[0].empty()) {
        const std::vector<std::string> cmdCopy = command;
        if (m_commandRunner) {
            m_commandRunner(m_commandRunnerUserData, cmdCopy);
        } else {
            (void)spawnDetachedCommand(cmdCopy);
        }
    }
}

void InputManager::armKeybindRepeat(std::uint32_t evdevKeycode, std::string action, std::uint64_t nowNs)
{
    if (m_keyboardConfig.repeatRate <= 0) {
        return;
    }
    const std::uint64_t delayNs =
        static_cast<std::uint64_t>(std::max<std::int32_t>(50, m_keyboardConfig.repeatDelayMs)) * 1'000'000ULL;
    m_repeatBind = ActiveRepeatBind{};
    m_repeatBind.active = true;
    m_repeatBind.keycode = evdevKeycode;
    m_repeatBind.mods = m_keymap.activeModifiers();
    m_repeatBind.nextFireNs = nowNs + delayNs;
    m_repeatBind.action = std::move(action);
}

std::string InputManager::boundKeyAction(std::uint32_t evdevKeycode) const
{
    std::uint32_t baseSym = 0;
    std::uint32_t stateSym = 0;
    m_keymap.lookupMatchKeysyms(evdevKeycode, baseSym, stateSym);
    const auto it = std::find_if(m_binds.cbegin(), m_binds.cend(), [&](const Keybind& b) {
        return b.trigger == BindTriggerKind::Key && b.keysym != 0 && !b.isShortcut
            && b.mods == m_keymap.activeModifiers() && b.submap == m_activeSubmap
            && (b.keysym == baseSym || b.keysym == stateSym
                || (b.keysym == kKeysymAboveTab && evdevKeycode == kEvdevKeyAboveTab));
    });
    return it == m_binds.cend() ? std::string() : it->action;
}

void InputManager::clearKeybindRepeat() noexcept
{
    m_repeatBind = ActiveRepeatBind{};
}

void InputManager::syncKeybindRepeatModifiers() noexcept
{
    if (m_repeatBind.active && m_keymap.activeModifiers() != m_repeatBind.mods) {
        clearKeybindRepeat();
    }
}

void InputManager::clearPendingReleaseBinds() noexcept
{
    m_pendingReleaseKeys.clear();
    m_pendingReleaseButtons.clear();
    m_pendingModifierTap = PendingModifierTap{};
}

void InputManager::cancelPendingModifierTap() noexcept
{
    if (m_pendingModifierTap.active) {
        m_pendingModifierTap.cancelled = true;
    }
}

void InputManager::advanceKeybindRepeat(std::uint64_t nowNs, bool sessionLocked, bool shortcutsInhibited)
{
    if (!m_repeatBind.active || m_keyboardConfig.repeatRate <= 0) {
        return;
    }
    if ((sessionLocked && !m_repeatBind.allowWhenLocked)
        || (shortcutsInhibited && !sessionLocked && !m_repeatBind.inhibitBypass)
        || m_keymap.activeModifiers() != m_repeatBind.mods) {
        clearKeybindRepeat();
        return;
    }
    if (nowNs < m_repeatBind.nextFireNs) {
        return;
    }
    const std::uint64_t intervalNs = 1'000'000'000ULL / static_cast<std::uint64_t>(m_keyboardConfig.repeatRate);
    m_repeatBind.nextFireNs = nowNs + std::max<std::uint64_t>(1'000'000ULL, intervalNs);
    const std::string actionCopy = m_repeatBind.action;
    const std::vector<std::string> cmdCopy = m_repeatBind.command;
    fireBindPayload(actionCopy, cmdCopy);
}

bool InputManager::interceptKey(std::uint32_t evdevKeycode, bool pressed, bool shortcutsInhibited, bool sessionLocked,
                                std::uint64_t nowNs)
{
    if (!pressed) {
        if (m_pendingModifierTap.active && m_pendingModifierTap.keycode == evdevKeycode) {
            PendingModifierTap pending = std::move(m_pendingModifierTap);
            m_pendingModifierTap = PendingModifierTap{};
            if (!pending.cancelled && pending.submap == m_activeSubmap && (!sessionLocked || pending.allowWhenLocked)
                && (!shortcutsInhibited || sessionLocked || pending.inhibitBypass)) {
                fireBindPayload(pending.action, pending.command);
            }
        }
        if (m_repeatBind.active
            && (m_repeatBind.keycode == evdevKeycode || m_keymap.activeModifiers() != m_repeatBind.mods)) {
            clearKeybindRepeat();
        }
        std::vector<PendingReleaseBind> toFire;
        for (auto it = m_pendingReleaseKeys.begin(); it != m_pendingReleaseKeys.end();) {
            if (it->code == evdevKeycode) {
                toFire.push_back(std::move(*it));
                it = m_pendingReleaseKeys.erase(it);
            } else {
                ++it;
            }
        }
        const bool firedRelease = !toFire.empty();
        auto supIt = std::find(m_suppressedKeys.begin(), m_suppressedKeys.end(), evdevKeycode);
        const bool wasSuppressed = (supIt != m_suppressedKeys.end());
        if (wasSuppressed) {
            m_suppressedKeys.erase(supIt);
        }
        for (const PendingReleaseBind& pending : toFire) {
            if (!sessionLocked || pending.allowWhenLocked) {
                fireBindPayload(pending.action, pending.command);
            }
        }
        return wasSuppressed || firedRelease;
    }

    const bool hadPendingModifierTap = m_pendingModifierTap.active;
    if (hadPendingModifierTap) {
        m_pendingModifierTap.cancelled = true;
    }

    if (m_repeatBind.active) {
        clearKeybindRepeat();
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
        if (b.trigger != BindTriggerKind::Key || b.keysym == 0 || b.mods != activeMods) {
            continue;
        }
        if (b.submap != m_activeSubmap) {
            continue;
        }
        if (b.keysym != baseSym && b.keysym != stateSym
            && !(b.keysym == kKeysymAboveTab && evdevKeycode == kEvdevKeyAboveTab)) {
            continue;
        }
        const bool allowLocked = (b.flags & BindFlagAllowWhenLocked) != 0;
        if (sessionLocked && !allowLocked) {
            continue;
        }
        const bool bypassInhibit = (b.flags & BindFlagInhibitBypass) != 0;
        if (shortcutsInhibited && !sessionLocked && !bypassInhibit) {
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
            return true;
        }

        const std::string actionCopy = b.action;
        const std::vector<std::string> cmdCopy = b.command;
        const std::uint32_t flags = b.flags;
        if ((flags & BindFlagOnRelease) != 0) {
            if (m_pendingReleaseKeys.size() < MaxSuppressedKeys) {
                m_pendingReleaseKeys.push_back(PendingReleaseBind{evdevKeycode, actionCopy, cmdCopy, allowLocked});
            }
            return true;
        }

        if ((flags & BindFlagRepeat) != 0) {
            armKeybindRepeat(evdevKeycode, actionCopy, nowNs);
            m_repeatBind.allowWhenLocked = allowLocked;
            m_repeatBind.inhibitBypass = bypassInhibit;
            m_repeatBind.command = cmdCopy;
        }
        fireBindPayload(actionCopy, cmdCopy);
        return true;
    }

    // Escape exits an active named submap when not explicitly bound in that submap.
    if (!m_activeSubmap.empty() && !sessionLocked && activeMods == ModNone
        && (baseSym == XKB_KEY_Escape || stateSym == XKB_KEY_Escape)) {
        if (std::find(m_suppressedKeys.begin(), m_suppressedKeys.end(), evdevKeycode) == m_suppressedKeys.end()
            && m_suppressedKeys.size() < MaxSuppressedKeys) {
            m_suppressedKeys.push_back(evdevKeycode);
        }
        setActiveSubmap({});
        return true;
    }

    // Arm a lone modifier-tap bind when pressing a modifier with no other keys, modifiers, or buttons held.
    if (!hadPendingModifierTap && activeMods == ModNone && m_pressedButtons.empty()) {
        const bool noOtherKeysHeld =
            m_pressedKeys.empty() || (m_pressedKeys.size() == 1u && m_pressedKeys[0] == evdevKeycode);
        const std::uint32_t baseMod = modifierBitForKeysym(baseSym);
        const std::uint32_t modBit = (baseMod != ModNone) ? baseMod : modifierBitForKeysym(stateSym);
        if (noOtherKeysHeld && modBit != ModNone) {
            const Keybind* exactMatch = nullptr;
            const Keybind* genericMatch = nullptr;
            for (const Keybind& b : m_binds) {
                if (b.trigger != BindTriggerKind::ModifierTap || b.mods != modBit || b.submap != m_activeSubmap) {
                    continue;
                }
                const bool allowLocked = (b.flags & BindFlagAllowWhenLocked) != 0;
                if (sessionLocked && !allowLocked) {
                    continue;
                }
                const bool bypassInhibit = (b.flags & BindFlagInhibitBypass) != 0;
                if (shortcutsInhibited && !sessionLocked && !bypassInhibit) {
                    continue;
                }
                if (b.keysym != 0) {
                    if ((b.keysym == baseSym || b.keysym == stateSym) && !exactMatch) {
                        exactMatch = &b;
                    }
                } else if (!genericMatch) {
                    genericMatch = &b;
                }
            }
            const Keybind* const matched = exactMatch ? exactMatch : genericMatch;
            if (matched) {
                m_pendingModifierTap.active = true;
                m_pendingModifierTap.cancelled = false;
                m_pendingModifierTap.keycode = evdevKeycode;
                m_pendingModifierTap.allowWhenLocked = (matched->flags & BindFlagAllowWhenLocked) != 0;
                m_pendingModifierTap.inhibitBypass = (matched->flags & BindFlagInhibitBypass) != 0;
                m_pendingModifierTap.submap = m_activeSubmap;
                m_pendingModifierTap.action = matched->action;
                m_pendingModifierTap.command = matched->command;
            }
        }
    }

    return false;
}

bool InputManager::interceptPointerButton(std::uint32_t button, bool pressed, bool shortcutsInhibited,
                                          bool sessionLocked)
{
    if (!pressed) {
        std::vector<PendingReleaseBind> toFire;
        for (auto it = m_pendingReleaseButtons.begin(); it != m_pendingReleaseButtons.end();) {
            if (it->code == button) {
                toFire.push_back(std::move(*it));
                it = m_pendingReleaseButtons.erase(it);
            } else {
                ++it;
            }
        }
        const bool firedRelease = !toFire.empty();
        auto supIt = std::find(m_suppressedButtons.begin(), m_suppressedButtons.end(), button);
        const bool wasSuppressed = (supIt != m_suppressedButtons.end());
        if (wasSuppressed) {
            m_suppressedButtons.erase(supIt);
        }
        for (const PendingReleaseBind& pending : toFire) {
            if (!sessionLocked || pending.allowWhenLocked) {
                fireBindPayload(pending.action, pending.command);
            }
        }
        return wasSuppressed || firedRelease;
    }

    cancelPendingModifierTap();
    if (m_binds.empty()) {
        return false;
    }
    const std::uint32_t activeMods = m_keymap.activeModifiers();
    for (std::size_t i = 0; i < m_binds.size(); ++i) {
        const Keybind& b = m_binds[i];
        if (b.trigger != BindTriggerKind::MouseButton || b.mouseButton != button || b.mods != activeMods
            || b.submap != m_activeSubmap) {
            continue;
        }
        const bool allowLocked = (b.flags & BindFlagAllowWhenLocked) != 0;
        if (sessionLocked && !allowLocked) {
            continue;
        }
        const bool bypassInhibit = (b.flags & BindFlagInhibitBypass) != 0;
        if (shortcutsInhibited && !sessionLocked && !bypassInhibit) {
            continue;
        }
        if (std::find(m_suppressedButtons.begin(), m_suppressedButtons.end(), button) == m_suppressedButtons.end()
            && m_suppressedButtons.size() < MaxPressedButtons) {
            m_suppressedButtons.push_back(button);
        }
        const std::string actionCopy = b.action;
        const std::vector<std::string> cmdCopy = b.command;
        if ((b.flags & BindFlagOnRelease) != 0) {
            if (m_pendingReleaseButtons.size() < MaxPressedButtons) {
                m_pendingReleaseButtons.push_back(PendingReleaseBind{button, actionCopy, cmdCopy, allowLocked});
            }
            return true;
        }
        fireBindPayload(actionCopy, cmdCopy);
        return true;
    }
    return false;
}

bool InputManager::interceptPointerWheel(WheelDirection direction, bool shortcutsInhibited, bool sessionLocked)
{
    if (direction != WheelDirection::None) {
        cancelPendingModifierTap();
    }
    if (direction == WheelDirection::None || m_binds.empty()) {
        return false;
    }
    const std::uint32_t activeMods = m_keymap.activeModifiers();
    for (std::size_t i = 0; i < m_binds.size(); ++i) {
        const Keybind& b = m_binds[i];
        if (b.trigger != BindTriggerKind::Wheel || b.wheelDirection != direction || b.mods != activeMods
            || b.submap != m_activeSubmap) {
            continue;
        }
        const bool allowLocked = (b.flags & BindFlagAllowWhenLocked) != 0;
        if (sessionLocked && !allowLocked) {
            continue;
        }
        const bool bypassInhibit = (b.flags & BindFlagInhibitBypass) != 0;
        if (shortcutsInhibited && !sessionLocked && !bypassInhibit) {
            continue;
        }
        const std::string actionCopy = b.action;
        const std::vector<std::string> cmdCopy = b.command;
        fireBindPayload(actionCopy, cmdCopy);
        return true;
    }
    return false;
}

bool InputManager::dispatchSwitchEvent(SwitchEventKind ev, bool sessionLocked)
{
    if (ev == SwitchEventKind::None || m_binds.empty()) {
        return false;
    }
    bool dispatched = false;
    // Snapshot matching payloads first so reload-config inside a callback cannot invalidate m_binds.
    std::vector<std::pair<std::string, std::vector<std::string>>> matched;
    for (const Keybind& b : m_binds) {
        if (b.trigger != BindTriggerKind::Switch || b.switchEvent != ev) {
            continue;
        }
        if (!b.submap.empty() && b.submap != m_activeSubmap) {
            continue;
        }
        const bool allowLocked = (b.flags & BindFlagAllowWhenLocked) != 0;
        if (sessionLocked && !allowLocked) {
            continue;
        }
        matched.emplace_back(b.action, b.command);
    }
    for (const auto& [act, cmd] : matched) {
        fireBindPayload(act, cmd);
        dispatched = true;
    }
    return dispatched;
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

std::string buildEffectiveXkbOptions(const KeyboardConfig& config)
{
    std::vector<std::string> tokens;
    auto appendCsv = [&](std::string_view csv) {
        std::size_t pos = 0;
        while (pos <= csv.size()) {
            const std::size_t comma = csv.find(',', pos);
            const std::string_view part =
                trimAscii(comma == std::string_view::npos ? csv.substr(pos) : csv.substr(pos, comma - pos));
            if (!part.empty()) {
                const std::string s(part);
                if (std::find(tokens.begin(), tokens.end(), s) == tokens.end()) {
                    tokens.push_back(s);
                }
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
    };
    appendCsv(config.options);
    appendCsv(config.layoutToggleShortcut);
    appendCsv(config.composeKey);
    std::string out;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        out.append(tokens[i]);
    }
    return out;
}

bool matchInputDeviceOverride(const InputDeviceOverride& rule, std::string_view deviceName, std::uint32_t vendorId,
                              std::uint32_t productId) noexcept
{
    const bool hasName = !rule.matchName.empty();
    const bool hasVendor = rule.vendorId.has_value();
    const bool hasProduct = rule.productId.has_value();
    if (!hasName && !hasVendor && !hasProduct) {
        return false;
    }
    if (hasVendor && *rule.vendorId != vendorId) {
        return false;
    }
    if (hasProduct && *rule.productId != productId) {
        return false;
    }
    if (hasName) {
        // Case-insensitive substring match so partial product names and exact names both match.
        if (deviceName.size() < rule.matchName.size()) {
            return false;
        }
        const std::size_t n = rule.matchName.size();
        bool found = false;
        for (std::size_t i = 0; i + n <= deviceName.size(); ++i) {
            if (iequalsAscii(deviceName.substr(i, n), rule.matchName)) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

float mapTabletPressure(const TabletConfig& config, float rawPressure) noexcept
{
    const float p = std::isfinite(rawPressure) ? std::clamp(rawPressure, 0.0f, 1.0f) : 0.0f;
    const float pMin = std::isfinite(config.pressureMin) ? std::clamp(config.pressureMin, 0.0f, 0.95f) : 0.0f;
    const float pMax = std::isfinite(config.pressureMax) ? std::clamp(config.pressureMax, pMin + 0.05f, 1.0f) : 1.0f;
    const float gamma = std::isfinite(config.pressureGamma) ? std::clamp(config.pressureGamma, 0.25f, 4.0f) : 1.0f;
    const float remapped = std::clamp((p - pMin) / (pMax - pMin), 0.0f, 1.0f);
    if (std::abs(gamma - 1.0f) < 1e-4f) {
        return remapped;
    }
    return std::clamp(std::pow(remapped, gamma), 0.0f, 1.0f);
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
    TouchpadConfig sanitized = config;
    sanitized.accelSpeed = std::isfinite(sanitized.accelSpeed) ? std::clamp(sanitized.accelSpeed, -1.0, 1.0) : 0.0;
    sanitized.scrollFactor =
        std::isfinite(sanitized.scrollFactor) ? std::clamp(sanitized.scrollFactor, 0.1, 10.0) : 1.0;
    m_deviceConfigs.touchpad = sanitized;
}

void InputManager::setTabletConfig(const TabletConfig& config)
{
    TabletConfig sanitized = config;
    sanitized.regionX = std::isfinite(config.regionX) ? std::clamp(config.regionX, 0.0, 0.999) : 0.0;
    sanitized.regionY = std::isfinite(config.regionY) ? std::clamp(config.regionY, 0.0, 0.999) : 0.0;
    const double maxW = std::max(1e-4, 1.0 - sanitized.regionX);
    const double maxH = std::max(1e-4, 1.0 - sanitized.regionY);
    sanitized.regionW = std::isfinite(config.regionW) ? std::clamp(config.regionW, 1e-4, maxW) : maxW;
    sanitized.regionH = std::isfinite(config.regionH) ? std::clamp(config.regionH, 1e-4, maxH) : maxH;
    sanitized.pressureMin = std::isfinite(config.pressureMin) ? std::clamp(config.pressureMin, 0.0f, 0.95f) : 0.0f;
    sanitized.pressureMax =
        std::isfinite(config.pressureMax) ? std::clamp(config.pressureMax, sanitized.pressureMin + 0.05f, 1.0f) : 1.0f;
    sanitized.pressureGamma =
        std::isfinite(config.pressureGamma) ? std::clamp(config.pressureGamma, 0.25f, 4.0f) : 1.0f;
    if (sanitized.hasCalibrationMatrix) {
        const bool allFinite =
            std::all_of(sanitized.calibrationMatrix.begin(), sanitized.calibrationMatrix.end(), [](float v) {
                return std::isfinite(v);
            });
        if (!allFinite) {
            sanitized.hasCalibrationMatrix = false;
            sanitized.calibrationMatrix = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
        }
    }
    m_deviceConfigs.tablet = std::move(sanitized);
}

void InputManager::setInputDeviceConfigs(const InputDeviceConfigs& configs)
{
    InputDeviceConfigs sanitized = configs;
    sanitized.mouse.accelSpeed =
        std::isfinite(sanitized.mouse.accelSpeed) ? std::clamp(sanitized.mouse.accelSpeed, -1.0, 1.0) : 0.0;
    sanitized.mouse.scrollFactor =
        std::isfinite(sanitized.mouse.scrollFactor) ? std::clamp(sanitized.mouse.scrollFactor, 0.1, 10.0) : 1.0;
    sanitized.mouse.scrollButton = std::min<std::uint32_t>(sanitized.mouse.scrollButton, 767u);
    sanitized.trackpoint.accelSpeed =
        std::isfinite(sanitized.trackpoint.accelSpeed) ? std::clamp(sanitized.trackpoint.accelSpeed, -1.0, 1.0) : 0.0;
    sanitized.trackpoint.scrollFactor = std::isfinite(sanitized.trackpoint.scrollFactor)
        ? std::clamp(sanitized.trackpoint.scrollFactor, 0.1, 10.0)
        : 1.0;
    sanitized.trackpoint.scrollButton = std::min<std::uint32_t>(sanitized.trackpoint.scrollButton, 767u);
    if (sanitized.touch.hasCalibrationMatrix) {
        const bool allFinite = std::all_of(sanitized.touch.calibrationMatrix.begin(),
                                           sanitized.touch.calibrationMatrix.end(), [](float v) {
                                               return std::isfinite(v);
                                           });
        if (!allFinite) {
            sanitized.touch.hasCalibrationMatrix = false;
            sanitized.touch.calibrationMatrix = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
        }
    }
    for (InputDeviceOverride& ov : sanitized.overrides) {
        if (ov.accelSpeed.has_value()) {
            ov.accelSpeed = std::isfinite(*ov.accelSpeed) ? std::clamp(*ov.accelSpeed, -1.0, 1.0) : 0.0;
        }
        if (ov.scrollFactor.has_value()) {
            ov.scrollFactor = std::isfinite(*ov.scrollFactor) ? std::clamp(*ov.scrollFactor, 0.1, 10.0) : 1.0;
        }
        if (ov.scrollButton.has_value()) {
            ov.scrollButton = std::min<std::uint32_t>(*ov.scrollButton, 767u);
        }
    }
    m_deviceConfigs = std::move(sanitized);
    setTouchpadConfig(m_deviceConfigs.touchpad);
    setTabletConfig(m_deviceConfigs.tablet);
}

void InputManager::setFocusConfig(const FocusConfig& config) noexcept
{
    FocusConfig sanitized = config;
    sanitized.focusFollowsMouseDelayMs = std::min<std::uint32_t>(sanitized.focusFollowsMouseDelayMs, 2000u);
    sanitized.focusFollowsMouseMaxScrollAmount = std::isfinite(sanitized.focusFollowsMouseMaxScrollAmount)
        ? std::clamp(sanitized.focusFollowsMouseMaxScrollAmount, 0.0, 1000.0)
        : 0.0;
    m_focusConfig = sanitized;
}

void InputManager::setCursorConfig(const CursorConfig& config)
{
    CursorConfig sanitized = config;
    sanitized.size = std::clamp<std::int32_t>(sanitized.size, 16, 96);
    if (sanitized.size != 24) {
        sanitized.sizeExplicit = true;
    }
    sanitized.hideAfterInactiveMs = std::min<std::uint32_t>(sanitized.hideAfterInactiveMs, 600000u);
    m_cursorConfig = std::move(sanitized);
}

void InputManager::setGestureConfig(const GestureConfig& config)
{
    GestureConfig sanitized = config;
    sanitized.swipeDistancePx = std::clamp<std::int32_t>(sanitized.swipeDistancePx, 40, 400);
    sanitized.pinchThreshold =
        std::isfinite(sanitized.pinchThreshold) ? std::clamp(sanitized.pinchThreshold, 0.05, 0.80) : 0.25;
    sanitized.dndEdgeDelayMs = std::clamp<std::uint32_t>(sanitized.dndEdgeDelayMs, 100u, 2000u);
    sanitized.hotCornerDelayMs = std::min<std::uint32_t>(sanitized.hotCornerDelayMs, 2000u);
    sanitized.hotCornerCooldownMs = std::min<std::uint32_t>(sanitized.hotCornerCooldownMs, 5000u);
    sanitized.hotCornerBarrierPx = std::clamp<std::int32_t>(sanitized.hotCornerBarrierPx, 0, 64);

    std::vector<CompositorGestureBind> validBindings;
    validBindings.reserve(sanitized.bindings.size());
    for (CompositorGestureBind& b : sanitized.bindings) {
        if (b.fingers < 2u || b.fingers > 5u) {
            continue;
        }
        const bool validDir = (b.kind == GestureKind::Swipe)
            ? (b.direction == GestureDirection::Left || b.direction == GestureDirection::Right
               || b.direction == GestureDirection::Up || b.direction == GestureDirection::Down)
            : (b.direction == GestureDirection::In || b.direction == GestureDirection::Out);
        if (!validDir) {
            continue;
        }
        const bool hasAction = isValidCompositorAction(b.action);
        if (!hasAction) {
            b.action.clear();
        }
        const bool hasCmd = !b.command.empty() && !b.command[0].empty();
        if (!hasAction && !hasCmd) {
            continue;
        }
        validBindings.push_back(std::move(b));
    }
    sanitized.bindings = std::move(validBindings);
    m_gestureConfig = std::move(sanitized);
}

} // namespace Phosphor
