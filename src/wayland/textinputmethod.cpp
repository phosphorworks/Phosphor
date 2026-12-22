// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/TextInputMethod.h>

#include <core/Compositor.h>

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include "input-method-unstable-v2-server-protocol.h"
#include "text-input-unstable-v3-server-protocol.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace Phosphor {

namespace {

constexpr std::uint32_t kV1ContentHintMask = 0x3FFu;

[[nodiscard]] std::uint32_t maxTextInputVersion() noexcept
{
#if defined(ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION)                                                     \
    && defined(ZWP_TEXT_INPUT_V3_SHOW_INPUT_PANEL_SINCE_VERSION)                                                       \
    && defined(ZWP_TEXT_INPUT_V3_HIDE_INPUT_PANEL_SINCE_VERSION)
    constexpr std::uint32_t kTarget = TextInputMethodGlobal::TextInputVersion;
#else
    constexpr std::uint32_t kTarget = 1;
#endif
    return std::min<std::uint32_t>(kTarget, static_cast<std::uint32_t>(zwp_text_input_manager_v3_interface.version));
}

/// Truncate UTF-8 text to at most @p maxBytes without splitting a multi-byte sequence.
std::string clampUtf8Bytes(const char* text, std::size_t maxBytes)
{
    if (!text || text[0] == '\0') {
        return {};
    }
    const std::size_t len = std::strlen(text);
    if (len <= maxBytes) {
        return std::string(text, len);
    }
    std::size_t cut = maxBytes;
    // Back up past any UTF-8 continuation bytes (10xxxxxx).
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(text, cut);
}

wl_resource* surfaceResourceFor(Compositor& compositor, SurfaceId surfaceId) noexcept
{
    if (!surfaceId.isValid()) {
        return nullptr;
    }
    const SurfaceCold* const sc = compositor.surfaces().cold(surfaceId);
    return sc ? sc->resource : nullptr;
}

wl_client* surfaceClientFor(Compositor& compositor, SurfaceId surfaceId) noexcept
{
    wl_resource* const res = surfaceResourceFor(compositor, surfaceId);
    return res ? wl_resource_get_client(res) : nullptr;
}

RectI findOutputGeometryForPoint(const Compositor& compositor, std::int32_t x, std::int32_t y) noexcept
{
    RectI fallback;
    bool hasFallback = false;
    compositor.outputs().forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (!oh.enabled || oh.logicalGeometry.width <= 0 || oh.logicalGeometry.height <= 0) {
            return;
        }
        if (!hasFallback) {
            fallback = oh.logicalGeometry;
            hasFallback = true;
        }
        const RectI& g = oh.logicalGeometry;
        if (x >= g.x && x < g.x + g.width && y >= g.y && y < g.y + g.height) {
            fallback = g;
        }
    });
    return fallback;
}

} // namespace

TextInputMethodGlobal::~TextInputMethodGlobal()
{
    destroy();
}

bool TextInputMethodGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;

    m_textInputMgrGlobal = wl_global_create(display, &zwp_text_input_manager_v3_interface,
                                            static_cast<int>(maxTextInputVersion()), this, &bindTextInputMgr);
    if (!m_textInputMgrGlobal) {
        destroy();
        return false;
    }

    m_inputMethodMgrGlobal = wl_global_create(display, &zwp_input_method_manager_v2_interface,
                                              static_cast<int>(InputMethodVersion), this, &bindInputMethodMgr);
    if (!m_inputMethodMgrGlobal) {
        destroy();
        return false;
    }

    return true;
}

void TextInputMethodGlobal::clearBindings()
{
    for (auto& [res, _] : m_textInputs) {
        wl_resource_set_user_data(res, nullptr);
    }
    for (auto& [res, _] : m_inputMethods) {
        wl_resource_set_user_data(res, nullptr);
    }
    for (auto& [res, popup] : m_popups) {
        if (popup) {
            detachPopupSurface(*popup);
        }
        wl_resource_set_user_data(res, nullptr);
    }
    for (auto& [res, _] : m_keyboardGrabs) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_textInputs.clear();
    m_inputMethods.clear();
    m_popups.clear();
    m_keyboardGrabs.clear();
    m_activeTextInput = nullptr;
    m_activeInputMethod = nullptr;
    m_activeGrab = nullptr;
    m_grabbedPressedKeys.clear();
    m_currentLanguage.clear();
}

void TextInputMethodGlobal::destroy()
{
    if (m_inputMethodMgrGlobal) {
        wl_global_destroy(m_inputMethodMgrGlobal);
        m_inputMethodMgrGlobal = nullptr;
    }
    if (m_textInputMgrGlobal) {
        wl_global_destroy(m_textInputMgrGlobal);
        m_textInputMgrGlobal = nullptr;
    }
    clearBindings();
    m_compositor = nullptr;
}

bool TextInputMethodGlobal::isPrivilegedGlobal(const wl_global* global) const noexcept
{
    return m_inputMethodMgrGlobal != nullptr && global == m_inputMethodMgrGlobal;
}

bool TextInputMethodGlobal::hasKeyboardGrab() const noexcept
{
    return m_activeGrab != nullptr && !m_activeGrab->inert && m_activeGrab->resource != nullptr;
}

bool TextInputMethodGlobal::isKeyGrabbed(std::uint32_t evdevKeycode) const noexcept
{
    return std::find(m_grabbedPressedKeys.begin(), m_grabbedPressedKeys.end(), evdevKeycode)
        != m_grabbedPressedKeys.end();
}

bool TextInputMethodGlobal::hasActiveInputMethod() const noexcept
{
    return m_activeInputMethod != nullptr && !m_activeInputMethod->inert;
}

bool TextInputMethodGlobal::isInputMethodActive() const noexcept
{
    return m_activeInputMethod != nullptr && !m_activeInputMethod->inert && m_activeInputMethod->active;
}

bool TextInputMethodGlobal::isPopupActive(SurfaceId surfaceId) const noexcept
{
    if (!m_compositor || !surfaceId.isValid() || m_compositor->isSessionLocked() || !m_activeTextInput
        || !m_activeTextInput->current.enabled || !m_activeTextInput->focusedSurface.isValid()) {
        return false;
    }
    for (const auto& [res, popup] : m_popups) {
        if (popup && popup->surface == surfaceId && popup->im != nullptr && !popup->im->inert && popup->im->active) {
            return true;
        }
    }
    return false;
}

SurfaceId TextInputMethodGlobal::activeTextInputSurface() const noexcept
{
    return (m_activeTextInput && m_activeTextInput->current.enabled) ? m_activeTextInput->focusedSurface : SurfaceId{};
}

std::size_t TextInputMethodGlobal::popupCount() const noexcept
{
    return m_popups.size();
}

bool TextInputMethodGlobal::isInputPanelRequested() const noexcept
{
    return m_activeTextInput != nullptr && m_activeTextInput->inputPanelRequested;
}

std::uint32_t TextInputMethodGlobal::activeContentHint() const noexcept
{
    return (m_activeTextInput && m_activeTextInput->current.enabled) ? m_activeTextInput->current.contentHint : 0u;
}

const std::vector<std::uint32_t>& TextInputMethodGlobal::activeAvailableActions() const noexcept
{
    static const std::vector<std::uint32_t> kEmpty;
    return (m_activeTextInput && m_activeTextInput->current.enabled) ? m_activeTextInput->current.availableActions
                                                                     : kEmpty;
}

bool TextInputMethodGlobal::hasActiveCursorRect() const noexcept
{
    return m_activeTextInput && m_activeTextInput->current.enabled && m_activeTextInput->current.hasCursorRect;
}

RectI TextInputMethodGlobal::activeCursorRect() const noexcept
{
    return hasActiveCursorRect() ? m_activeTextInput->current.cursorRect : RectI{};
}

void TextInputMethodGlobal::sendActionToActiveTextInput(std::uint32_t action)
{
#ifdef ZWP_TEXT_INPUT_V3_ACTION_SINCE_VERSION
    if (!m_compositor || !m_activeTextInput || !m_activeTextInput->resource || !m_activeTextInput->current.enabled) {
        return;
    }
    if (wl_resource_get_version(m_activeTextInput->resource) < ZWP_TEXT_INPUT_V3_ACTION_SINCE_VERSION) {
        return;
    }
    if (action == ZWP_TEXT_INPUT_V3_ACTION_NONE || action > ZWP_TEXT_INPUT_V3_ACTION_SUBMIT) {
        return;
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    zwp_text_input_v3_send_action(m_activeTextInput->resource, action, serial);
    zwp_text_input_v3_send_done(m_activeTextInput->resource, m_activeTextInput->commitSerial);
#else
    (void)action;
#endif
}

void TextInputMethodGlobal::setInputLanguage(std::string_view bcp47Tag)
{
    m_currentLanguage.assign(bcp47Tag);
#ifdef ZWP_TEXT_INPUT_V3_LANGUAGE_SINCE_VERSION
    for (auto& [res, ti] : m_textInputs) {
        if (ti && res && wl_resource_get_version(res) >= ZWP_TEXT_INPUT_V3_LANGUAGE_SINCE_VERSION) {
            zwp_text_input_v3_send_language(res, m_currentLanguage.c_str());
        }
    }
#endif
}

void TextInputMethodGlobal::sendPreeditHintToActiveTextInput(std::uint32_t start, std::uint32_t end, std::uint32_t hint)
{
#ifdef ZWP_TEXT_INPUT_V3_PREEDIT_HINT_SINCE_VERSION
    if (!m_activeTextInput || !m_activeTextInput->resource || !m_activeTextInput->current.enabled) {
        return;
    }
    if (wl_resource_get_version(m_activeTextInput->resource) < ZWP_TEXT_INPUT_V3_PREEDIT_HINT_SINCE_VERSION) {
        return;
    }
    if (start > end || hint < ZWP_TEXT_INPUT_V3_PREEDIT_HINT_WHOLE
        || hint > ZWP_TEXT_INPUT_V3_PREEDIT_HINT_COMPOSE_ERROR) {
        return;
    }
    zwp_text_input_v3_send_preedit_hint(m_activeTextInput->resource, start, end, hint);
#else
    (void)start;
    (void)end;
    (void)hint;
#endif
}

void TextInputMethodGlobal::onKeyboardFocusChanged(SurfaceId oldFocus, SurfaceId newFocus)
{
    if (!m_compositor || oldFocus == newFocus) {
        return;
    }

    // 1. Leave old focused surface on all text inputs belonging to its client.
    if (oldFocus.isValid()) {
        wl_resource* const oldRes = surfaceResourceFor(*m_compositor, oldFocus);
        wl_client* const oldClient = oldRes ? wl_resource_get_client(oldRes) : nullptr;
        for (auto& [res, ti] : m_textInputs) {
            if (!ti) {
                continue;
            }
            if (ti->focusedSurface == oldFocus
                || (oldClient && ti->client == oldClient && ti->focusedSurface.isValid())) {
                if (m_activeTextInput == ti.get()) {
                    deactivateTextInput(ti.get(), /*sendImDeactivate=*/true);
                }
                if (oldRes) {
                    zwp_text_input_v3_send_leave(res, oldRes);
                }
                ti->focusedSurface = SurfaceId{};
                ti->inputPanelRequested = false;
                ti->hasCommittedCursorRect = false;
                ti->committedCursorRect = RectI{};
                ti->pending = TextInputState{};
                ti->current = TextInputState{};
            }
        }
    }

    // 2. Enter new focused surface on all text inputs belonging to its client
    //    (suppressed while the session is locked so lockscreen input never exposes text to an IM).
    if (newFocus.isValid() && !m_compositor->isSessionLocked()) {
        wl_resource* const newRes = surfaceResourceFor(*m_compositor, newFocus);
        wl_client* const newClient = newRes ? wl_resource_get_client(newRes) : nullptr;
        if (newRes && newClient) {
            for (auto& [res, ti] : m_textInputs) {
                if (!ti || ti->client != newClient) {
                    continue;
                }
                ti->focusedSurface = newFocus;
                ti->inputPanelRequested = false;
                ti->hasCommittedCursorRect = false;
                ti->committedCursorRect = RectI{};
                ti->pending = TextInputState{};
                ti->current = TextInputState{};
                zwp_text_input_v3_send_enter(res, newRes);
            }
        }
    }

    updateAllPopups();
}

void TextInputMethodGlobal::onSurfaceCommitted(SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    bool relevant = (m_activeTextInput && m_activeTextInput->focusedSurface == surfaceId);
    for (auto& [res, ti] : m_textInputs) {
        if (!ti || ti->focusedSurface != surfaceId || !ti->hasCommittedCursorRect) {
            continue;
        }
        if (ti->current.enabled) {
            ti->current.cursorRect = ti->committedCursorRect;
            ti->current.hasCursorRect = true;
            relevant = true;
        }
        ti->hasCommittedCursorRect = false;
        ti->committedCursorRect = RectI{};
    }
    for (auto& [res, popup] : m_popups) {
        if (popup && popup->surface == surfaceId) {
            relevant = true;
            break;
        }
    }
    if (relevant) {
        updateAllPopups();
    }
}

void TextInputMethodGlobal::onSurfaceMoved(SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid() || m_popups.empty()) {
        return;
    }
    if (m_activeTextInput && m_activeTextInput->focusedSurface == surfaceId) {
        updateAllPopups();
    }
}

void TextInputMethodGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }

    for (auto& [res, ti] : m_textInputs) {
        if (!ti || ti->focusedSurface != surfaceId) {
            continue;
        }
        if (m_activeTextInput == ti.get()) {
            deactivateTextInput(ti.get(), /*sendImDeactivate=*/true);
        }
        if (wl_resource* const surfRes = surfaceResourceFor(*m_compositor, surfaceId)) {
            zwp_text_input_v3_send_leave(res, surfRes);
        }
        ti->focusedSurface = SurfaceId{};
        ti->inputPanelRequested = false;
        ti->hasCommittedCursorRect = false;
        ti->committedCursorRect = RectI{};
        ti->pending = TextInputState{};
        ti->current = TextInputState{};
    }

    for (auto& [res, popup] : m_popups) {
        if (!popup || popup->surface != surfaceId) {
            continue;
        }
        detachPopupSurface(*popup);
        popup->surface = SurfaceId{};
    }
}

void TextInputMethodGlobal::onSessionLockChanged(bool locked)
{
    if (!m_compositor) {
        return;
    }
    if (locked) {
        // Leave all focused text inputs and deactivate any active input method so
        // lockscreen input is never relayed to an IM daemon.
        for (auto& [res, ti] : m_textInputs) {
            if (!ti || !ti->focusedSurface.isValid()) {
                continue;
            }
            const SurfaceId prevSurf = ti->focusedSurface;
            if (m_activeTextInput == ti.get()) {
                deactivateTextInput(ti.get(), /*sendImDeactivate=*/true);
            }
            if (wl_resource* const surfRes = surfaceResourceFor(*m_compositor, prevSurf)) {
                zwp_text_input_v3_send_leave(res, surfRes);
            }
            ti->focusedSurface = SurfaceId{};
            ti->inputPanelRequested = false;
            ti->hasCommittedCursorRect = false;
            ti->committedCursorRect = RectI{};
            ti->pending = TextInputState{};
            ti->current = TextInputState{};
        }
        sendInputMethodDeactivate();
    }
    updateAllPopups();
}

void TextInputMethodGlobal::broadcastKeymap()
{
    if (hasKeyboardGrab()) {
        sendKeymapToGrab(m_activeGrab->resource);
    }
}

void TextInputMethodGlobal::broadcastRepeatInfo()
{
    if (hasKeyboardGrab()) {
        sendRepeatInfoToGrab(m_activeGrab->resource);
    }
}

bool TextInputMethodGlobal::forwardKeyToGrab(std::uint32_t timeMs, std::uint32_t evdevKeycode, bool pressed)
{
    if (!m_compositor) {
        return false;
    }

    if (!pressed) {
        auto it = std::find(m_grabbedPressedKeys.begin(), m_grabbedPressedKeys.end(), evdevKeycode);
        if (it != m_grabbedPressedKeys.end()) {
            m_grabbedPressedKeys.erase(it);
            if (hasKeyboardGrab()) {
                const std::uint32_t serial = m_compositor->display().nextSerial();
                zwp_input_method_keyboard_grab_v2_send_key(m_activeGrab->resource, serial, timeMs, evdevKeycode,
                                                           WL_KEYBOARD_KEY_STATE_RELEASED);
            }
            // Consume releases for keys whose press went to the IM grab so wl_seat
            // never receives an unmatched release (including pre-lock keys).
            return true;
        }
        // Key was not pressed while grabbed (e.g., held before grab_keyboard or pressed
        // on the lockscreen): deliver its release to wl_seat so it never sticks.
        return false;
    }

    if (m_compositor->isSessionLocked() || !hasKeyboardGrab()) {
        // Clear any stale key entry if the grab disappeared before a physical release.
        auto it = std::find(m_grabbedPressedKeys.begin(), m_grabbedPressedKeys.end(), evdevKeycode);
        if (it != m_grabbedPressedKeys.end()) {
            m_grabbedPressedKeys.erase(it);
        }
        return false;
    }

    if (std::find(m_grabbedPressedKeys.begin(), m_grabbedPressedKeys.end(), evdevKeycode) == m_grabbedPressedKeys.end()
        && m_grabbedPressedKeys.size() < InputManager::MaxPressedKeys) {
        m_grabbedPressedKeys.push_back(evdevKeycode);
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    zwp_input_method_keyboard_grab_v2_send_key(m_activeGrab->resource, serial, timeMs, evdevKeycode,
                                               WL_KEYBOARD_KEY_STATE_PRESSED);
    return true;
}

bool TextInputMethodGlobal::forwardModifiersToGrab(const XkbModifierWireState& mods)
{
    if (!m_compositor || m_compositor->isSessionLocked() || !hasKeyboardGrab()) {
        return false;
    }
    sendModifiersToGrab(m_activeGrab->resource, mods);
    return true;
}

// ── Internal relay helpers ───────────────────────────────────────────────────

void TextInputMethodGlobal::deactivateTextInput(TextInputBinding* ti, bool sendImDeactivate)
{
    if (!ti) {
        return;
    }
    ti->current.enabled = false;
    ti->inputPanelRequested = false;
    if (m_activeTextInput == ti) {
        m_activeTextInput = nullptr;
        if (sendImDeactivate) {
            sendInputMethodDeactivate();
        }
        updateAllPopups();
    }
}

void TextInputMethodGlobal::syncInputMethodFromTextInput(TextInputBinding& ti, bool sendActivate)
{
    if (!m_activeInputMethod || m_activeInputMethod->inert || !m_activeInputMethod->resource) {
        return;
    }
    wl_resource* const imRes = m_activeInputMethod->resource;
    if (sendActivate || !m_activeInputMethod->active) {
        m_activeInputMethod->active = true;
        m_activeInputMethod->pending = InputMethodPending{};
        zwp_input_method_v2_send_activate(imRes);
    }
    if (ti.current.hasSurrounding) {
        const std::uint32_t cursor = static_cast<std::uint32_t>(std::clamp<std::int32_t>(
            ti.current.surroundingCursor, 0, static_cast<std::int32_t>(ti.current.surroundingText.size())));
        const std::uint32_t anchor = static_cast<std::uint32_t>(std::clamp<std::int32_t>(
            ti.current.surroundingAnchor, 0, static_cast<std::int32_t>(ti.current.surroundingText.size())));
        zwp_input_method_v2_send_surrounding_text(imRes, ti.current.surroundingText.c_str(), cursor, anchor);
    }
    if (ti.current.hasChangeCause) {
        zwp_input_method_v2_send_text_change_cause(imRes, ti.current.changeCause);
    }
    if (ti.current.hasContentType) {
        zwp_input_method_v2_send_content_type(imRes, ti.current.contentHint & kV1ContentHintMask,
                                              ti.current.contentPurpose);
    }
    ++m_activeInputMethod->doneSerial;
    zwp_input_method_v2_send_done(imRes);
}

void TextInputMethodGlobal::sendInputMethodDeactivate()
{
    if (!m_activeInputMethod || m_activeInputMethod->inert || !m_activeInputMethod->resource) {
        return;
    }
    if (!m_activeInputMethod->active) {
        return;
    }
    m_activeInputMethod->active = false;
    m_activeInputMethod->pending = InputMethodPending{};
    zwp_input_method_v2_send_deactivate(m_activeInputMethod->resource);
    ++m_activeInputMethod->doneSerial;
    zwp_input_method_v2_send_done(m_activeInputMethod->resource);
}

void TextInputMethodGlobal::sendKeymapToGrab(wl_resource* grabRes)
{
    if (!m_compositor || !grabRes) {
        return;
    }
    const XkbKeymapState& km = m_compositor->input().keymap();
    if (!km.isValid()) {
        return;
    }
    zwp_input_method_keyboard_grab_v2_send_keymap(grabRes, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, km.keymapFd(),
                                                  km.keymapSize());
}

void TextInputMethodGlobal::sendRepeatInfoToGrab(wl_resource* grabRes)
{
    if (!m_compositor || !grabRes) {
        return;
    }
    const KeyboardConfig& cfg = m_compositor->input().keyboardConfig();
    zwp_input_method_keyboard_grab_v2_send_repeat_info(grabRes, std::max(0, cfg.repeatRate),
                                                       std::max(0, cfg.repeatDelayMs));
}

void TextInputMethodGlobal::sendModifiersToGrab(wl_resource* grabRes, const XkbModifierWireState& mods)
{
    if (!m_compositor || !grabRes) {
        return;
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    zwp_input_method_keyboard_grab_v2_send_modifiers(grabRes, serial, mods.depressed, mods.latched, mods.locked,
                                                     mods.group);
}

void TextInputMethodGlobal::updatePopup(PopupBinding& popup)
{
    if (!m_compositor || !popup.surface.isValid()) {
        return;
    }
    SurfaceHot* const sh = m_compositor->surfaces().hot(popup.surface);
    if (!sh) {
        return;
    }

    const bool canShow = popup.im != nullptr && !popup.im->inert && popup.im->active && m_activeTextInput != nullptr
        && m_activeTextInput->current.enabled && m_activeTextInput->focusedSurface.isValid() && sh->committed.mapped
        && !m_compositor->isSessionLocked();

    const NodeHot* const containerHot = m_compositor->scene().hot(sh->containerNode);
    const bool wasEnabled = containerHot && hasNodeFlag(containerHot->flags, NodeFlags::Enabled);

    if (!canShow) {
        if (wasEnabled) {
            m_compositor->seat().onSurfaceUnmapped(popup.surface);
        }
        m_compositor->scene().setEnabled(sh->containerNode, false);
        m_compositor->scene().setEnabled(sh->contentNode, false);
        m_compositor->damageAllOutputs();
        return;
    }

    const SurfaceHot* const focusSh = m_compositor->surfaces().hot(m_activeTextInput->focusedSurface);
    if (!focusSh) {
        if (wasEnabled) {
            m_compositor->seat().onSurfaceUnmapped(popup.surface);
        }
        m_compositor->scene().setEnabled(sh->containerNode, false);
        m_compositor->scene().setEnabled(sh->contentNode, false);
        m_compositor->damageAllOutputs();
        return;
    }

    auto clampI32 = [](std::int64_t v) noexcept -> std::int32_t {
        return static_cast<std::int32_t>(std::clamp<std::int64_t>(v, std::numeric_limits<std::int32_t>::min(),
                                                                  std::numeric_limits<std::int32_t>::max()));
    };

    const RectI surfGeom = m_compositor->scene().globalGeometry(focusSh->contentNode);
    std::int64_t curX = surfGeom.x;
    std::int64_t curY = surfGeom.y;
    std::int64_t curW = 1;
    std::int64_t curH = 1;
    if (m_activeTextInput->current.hasCursorRect) {
        const RectI& cr = m_activeTextInput->current.cursorRect;
        curX = static_cast<std::int64_t>(surfGeom.x) + static_cast<std::int64_t>(cr.x);
        curY = static_cast<std::int64_t>(surfGeom.y) + static_cast<std::int64_t>(cr.y);
        curW = std::max<std::int64_t>(1, cr.width);
        curH = std::max<std::int64_t>(1, cr.height);
    }

    const std::int64_t popupW = std::max<std::int64_t>(1, sh->committed.surfaceWidth);
    const std::int64_t popupH = std::max<std::int64_t>(1, sh->committed.surfaceHeight);
    std::int64_t px = curX;
    std::int64_t py = curY + curH;

    const RectI outGeom = findOutputGeometryForPoint(*m_compositor, clampI32(curX), clampI32(curY));
    if (outGeom.width > 0 && outGeom.height > 0) {
        const std::int64_t outX = outGeom.x;
        const std::int64_t outY = outGeom.y;
        const std::int64_t outRight = outX + static_cast<std::int64_t>(outGeom.width);
        const std::int64_t outBottom = outY + static_cast<std::int64_t>(outGeom.height);
        if (py + popupH > outBottom && curY - popupH >= outY) {
            py = curY - popupH;
        }
        const std::int64_t maxX = std::max(outX, outRight - popupW);
        const std::int64_t maxY = std::max(outY, outBottom - popupH);
        px = std::clamp(px, outX, maxX);
        py = std::clamp(py, outY, maxY);
    }

    const std::int32_t finalPx = clampI32(px);
    const std::int32_t finalPy = clampI32(py);
    const std::int32_t finalW = clampI32(popupW);
    const std::int32_t finalH = clampI32(popupH);
    m_compositor->scene().setGeometry(sh->containerNode, RectI{finalPx, finalPy, finalW, finalH});
    m_compositor->scene().setEnabled(sh->containerNode, true);
    m_compositor->scene().setEnabled(sh->contentNode, true);
    m_compositor->damageAllOutputs();

    const RectI localRect{
        clampI32(curX - px),
        clampI32(curY - py),
        clampI32(curW),
        clampI32(curH),
    };
    if (popup.resource && (!popup.hasLastSentRect || popup.lastSentRect != localRect)) {
        popup.hasLastSentRect = true;
        popup.lastSentRect = localRect;
        zwp_input_popup_surface_v2_send_text_input_rectangle(popup.resource, localRect.x, localRect.y, localRect.width,
                                                             localRect.height);
    }
}

void TextInputMethodGlobal::updateAllPopups()
{
    for (auto& [res, popup] : m_popups) {
        if (popup) {
            updatePopup(*popup);
        }
    }
}

void TextInputMethodGlobal::detachPopupSurface(PopupBinding& popup)
{
    if (!m_compositor || !popup.surface.isValid()) {
        return;
    }
    if (SurfaceHot* const sh = m_compositor->surfaces().hot(popup.surface)) {
        m_compositor->seat().onSurfaceUnmapped(popup.surface);
        m_compositor->scene().setEnabled(sh->containerNode, false);
        m_compositor->scene().setEnabled(sh->contentNode, false);
        m_compositor->scene().reparent(sh->containerNode, m_compositor->scene().root());
        if (sh->role == SurfaceRole::InputPopup) {
            sh->role = SurfaceRole::None;
        }
        m_compositor->damageAllOutputs();
    }
}

// ── zwp_text_input_manager_v3 / zwp_text_input_v3 ────────────────────────────

void TextInputMethodGlobal::bindTextInputMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<TextInputMethodGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* const res = wl_resource_create(client, &zwp_text_input_manager_v3_interface,
                                                static_cast<int>(std::min(version, maxTextInputVersion())), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwp_text_input_manager_v3_interface kMgrIface = {
        .destroy = &tiMgrDestroy,
        .get_text_input = &tiMgrGetTextInput,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void TextInputMethodGlobal::tiMgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void TextInputMethodGlobal::tiMgrGetTextInput(wl_client* client, wl_resource* resource, std::uint32_t id,
                                              wl_resource* /*seatRes*/)
{
    auto* self = static_cast<TextInputMethodGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    wl_resource* const tiRes =
        wl_resource_create(client, &zwp_text_input_v3_interface, wl_resource_get_version(resource), id);
    if (!tiRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<TextInputBinding>();
    binding->owner = self;
    binding->client = client;
    binding->resource = tiRes;
    TextInputBinding* const raw = binding.get();
    self->m_textInputs.emplace(tiRes, std::move(binding));

    static constexpr struct zwp_text_input_v3_interface kTextInputIface = {
        .destroy = &tiDestroy,
        .enable = &tiEnable,
        .disable = &tiDisable,
        .set_surrounding_text = &tiSetSurroundingText,
        .set_text_change_cause = &tiSetTextChangeCause,
        .set_content_type = &tiSetContentType,
        .set_cursor_rectangle = &tiSetCursorRectangle,
        .commit = &tiCommit,
#ifdef ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION
        .set_available_actions = &tiSetAvailableActions,
        .show_input_panel = &tiShowInputPanel,
        .hide_input_panel = &tiHideInputPanel,
#endif
    };
    wl_resource_set_implementation(tiRes, &kTextInputIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<TextInputBinding*>(wl_resource_get_user_data(r));
        if (!bind || !bind->owner) {
            return;
        }
        TextInputMethodGlobal* const owner = bind->owner;
        if (owner->m_activeTextInput == bind) {
            owner->deactivateTextInput(bind, /*sendImDeactivate=*/true);
        }
        owner->m_textInputs.erase(r);
    });

    // If this client already owns the keyboard-focused surface (and session is unlocked),
    // send enter immediately.
    if (!self->m_compositor->isSessionLocked()) {
        const SurfaceId kbFocus = self->m_compositor->input().keyboardFocus();
        if (kbFocus.isValid() && surfaceClientFor(*self->m_compositor, kbFocus) == client) {
            if (wl_resource* const surfRes = surfaceResourceFor(*self->m_compositor, kbFocus)) {
                raw->focusedSurface = kbFocus;
                zwp_text_input_v3_send_enter(tiRes, surfRes);
            }
        }
    }
#ifdef ZWP_TEXT_INPUT_V3_LANGUAGE_SINCE_VERSION
    if (!self->m_currentLanguage.empty()
        && wl_resource_get_version(tiRes) >= ZWP_TEXT_INPUT_V3_LANGUAGE_SINCE_VERSION) {
        zwp_text_input_v3_send_language(tiRes, self->m_currentLanguage.c_str());
    }
#endif
}

void TextInputMethodGlobal::tiDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void TextInputMethodGlobal::tiEnable(wl_client*, wl_resource* resource)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti || !ti->focusedSurface.isValid()) {
        return;
    }
    ti->pending = TextInputState{};
    ti->pending.enabled = true;
    ti->pending.enableRequested = true;
}

void TextInputMethodGlobal::tiDisable(wl_client*, wl_resource* resource)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti || !ti->focusedSurface.isValid()) {
        return;
    }
    ti->pending.enabled = false;
    ti->pending.enableRequested = false;
}

void TextInputMethodGlobal::tiSetSurroundingText(wl_client*, wl_resource* resource, const char* text,
                                                 std::int32_t cursor, std::int32_t anchor)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti || !ti->focusedSurface.isValid()) {
        return;
    }
    ti->pending.surroundingText = clampUtf8Bytes(text, MaxUtf8TextBytes);
    const std::int32_t maxOffset = static_cast<std::int32_t>(ti->pending.surroundingText.size());
    ti->pending.surroundingCursor = std::clamp(cursor, 0, maxOffset);
    ti->pending.surroundingAnchor = std::clamp(anchor, 0, maxOffset);
    ti->pending.hasSurrounding = true;
}

void TextInputMethodGlobal::tiSetTextChangeCause(wl_client*, wl_resource* resource, std::uint32_t cause)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti || !ti->focusedSurface.isValid()) {
        return;
    }
    ti->pending.changeCause = (cause <= ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER)
        ? cause
        : static_cast<std::uint32_t>(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD);
    ti->pending.hasChangeCause = true;
}

void TextInputMethodGlobal::tiSetContentType(wl_client*, wl_resource* resource, std::uint32_t hint,
                                             std::uint32_t purpose)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti || !ti->focusedSurface.isValid()) {
        return;
    }
    std::uint32_t hintMask = kV1ContentHintMask;
#ifdef ZWP_TEXT_INPUT_V3_CONTENT_HINT_PREEDIT_SHOWN_SINCE_VERSION
    if (wl_resource_get_version(resource) >= ZWP_TEXT_INPUT_V3_CONTENT_HINT_PREEDIT_SHOWN_SINCE_VERSION) {
        hintMask |= ZWP_TEXT_INPUT_V3_CONTENT_HINT_ON_SCREEN_INPUT_PROVIDED | ZWP_TEXT_INPUT_V3_CONTENT_HINT_NO_EMOJI
            | ZWP_TEXT_INPUT_V3_CONTENT_HINT_PREEDIT_SHOWN;
    }
#endif
    ti->pending.contentHint = hint & hintMask;
    ti->pending.contentPurpose = (purpose <= ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_TERMINAL)
        ? purpose
        : static_cast<std::uint32_t>(ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
    ti->pending.hasContentType = true;
}

void TextInputMethodGlobal::tiSetCursorRectangle(wl_client*, wl_resource* resource, std::int32_t x, std::int32_t y,
                                                 std::int32_t width, std::int32_t height)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti || !ti->focusedSurface.isValid()) {
        return;
    }
    ti->pending.cursorRect = RectI{x, y, std::max<std::int32_t>(0, width), std::max<std::int32_t>(0, height)};
    ti->pending.hasCursorRect = true;
}

void TextInputMethodGlobal::tiCommit(wl_client*, wl_resource* resource)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti || !ti->owner) {
        return;
    }
    TextInputMethodGlobal* const self = ti->owner;
    ++ti->commitSerial;

    // Reset change_cause to initial after every commit (per zwp_text_input_v3 spec).
    const TextInputState pendingCopy = ti->pending;
    ti->pending.changeCause = ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD;
    ti->pending.hasChangeCause = false;
    ti->pending.enableRequested = false;

    if (!ti->focusedSurface.isValid() || (self->m_compositor && self->m_compositor->isSessionLocked())) {
        return;
    }

    if (pendingCopy.enabled) {
        // Spec: requests to enable a text input when another text input is already
        // enabled on the same seat must be ignored by the compositor.
        if (self->m_activeTextInput && self->m_activeTextInput != ti) {
            return;
        }
        const bool wasEnabled = ti->current.enabled;
        const bool prevHasCursorRect = ti->current.hasCursorRect;
        const RectI prevCursorRect = ti->current.cursorRect;
        const bool deferCursorRect = (wl_resource_get_version(resource) >= 2);
        ti->current = pendingCopy;
        ti->current.enabled = true;
        if (deferCursorRect) {
            // In zwp_text_input_v3 v2, set_cursor_rectangle is synchronized with the
            // focused wl_surface.commit. A committed enable resets any prior cursor rect.
            if (pendingCopy.enableRequested || !wasEnabled) {
                ti->current.hasCursorRect = false;
                ti->current.cursorRect = RectI{};
                ti->hasCommittedCursorRect = false;
                ti->committedCursorRect = RectI{};
            } else {
                ti->current.hasCursorRect = prevHasCursorRect;
                ti->current.cursorRect = prevCursorRect;
            }
            if (pendingCopy.hasCursorRect) {
                ti->hasCommittedCursorRect = true;
                ti->committedCursorRect = pendingCopy.cursorRect;
                ti->pending.hasCursorRect = false;
                ti->pending.cursorRect = RectI{};
            }
        }
        self->m_activeTextInput = ti;

        const bool sendActivate = !wasEnabled || pendingCopy.enableRequested;
        self->syncInputMethodFromTextInput(*ti, sendActivate);
        self->updateAllPopups();
    } else {
        ti->current = TextInputState{};
        ti->hasCommittedCursorRect = false;
        ti->committedCursorRect = RectI{};
        if (self->m_activeTextInput == ti) {
            self->deactivateTextInput(ti, /*sendImDeactivate=*/true);
        }
    }
}

void TextInputMethodGlobal::tiSetAvailableActions(wl_client*, wl_resource* resource, wl_array* availableActions)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti) {
        return;
    }
#ifdef ZWP_TEXT_INPUT_V3_SET_AVAILABLE_ACTIONS_SINCE_VERSION
    if (!availableActions || (availableActions->size % sizeof(std::uint32_t)) != 0) {
        wl_resource_post_error(resource, ZWP_TEXT_INPUT_V3_ERROR_INVALID_ACTION,
                               "available_actions array size is not a multiple of uint32");
        return;
    }
    const std::size_t count = availableActions->size / sizeof(std::uint32_t);
    if (count > static_cast<std::size_t>(ZWP_TEXT_INPUT_V3_ACTION_SUBMIT) || (count > 0 && !availableActions->data)) {
        wl_resource_post_error(resource, ZWP_TEXT_INPUT_V3_ERROR_INVALID_ACTION,
                               "available_actions contains invalid or duplicate entries");
        return;
    }
    std::vector<std::uint32_t> parsed;
    parsed.reserve(count);
    const auto* entries = static_cast<const std::uint32_t*>(availableActions->data);
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t act = entries[i];
        if (act == ZWP_TEXT_INPUT_V3_ACTION_NONE || act > ZWP_TEXT_INPUT_V3_ACTION_SUBMIT) {
            wl_resource_post_error(resource, ZWP_TEXT_INPUT_V3_ERROR_INVALID_ACTION,
                                   "invalid action %u in available_actions", act);
            return;
        }
        if (std::find(parsed.begin(), parsed.end(), act) != parsed.end()) {
            wl_resource_post_error(resource, ZWP_TEXT_INPUT_V3_ERROR_INVALID_ACTION,
                                   "duplicate action %u in available_actions", act);
            return;
        }
        parsed.push_back(act);
    }
    if (!ti->focusedSurface.isValid()) {
        return;
    }
    ti->pending.availableActions = std::move(parsed);
    ti->pending.hasAvailableActions = true;
#else
    (void)availableActions;
#endif
}

void TextInputMethodGlobal::tiShowInputPanel(wl_client*, wl_resource* resource)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti || !ti->focusedSurface.isValid()) {
        return;
    }
    ti->inputPanelRequested = true;
}

void TextInputMethodGlobal::tiHideInputPanel(wl_client*, wl_resource* resource)
{
    auto* ti = static_cast<TextInputBinding*>(wl_resource_get_user_data(resource));
    if (!ti) {
        return;
    }
    ti->inputPanelRequested = false;
}

// ── zwp_input_method_manager_v2 / zwp_input_method_v2 ────────────────────────

void TextInputMethodGlobal::bindInputMethodMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<TextInputMethodGlobal*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    if (!self->m_compositor->isClientPrivileged(client)) {
        wl_client_post_implementation_error(client, "client is not authorized to bind zwp_input_method_manager_v2");
        return;
    }
    wl_resource* const res = wl_resource_create(client, &zwp_input_method_manager_v2_interface,
                                                static_cast<int>(std::min(version, InputMethodVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwp_input_method_manager_v2_interface kMgrIface = {
        .get_input_method = &imMgrGetInputMethod,
        .destroy = &imMgrDestroy,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void TextInputMethodGlobal::imMgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void TextInputMethodGlobal::imMgrGetInputMethod(wl_client* client, wl_resource* resource, wl_resource* /*seatRes*/,
                                                std::uint32_t id)
{
    auto* self = static_cast<TextInputMethodGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    wl_resource* const imRes =
        wl_resource_create(client, &zwp_input_method_v2_interface, wl_resource_get_version(resource), id);
    if (!imRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<InputMethodBinding>();
    binding->owner = self;
    binding->client = client;
    binding->resource = imRes;
    const bool privileged = self->m_compositor->isClientPrivileged(client);
    const bool alreadyClaimed = (self->m_activeInputMethod != nullptr);
    binding->inert = (!privileged || alreadyClaimed);
    InputMethodBinding* const raw = binding.get();
    self->m_inputMethods.emplace(imRes, std::move(binding));

    static constexpr struct zwp_input_method_v2_interface kImIface = {
        .commit_string = &imCommitString,
        .set_preedit_string = &imSetPreeditString,
        .delete_surrounding_text = &imDeleteSurroundingText,
        .commit = &imCommit,
        .get_input_popup_surface = &imGetInputPopupSurface,
        .grab_keyboard = &imGrabKeyboard,
        .destroy = &imDestroy,
    };
    wl_resource_set_implementation(imRes, &kImIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<InputMethodBinding*>(wl_resource_get_user_data(r));
        if (!bind || !bind->owner) {
            return;
        }
        TextInputMethodGlobal* const owner = bind->owner;
        // Detach any popups and keyboard grabs belonging to this IM.
        for (auto& [pRes, popup] : owner->m_popups) {
            if (popup && popup->im == bind) {
                popup->im = nullptr;
                owner->updatePopup(*popup);
            }
        }
        for (auto& [gRes, grab] : owner->m_keyboardGrabs) {
            if (grab && grab->im == bind) {
                grab->im = nullptr;
                grab->inert = true;
                if (owner->m_activeGrab == grab.get()) {
                    owner->m_activeGrab = nullptr;
                    if (owner->m_compositor) {
                        owner->m_compositor->seat().sendModifiers(owner->m_compositor->input().keymap().wireState());
                    }
                }
            }
        }
        if (owner->m_activeInputMethod == bind) {
            owner->m_activeInputMethod = nullptr;
            // Clear any in-progress preedit on the active text input.
            if (owner->m_activeTextInput && owner->m_activeTextInput->resource) {
                zwp_text_input_v3_send_done(owner->m_activeTextInput->resource, owner->m_activeTextInput->commitSerial);
            }
        }
        owner->m_inputMethods.erase(r);
    });

    if (raw->inert) {
        zwp_input_method_v2_send_unavailable(imRes);
        return;
    }

    self->m_activeInputMethod = raw;
    if (self->m_activeTextInput && self->m_activeTextInput->current.enabled) {
        self->syncInputMethodFromTextInput(*self->m_activeTextInput, /*sendActivate=*/true);
        self->updateAllPopups();
    }
}

void TextInputMethodGlobal::imCommitString(wl_client*, wl_resource* resource, const char* text)
{
    auto* im = static_cast<InputMethodBinding*>(wl_resource_get_user_data(resource));
    if (!im || im->inert) {
        return;
    }
    im->pending.commitString = clampUtf8Bytes(text, MaxUtf8TextBytes);
    im->pending.hasCommitString = true;
}

void TextInputMethodGlobal::imSetPreeditString(wl_client*, wl_resource* resource, const char* text,
                                               std::int32_t cursorBegin, std::int32_t cursorEnd)
{
    auto* im = static_cast<InputMethodBinding*>(wl_resource_get_user_data(resource));
    if (!im || im->inert) {
        return;
    }
    im->pending.preeditText = clampUtf8Bytes(text, MaxUtf8TextBytes);
    const std::int32_t maxOffset = static_cast<std::int32_t>(im->pending.preeditText.size());
    if (cursorBegin == -1 && cursorEnd == -1) {
        im->pending.preeditCursorBegin = -1;
        im->pending.preeditCursorEnd = -1;
    } else {
        im->pending.preeditCursorBegin = std::clamp(cursorBegin, 0, maxOffset);
        im->pending.preeditCursorEnd = std::clamp(cursorEnd, 0, maxOffset);
    }
    im->pending.hasPreedit = true;
}

void TextInputMethodGlobal::imDeleteSurroundingText(wl_client*, wl_resource* resource, std::uint32_t beforeLength,
                                                    std::uint32_t afterLength)
{
    auto* im = static_cast<InputMethodBinding*>(wl_resource_get_user_data(resource));
    if (!im || im->inert) {
        return;
    }
    im->pending.deleteBefore = beforeLength;
    im->pending.deleteAfter = afterLength;
    im->pending.hasDeleteSurrounding = true;
}

void TextInputMethodGlobal::imCommit(wl_client*, wl_resource* resource, std::uint32_t serial)
{
    auto* im = static_cast<InputMethodBinding*>(wl_resource_get_user_data(resource));
    if (!im || !im->owner) {
        return;
    }
    const InputMethodPending pendingCopy = std::move(im->pending);
    im->pending = InputMethodPending{};

    if (im->inert || !im->active || serial != im->doneSerial) {
        return;
    }
    TextInputBinding* const ti = im->owner->m_activeTextInput;
    if (!ti || !ti->resource || !ti->current.enabled) {
        return;
    }
    if (pendingCopy.hasPreedit) {
        zwp_text_input_v3_send_preedit_string(ti->resource, pendingCopy.preeditText.c_str(),
                                              pendingCopy.preeditCursorBegin, pendingCopy.preeditCursorEnd);
    }
    if (pendingCopy.hasCommitString) {
        zwp_text_input_v3_send_commit_string(ti->resource, pendingCopy.commitString.c_str());
    }
    if (pendingCopy.hasDeleteSurrounding) {
        zwp_text_input_v3_send_delete_surrounding_text(ti->resource, pendingCopy.deleteBefore, pendingCopy.deleteAfter);
    }
    zwp_text_input_v3_send_done(ti->resource, ti->commitSerial);
}

void TextInputMethodGlobal::imGetInputPopupSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                   wl_resource* surfaceRes)
{
    auto* im = static_cast<InputMethodBinding*>(wl_resource_get_user_data(resource));
    if (!im || !im->owner || !im->owner->m_compositor) {
        return;
    }
    TextInputMethodGlobal* const self = im->owner;

    SurfaceId surfId;
    if (!im->inert) {
        surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
        SurfaceHot* const sh = surfId.isValid() ? self->m_compositor->surfaces().hot(surfId) : nullptr;
        if (!sh) {
            return;
        }
        if (sh->role != SurfaceRole::None || sh->xdgSurface.isValid()) {
            wl_resource_post_error(resource, ZWP_INPUT_METHOD_V2_ERROR_ROLE, "wl_surface already has another role");
            return;
        }
        sh->role = SurfaceRole::InputPopup;
        self->m_compositor->scene().reparent(sh->containerNode, self->m_compositor->layerRoot(3));
        self->m_compositor->scene().setEnabled(sh->containerNode, false);
        self->m_compositor->scene().setEnabled(sh->contentNode, false);
    }

    wl_resource* const popupRes =
        wl_resource_create(client, &zwp_input_popup_surface_v2_interface, wl_resource_get_version(resource), id);
    if (!popupRes) {
        if (surfId.isValid()) {
            if (SurfaceHot* const sh = self->m_compositor->surfaces().hot(surfId)) {
                self->m_compositor->scene().reparent(sh->containerNode, self->m_compositor->scene().root());
                sh->role = SurfaceRole::None;
            }
        }
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<PopupBinding>();
    binding->owner = self;
    binding->im = im->inert ? nullptr : im;
    binding->resource = popupRes;
    binding->surface = surfId;
    PopupBinding* const raw = binding.get();
    self->m_popups.emplace(popupRes, std::move(binding));

    static constexpr struct zwp_input_popup_surface_v2_interface kPopupIface = {
        .destroy = &popupDestroy,
    };
    wl_resource_set_implementation(popupRes, &kPopupIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<PopupBinding*>(wl_resource_get_user_data(r));
        if (!bind || !bind->owner) {
            return;
        }
        TextInputMethodGlobal* const owner = bind->owner;
        owner->detachPopupSurface(*bind);
        owner->m_popups.erase(r);
    });

    if (!im->inert) {
        self->updatePopup(*raw);
    }
}

void TextInputMethodGlobal::imGrabKeyboard(wl_client* client, wl_resource* resource, std::uint32_t keyboardId)
{
    auto* im = static_cast<InputMethodBinding*>(wl_resource_get_user_data(resource));
    if (!im || !im->owner || !im->owner->m_compositor) {
        return;
    }
    TextInputMethodGlobal* const self = im->owner;
    wl_resource* const grabRes = wl_resource_create(client, &zwp_input_method_keyboard_grab_v2_interface,
                                                    wl_resource_get_version(resource), keyboardId);
    if (!grabRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<KeyboardGrabBinding>();
    binding->owner = self;
    binding->im = im->inert ? nullptr : im;
    binding->resource = grabRes;
    binding->inert = im->inert;
    KeyboardGrabBinding* const raw = binding.get();
    self->m_keyboardGrabs.emplace(grabRes, std::move(binding));

    static constexpr struct zwp_input_method_keyboard_grab_v2_interface kGrabIface = {
        .release = &grabRelease,
    };
    wl_resource_set_implementation(grabRes, &kGrabIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<KeyboardGrabBinding*>(wl_resource_get_user_data(r));
        if (!bind || !bind->owner) {
            return;
        }
        TextInputMethodGlobal* const owner = bind->owner;
        if (owner->m_activeGrab == bind) {
            owner->m_activeGrab = nullptr;
            if (owner->m_compositor) {
                owner->m_compositor->seat().sendModifiers(owner->m_compositor->input().keymap().wireState());
            }
        }
        owner->m_keyboardGrabs.erase(r);
    });

    if (raw->inert) {
        return;
    }

    if (self->m_activeGrab && self->m_activeGrab != raw) {
        self->m_activeGrab->inert = true;
    }
    self->m_activeGrab = raw;

    self->sendKeymapToGrab(grabRes);
    self->sendRepeatInfoToGrab(grabRes);
    self->sendModifiersToGrab(grabRes, self->m_compositor->input().keymap().wireState());
}

void TextInputMethodGlobal::imDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void TextInputMethodGlobal::popupDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void TextInputMethodGlobal::grabRelease(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace Phosphor
