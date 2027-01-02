// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlSeat.h>

#include <core/Compositor.h>

#include "cursor-shape-v1-server-protocol.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-server-protocol.h"
#include "pointer-constraints-unstable-v1-server-protocol.h"
#include "relative-pointer-unstable-v1-server-protocol.h"
#include "virtual-keyboard-unstable-v1-server-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-server-protocol.h"
#include <wayland-server-protocol.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>
#include <unistd.h>
#include <utility>

namespace Phosphor {

namespace {

constexpr std::uint32_t MaxVirtualKeymapBytes = 4u * 1024u * 1024u;
constexpr std::uint32_t MaxCursorShapeV1 = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT;
#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION
constexpr std::uint32_t MaxCursorShapeV2 = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE;
#endif

[[nodiscard]] std::uint32_t maxSeatVersion() noexcept
{
#if defined(WL_POINTER_WARP_SINCE_VERSION)
    constexpr std::uint32_t kTarget = WlSeatGlobal::SeatVersion;
#elif defined(WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION)
    constexpr std::uint32_t kTarget = 10;
#else
    constexpr std::uint32_t kTarget = 9;
#endif
    return std::min<std::uint32_t>(kTarget, static_cast<std::uint32_t>(wl_seat_interface.version));
}

[[nodiscard]] std::uint32_t maxCursorShapeVersion() noexcept
{
#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION
    constexpr std::uint32_t kTarget = WlSeatGlobal::CursorShapeVersion;
#else
    constexpr std::uint32_t kTarget = 1;
#endif
    return std::min<std::uint32_t>(kTarget, static_cast<std::uint32_t>(wp_cursor_shape_manager_v1_interface.version));
}

struct ScopedFd
{
    int fd = -1;
    explicit ScopedFd(int f) noexcept
        : fd(f)
    {
    }
    ~ScopedFd()
    {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
};

} // namespace

WlSeatGlobal::~WlSeatGlobal()
{
    destroy();
}

bool WlSeatGlobal::init(Compositor& compositor, wl_display* display)
{
    if (!display) {
        return false;
    }
    m_compositor = &compositor;
    m_seatGlobal = wl_global_create(display, &wl_seat_interface, static_cast<int>(maxSeatVersion()), this,
                                    &WlSeatGlobal::bindSeat);
    m_relPtrGlobal = wl_global_create(display, &zwp_relative_pointer_manager_v1_interface, RelativePointerVersion, this,
                                      &WlSeatGlobal::bindRelativePointerMgr);
    m_constraintsGlobal = wl_global_create(display, &zwp_pointer_constraints_v1_interface, PointerConstraintsVersion,
                                           this, &WlSeatGlobal::bindPointerConstraints);
    m_cursorShapeGlobal =
        wl_global_create(display, &wp_cursor_shape_manager_v1_interface, static_cast<int>(maxCursorShapeVersion()),
                         this, &WlSeatGlobal::bindCursorShapeMgr);
    m_shortcutsInhibitGlobal = wl_global_create(display, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface,
                                                ShortcutsInhibitVersion, this, &WlSeatGlobal::bindShortcutsInhibitMgr);
    m_virtualKeyboardGlobal = wl_global_create(display, &zwp_virtual_keyboard_manager_v1_interface,
                                               VirtualKeyboardVersion, this, &WlSeatGlobal::bindVirtualKeyboardMgr);
    m_virtualPointerGlobal = wl_global_create(display, &zwlr_virtual_pointer_manager_v1_interface,
                                              VirtualPointerVersion, this, &WlSeatGlobal::bindVirtualPointerMgr);

    if (!m_seatGlobal || !m_relPtrGlobal || !m_constraintsGlobal || !m_cursorShapeGlobal || !m_shortcutsInhibitGlobal
        || !m_virtualKeyboardGlobal || !m_virtualPointerGlobal) {
        destroy();
        return false;
    }
    return true;
}

void WlSeatGlobal::destroy()
{
    auto destroyGlobal = [](wl_global*& g) {
        if (g) {
            wl_global_destroy(g);
            g = nullptr;
        }
    };
    destroyGlobal(m_virtualPointerGlobal);
    destroyGlobal(m_virtualKeyboardGlobal);
    destroyGlobal(m_shortcutsInhibitGlobal);
    destroyGlobal(m_cursorShapeGlobal);
    destroyGlobal(m_constraintsGlobal);
    destroyGlobal(m_relPtrGlobal);
    destroyGlobal(m_seatGlobal);
    m_activeConstraint = nullptr;
}

void WlSeatGlobal::clearBindings()
{
    m_activeConstraint = nullptr;
    m_virtualPointerBindings.clear();
    m_virtualKeyboardBindings.clear();
    m_inhibitorBindings.clear();
    m_constraintBindings.clear();
    for (auto& [res, bind] : m_cursorShapeBindings) {
        if (bind && bind->tabletToolRes) {
            wl_list_remove(&bind->tabletToolDestroyListener.link);
            bind->tabletToolRes = nullptr;
        }
        wl_resource_set_user_data(res, nullptr);
    }
    m_cursorShapeBindings.clear();
    m_relPtrBindings.clear();
    m_touchBindings.clear();
    m_keyboardBindings.clear();
    m_pointerBindings.clear();
    m_seatBindings.clear();
    m_sentModifiers = {};
    m_compositor = nullptr;
    m_pointerFrameDirty = false;
    m_hasTouchCapability = false;
    m_touchDirtyClients.clear();
    m_hasLastButtonPress = false;
    m_lastButtonSerial = 0;
    m_lastButtonClient = nullptr;
    m_lastButtonSurface = {};
    m_lastButtonCode = 0;
    clearPointerFocusEnterSerials();
}

bool WlSeatGlobal::isPrivilegedGlobal(const wl_global* global) const noexcept
{
    return global != nullptr && (global == m_virtualKeyboardGlobal || global == m_virtualPointerGlobal);
}

wl_resource* WlSeatGlobal::surfaceResource(SurfaceId surfaceId) const noexcept
{
    if (!m_compositor || !surfaceId.isValid()) {
        return nullptr;
    }
    const SurfaceCold* const sc = m_compositor->surfaces().cold(surfaceId);
    return sc ? sc->resource : nullptr;
}

wl_client* WlSeatGlobal::surfaceClient(SurfaceId surfaceId) const noexcept
{
    wl_resource* const res = surfaceResource(surfaceId);
    return res ? wl_resource_get_client(res) : nullptr;
}

RectI WlSeatGlobal::shownSurfaceRect(SurfaceId surfaceId) const noexcept
{
    const RectI rect = surfaceGlobalRect(surfaceId);
    const SurfaceHot* const sh = m_compositor ? m_compositor->surfaces().hot(surfaceId) : nullptr;
    const RectI crop = sh ? m_compositor->scene().cropOf(sh->contentNode) : RectI{};
    return crop.isEmpty() ? rect : rect.intersected(crop);
}

RectI WlSeatGlobal::surfaceGlobalRect(SurfaceId surfaceId) const noexcept
{
    if (!m_compositor || !surfaceId.isValid()) {
        return {};
    }
    const SurfaceHot* const sh = m_compositor->surfaces().hot(surfaceId);
    if (!sh || !sh->committed.mapped) {
        return {};
    }
    return m_compositor->scene().globalGeometry(sh->contentNode);
}

void WlSeatGlobal::sendKeymapToKeyboard(wl_resource* keyboardRes)
{
    if (!m_compositor || !keyboardRes) {
        return;
    }
    const XkbKeymapState& km = m_compositor->input().keymap();
    if (!km.isValid()) {
        return;
    }
    wl_keyboard_send_keymap(keyboardRes, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, km.keymapFd(), km.keymapSize());
}

void WlSeatGlobal::sendRepeatInfoToKeyboard(wl_resource* keyboardRes)
{
    if (!m_compositor || !keyboardRes) {
        return;
    }
    if (wl_resource_get_version(keyboardRes) < WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
        return;
    }
    const KeyboardConfig& cfg = m_compositor->input().keyboardConfig();
    wl_keyboard_send_repeat_info(keyboardRes, cfg.repeatRate, cfg.repeatDelayMs);
}

void WlSeatGlobal::broadcastKeymap()
{
    if (m_compositor) {
        m_sentModifiers = m_compositor->input().keymap().wireState();
    }
    for (auto& [res, binding] : m_keyboardBindings) {
        sendKeymapToKeyboard(res);
    }
}

void WlSeatGlobal::broadcastRepeatInfo()
{
    for (auto& [res, binding] : m_keyboardBindings) {
        sendRepeatInfoToKeyboard(res);
    }
}

void WlSeatGlobal::sendKeyboardEnterToClient(wl_client* client, wl_resource* surfaceRes, std::uint32_t serial)
{
    if (!m_compositor || !client || !surfaceRes) {
        return;
    }
    recordInputSerial(client, serial);
    m_keyboardEnterSerial = serial;
    wl_array keys;
    wl_array_init(&keys);
    for (const std::uint32_t keycode : m_compositor->input().pressedKeys()) {
        if (m_compositor->input().isKeySuppressed(keycode) || m_compositor->isKeyOverviewConsumed(keycode)
            || m_compositor->textInputMethod().isKeyGrabbed(keycode)) {
            continue;
        }
        if (void* ptr = wl_array_add(&keys, sizeof(std::uint32_t))) {
            std::memcpy(ptr, &keycode, sizeof(std::uint32_t));
        }
    }
    const XkbModifierWireState mods = m_compositor->input().keymap().wireState();
    for (auto& [res, binding] : m_keyboardBindings) {
        if (binding && binding->client == client) {
            wl_keyboard_send_enter(res, serial, surfaceRes, &keys);
            wl_keyboard_send_modifiers(res, serial, mods.depressed, mods.latched, mods.locked, mods.group);
        }
    }
    wl_array_release(&keys);
}

void WlSeatGlobal::setKeyboardFocus(SurfaceId surfaceId)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId oldFocus = m_compositor->input().keyboardFocus();
    if (oldFocus == surfaceId) {
        return;
    }

    if (oldFocus.isValid()) {
        if (wl_resource* oldRes = surfaceResource(oldFocus)) {
            wl_client* const oldClient = wl_resource_get_client(oldRes);
            const std::uint32_t leaveSerial = m_compositor->display().nextSerial();
            for (auto& [res, binding] : m_keyboardBindings) {
                if (binding && binding->client == oldClient) {
                    wl_keyboard_send_leave(res, leaveSerial, oldRes);
                }
            }
        }
    }

    m_compositor->input().setKeyboardFocus(surfaceId);
    updateInhibitorsForFocus(surfaceId);
    // The enter brings the modifiers of the keymap. A release that moves the focus, as at the end of Alt+Tab, sends no
    // other event for them.
    const XkbModifierWireState mods = m_compositor->input().keymap().wireState();
    const bool isChanged = std::exchange(m_sentModifiers, mods) != mods;
    m_compositor->dataDevice().onKeyboardFocusChanged(surfaceId);

    if (surfaceId.isValid()) {
        if (wl_resource* newRes = surfaceResource(surfaceId)) {
            wl_client* const newClient = wl_resource_get_client(newRes);
            const std::uint32_t enterSerial = m_compositor->display().nextSerial();
            sendKeyboardEnterToClient(newClient, newRes, enterSerial);
        }
    }
    if (isChanged) {
        m_compositor->dataDevice().onModifiersChanged();
    }
    m_compositor->textInputMethod().onKeyboardFocusChanged(oldFocus, surfaceId);
}

void WlSeatGlobal::sendKey(std::uint32_t timeMs, std::uint32_t evdevKeycode, bool pressed)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId focus = m_compositor->input().keyboardFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    const std::uint32_t state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;
    for (auto& [res, binding] : m_keyboardBindings) {
        if (binding && binding->client == client) {
            wl_keyboard_send_key(res, serial, timeMs, evdevKeycode, state);
        }
    }
    recordInputSerial(client, serial, pressed);
}

void WlSeatGlobal::sendKeyRepeat(std::uint32_t timeMs, std::uint32_t evdevKeycode)
{
#ifdef WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION
    if (!m_compositor || m_compositor->input().keyboardConfig().repeatRate != 0) {
        return;
    }
    const SurfaceId focus = m_compositor->input().keyboardFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    for (auto& [res, binding] : m_keyboardBindings) {
        if (binding && binding->client == client
            && wl_resource_get_version(res) >= WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION) {
            wl_keyboard_send_key(res, serial, timeMs, evdevKeycode, WL_KEYBOARD_KEY_STATE_REPEATED);
        }
    }
    recordInputSerial(client, serial);
#else
    (void)timeMs;
    (void)evdevKeycode;
#endif
}

void WlSeatGlobal::sendModifiers(const XkbModifierWireState& mods)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId focus = m_compositor->input().keyboardFocus();
    sendModifiersTo(surfaceClient(focus), mods);
    m_sentModifiers = mods;
    m_compositor->dataDevice().onModifiersChanged();
}

void WlSeatGlobal::sendModifiersTo(wl_client* client, const XkbModifierWireState& mods)
{
    if (!m_compositor || !client) {
        return;
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    for (auto& [res, binding] : m_keyboardBindings) {
        if (binding && binding->client == client) {
            wl_keyboard_send_modifiers(res, serial, mods.depressed, mods.latched, mods.locked, mods.group);
        }
    }
}

void WlSeatGlobal::recordPointerFocusEnterSerial(wl_client* client, std::uint32_t serial) noexcept
{
    if (!client) {
        return;
    }
    recordInputSerial(client, serial);
    if (m_pointerFocusSerialClient != client) {
        m_pointerFocusSerialClient = client;
        m_pointerFocusEnterSerialCount = 0;
        m_pointerFocusEnterSerialNext = 0;
    }
    m_pointerFocusEnterSerials[m_pointerFocusEnterSerialNext] = serial;
    m_pointerFocusEnterSerialNext =
        static_cast<std::uint8_t>((m_pointerFocusEnterSerialNext + 1u) % MaxPointerFocusEnterSerials);
    if (m_pointerFocusEnterSerialCount < MaxPointerFocusEnterSerials) {
        ++m_pointerFocusEnterSerialCount;
    }
}

void WlSeatGlobal::clearPointerFocusEnterSerials() noexcept
{
    m_pointerFocusSerialClient = nullptr;
    m_pointerFocusEnterSerialCount = 0;
    m_pointerFocusEnterSerialNext = 0;
}

void WlSeatGlobal::sendPointerEnterToClient(wl_client* client, wl_resource* surfaceRes, double localX, double localY,
                                            std::uint32_t serial)
{
    if (!client || !surfaceRes) {
        return;
    }
    const wl_fixed_t fx = wl_fixed_from_double(localX);
    const wl_fixed_t fy = wl_fixed_from_double(localY);
    bool delivered = false;
    for (auto& [res, binding] : m_pointerBindings) {
        if (binding && binding->client == client) {
            binding->hasEnterSerial = true;
            binding->lastEnterSerial = serial;
            wl_pointer_send_enter(res, serial, surfaceRes, fx, fy);
            if (wl_resource_get_version(res) >= WL_POINTER_FRAME_SINCE_VERSION) {
                wl_pointer_send_frame(res);
            }
            delivered = true;
        }
    }
    if (delivered) {
        recordPointerFocusEnterSerial(client, serial);
    }
}

void WlSeatGlobal::setPointerFocus(SurfaceId surfaceId, double localX, double localY)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId oldFocus = m_compositor->input().pointerFocus();
    if (oldFocus == surfaceId) {
        return;
    }

    m_pointerFrameDirty = false;
    m_compositor->pointerGestures().onPointerFocusChanged(surfaceId);
    if (m_activeConstraint && m_activeConstraint->surface != surfaceId) {
        // When switching focus to another valid surface, do not warp pointer coordinates to the
        // old surface's cursor hint, and never send wl_pointer.motion immediately before leave.
        deactivateConstraint(*m_activeConstraint, /*sendEvent=*/true,
                             /*applyCursorHint=*/!surfaceId.isValid(), /*sendHintMotion=*/false);
    }

    wl_client* oldClient = nullptr;
    if (oldFocus.isValid()) {
        if (wl_resource* oldRes = surfaceResource(oldFocus)) {
            oldClient = wl_resource_get_client(oldRes);
            const std::uint32_t leaveSerial = m_compositor->display().nextSerial();
            for (auto& [res, binding] : m_pointerBindings) {
                if (binding && binding->client == oldClient) {
                    binding->hasEnterSerial = false;
                    binding->lastEnterSerial = 0;
                    wl_pointer_send_leave(res, leaveSerial, oldRes);
                    if (wl_resource_get_version(res) >= WL_POINTER_FRAME_SINCE_VERSION) {
                        wl_pointer_send_frame(res);
                    }
                }
            }
        }
    }

    m_compositor->input().setPointerFocus(surfaceId);

    wl_client* newClient = nullptr;
    if (surfaceId.isValid()) {
        if (wl_resource* newRes = surfaceResource(surfaceId)) {
            newClient = wl_resource_get_client(newRes);
            if (newClient != m_pointerFocusSerialClient) {
                clearPointerFocusEnterSerials();
            }
            double wireX = localX;
            double wireY = localY;
            if (const SurfaceHot* const sh = m_compositor->surfaces().hot(surfaceId);
                sh && sh->committed.xwaylandScale > 1.0001) {
                wireX *= sh->committed.xwaylandScale;
                wireY *= sh->committed.xwaylandScale;
            }
            const std::uint32_t enterSerial = m_compositor->display().nextSerial();
            sendPointerEnterToClient(newClient, newRes, wireX, wireY, enterSerial);
        } else {
            clearPointerFocusEnterSerials();
        }
    } else {
        clearPointerFocusEnterSerials();
    }

    if (!surfaceId.isValid() || oldClient != newClient) {
        m_compositor->input().cursorState() = PointerCursorState{};
        m_compositor->notifyCursorChanged();
    }

    // Activate any matching constraint strictly AFTER wl_pointer.enter + frame
    // (pointer-constraints-unstable-v1 guarantees focus precedes locked/confined).
    activateConstraintForFocus(surfaceId);
}

void WlSeatGlobal::sendPointerMotion(std::uint32_t timeMs, double localX, double localY)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    double wireX = localX;
    double wireY = localY;
    if (const SurfaceHot* const sh = m_compositor->surfaces().hot(focus); sh && sh->committed.xwaylandScale > 1.0001) {
        wireX *= sh->committed.xwaylandScale;
        wireY *= sh->committed.xwaylandScale;
    }
    const wl_fixed_t fx = wl_fixed_from_double(wireX);
    const wl_fixed_t fy = wl_fixed_from_double(wireY);
    for (auto& [res, binding] : m_pointerBindings) {
        if (binding && binding->client == client) {
            wl_pointer_send_motion(res, timeMs, fx, fy);
            m_pointerFrameDirty = true;
        }
    }
}

void WlSeatGlobal::sendPointerWarp(double localX, double localY)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    // wl_pointer.warp must not occur in the same wl_pointer.frame as enter or motion.
    if (m_pointerFrameDirty) {
        sendPointerFrame();
    }
    double wireX = localX;
    double wireY = localY;
    if (const SurfaceHot* const sh = m_compositor->surfaces().hot(focus); sh && sh->committed.xwaylandScale > 1.0001) {
        wireX *= sh->committed.xwaylandScale;
        wireY *= sh->committed.xwaylandScale;
    }
    const wl_fixed_t fx = wl_fixed_from_double(wireX);
    const wl_fixed_t fy = wl_fixed_from_double(wireY);
    const auto timeMs = static_cast<std::uint32_t>(m_compositor->currentMonotonicNs() / 1'000'000ULL);
    for (auto& [res, binding] : m_pointerBindings) {
        if (!binding || binding->client != client) {
            continue;
        }
        const int ver = wl_resource_get_version(res);
#ifdef WL_POINTER_WARP_SINCE_VERSION
        if (ver >= WL_POINTER_WARP_SINCE_VERSION) {
            wl_pointer_send_warp(res, fx, fy);
            wl_pointer_send_frame(res);
            continue;
        }
#endif
        wl_pointer_send_motion(res, timeMs, fx, fy);
        if (ver >= WL_POINTER_FRAME_SINCE_VERSION) {
            wl_pointer_send_frame(res);
        }
    }
}

void WlSeatGlobal::sendRelativeMotion(std::uint64_t timeUsec, double dx, double dy, double dxUnaccel, double dyUnaccel)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    const std::uint32_t hi = static_cast<std::uint32_t>(timeUsec >> 32);
    const std::uint32_t lo = static_cast<std::uint32_t>(timeUsec & 0xFFFFFFFFu);
    const wl_fixed_t fdx = wl_fixed_from_double(dx);
    const wl_fixed_t fdy = wl_fixed_from_double(dy);
    const wl_fixed_t fdxu = wl_fixed_from_double(dxUnaccel);
    const wl_fixed_t fdyu = wl_fixed_from_double(dyUnaccel);
    for (auto& [res, binding] : m_relPtrBindings) {
        if (binding && binding->client == client) {
            zwp_relative_pointer_v1_send_relative_motion(res, hi, lo, fdx, fdy, fdxu, fdyu);
        }
    }
}

void WlSeatGlobal::sendPointerButton(std::uint32_t timeMs, std::uint32_t button, bool pressed)
{
    if (!m_compositor) {
        return;
    }
    auto clearLastButtonPress = [this]() {
        m_hasLastButtonPress = false;
        m_lastButtonSerial = 0;
        m_lastButtonClient = nullptr;
        m_lastButtonSurface = {};
        m_lastButtonCode = 0;
    };
    if (!pressed && m_hasLastButtonPress && button == m_lastButtonCode) {
        clearLastButtonPress();
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        if (pressed) {
            clearLastButtonPress();
        }
        return;
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    const std::uint32_t state = pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED;
    recordInputSerial(client, serial, pressed);
    bool delivered = false;
    for (auto& [res, binding] : m_pointerBindings) {
        if (binding && binding->client == client) {
            wl_pointer_send_button(res, serial, timeMs, button, state);
            m_pointerFrameDirty = true;
            delivered = true;
        }
    }
    if (pressed) {
        if (delivered) {
            m_hasLastButtonPress = true;
            m_lastButtonSerial = serial;
            m_lastButtonClient = client;
            m_lastButtonSurface = focus;
            m_lastButtonCode = button;
        } else {
            clearLastButtonPress();
        }
    }
}

bool WlSeatGlobal::matchesLastButtonPress(wl_client* client, std::uint32_t serial,
                                          std::uint32_t* outButton) const noexcept
{
    if (!m_hasLastButtonPress || !client || serial == 0) {
        return false;
    }
    if (m_lastButtonClient != client || m_lastButtonSerial != serial) {
        return false;
    }
    if (outButton) {
        *outButton = m_lastButtonCode;
    }
    return true;
}

void WlSeatGlobal::recordInputSerial(wl_client* client, std::uint32_t serial, bool press) noexcept
{
    if (press) {
        dropInputSerialsOfOthers(client);
    }
    m_inputSerials[m_inputSerialNext] = {.client = client, .serial = serial};
    m_inputSerialNext = (m_inputSerialNext + 1) % MaxInputSerials;
}

void WlSeatGlobal::dropInputSerialsOfOthers(const wl_client* client) noexcept
{
    std::replace_if(
        m_inputSerials.begin(), m_inputSerials.end(),
        [client](const InputSerial& input) {
            return input.client != client;
        },
        InputSerial{});
}

void WlSeatGlobal::recordPressFor(SurfaceId surfaceId) noexcept
{
    if (const wl_client* const client = surfaceClient(surfaceId)) {
        dropInputSerialsOfOthers(client);
    }
}

bool WlSeatGlobal::isRecentInputSerial(wl_client* client, std::uint32_t serial) const noexcept
{
    if (!client || serial == 0) {
        return false;
    }
    if (serial == m_keyboardEnterSerial && m_compositor
        && surfaceClient(m_compositor->input().keyboardFocus()) == client) {
        // Some clients give this one for each request, however much the user typed since.
        return true;
    }
    return std::any_of(m_inputSerials.begin(), m_inputSerials.end(), [&](const InputSerial& input) {
        return input.client == client && input.serial == serial;
    });
}

bool WlSeatGlobal::matchesPointerWarpSerial(wl_resource* pointerRes, wl_client* client,
                                            std::uint32_t serial) const noexcept
{
    if (!pointerRes || !client || m_pointerFocusSerialClient != client) {
        return false;
    }
    const auto it = m_pointerBindings.find(pointerRes);
    if (it == m_pointerBindings.end() || !it->second || it->second->client != client) {
        return false;
    }
    for (std::uint8_t i = 0; i < m_pointerFocusEnterSerialCount; ++i) {
        if (m_pointerFocusEnterSerials[i] == serial) {
            return true;
        }
    }
    return false;
}

void WlSeatGlobal::sendPointerAxis(std::uint32_t timeMs, std::uint32_t axis, double value)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    const wl_fixed_t fv = wl_fixed_from_double(value);
    for (auto& [res, binding] : m_pointerBindings) {
        if (binding && binding->client == client) {
            wl_pointer_send_axis(res, timeMs, axis, fv);
            m_pointerFrameDirty = true;
        }
    }
}

void WlSeatGlobal::sendPointerAxisSource(std::uint32_t source)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    const int minVer = (source == WL_POINTER_AXIS_SOURCE_WHEEL_TILT) ? WL_POINTER_AXIS_SOURCE_WHEEL_TILT_SINCE_VERSION
                                                                     : WL_POINTER_AXIS_SOURCE_SINCE_VERSION;
    for (auto& [res, binding] : m_pointerBindings) {
        if (binding && binding->client == client && wl_resource_get_version(res) >= minVer) {
            wl_pointer_send_axis_source(res, source);
            m_pointerFrameDirty = true;
        }
    }
}

void WlSeatGlobal::sendPointerAxisStop(std::uint32_t timeMs, std::uint32_t axis)
{
    if (!m_compositor) {
        return;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    for (auto& [res, binding] : m_pointerBindings) {
        if (binding && binding->client == client
            && wl_resource_get_version(res) >= WL_POINTER_AXIS_STOP_SINCE_VERSION) {
            wl_pointer_send_axis_stop(res, timeMs, axis);
            m_pointerFrameDirty = true;
        }
    }
}

void WlSeatGlobal::sendPointerAxisDiscrete(std::uint32_t axis, std::int32_t discrete)
{
    if (!m_compositor || discrete == 0) {
        return;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    const std::int64_t scaled = static_cast<std::int64_t>(discrete) * 120LL;
    const std::int32_t value120 = static_cast<std::int32_t>(std::clamp<std::int64_t>(
        scaled, std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()));
    for (auto& [res, binding] : m_pointerBindings) {
        if (!binding || binding->client != client) {
            continue;
        }
        const int ver = wl_resource_get_version(res);
        if (ver >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION) {
            wl_pointer_send_axis_value120(res, axis, value120);
            m_pointerFrameDirty = true;
        } else if (ver >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION) {
            wl_pointer_send_axis_discrete(res, axis, discrete);
            m_pointerFrameDirty = true;
        }
    }
}

void WlSeatGlobal::sendPointerAxisValue120(std::uint32_t axis, std::int32_t value120)
{
    if (!m_compositor || value120 == 0) {
        return;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    for (auto& [res, binding] : m_pointerBindings) {
        if (!binding || binding->client != client) {
            continue;
        }
        const int ver = wl_resource_get_version(res);
        if (ver >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION) {
            wl_pointer_send_axis_value120(res, axis, value120);
            m_pointerFrameDirty = true;
        } else if (ver >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION) {
            const std::int32_t disc = value120 / 120 != 0 ? value120 / 120 : (value120 > 0 ? 1 : -1);
            wl_pointer_send_axis_discrete(res, axis, disc);
            m_pointerFrameDirty = true;
        }
    }
}

void WlSeatGlobal::sendPointerFrame()
{
    if (!m_compositor || !m_pointerFrameDirty) {
        return;
    }
    m_pointerFrameDirty = false;
    const SurfaceId focus = m_compositor->input().pointerFocus();
    wl_client* const client = surfaceClient(focus);
    if (!client) {
        return;
    }
    for (auto& [res, binding] : m_pointerBindings) {
        if (binding && binding->client == client && wl_resource_get_version(res) >= WL_POINTER_FRAME_SINCE_VERSION) {
            wl_pointer_send_frame(res);
        }
    }
}

std::uint32_t WlSeatGlobal::seatCapabilities() const noexcept
{
    std::uint32_t caps = WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD;
    if (m_hasTouchCapability) {
        caps |= WL_SEAT_CAPABILITY_TOUCH;
    }
    return caps;
}

void WlSeatGlobal::setHasTouchCapability(bool hasTouch)
{
    if (m_hasTouchCapability == hasTouch) {
        return;
    }
    m_hasTouchCapability = hasTouch;
    const std::uint32_t caps = seatCapabilities();
    for (auto& [res, binding] : m_seatBindings) {
        if (!binding) {
            continue;
        }
        if (hasTouch) {
            binding->everAdvertisedTouch = true;
        }
        wl_seat_send_capabilities(res, caps);
    }
}

void WlSeatGlobal::markTouchClientDirty(wl_client* client)
{
    if (!client) {
        return;
    }
    if (!std::ranges::contains(m_touchDirtyClients, client)) {
        m_touchDirtyClients.push_back(client);
    }
}

std::uint32_t WlSeatGlobal::sendTouchDown(SurfaceId surfaceId, std::uint32_t timeMs, std::int32_t touchId,
                                          double localX, double localY)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return 0;
    }
    wl_resource* const surfRes = surfaceResource(surfaceId);
    if (!surfRes) {
        return 0;
    }
    wl_client* const client = wl_resource_get_client(surfRes);
    if (!client) {
        return 0;
    }
    double wireX = localX;
    double wireY = localY;
    if (const SurfaceHot* const sh = m_compositor->surfaces().hot(surfaceId);
        sh && sh->committed.xwaylandScale > 1.0001) {
        wireX *= sh->committed.xwaylandScale;
        wireY *= sh->committed.xwaylandScale;
    }
    const wl_fixed_t fx = wl_fixed_from_double(wireX);
    const wl_fixed_t fy = wl_fixed_from_double(wireY);
    const std::uint32_t serial = m_compositor->display().nextSerial();
    recordInputSerial(client, serial, /*press=*/true);
    bool delivered = false;
    for (auto& [res, binding] : m_touchBindings) {
        if (binding && binding->client == client) {
            wl_touch_send_down(res, serial, timeMs, surfRes, touchId, fx, fy);
            delivered = true;
        }
    }
    if (delivered) {
        markTouchClientDirty(client);
        return serial;
    }
    return 0;
}

void WlSeatGlobal::sendTouchMotion(SurfaceId surfaceId, std::uint32_t timeMs, std::int32_t touchId, double localX,
                                   double localY)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    wl_client* const client = surfaceClient(surfaceId);
    if (!client) {
        return;
    }
    double wireX = localX;
    double wireY = localY;
    if (const SurfaceHot* const sh = m_compositor->surfaces().hot(surfaceId);
        sh && sh->committed.xwaylandScale > 1.0001) {
        wireX *= sh->committed.xwaylandScale;
        wireY *= sh->committed.xwaylandScale;
    }
    const wl_fixed_t fx = wl_fixed_from_double(wireX);
    const wl_fixed_t fy = wl_fixed_from_double(wireY);
    bool delivered = false;
    for (auto& [res, binding] : m_touchBindings) {
        if (binding && binding->client == client) {
            wl_touch_send_motion(res, timeMs, touchId, fx, fy);
            delivered = true;
        }
    }
    if (delivered) {
        markTouchClientDirty(client);
    }
}

std::uint32_t WlSeatGlobal::sendTouchUp(SurfaceId surfaceId, std::uint32_t timeMs, std::int32_t touchId)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return 0;
    }
    wl_client* const client = surfaceClient(surfaceId);
    if (!client) {
        return 0;
    }
    const std::uint32_t serial = m_compositor->display().nextSerial();
    recordInputSerial(client, serial, /*press=*/false);
    bool delivered = false;
    for (auto& [res, binding] : m_touchBindings) {
        if (binding && binding->client == client) {
            wl_touch_send_up(res, serial, timeMs, touchId);
            delivered = true;
        }
    }
    if (delivered) {
        markTouchClientDirty(client);
        return serial;
    }
    return 0;
}

void WlSeatGlobal::sendTouchFrame()
{
    if (m_touchDirtyClients.empty()) {
        return;
    }
    for (wl_client* const client : m_touchDirtyClients) {
        if (!client) {
            continue;
        }
        for (auto& [res, binding] : m_touchBindings) {
            if (binding && binding->client == client) {
                wl_touch_send_frame(res);
            }
        }
    }
    m_touchDirtyClients.clear();
}

void WlSeatGlobal::sendTouchFrame(SurfaceId surfaceId)
{
    wl_client* const client = surfaceClient(surfaceId);
    if (!client) {
        return;
    }
    for (auto& [res, binding] : m_touchBindings) {
        if (binding && binding->client == client) {
            wl_touch_send_frame(res);
        }
    }
    std::erase(m_touchDirtyClients, client);
}

void WlSeatGlobal::sendTouchCancel(SurfaceId surfaceId)
{
    sendTouchCancelToClient(surfaceClient(surfaceId));
}

void WlSeatGlobal::sendTouchCancelToClient(wl_client* client)
{
    if (!client) {
        return;
    }
    for (auto& [res, binding] : m_touchBindings) {
        if (binding && binding->client == client) {
            wl_touch_send_cancel(res);
        }
    }
    std::erase(m_touchDirtyClients, client);
}

bool WlSeatGlobal::isPointerLocked() const noexcept
{
    return m_activeConstraint != nullptr && m_activeConstraint->active && m_activeConstraint->isLock;
}

bool WlSeatGlobal::constraintContainsPointer(const ConstraintBinding& c, double globalX, double globalY) const noexcept
{
    const RectI surfRect = surfaceGlobalRect(c.surface);
    if (surfRect.isEmpty()) {
        return false;
    }
    const double lx = globalX - static_cast<double>(surfRect.x);
    const double ly = globalY - static_cast<double>(surfRect.y);
    if (lx < 0.0 || ly < 0.0 || lx >= static_cast<double>(surfRect.width)
        || ly >= static_cast<double>(surfRect.height)) {
        return false;
    }
    const RectI shownRect = shownSurfaceRect(c.surface);
    if (globalX < static_cast<double>(shownRect.x) || globalY < static_cast<double>(shownRect.y)
        || globalX >= static_cast<double>(shownRect.right64())
        || globalY >= static_cast<double>(shownRect.bottom64())) {
        return false;
    }
    if (!c.hasRegion) {
        return true;
    }
    if (c.region.isEmpty()) {
        return false;
    }
    double scale = 1.0;
    if (m_compositor) {
        if (const SurfaceHot* const sh = m_compositor->surfaces().hot(c.surface);
            sh && sh->role == SurfaceRole::XwaylandSurface && sh->committed.xwaylandScale > 1.0001) {
            scale = sh->committed.xwaylandScale;
        }
    }
    const std::int32_t ix = static_cast<std::int32_t>(std::floor(lx * scale));
    const std::int32_t iy = static_cast<std::int32_t>(std::floor(ly * scale));
    for (const RectI& r : c.region.rects()) {
        if (r.contains(ix, iy)) {
            return true;
        }
    }
    return false;
}

bool WlSeatGlobal::clampConfinedPointer(double& globalX, double& globalY) const noexcept
{
    if (!m_activeConstraint || !m_activeConstraint->active || m_activeConstraint->isLock) {
        return false;
    }
    const RectI surfRect = surfaceGlobalRect(m_activeConstraint->surface);
    const RectI shownRect = shownSurfaceRect(m_activeConstraint->surface);
    if (shownRect.isEmpty()) {
        return false;
    }

    if (m_activeConstraint->hasRegion) {
        if (m_activeConstraint->region.isEmpty()) {
            return false;
        }
        double scale = 1.0;
        if (m_compositor) {
            if (const SurfaceHot* const sh = m_compositor->surfaces().hot(m_activeConstraint->surface);
                sh && sh->role == SurfaceRole::XwaylandSurface && sh->committed.xwaylandScale > 1.0001) {
                scale = sh->committed.xwaylandScale;
            }
        }
        bool haveBest = false;
        double bestDistSq = 0.0;
        double bestX = globalX;
        double bestY = globalY;
        for (const RectI& r : m_activeConstraint->region.rects()) {
            const std::int32_t rx = static_cast<std::int32_t>(std::floor(static_cast<double>(r.x) / scale));
            const std::int32_t ry = static_cast<std::int32_t>(std::floor(static_cast<double>(r.y) / scale));
            const std::int32_t rx2 = static_cast<std::int32_t>(std::ceil(static_cast<double>(r.right64()) / scale));
            const std::int32_t ry2 = static_cast<std::int32_t>(std::ceil(static_cast<double>(r.bottom64()) / scale));
            const RectI regGlobal{surfRect.x + rx, surfRect.y + ry, std::max<std::int32_t>(0, rx2 - rx),
                                  std::max<std::int32_t>(0, ry2 - ry)};
            const RectI clipped = shownRect.intersected(regGlobal);
            if (clipped.isEmpty()) {
                continue;
            }
            const double minX = static_cast<double>(clipped.x);
            const double minY = static_cast<double>(clipped.y);
            const double maxX = static_cast<double>(clipped.right() - 1);
            const double maxY = static_cast<double>(clipped.bottom() - 1);
            const double cx = std::clamp(globalX, minX, std::max(minX, maxX));
            const double cy = std::clamp(globalY, minY, std::max(minY, maxY));
            const double dx = globalX - cx;
            const double dy = globalY - cy;
            const double distSq = dx * dx + dy * dy;
            if (!haveBest || distSq < bestDistSq) {
                haveBest = true;
                bestDistSq = distSq;
                bestX = cx;
                bestY = cy;
            }
        }
        if (!haveBest) {
            return false;
        }
        globalX = bestX;
        globalY = bestY;
        return true;
    }

    const double minX = static_cast<double>(shownRect.x);
    const double minY = static_cast<double>(shownRect.y);
    const double maxX = static_cast<double>(shownRect.right() - 1);
    const double maxY = static_cast<double>(shownRect.bottom() - 1);
    globalX = std::clamp(globalX, minX, std::max(minX, maxX));
    globalY = std::clamp(globalY, minY, std::max(minY, maxY));
    return true;
}

bool WlSeatGlobal::isShortcutsInhibited(SurfaceId surfaceId) const noexcept
{
    if (!surfaceId.isValid()) {
        return false;
    }
    for (const auto& [res, binding] : m_inhibitorBindings) {
        if (binding && binding->surface == surfaceId && binding->active) {
            return true;
        }
    }
    return false;
}

void WlSeatGlobal::deactivateConstraint(ConstraintBinding& c, bool sendEvent, bool applyCursorHint, bool sendHintMotion)
{
    if (!c.active) {
        return;
    }
    c.active = false;
    if (m_activeConstraint == &c) {
        m_activeConstraint = nullptr;
        if (m_compositor) {
            m_compositor->notifyHostPointerConstraint(HostPointerConstraint::None);
        }
    }
    if (c.oneshot) {
        c.defunct = true;
    }
    if (applyCursorHint && c.isLock && c.hasCursorHint && std::isfinite(c.cursorHintX) && std::isfinite(c.cursorHintY)
        && m_compositor) {
        const RectI surfRect = surfaceGlobalRect(c.surface);
        const RectI shownRect = shownSurfaceRect(c.surface);
        if (!shownRect.isEmpty()) {
            double scale = 1.0;
            if (const SurfaceHot* const sh = m_compositor->surfaces().hot(c.surface);
                sh && sh->role == SurfaceRole::XwaylandSurface && sh->committed.xwaylandScale > 1.0001) {
                scale = sh->committed.xwaylandScale;
            }
            const double minX = static_cast<double>(shownRect.x);
            const double minY = static_cast<double>(shownRect.y);
            const double maxX = static_cast<double>(shownRect.right() - 1);
            const double maxY = static_cast<double>(shownRect.bottom() - 1);
            const double gx = std::clamp(surfRect.x + (c.cursorHintX / scale), minX, std::max(minX, maxX));
            const double gy = std::clamp(surfRect.y + (c.cursorHintY / scale), minY, std::max(minY, maxY));
            m_compositor->putPointerAt(gx, gy);
            m_compositor->syncSoftwareCursorPosition();
            if (sendHintMotion && m_compositor->input().pointerFocus() == c.surface) {
                sendPointerWarp(gx - surfRect.x, gy - surfRect.y);
            }
        }
    }
    if (sendEvent && c.resource) {
        if (c.isLock) {
            zwp_locked_pointer_v1_send_unlocked(c.resource);
        } else {
            zwp_confined_pointer_v1_send_unconfined(c.resource);
        }
    }
}

void WlSeatGlobal::activateConstraintForFocus(SurfaceId pointerFocus)
{
    if (!m_compositor || !pointerFocus.isValid() || m_activeConstraint) {
        return;
    }
    const double gx = m_compositor->input().pointerX();
    const double gy = m_compositor->input().pointerY();
    for (auto& [res, binding] : m_constraintBindings) {
        if (binding && binding->surface == pointerFocus && !binding->defunct
            && constraintContainsPointer(*binding, gx, gy)) {
            binding->active = true;
            m_activeConstraint = binding.get();
            if (binding->isLock) {
                zwp_locked_pointer_v1_send_locked(res);
            } else {
                zwp_confined_pointer_v1_send_confined(res);
            }
            m_compositor->notifyHostPointerConstraint(binding->isLock ? HostPointerConstraint::Locked
                                                                      : HostPointerConstraint::Confined);
            break;
        }
    }
}

void WlSeatGlobal::onPointerMoved(double globalX, double globalY)
{
    if (!m_compositor || m_activeConstraint) {
        return;
    }
    const SurfaceId focus = m_compositor->input().pointerFocus();
    if (!focus.isValid()) {
        return;
    }
    for (auto& [res, binding] : m_constraintBindings) {
        if (binding && binding->surface == focus && !binding->defunct
            && constraintContainsPointer(*binding, globalX, globalY)) {
            binding->active = true;
            m_activeConstraint = binding.get();
            if (binding->isLock) {
                zwp_locked_pointer_v1_send_locked(res);
            } else {
                zwp_confined_pointer_v1_send_confined(res);
            }
            m_compositor->notifyHostPointerConstraint(binding->isLock ? HostPointerConstraint::Locked
                                                                      : HostPointerConstraint::Confined);
            break;
        }
    }
}

void WlSeatGlobal::onSurfaceCommitted(SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    bool regionUpdated = false;
    for (auto& [res, binding] : m_constraintBindings) {
        if (!binding || binding->surface != surfaceId) {
            continue;
        }
        if (binding->pendingRegionChanged) {
            binding->hasRegion = binding->pendingHasRegion;
            binding->region = std::move(binding->pendingRegion);
            binding->pendingRegion.clear();
            binding->pendingRegionChanged = false;
            regionUpdated = true;
        }
        if (binding->pendingCursorHintChanged) {
            binding->hasCursorHint = true;
            binding->cursorHintX = binding->pendingCursorHintX;
            binding->cursorHintY = binding->pendingCursorHintY;
            binding->pendingCursorHintChanged = false;
        }
    }
    if (regionUpdated && m_compositor->input().pointerFocus() == surfaceId) {
        if (m_activeConstraint && m_activeConstraint->surface == surfaceId) {
            const double curX = m_compositor->input().pointerX();
            const double curY = m_compositor->input().pointerY();
            if (!constraintContainsPointer(*m_activeConstraint, curX, curY)) {
                if (!m_activeConstraint->isLock) {
                    double warpedX = curX;
                    double warpedY = curY;
                    if (clampConfinedPointer(warpedX, warpedY)) {
                        m_compositor->putPointerAt(warpedX, warpedY);
                        m_compositor->syncSoftwareCursorPosition();
                        const RectI surfRect = surfaceGlobalRect(surfaceId);
                        sendPointerWarp(warpedX - static_cast<double>(surfRect.x),
                                        warpedY - static_cast<double>(surfRect.y));
                    } else {
                        deactivateConstraint(*m_activeConstraint, /*sendEvent=*/true);
                    }
                } else {
                    deactivateConstraint(*m_activeConstraint, /*sendEvent=*/true);
                }
            }
        } else {
            activateConstraintForFocus(surfaceId);
        }
    }
}

void WlSeatGlobal::updateInhibitorsForFocus(SurfaceId newKeyboardFocus)
{
    // Per keyboard-shortcuts-inhibit-unstable-v1, focus loss does NOT emit 'inactive';
    // inhibition is simply scoped to keyboard focus once granted via 'active'.
    if (!newKeyboardFocus.isValid()) {
        return;
    }
    for (auto& [res, binding] : m_inhibitorBindings) {
        if (binding && binding->surface == newKeyboardFocus && !binding->active) {
            binding->active = true;
            zwp_keyboard_shortcuts_inhibitor_v1_send_active(res);
        }
    }
}

void WlSeatGlobal::onSurfaceUnmapped(SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    m_compositor->pointerGestures().onSurfaceUnmapped(surfaceId);
    m_compositor->tabletV2().onSurfaceUnmapped(surfaceId);
    m_compositor->onTouchSurfaceUnmapped(surfaceId);
    if (m_activeConstraint && m_activeConstraint->surface == surfaceId) {
        deactivateConstraint(*m_activeConstraint, /*sendEvent=*/true, /*applyCursorHint=*/true,
                             /*sendHintMotion=*/false);
    }
    if (m_compositor->input().pointerFocus() == surfaceId) {
        setPointerFocus(SurfaceId{}, 0.0, 0.0);
    }
    if (m_compositor->input().keyboardFocus() == surfaceId) {
        setKeyboardFocus(SurfaceId{});
    }
    if (m_hasLastButtonPress && m_lastButtonSurface == surfaceId) {
        m_hasLastButtonPress = false;
        m_lastButtonSerial = 0;
        m_lastButtonClient = nullptr;
        m_lastButtonSurface = {};
        m_lastButtonCode = 0;
    }
    if (m_compositor->input().cursorState().surface == surfaceId) {
        // Keep surface bound so a subsequent buffer commit re-shows the cursor per wl_pointer.set_cursor.
        m_compositor->notifyCursorChanged();
    }
}

void WlSeatGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!m_compositor || !surfaceId.isValid()) {
        return;
    }
    const bool wasActiveCursorSurface = (m_compositor->input().cursorState().surface == surfaceId);
    onSurfaceUnmapped(surfaceId);
    if (wasActiveCursorSurface && m_compositor) {
        PointerCursorState& cs = m_compositor->input().cursorState();
        cs.surface = SurfaceId{};
        cs.hotspotX = 0;
        cs.hotspotY = 0;
        cs.hasSurface = false;
        cs.hidden = m_compositor->input().pointerFocus().isValid();
        m_compositor->notifyCursorChanged();
    }
    for (auto& [res, binding] : m_constraintBindings) {
        if (binding && binding->surface == surfaceId) {
            if (binding->active) {
                deactivateConstraint(*binding, /*sendEvent=*/true, /*applyCursorHint=*/true,
                                     /*sendHintMotion=*/false);
            }
            binding->surface = SurfaceId{};
            binding->defunct = true;
        }
    }
    for (auto& [res, binding] : m_inhibitorBindings) {
        if (binding && binding->surface == surfaceId) {
            binding->active = false;
            binding->surface = SurfaceId{};
        }
    }
}

// ── wl_seat / wl_pointer / wl_keyboard / wl_touch ────────────────────────────

void WlSeatGlobal::seatGetPointer(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* seatBind = static_cast<SeatResourceBinding*>(wl_resource_get_user_data(resource));
    if (!seatBind || !seatBind->owner) {
        return;
    }
    WlSeatGlobal* const self = seatBind->owner;
    wl_resource* ptrRes = wl_resource_create(client, &wl_pointer_interface, wl_resource_get_version(resource), id);
    if (!ptrRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<SeatResourceBinding>();
    b->owner = self;
    b->client = client;
    b->resource = ptrRes;
    SeatResourceBinding* const raw = b.get();
    self->m_pointerBindings.emplace(ptrRes, std::move(b));

    static constexpr struct wl_pointer_interface kPointerIface = {
        .set_cursor = &WlSeatGlobal::pointerSetCursor,
        .release = &WlSeatGlobal::pointerRelease,
    };
    wl_resource_set_implementation(ptrRes, &kPointerIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<SeatResourceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            for (auto& [csRes, csBind] : bind->owner->m_cursorShapeBindings) {
                if (csBind && csBind->pointerBinding == bind) {
                    csBind->pointerBinding = nullptr;
                }
            }
            const bool trackButtonClient =
                bind->owner->m_hasLastButtonPress && bind->owner->m_lastButtonClient == bind->client;
            const bool trackFocusClient = bind->owner->m_pointerFocusSerialClient == bind->client;
            if (trackButtonClient || trackFocusClient) {
                bool otherPointerForClient = false;
                for (const auto& [otherRes, otherBind] : bind->owner->m_pointerBindings) {
                    if (otherRes != r && otherBind && otherBind->client == bind->client) {
                        otherPointerForClient = true;
                        break;
                    }
                }
                if (!otherPointerForClient) {
                    if (trackButtonClient) {
                        bind->owner->m_hasLastButtonPress = false;
                        bind->owner->m_lastButtonSerial = 0;
                        bind->owner->m_lastButtonClient = nullptr;
                        bind->owner->m_lastButtonSurface = {};
                        bind->owner->m_lastButtonCode = 0;
                    }
                    if (trackFocusClient) {
                        bind->owner->clearPointerFocusEnterSerials();
                    }
                }
            }
            bind->owner->m_pointerBindings.erase(r);
        }
    });

    if (self->m_compositor) {
        const SurfaceId focus = self->m_compositor->input().pointerFocus();
        if (wl_resource* surfRes = self->surfaceResource(focus); surfRes && wl_resource_get_client(surfRes) == client) {
            const RectI rect = self->surfaceGlobalRect(focus);
            double lx = self->m_compositor->input().pointerX() - static_cast<double>(rect.x);
            double ly = self->m_compositor->input().pointerY() - static_cast<double>(rect.y);
            if (const SurfaceHot* const sh = self->m_compositor->surfaces().hot(focus);
                sh && sh->committed.xwaylandScale > 1.0001) {
                lx *= sh->committed.xwaylandScale;
                ly *= sh->committed.xwaylandScale;
            }
            const std::uint32_t serial = self->m_compositor->display().nextSerial();
            raw->hasEnterSerial = true;
            raw->lastEnterSerial = serial;
            wl_pointer_send_enter(ptrRes, serial, surfRes, wl_fixed_from_double(lx), wl_fixed_from_double(ly));
            if (wl_resource_get_version(ptrRes) >= WL_POINTER_FRAME_SINCE_VERSION) {
                wl_pointer_send_frame(ptrRes);
            }
            self->recordPointerFocusEnterSerial(client, serial);
        }
    }
}

void WlSeatGlobal::seatGetKeyboard(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* seatBind = static_cast<SeatResourceBinding*>(wl_resource_get_user_data(resource));
    if (!seatBind || !seatBind->owner) {
        return;
    }
    WlSeatGlobal* const self = seatBind->owner;
    wl_resource* kbRes = wl_resource_create(client, &wl_keyboard_interface, wl_resource_get_version(resource), id);
    if (!kbRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<SeatResourceBinding>();
    b->owner = self;
    b->client = client;
    b->resource = kbRes;
    SeatResourceBinding* const raw = b.get();
    self->m_keyboardBindings.emplace(kbRes, std::move(b));

    static constexpr struct wl_keyboard_interface kKeyboardIface = {
        .release = &WlSeatGlobal::keyboardRelease,
    };
    wl_resource_set_implementation(kbRes, &kKeyboardIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<SeatResourceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_keyboardBindings.erase(r);
        }
    });

    self->sendKeymapToKeyboard(kbRes);
    self->sendRepeatInfoToKeyboard(kbRes);

    if (self->m_compositor) {
        const SurfaceId focus = self->m_compositor->input().keyboardFocus();
        if (wl_resource* surfRes = self->surfaceResource(focus); surfRes && wl_resource_get_client(surfRes) == client) {
            wl_array keys;
            wl_array_init(&keys);
            for (const std::uint32_t keycode : self->m_compositor->input().pressedKeys()) {
                if (self->m_compositor->input().isKeySuppressed(keycode)
                    || self->m_compositor->isKeyOverviewConsumed(keycode)
                    || self->m_compositor->textInputMethod().isKeyGrabbed(keycode)) {
                    continue;
                }
                if (void* ptr = wl_array_add(&keys, sizeof(std::uint32_t))) {
                    std::memcpy(ptr, &keycode, sizeof(std::uint32_t));
                }
            }
            // The same enter as that of the other keyboards of the client, so the same serial.
            const std::uint32_t serial = self->m_keyboardEnterSerial;
            const XkbModifierWireState mods = self->m_compositor->input().keymap().wireState();
            wl_keyboard_send_enter(kbRes, serial, surfRes, &keys);
            wl_keyboard_send_modifiers(kbRes, serial, mods.depressed, mods.latched, mods.locked, mods.group);
            wl_array_release(&keys);
        }
    }
}

void WlSeatGlobal::seatGetTouch(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* seatBind = static_cast<SeatResourceBinding*>(wl_resource_get_user_data(resource));
    if (!seatBind || !seatBind->owner) {
        return;
    }
    WlSeatGlobal* const self = seatBind->owner;
    if (!seatBind->everAdvertisedTouch && !self->m_hasTouchCapability) {
        wl_resource_post_error(resource, WL_SEAT_ERROR_MISSING_CAPABILITY, "seat does not advertise touch capability");
        return;
    }
    wl_resource* touchRes = wl_resource_create(client, &wl_touch_interface, wl_resource_get_version(resource), id);
    if (!touchRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<SeatResourceBinding>();
    b->owner = self;
    b->client = client;
    b->resource = touchRes;
    SeatResourceBinding* const raw = b.get();
    self->m_touchBindings.emplace(touchRes, std::move(b));

    static constexpr struct wl_touch_interface kTouchIface = {
        .release = &WlSeatGlobal::touchRelease,
    };
    wl_resource_set_implementation(touchRes, &kTouchIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<SeatResourceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            wl_client* const c = bind->client;
            WlSeatGlobal* const owner = bind->owner;
            owner->m_touchBindings.erase(r);
            const bool otherTouchForClient =
                std::any_of(owner->m_touchBindings.begin(), owner->m_touchBindings.end(), [c](const auto& entry) {
                    return entry.second && entry.second->client == c;
                });
            if (!otherTouchForClient) {
                std::erase(owner->m_touchDirtyClients, c);
            }
        }
    });
}

void WlSeatGlobal::seatRelease(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::pointerSetCursor(wl_client* client, wl_resource* resource, std::uint32_t serial,
                                    wl_resource* surfaceRes, std::int32_t hotspotX, std::int32_t hotspotY)
{
    auto* bind = static_cast<SeatResourceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    WlSeatGlobal* const self = bind->owner;
    Compositor& comp = *self->m_compositor;
    if (self->surfaceClient(comp.input().pointerFocus()) != client || !bind->hasEnterSerial
        || serial != bind->lastEnterSerial) {
        return;
    }

    PointerCursorState& cs = comp.input().cursorState();
    if (!surfaceRes) {
        cs.surface = SurfaceId{};
        cs.hotspotX = 0;
        cs.hotspotY = 0;
        cs.hasSurface = false;
        cs.hidden = true;
        comp.notifyCursorChanged();
        return;
    }

    const SurfaceId surfId = comp.surfaceIdFromResource(surfaceRes);
    SurfaceHot* const sh = comp.surfaces().hot(surfId);
    if (!sh) {
        return;
    }
    if ((sh->role != SurfaceRole::None && sh->role != SurfaceRole::Cursor)
        || (sh->role == SurfaceRole::Cursor && sh->cursorRoleOwner != 0 && sh->cursorRoleOwner != 1u)) {
        wl_resource_post_error(resource, WL_POINTER_ERROR_ROLE, "wl_surface already has a different role");
        return;
    }
    sh->role = SurfaceRole::Cursor;
    sh->cursorRoleOwner = 1u;
    cs.surface = surfId;
    cs.hotspotX = hotspotX;
    cs.hotspotY = hotspotY;
    cs.hasSurface = true;
    cs.hidden = false;

    comp.notifyCursorChanged(/*ensureVisible=*/true);
}

void WlSeatGlobal::pointerRelease(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::keyboardRelease(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::touchRelease(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::bindSeat(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlSeatGlobal*>(data);
    if (!self) {
        return;
    }
    const std::uint32_t boundVer = std::min(version, maxSeatVersion());
    wl_resource* res = wl_resource_create(client, &wl_seat_interface, static_cast<int>(boundVer), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<SeatResourceBinding>();
    b->owner = self;
    b->client = client;
    b->resource = res;
    SeatResourceBinding* const raw = b.get();
    self->m_seatBindings.emplace(res, std::move(b));

    static constexpr struct wl_seat_interface kSeatIface = {
        .get_pointer = &WlSeatGlobal::seatGetPointer,
        .get_keyboard = &WlSeatGlobal::seatGetKeyboard,
        .get_touch = &WlSeatGlobal::seatGetTouch,
        .release = &WlSeatGlobal::seatRelease,
    };
    wl_resource_set_implementation(res, &kSeatIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<SeatResourceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_seatBindings.erase(r);
        }
    });

    if (boundVer >= WL_SEAT_NAME_SINCE_VERSION) {
        wl_seat_send_name(res, "seat0");
    }
    if (self->m_hasTouchCapability) {
        raw->everAdvertisedTouch = true;
    }
    wl_seat_send_capabilities(res, self->seatCapabilities());
}

// ── zwp_relative_pointer_manager_v1 ──────────────────────────────────────────

void WlSeatGlobal::relPtrMgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::relPtrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::relPtrMgrGetRelPtr(wl_client* client, wl_resource* resource, std::uint32_t id,
                                      wl_resource* /*pointerRes*/)
{
    auto* self = static_cast<WlSeatGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* relRes =
        wl_resource_create(client, &zwp_relative_pointer_v1_interface, wl_resource_get_version(resource), id);
    if (!relRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<SeatResourceBinding>();
    b->owner = self;
    b->client = client;
    b->resource = relRes;
    SeatResourceBinding* const raw = b.get();
    self->m_relPtrBindings.emplace(relRes, std::move(b));

    static constexpr struct zwp_relative_pointer_v1_interface kRelPtrIface = {
        .destroy = &WlSeatGlobal::relPtrDestroy,
    };
    wl_resource_set_implementation(relRes, &kRelPtrIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<SeatResourceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_relPtrBindings.erase(r);
        }
    });
}

void WlSeatGlobal::bindRelativePointerMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    wl_resource* res = wl_resource_create(client, &zwp_relative_pointer_manager_v1_interface,
                                          std::min(version, RelativePointerVersion), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwp_relative_pointer_manager_v1_interface kMgrIface = {
        .destroy = &WlSeatGlobal::relPtrMgrDestroy,
        .get_relative_pointer = &WlSeatGlobal::relPtrMgrGetRelPtr,
    };
    wl_resource_set_implementation(res, &kMgrIface, data, nullptr);
}

// ── zwp_pointer_constraints_v1 ───────────────────────────────────────────────

void WlSeatGlobal::constraintsDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::lockedPointerDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::lockedPointerSetCursorHint(wl_client*, wl_resource* resource, wl_fixed_t sx, wl_fixed_t sy)
{
    auto* c = static_cast<ConstraintBinding*>(wl_resource_get_user_data(resource));
    if (!c) {
        return;
    }
    c->pendingCursorHintChanged = true;
    c->pendingCursorHintX = wl_fixed_to_double(sx);
    c->pendingCursorHintY = wl_fixed_to_double(sy);
}

void WlSeatGlobal::lockedPointerSetRegion(wl_client*, wl_resource* resource, wl_resource* regionRes)
{
    auto* c = static_cast<ConstraintBinding*>(wl_resource_get_user_data(resource));
    if (!c || !c->owner || !c->owner->m_compositor) {
        return;
    }
    c->pendingRegionChanged = true;
    if (!regionRes) {
        c->pendingHasRegion = false;
        c->pendingRegion.clear();
        return;
    }
    if (const RegionCold* rc = c->owner->m_compositor->regionColdFromResource(regionRes)) {
        c->pendingHasRegion = true;
        c->pendingRegion = rc->region;
    }
}

void WlSeatGlobal::confinedPointerDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::confinedPointerSetRegion(wl_client* client, wl_resource* resource, wl_resource* regionRes)
{
    lockedPointerSetRegion(client, resource, regionRes);
}

void WlSeatGlobal::constraintsLockPointer(wl_client* client, wl_resource* resource, std::uint32_t id,
                                          wl_resource* surfaceRes, wl_resource* /*pointerRes*/, wl_resource* regionRes,
                                          std::uint32_t lifetime)
{
    auto* self = static_cast<WlSeatGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    if (lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT
        && lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT) {
        wl_client_post_implementation_error(client, "invalid pointer constraint lifetime");
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    for (const auto& [existingRes, existing] : self->m_constraintBindings) {
        if (existing && existing->surface == surfId) {
            wl_resource_post_error(resource, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                                   "pointer constraint already exists for surface");
            return;
        }
    }

    wl_resource* lockRes =
        wl_resource_create(client, &zwp_locked_pointer_v1_interface, wl_resource_get_version(resource), id);
    if (!lockRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto c = std::make_unique<ConstraintBinding>();
    c->owner = self;
    c->client = client;
    c->resource = lockRes;
    c->surface = surfId;
    c->isLock = true;
    c->oneshot = (lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    if (regionRes) {
        if (const RegionCold* rc = self->m_compositor->regionColdFromResource(regionRes)) {
            c->hasRegion = true;
            c->region = rc->region;
        }
    }
    ConstraintBinding* const raw = c.get();
    self->m_constraintBindings.emplace(lockRes, std::move(c));

    static constexpr struct zwp_locked_pointer_v1_interface kLockIface = {
        .destroy = &WlSeatGlobal::lockedPointerDestroy,
        .set_cursor_position_hint = &WlSeatGlobal::lockedPointerSetCursorHint,
        .set_region = &WlSeatGlobal::lockedPointerSetRegion,
    };
    wl_resource_set_implementation(lockRes, &kLockIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<ConstraintBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->deactivateConstraint(*bind, /*sendEvent=*/false);
            bind->owner->m_constraintBindings.erase(r);
        }
    });

    self->activateConstraintForFocus(self->m_compositor->input().pointerFocus());
}

void WlSeatGlobal::constraintsConfinePointer(wl_client* client, wl_resource* resource, std::uint32_t id,
                                             wl_resource* surfaceRes, wl_resource* /*pointerRes*/,
                                             wl_resource* regionRes, std::uint32_t lifetime)
{
    auto* self = static_cast<WlSeatGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    if (lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT
        && lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT) {
        wl_client_post_implementation_error(client, "invalid pointer constraint lifetime");
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    for (const auto& [existingRes, existing] : self->m_constraintBindings) {
        if (existing && existing->surface == surfId) {
            wl_resource_post_error(resource, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                                   "pointer constraint already exists for surface");
            return;
        }
    }

    wl_resource* confRes =
        wl_resource_create(client, &zwp_confined_pointer_v1_interface, wl_resource_get_version(resource), id);
    if (!confRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto c = std::make_unique<ConstraintBinding>();
    c->owner = self;
    c->client = client;
    c->resource = confRes;
    c->surface = surfId;
    c->isLock = false;
    c->oneshot = (lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    if (regionRes) {
        if (const RegionCold* rc = self->m_compositor->regionColdFromResource(regionRes)) {
            c->hasRegion = true;
            c->region = rc->region;
        }
    }
    ConstraintBinding* const raw = c.get();
    self->m_constraintBindings.emplace(confRes, std::move(c));

    static constexpr struct zwp_confined_pointer_v1_interface kConfineIface = {
        .destroy = &WlSeatGlobal::confinedPointerDestroy,
        .set_region = &WlSeatGlobal::confinedPointerSetRegion,
    };
    wl_resource_set_implementation(confRes, &kConfineIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<ConstraintBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->deactivateConstraint(*bind, /*sendEvent=*/false);
            bind->owner->m_constraintBindings.erase(r);
        }
    });

    self->activateConstraintForFocus(self->m_compositor->input().pointerFocus());
}

void WlSeatGlobal::bindPointerConstraints(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    wl_resource* res = wl_resource_create(client, &zwp_pointer_constraints_v1_interface,
                                          std::min(version, PointerConstraintsVersion), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwp_pointer_constraints_v1_interface kIface = {
        .destroy = &WlSeatGlobal::constraintsDestroy,
        .lock_pointer = &WlSeatGlobal::constraintsLockPointer,
        .confine_pointer = &WlSeatGlobal::constraintsConfinePointer,
    };
    wl_resource_set_implementation(res, &kIface, data, nullptr);
}

// ── wp_cursor_shape_manager_v1 ───────────────────────────────────────────────

void WlSeatGlobal::cursorShapeMgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::cursorShapeDeviceDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::cursorShapeDeviceSetShape(wl_client* client, wl_resource* resource, std::uint32_t serial,
                                             std::uint32_t shape)
{
    auto* bind = static_cast<CursorShapeDeviceBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    std::uint32_t maxShape = MaxCursorShapeV1;
#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION
    if (wl_resource_get_version(resource) >= WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION) {
        maxShape = MaxCursorShapeV2;
    }
#endif
    if (shape < WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT || shape > maxShape) {
        wl_resource_post_error(resource, WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE, "invalid cursor shape");
        return;
    }
    WlSeatGlobal* const self = bind->owner;
    Compositor& comp = *self->m_compositor;
    if (bind->tabletToolRes) {
        if (!comp.tabletV2().matchesToolProximitySerial(bind->tabletToolRes, client, serial)) {
            return;
        }
    } else if (bind->pointerBinding) {
        if (self->surfaceClient(comp.input().pointerFocus()) != client || !bind->pointerBinding->hasEnterSerial
            || serial != bind->pointerBinding->lastEnterSerial) {
            return;
        }
    } else {
        return;
    }

    PointerCursorState& cs = comp.input().cursorState();
    cs.surface = SurfaceId{};
    cs.hotspotX = 0;
    cs.hotspotY = 0;
    cs.hasSurface = false;
    cs.hidden = false;
    cs.shape = shape;
    comp.notifyCursorChanged(/*ensureVisible=*/true);
}

void WlSeatGlobal::cursorShapeMgrGetPointer(wl_client* client, wl_resource* resource, std::uint32_t id,
                                            wl_resource* pointerRes)
{
    auto* self = static_cast<WlSeatGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* devRes =
        wl_resource_create(client, &wp_cursor_shape_device_v1_interface, wl_resource_get_version(resource), id);
    if (!devRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<CursorShapeDeviceBinding>();
    b->owner = self;
    b->client = client;
    if (pointerRes) {
        if (auto it = self->m_pointerBindings.find(pointerRes); it != self->m_pointerBindings.end()) {
            b->pointerBinding = it->second.get();
        }
    }
    CursorShapeDeviceBinding* const raw = b.get();
    self->m_cursorShapeBindings.emplace(devRes, std::move(b));

    static constexpr struct wp_cursor_shape_device_v1_interface kDevIface = {
        .destroy = &WlSeatGlobal::cursorShapeDeviceDestroy,
        .set_shape = &WlSeatGlobal::cursorShapeDeviceSetShape,
    };
    wl_resource_set_implementation(devRes, &kDevIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<CursorShapeDeviceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            if (bind->tabletToolRes) {
                wl_list_remove(&bind->tabletToolDestroyListener.link);
                bind->tabletToolRes = nullptr;
            }
            bind->owner->m_cursorShapeBindings.erase(r);
        }
    });
}

void WlSeatGlobal::cursorShapeMgrGetTabletTool(wl_client* client, wl_resource* resource, std::uint32_t id,
                                               wl_resource* toolRes)
{
    auto* self = static_cast<WlSeatGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* devRes =
        wl_resource_create(client, &wp_cursor_shape_device_v1_interface, wl_resource_get_version(resource), id);
    if (!devRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<CursorShapeDeviceBinding>();
    b->owner = self;
    b->client = client;
    b->tabletToolRes = toolRes;
    CursorShapeDeviceBinding* const raw = b.get();
    if (toolRes) {
        b->tabletToolDestroyListener.notify = [](wl_listener* listener, void*) {
            // Standard container_of for wl_listener.
            CursorShapeDeviceBinding* binding = nullptr;
            binding = wl_container_of(listener, binding, tabletToolDestroyListener);
            if (binding) {
                wl_list_remove(&binding->tabletToolDestroyListener.link);
                binding->tabletToolRes = nullptr;
            }
        };
        wl_resource_add_destroy_listener(toolRes, &b->tabletToolDestroyListener);
    }
    self->m_cursorShapeBindings.emplace(devRes, std::move(b));

    static constexpr struct wp_cursor_shape_device_v1_interface kDevIface = {
        .destroy = &WlSeatGlobal::cursorShapeDeviceDestroy,
        .set_shape = &WlSeatGlobal::cursorShapeDeviceSetShape,
    };
    wl_resource_set_implementation(devRes, &kDevIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<CursorShapeDeviceBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            if (bind->tabletToolRes) {
                wl_list_remove(&bind->tabletToolDestroyListener.link);
                bind->tabletToolRes = nullptr;
            }
            bind->owner->m_cursorShapeBindings.erase(r);
        }
    });
}

void WlSeatGlobal::bindCursorShapeMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    wl_resource* res = wl_resource_create(client, &wp_cursor_shape_manager_v1_interface,
                                          static_cast<int>(std::min(version, maxCursorShapeVersion())), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_cursor_shape_manager_v1_interface kIface = {
        .destroy = &WlSeatGlobal::cursorShapeMgrDestroy,
        .get_pointer = &WlSeatGlobal::cursorShapeMgrGetPointer,
        .get_tablet_tool_v2 = &WlSeatGlobal::cursorShapeMgrGetTabletTool,
    };
    wl_resource_set_implementation(res, &kIface, data, nullptr);
}

// ── zwp_keyboard_shortcuts_inhibit_manager_v1 ────────────────────────────────

void WlSeatGlobal::inhibitMgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::inhibitorDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::inhibitMgrInhibit(wl_client* client, wl_resource* resource, std::uint32_t id,
                                     wl_resource* surfaceRes, wl_resource* /*seatRes*/)
{
    auto* self = static_cast<WlSeatGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    for (const auto& [existingRes, existing] : self->m_inhibitorBindings) {
        if (existing && existing->surface == surfId) {
            wl_resource_post_error(resource, ZWP_KEYBOARD_SHORTCUTS_INHIBIT_MANAGER_V1_ERROR_ALREADY_INHIBITED,
                                   "shortcuts already inhibited for surface");
            return;
        }
    }

    wl_resource* inhRes = wl_resource_create(client, &zwp_keyboard_shortcuts_inhibitor_v1_interface,
                                             wl_resource_get_version(resource), id);
    if (!inhRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<InhibitorBinding>();
    b->owner = self;
    b->client = client;
    b->resource = inhRes;
    b->surface = surfId;
    InhibitorBinding* const raw = b.get();
    self->m_inhibitorBindings.emplace(inhRes, std::move(b));

    static constexpr struct zwp_keyboard_shortcuts_inhibitor_v1_interface kInhIface = {
        .destroy = &WlSeatGlobal::inhibitorDestroy,
    };
    wl_resource_set_implementation(inhRes, &kInhIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<InhibitorBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            bind->owner->m_inhibitorBindings.erase(r);
        }
    });

    self->updateInhibitorsForFocus(self->m_compositor->input().keyboardFocus());
}

void WlSeatGlobal::bindShortcutsInhibitMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    wl_resource* res = wl_resource_create(client, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface,
                                          std::min(version, ShortcutsInhibitVersion), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwp_keyboard_shortcuts_inhibit_manager_v1_interface kIface = {
        .destroy = &WlSeatGlobal::inhibitMgrDestroy,
        .inhibit_shortcuts = &WlSeatGlobal::inhibitMgrInhibit,
    };
    wl_resource_set_implementation(res, &kIface, data, nullptr);
}

// ── zwp_virtual_keyboard_manager_v1 (privileged) ─────────────────────────────

void WlSeatGlobal::vkbKeymap(wl_client*, wl_resource* resource, std::uint32_t format, std::int32_t fd,
                             std::uint32_t size)
{
    ScopedFd keymapFd(fd);
    auto* bind = static_cast<VirtualKeyboardBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        wl_resource_post_error(resource, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_INVALID_KEYMAP_FORMAT,
                               "unsupported virtual keyboard keymap format");
        return;
    }
    if (keymapFd.fd < 0 || size == 0 || size > MaxVirtualKeymapBytes) {
        wl_resource_post_error(resource, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_INVALID_KEYMAP_FORMAT,
                               "invalid virtual keyboard keymap fd or size");
        return;
    }
    std::string text(size, '\0');
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t rc = ::pread(keymapFd.fd, text.data() + offset, size - offset, static_cast<off_t>(offset));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (rc == 0) {
            break;
        }
        offset += static_cast<std::size_t>(rc);
    }
    if (offset == 0) {
        return;
    }
    text.resize(offset);
    if (bind->owner->m_compositor->input().keymap().setKeymapFromString(text)) {
        bind->hasKeymap = true;
        bind->owner->broadcastKeymap();
    } else {
        wl_resource_post_error(resource, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_INVALID_KEYMAP_FORMAT,
                               "failed to compile virtual keyboard XKB keymap");
    }
}

void WlSeatGlobal::vkbKey(wl_client*, wl_resource* resource, std::uint32_t time, std::uint32_t key, std::uint32_t state)
{
    auto* bind = static_cast<VirtualKeyboardBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (!bind->hasKeymap) {
        wl_resource_post_error(resource, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP,
                               "keymap must be set before sending virtual keyboard key events");
        return;
    }
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED && state != WL_KEYBOARD_KEY_STATE_RELEASED) {
        return;
    }
    const bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
    auto it = std::find(bind->pressedKeys.begin(), bind->pressedKeys.end(), key);
    if (pressed) {
        if (it != bind->pressedKeys.end() || bind->pressedKeys.size() >= InputManager::MaxPressedKeys) {
            return;
        }
        bind->pressedKeys.push_back(key);
    } else {
        if (it == bind->pressedKeys.end()) {
            return;
        }
        bind->pressedKeys.erase(it);
    }
    const bool isHidden = std::erase(bind->hiddenKeys, key) > 0;
    bind->owner->m_compositor->injectKey(time, key, pressed, /*fromVirtualKeyboard=*/true, /*isSeen=*/!isHidden);
}

void WlSeatGlobal::hideHeldVirtualKeys()
{
    for (auto& [res, bind] : m_virtualKeyboardBindings) {
        bind->hiddenKeys = bind->pressedKeys;
    }
}

void WlSeatGlobal::vkbModifiers(wl_client*, wl_resource* resource, std::uint32_t depressed, std::uint32_t latched,
                                std::uint32_t locked, std::uint32_t group)
{
    auto* bind = static_cast<VirtualKeyboardBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (!bind->hasKeymap) {
        wl_resource_post_error(resource, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP,
                               "keymap must be set before sending virtual keyboard modifiers");
        return;
    }
    bind->owner->m_compositor->injectModifiers(depressed, latched, locked, group, /*fromVirtualKeyboard=*/true);
}

void WlSeatGlobal::vkbDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::vkbMgrCreate(wl_client* client, wl_resource* resource, wl_resource* /*seatRes*/, std::uint32_t id)
{
    auto* self = static_cast<WlSeatGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    if (!self->m_compositor->isClientPrivileged(client)) {
        wl_resource_post_error(resource, ZWP_VIRTUAL_KEYBOARD_MANAGER_V1_ERROR_UNAUTHORIZED,
                               "client is not authorized to create a virtual keyboard");
        return;
    }
    wl_resource* vkbRes =
        wl_resource_create(client, &zwp_virtual_keyboard_v1_interface, wl_resource_get_version(resource), id);
    if (!vkbRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<VirtualKeyboardBinding>();
    b->owner = self;
    VirtualKeyboardBinding* const raw = b.get();
    self->m_virtualKeyboardBindings.emplace(vkbRes, std::move(b));

    static constexpr struct zwp_virtual_keyboard_v1_interface kVkbIface = {
        .keymap = &WlSeatGlobal::vkbKeymap,
        .key = &WlSeatGlobal::vkbKey,
        .modifiers = &WlSeatGlobal::vkbModifiers,
        .destroy = &WlSeatGlobal::vkbDestroy,
    };
    wl_resource_set_implementation(vkbRes, &kVkbIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<VirtualKeyboardBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            if (bind->owner->m_compositor) {
                for (const std::uint32_t k : bind->pressedKeys) {
                    bind->owner->m_compositor->injectKey(0, k, false, /*fromVirtualKeyboard=*/true,
                                                         /*isSeen=*/!std::ranges::contains(bind->hiddenKeys, k));
                }
            }
            bind->owner->m_virtualKeyboardBindings.erase(r);
        }
    });
}

void WlSeatGlobal::bindVirtualKeyboardMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlSeatGlobal*>(data);
    if (!self || !self->m_compositor || !self->m_compositor->isClientPrivileged(client)) {
        wl_client_post_implementation_error(client, "virtual keyboard protocol requires privileged client");
        return;
    }
    wl_resource* res = wl_resource_create(client, &zwp_virtual_keyboard_manager_v1_interface,
                                          std::min(version, VirtualKeyboardVersion), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwp_virtual_keyboard_manager_v1_interface kIface = {
        .create_virtual_keyboard = &WlSeatGlobal::vkbMgrCreate,
    };
    wl_resource_set_implementation(res, &kIface, data, nullptr);
}

// ── zwlr_virtual_pointer_manager_v1 (privileged) ─────────────────────────────

void WlSeatGlobal::vptrMotion(wl_client*, wl_resource* resource, std::uint32_t time, wl_fixed_t dx, wl_fixed_t dy)
{
    auto* bind = static_cast<VirtualPointerBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    bind->owner->m_compositor->injectPointerMotionRelative(time, wl_fixed_to_double(dx), wl_fixed_to_double(dy));
}

void WlSeatGlobal::vptrMotionAbsolute(wl_client*, wl_resource* resource, std::uint32_t time, std::uint32_t x,
                                      std::uint32_t y, std::uint32_t xExtent, std::uint32_t yExtent)
{
    auto* bind = static_cast<VirtualPointerBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor || xExtent == 0 || yExtent == 0) {
        return;
    }
    Compositor& comp = *bind->owner->m_compositor;
    RectI area{};
    if (bind->boundOutput.isValid()) {
        if (const OutputHot* oh = comp.outputs().hot(bind->boundOutput)) {
            area = oh->logicalGeometry;
        }
    }
    if (area.isEmpty()) {
        bool first = true;
        std::int32_t minX = 0;
        std::int32_t minY = 0;
        std::int32_t maxX = 0;
        std::int32_t maxY = 0;
        comp.outputs().forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
            if (!oh.enabled || oh.logicalGeometry.isEmpty()) {
                return;
            }
            if (first) {
                minX = oh.logicalGeometry.x;
                minY = oh.logicalGeometry.y;
                maxX = oh.logicalGeometry.right();
                maxY = oh.logicalGeometry.bottom();
                first = false;
            } else {
                minX = std::min(minX, oh.logicalGeometry.x);
                minY = std::min(minY, oh.logicalGeometry.y);
                maxX = std::max(maxX, oh.logicalGeometry.right());
                maxY = std::max(maxY, oh.logicalGeometry.bottom());
            }
        });
        if (!first) {
            area = RectI{minX, minY, maxX - minX, maxY - minY};
        }
    }
    if (area.isEmpty()) {
        return;
    }
    const double nx = std::clamp(static_cast<double>(x) / static_cast<double>(xExtent), 0.0, 1.0);
    const double ny = std::clamp(static_cast<double>(y) / static_cast<double>(yExtent), 0.0, 1.0);
    const double gx = static_cast<double>(area.x) + nx * static_cast<double>(area.width);
    const double gy = static_cast<double>(area.y) + ny * static_cast<double>(area.height);
    comp.injectPointerMotionAbsolute(time, gx, gy);
}

void WlSeatGlobal::vptrButton(wl_client*, wl_resource* resource, std::uint32_t time, std::uint32_t button,
                              std::uint32_t state)
{
    auto* bind = static_cast<VirtualPointerBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (state != WL_POINTER_BUTTON_STATE_PRESSED && state != WL_POINTER_BUTTON_STATE_RELEASED) {
        return;
    }
    const bool pressed = (state == WL_POINTER_BUTTON_STATE_PRESSED);
    auto it = std::find(bind->pressedButtons.begin(), bind->pressedButtons.end(), button);
    if (pressed) {
        if (it == bind->pressedButtons.end() && bind->pressedButtons.size() < InputManager::MaxPressedButtons) {
            bind->pressedButtons.push_back(button);
        }
    } else if (it != bind->pressedButtons.end()) {
        bind->pressedButtons.erase(it);
    }
    bind->owner->m_compositor->injectPointerButton(time, button, pressed);
}

void WlSeatGlobal::vptrAxis(wl_client*, wl_resource* resource, std::uint32_t time, std::uint32_t axis, wl_fixed_t value)
{
    auto* bind = static_cast<VirtualPointerBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL && axis != WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
        wl_resource_post_error(resource, ZWLR_VIRTUAL_POINTER_V1_ERROR_INVALID_AXIS, "invalid pointer axis");
        return;
    }
    bind->owner->m_compositor->injectPointerAxis(time, axis, wl_fixed_to_double(value));
}

void WlSeatGlobal::vptrFrame(wl_client*, wl_resource* resource)
{
    auto* bind = static_cast<VirtualPointerBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    bind->owner->m_compositor->injectPointerFrame();
}

void WlSeatGlobal::vptrAxisSource(wl_client*, wl_resource* resource, std::uint32_t axisSource)
{
    auto* bind = static_cast<VirtualPointerBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (axisSource > WL_POINTER_AXIS_SOURCE_WHEEL_TILT) {
        wl_resource_post_error(resource, ZWLR_VIRTUAL_POINTER_V1_ERROR_INVALID_AXIS_SOURCE,
                               "invalid pointer axis source");
        return;
    }
    bind->owner->m_compositor->injectPointerAxisSource(axisSource);
}

void WlSeatGlobal::vptrAxisStop(wl_client*, wl_resource* resource, std::uint32_t time, std::uint32_t axis)
{
    auto* bind = static_cast<VirtualPointerBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL && axis != WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
        wl_resource_post_error(resource, ZWLR_VIRTUAL_POINTER_V1_ERROR_INVALID_AXIS, "invalid pointer axis");
        return;
    }
    bind->owner->m_compositor->injectPointerAxisStop(time, axis);
}

void WlSeatGlobal::vptrAxisDiscrete(wl_client*, wl_resource* resource, std::uint32_t time, std::uint32_t axis,
                                    wl_fixed_t value, std::int32_t discrete)
{
    auto* bind = static_cast<VirtualPointerBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner || !bind->owner->m_compositor) {
        return;
    }
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL && axis != WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
        wl_resource_post_error(resource, ZWLR_VIRTUAL_POINTER_V1_ERROR_INVALID_AXIS, "invalid pointer axis");
        return;
    }
    // Per wayland.xml, axis_discrete / axis_value120 precedes the paired axis event.
    if (discrete != 0) {
        bind->owner->m_compositor->injectPointerAxisDiscrete(axis, discrete);
    }
    bind->owner->m_compositor->injectPointerAxis(time, axis, wl_fixed_to_double(value));
}

void WlSeatGlobal::vptrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::vptrMgrCreate(wl_client* client, wl_resource* resource, wl_resource* seatRes, std::uint32_t id)
{
    vptrMgrCreateWithOutput(client, resource, seatRes, nullptr, id);
}

void WlSeatGlobal::vptrMgrCreateWithOutput(wl_client* client, wl_resource* resource, wl_resource* /*seatRes*/,
                                           wl_resource* outputRes, std::uint32_t id)
{
    auto* self = static_cast<WlSeatGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* vptrRes =
        wl_resource_create(client, &zwlr_virtual_pointer_v1_interface, wl_resource_get_version(resource), id);
    if (!vptrRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto b = std::make_unique<VirtualPointerBinding>();
    b->owner = self;
    if (outputRes && self->m_compositor) {
        b->boundOutput = self->m_compositor->outputManager().outputIdFromResource(outputRes);
    }
    VirtualPointerBinding* const raw = b.get();
    self->m_virtualPointerBindings.emplace(vptrRes, std::move(b));

    static constexpr struct zwlr_virtual_pointer_v1_interface kVptrIface = {
        .motion = &WlSeatGlobal::vptrMotion,
        .motion_absolute = &WlSeatGlobal::vptrMotionAbsolute,
        .button = &WlSeatGlobal::vptrButton,
        .axis = &WlSeatGlobal::vptrAxis,
        .frame = &WlSeatGlobal::vptrFrame,
        .axis_source = &WlSeatGlobal::vptrAxisSource,
        .axis_stop = &WlSeatGlobal::vptrAxisStop,
        .axis_discrete = &WlSeatGlobal::vptrAxisDiscrete,
        .destroy = &WlSeatGlobal::vptrDestroy,
    };
    wl_resource_set_implementation(vptrRes, &kVptrIface, raw, [](wl_resource* r) {
        auto* bind = static_cast<VirtualPointerBinding*>(wl_resource_get_user_data(r));
        if (bind && bind->owner) {
            if (bind->owner->m_compositor && !bind->pressedButtons.empty()) {
                for (const std::uint32_t btn : bind->pressedButtons) {
                    bind->owner->m_compositor->injectPointerButton(0, btn, false);
                }
                bind->owner->m_compositor->injectPointerFrame();
            }
            bind->owner->m_virtualPointerBindings.erase(r);
        }
    });
}

void WlSeatGlobal::vptrMgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSeatGlobal::bindVirtualPointerMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlSeatGlobal*>(data);
    if (!self || !self->m_compositor || !self->m_compositor->isClientPrivileged(client)) {
        wl_client_post_implementation_error(client, "virtual pointer protocol requires privileged client");
        return;
    }
    wl_resource* res = wl_resource_create(client, &zwlr_virtual_pointer_manager_v1_interface,
                                          std::min(version, VirtualPointerVersion), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct zwlr_virtual_pointer_manager_v1_interface kIface = {
        .create_virtual_pointer = &WlSeatGlobal::vptrMgrCreate,
        .destroy = &WlSeatGlobal::vptrMgrDestroy,
        .create_virtual_pointer_with_output = &WlSeatGlobal::vptrMgrCreateWithOutput,
    };
    wl_resource_set_implementation(res, &kIface, data, nullptr);
}

} // namespace Phosphor
