// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/drm/LibinputManager.h>
#include <backend/drm/SeatSession.h>
#include <core/Compositor.h>

#include "tablet-v2-server-protocol.h"

#include <fcntl.h>
#include <libinput.h>
#include <linux/input-event-codes.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#include <algorithm>
#include <cerrno>
#include <cmath>

namespace Phosphor {
namespace {

[[nodiscard]] int vtNumberForKeycode(std::uint32_t evdevKeycode) noexcept
{
    if (evdevKeycode >= KEY_F1 && evdevKeycode <= KEY_F10) {
        return static_cast<int>(evdevKeycode - KEY_F1) + 1;
    }
    if (evdevKeycode == KEY_F11) {
        return 11;
    }
    if (evdevKeycode == KEY_F12) {
        return 12;
    }
    return 0;
}

} // namespace

SessionHotkeyAction SessionHotkeyTracker::onKey(std::uint32_t evdevKeycode, bool pressed) noexcept
{
    switch (evdevKeycode) {
    case KEY_LEFTCTRL:
        m_leftCtrl = pressed;
        return {};
    case KEY_RIGHTCTRL:
        m_rightCtrl = pressed;
        return {};
    case KEY_LEFTALT:
        m_leftAlt = pressed;
        return {};
    case KEY_RIGHTALT:
        m_rightAlt = pressed;
        return {};
    default:
        break;
    }

    if (!pressed || !ctrlHeld() || !altHeld()) {
        return {};
    }

    if (const int vt = vtNumberForKeycode(evdevKeycode); vt > 0) {
        return SessionHotkeyAction{SessionHotkeyKind::SwitchVt, vt};
    }
    if (evdevKeycode == KEY_BACKSPACE) {
        return SessionHotkeyAction{SessionHotkeyKind::EmergencyQuit, 0};
    }
    return {};
}

void SessionHotkeyTracker::reset() noexcept
{
    m_leftCtrl = false;
    m_rightCtrl = false;
    m_leftAlt = false;
    m_rightAlt = false;
}

LibinputManager::~LibinputManager()
{
    stop();
}

int LibinputManager::openRestricted(const char* path, int flags, void* userData)
{
    auto* self = static_cast<LibinputManager*>(userData);
    if (!self || !self->m_seat || !path) {
        return -EACCES;
    }
    int fd = -1;
    const int devId = self->m_seat->openDevice(path, fd);
    if (devId < 0 || fd < 0) {
        if (devId >= 0) {
            (void)self->m_seat->closeDevice(devId);
        }
        if (fd >= 0) {
            ::close(fd);
        }
        return -EACCES;
    }
    if ((flags & O_NONBLOCK) != 0) {
        const int curFlags = ::fcntl(fd, F_GETFL, 0);
        if (curFlags >= 0 && (curFlags & O_NONBLOCK) == 0) {
            (void)::fcntl(fd, F_SETFL, curFlags | O_NONBLOCK);
        }
    }
    self->m_fdToSeatDeviceId[fd] = devId;
    return fd;
}

void LibinputManager::closeRestricted(int fd, void* userData)
{
    auto* self = static_cast<LibinputManager*>(userData);
    if (self && self->m_seat) {
        if (const auto it = self->m_fdToSeatDeviceId.find(fd); it != self->m_fdToSeatDeviceId.end()) {
            const int devId = it->second;
            self->m_fdToSeatDeviceId.erase(it);
            (void)self->m_seat->closeDevice(devId);
        }
    }
    if (fd >= 0) {
        ::close(fd);
    }
}

bool LibinputManager::start(Compositor& compositor, SeatSession& seat, struct udev* udevHandle,
                            const std::string& seatName, const LibinputSessionCallbacks& callbacks)
{
    stop();
    if (!udevHandle) {
        return false;
    }
    m_compositor = &compositor;
    m_seat = &seat;
    m_callbacks = callbacks;
    m_hotkeys.reset();

    static const struct libinput_interface kIface = {
        .open_restricted = &LibinputManager::openRestricted,
        .close_restricted = &LibinputManager::closeRestricted,
    };

    m_libinput = libinput_udev_create_context(&kIface, this, udevHandle);
    if (!m_libinput) {
        stop();
        return false;
    }
    const std::string effectiveSeat = seatName.empty() ? std::string("seat0") : seatName;
    if (libinput_udev_assign_seat(m_libinput, effectiveSeat.c_str()) != 0) {
        stop();
        return false;
    }
    m_suspended = false;
    return true;
}

void LibinputManager::stop()
{
    if (m_compositor) {
        for (const auto& [_, padId] : m_deviceToPadId) {
            m_compositor->removeTabletPad(padId);
        }
        for (const auto& [_, toolId] : m_toolToId) {
            m_compositor->removeTabletTool(toolId);
        }
        for (const auto& [_, tabId] : m_deviceToTabletId) {
            m_compositor->removeTabletDevice(tabId);
        }
    }
    for (auto& [tool, _] : m_toolToId) {
        if (tool) {
            libinput_tablet_tool_unref(tool);
        }
    }
    m_toolToId.clear();
    m_deviceToPadId.clear();
    m_deviceToTabletId.clear();
    m_groupToTabletId.clear();
    m_deviceScrollFactor.clear();
    m_padRingMap.clear();
    m_padStripMap.clear();
    for (struct libinput_device* dev : m_devices) {
        if (dev) {
            libinput_device_unref(dev);
        }
    }
    m_devices.clear();

    if (m_libinput) {
        libinput_unref(m_libinput);
        m_libinput = nullptr;
    }
    if (m_seat) {
        for (const auto& [fd, devId] : m_fdToSeatDeviceId) {
            (void)m_seat->closeDevice(devId);
            if (fd >= 0) {
                ::close(fd);
            }
        }
    }
    m_fdToSeatDeviceId.clear();
    m_swallowedKeys.clear();
    m_hotkeys.reset();
    m_compositor = nullptr;
    m_seat = nullptr;
    m_callbacks = LibinputSessionCallbacks{};
    m_suspended = false;
}

int LibinputManager::fd() const noexcept
{
    return m_libinput ? libinput_get_fd(m_libinput) : -1;
}

void LibinputManager::suspend()
{
    if (m_libinput && !m_suspended) {
        libinput_suspend(m_libinput);
        m_suspended = true;
    }
    m_swallowedKeys.clear();
    m_hotkeys.reset();
}

bool LibinputManager::resume()
{
    if (!m_libinput) {
        return false;
    }
    if (!m_suspended) {
        return true;
    }
    if (libinput_resume(m_libinput) != 0) {
        return false;
    }
    m_suspended = false;
    return true;
}

bool LibinputManager::dispatch()
{
    if (!m_libinput) {
        return true;
    }
    if (libinput_dispatch(m_libinput) != 0) {
        return false;
    }
    while (struct libinput_event* const ev = libinput_get_event(m_libinput)) {
        handleEvent(ev);
        libinput_event_destroy(ev);
    }
    return true;
}

void LibinputManager::handleEvent(struct libinput_event* ev)
{
    if (!ev || !m_compositor) {
        return;
    }
    const enum libinput_event_type type = libinput_event_get_type(ev);
    switch (type) {
    case LIBINPUT_EVENT_KEYBOARD_KEY: {
        struct libinput_event_keyboard* const kb = libinput_event_get_keyboard_event(ev);
        const std::uint32_t key = libinput_event_keyboard_get_key(kb);
        const bool pressed = (libinput_event_keyboard_get_key_state(kb) == LIBINPUT_KEY_STATE_PRESSED);
        const std::uint32_t timeMs = libinput_event_keyboard_get_time(kb);

        const SessionHotkeyAction action = m_hotkeys.onKey(key, pressed);
        if (action.kind == SessionHotkeyKind::SwitchVt) {
            m_swallowedKeys.insert(key);
            if (m_callbacks.onSwitchVt) {
                m_callbacks.onSwitchVt(m_callbacks.userData, action.vtNumber);
            }
            return;
        }
        if (action.kind == SessionHotkeyKind::EmergencyQuit) {
            m_swallowedKeys.insert(key);
            if (m_callbacks.onEmergencyQuit) {
                m_callbacks.onEmergencyQuit(m_callbacks.userData);
            }
            return;
        }
        if (!pressed && m_swallowedKeys.erase(key) > 0) {
            return;
        }
        m_compositor->injectKey(timeMs, key, pressed);
        break;
    }
    case LIBINPUT_EVENT_POINTER_MOTION: {
        struct libinput_event_pointer* const ptr = libinput_event_get_pointer_event(ev);
        const std::uint32_t timeMs = libinput_event_pointer_get_time(ptr);
        const double dx = libinput_event_pointer_get_dx(ptr);
        const double dy = libinput_event_pointer_get_dy(ptr);
        const double dxUnaccel = libinput_event_pointer_get_dx_unaccelerated(ptr);
        const double dyUnaccel = libinput_event_pointer_get_dy_unaccelerated(ptr);
        m_compositor->injectPointerMotionRelative(timeMs, dx, dy, dxUnaccel, dyUnaccel);
        m_compositor->injectPointerFrame();
        break;
    }
    case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE: {
        struct libinput_event_pointer* const ptr = libinput_event_get_pointer_event(ev);
        const std::uint32_t timeMs = libinput_event_pointer_get_time(ptr);
        // Map normalized absolute pointer onto the bounding box of active outputs.
        std::int64_t minX = 0;
        std::int64_t minY = 0;
        std::int64_t maxX = 1;
        std::int64_t maxY = 1;
        bool any = false;
        m_compositor->outputs().forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
            if (!oh.enabled) {
                return;
            }
            if (!any) {
                minX = oh.logicalGeometry.x;
                minY = oh.logicalGeometry.y;
                maxX = oh.logicalGeometry.right64();
                maxY = oh.logicalGeometry.bottom64();
                any = true;
            } else {
                minX = std::min<std::int64_t>(minX, oh.logicalGeometry.x);
                minY = std::min<std::int64_t>(minY, oh.logicalGeometry.y);
                maxX = std::max<std::int64_t>(maxX, oh.logicalGeometry.right64());
                maxY = std::max<std::int64_t>(maxY, oh.logicalGeometry.bottom64());
            }
        });
        const std::uint32_t spanW = static_cast<std::uint32_t>(std::clamp<std::int64_t>(maxX - minX, 1, UINT32_MAX));
        const std::uint32_t spanH = static_cast<std::uint32_t>(std::clamp<std::int64_t>(maxY - minY, 1, UINT32_MAX));
        const double gx = static_cast<double>(minX) + libinput_event_pointer_get_absolute_x_transformed(ptr, spanW);
        const double gy = static_cast<double>(minY) + libinput_event_pointer_get_absolute_y_transformed(ptr, spanH);
        m_compositor->injectPointerMotionAbsolute(timeMs, gx, gy);
        m_compositor->injectPointerFrame();
        break;
    }
    case LIBINPUT_EVENT_POINTER_BUTTON: {
        struct libinput_event_pointer* const ptr = libinput_event_get_pointer_event(ev);
        const std::uint32_t timeMs = libinput_event_pointer_get_time(ptr);
        const std::uint32_t button = libinput_event_pointer_get_button(ptr);
        const bool pressed = (libinput_event_pointer_get_button_state(ptr) == LIBINPUT_BUTTON_STATE_PRESSED);
        m_compositor->injectPointerButton(timeMs, button, pressed);
        m_compositor->injectPointerFrame();
        break;
    }
    case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL:
    case LIBINPUT_EVENT_POINTER_SCROLL_FINGER:
    case LIBINPUT_EVENT_POINTER_SCROLL_CONTINUOUS: {
        struct libinput_event_pointer* const ptr = libinput_event_get_pointer_event(ev);
        const std::uint32_t timeMs = libinput_event_pointer_get_time(ptr);
        const bool isWheel = (type == LIBINPUT_EVENT_POINTER_SCROLL_WHEEL);
        std::uint32_t source = WL_POINTER_AXIS_SOURCE_CONTINUOUS;
        if (isWheel) {
            source = WL_POINTER_AXIS_SOURCE_WHEEL;
        } else if (type == LIBINPUT_EVENT_POINTER_SCROLL_FINGER) {
            source = WL_POINTER_AXIS_SOURCE_FINGER;
        }

        const bool hasVert = libinput_event_pointer_has_axis(ptr, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL) != 0;
        const bool hasHoriz = libinput_event_pointer_has_axis(ptr, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL) != 0;
        if (!hasVert && !hasHoriz) {
            break;
        }

        double vertVal = 0.0;
        std::int32_t vertV120 = 0;
        bool vertStop = false;
        double scrollScale = 1.0;
        if (struct libinput_device* const dev = libinput_event_get_device(ev)) {
            if (const auto sfIt = m_deviceScrollFactor.find(dev); sfIt != m_deviceScrollFactor.end()) {
                scrollScale = sfIt->second;
            }
        }
        auto scaleV120 = [scrollScale](double rawV120) -> std::int32_t {
            if (std::abs(rawV120) < 1e-6) {
                return 0;
            }
            const auto scaled = static_cast<std::int32_t>(
                std::clamp<long long>(std::llround(rawV120 * scrollScale), std::numeric_limits<std::int32_t>::min(),
                                      std::numeric_limits<std::int32_t>::max()));
            if (scaled == 0) {
                return rawV120 > 0.0 ? 1 : -1;
            }
            return scaled;
        };
        if (hasVert) {
            vertVal = libinput_event_pointer_get_scroll_value(ptr, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL) * scrollScale;
            if (!isWheel && std::abs(vertVal) < 1e-6) {
                vertStop = true;
            } else if (isWheel) {
                vertV120 =
                    scaleV120(libinput_event_pointer_get_scroll_value_v120(ptr, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL));
            }
        }

        double horizVal = 0.0;
        std::int32_t horizV120 = 0;
        bool horizStop = false;
        if (hasHoriz) {
            horizVal =
                libinput_event_pointer_get_scroll_value(ptr, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL) * scrollScale;
            if (!isWheel && std::abs(horizVal) < 1e-6) {
                horizStop = true;
            } else if (isWheel) {
                horizV120 = scaleV120(
                    libinput_event_pointer_get_scroll_value_v120(ptr, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL));
            }
        }

        m_compositor->injectPointerScrollGroup(timeMs, source, hasVert, vertVal, isWheel, vertV120, vertStop, hasHoriz,
                                               horizVal, isWheel, horizV120, horizStop);
        break;
    }
    case LIBINPUT_EVENT_DEVICE_ADDED:
        onDeviceAdded(libinput_event_get_device(ev));
        break;
    case LIBINPUT_EVENT_DEVICE_REMOVED:
        onDeviceRemoved(libinput_event_get_device(ev));
        break;
    case LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN: {
        struct libinput_event_gesture* const g = libinput_event_get_gesture_event(ev);
        m_compositor->injectPointerSwipeBegin(libinput_event_gesture_get_time(g),
                                              static_cast<std::uint32_t>(libinput_event_gesture_get_finger_count(g)));
        break;
    }
    case LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE: {
        struct libinput_event_gesture* const g = libinput_event_get_gesture_event(ev);
        m_compositor->injectPointerSwipeUpdate(libinput_event_gesture_get_time(g), libinput_event_gesture_get_dx(g),
                                               libinput_event_gesture_get_dy(g));
        break;
    }
    case LIBINPUT_EVENT_GESTURE_SWIPE_END: {
        struct libinput_event_gesture* const g = libinput_event_get_gesture_event(ev);
        m_compositor->injectPointerSwipeEnd(libinput_event_gesture_get_time(g),
                                            libinput_event_gesture_get_cancelled(g) != 0);
        break;
    }
    case LIBINPUT_EVENT_GESTURE_PINCH_BEGIN: {
        struct libinput_event_gesture* const g = libinput_event_get_gesture_event(ev);
        m_compositor->injectPointerPinchBegin(libinput_event_gesture_get_time(g),
                                              static_cast<std::uint32_t>(libinput_event_gesture_get_finger_count(g)));
        break;
    }
    case LIBINPUT_EVENT_GESTURE_PINCH_UPDATE: {
        struct libinput_event_gesture* const g = libinput_event_get_gesture_event(ev);
        m_compositor->injectPointerPinchUpdate(libinput_event_gesture_get_time(g), libinput_event_gesture_get_dx(g),
                                               libinput_event_gesture_get_dy(g), libinput_event_gesture_get_scale(g),
                                               libinput_event_gesture_get_angle_delta(g));
        break;
    }
    case LIBINPUT_EVENT_GESTURE_PINCH_END: {
        struct libinput_event_gesture* const g = libinput_event_get_gesture_event(ev);
        m_compositor->injectPointerPinchEnd(libinput_event_gesture_get_time(g),
                                            libinput_event_gesture_get_cancelled(g) != 0);
        break;
    }
    case LIBINPUT_EVENT_GESTURE_HOLD_BEGIN: {
        struct libinput_event_gesture* const g = libinput_event_get_gesture_event(ev);
        m_compositor->injectPointerHoldBegin(libinput_event_gesture_get_time(g),
                                             static_cast<std::uint32_t>(libinput_event_gesture_get_finger_count(g)));
        break;
    }
    case LIBINPUT_EVENT_GESTURE_HOLD_END: {
        struct libinput_event_gesture* const g = libinput_event_get_gesture_event(ev);
        m_compositor->injectPointerHoldEnd(libinput_event_gesture_get_time(g),
                                           libinput_event_gesture_get_cancelled(g) != 0);
        break;
    }
    case LIBINPUT_EVENT_SWITCH_TOGGLE: {
        struct libinput_event_switch* const sw = libinput_event_get_switch_event(ev);
        const enum libinput_switch kind = libinput_event_switch_get_switch(sw);
        const bool on = (libinput_event_switch_get_switch_state(sw) == LIBINPUT_SWITCH_STATE_ON);
        if (kind == LIBINPUT_SWITCH_LID) {
            m_compositor->injectSwitchToggle(on ? SwitchEventKind::LidClose : SwitchEventKind::LidOpen);
        } else if (kind == LIBINPUT_SWITCH_TABLET_MODE) {
            m_compositor->injectSwitchToggle(on ? SwitchEventKind::TabletModeOn : SwitchEventKind::TabletModeOff);
        }
        break;
    }
    case LIBINPUT_EVENT_TABLET_TOOL_PROXIMITY: {
        struct libinput_event_tablet_tool* const t = libinput_event_get_tablet_tool_event(ev);
        struct libinput_device* const dev = libinput_event_get_device(ev);
        const std::uint32_t toolId = ensureTabletToolId(libinput_event_tablet_tool_get_tool(t));
        const auto tabIt = m_deviceToTabletId.find(dev);
        const std::uint32_t tabletId = (tabIt != m_deviceToTabletId.end()) ? tabIt->second : 0u;
        const bool inProx =
            (libinput_event_tablet_tool_get_proximity_state(t) == LIBINPUT_TABLET_TOOL_PROXIMITY_STATE_IN);
        const bool hasCalib = dev && libinput_device_config_calibration_has_matrix(dev) != 0;
        const bool hasLeftHanded = dev && libinput_device_config_left_handed_is_available(dev) != 0;
        const double nx = libinput_event_tablet_tool_get_x_transformed(t, 1);
        const double ny = libinput_event_tablet_tool_get_y_transformed(t, 1);
        m_compositor->injectTabletToolProximity(toolId, tabletId, inProx, nx, ny,
                                                libinput_event_tablet_tool_get_time(t),
                                                /*alreadyCalibrated=*/hasCalib,
                                                /*libinputLeftHandedApplied=*/hasLeftHanded);
        break;
    }
    case LIBINPUT_EVENT_TABLET_TOOL_AXIS: {
        struct libinput_event_tablet_tool* const t = libinput_event_get_tablet_tool_event(ev);
        struct libinput_device* const dev = libinput_event_get_device(ev);
        const std::uint32_t toolId = ensureTabletToolId(libinput_event_tablet_tool_get_tool(t));
        const auto tabIt = m_deviceToTabletId.find(dev);
        const std::uint32_t tabletId = (tabIt != m_deviceToTabletId.end()) ? tabIt->second : 0u;
        const bool hasCalib = dev && libinput_device_config_calibration_has_matrix(dev) != 0;
        const bool hasLeftHanded = dev && libinput_device_config_left_handed_is_available(dev) != 0;

        TabletToolAxisEvent axisEv;
        axisEv.timeMs = libinput_event_tablet_tool_get_time(t);
        if (libinput_event_tablet_tool_x_has_changed(t) || libinput_event_tablet_tool_y_has_changed(t)) {
            axisEv.hasPosition = true;
            axisEv.normX = libinput_event_tablet_tool_get_x_transformed(t, 1);
            axisEv.normY = libinput_event_tablet_tool_get_y_transformed(t, 1);
            axisEv.dx = libinput_event_tablet_tool_get_dx(t);
            axisEv.dy = libinput_event_tablet_tool_get_dy(t);
        }
        if (libinput_event_tablet_tool_pressure_has_changed(t)) {
            axisEv.hasPressure = true;
            axisEv.pressure = static_cast<double>(mapTabletPressure(
                m_deviceConfigs.tablet, static_cast<float>(libinput_event_tablet_tool_get_pressure(t))));
        }
        if (libinput_event_tablet_tool_distance_has_changed(t)) {
            axisEv.hasDistance = true;
            axisEv.distance = libinput_event_tablet_tool_get_distance(t);
        }
        if (libinput_event_tablet_tool_tilt_x_has_changed(t) || libinput_event_tablet_tool_tilt_y_has_changed(t)) {
            axisEv.hasTilt = true;
            axisEv.tiltX = libinput_event_tablet_tool_get_tilt_x(t);
            axisEv.tiltY = libinput_event_tablet_tool_get_tilt_y(t);
        }
        if (libinput_event_tablet_tool_rotation_has_changed(t)) {
            axisEv.hasRotation = true;
            axisEv.rotation = libinput_event_tablet_tool_get_rotation(t);
        }
        if (libinput_event_tablet_tool_slider_has_changed(t)) {
            axisEv.hasSlider = true;
            axisEv.slider = libinput_event_tablet_tool_get_slider_position(t);
        }
        if (libinput_event_tablet_tool_wheel_has_changed(t)) {
            axisEv.hasWheel = true;
            axisEv.wheelDegrees = libinput_event_tablet_tool_get_wheel_delta(t);
            axisEv.wheelClicks = libinput_event_tablet_tool_get_wheel_delta_discrete(t);
        }
        m_compositor->injectTabletToolAxis(toolId, tabletId, axisEv, /*alreadyCalibrated=*/hasCalib,
                                           /*libinputLeftHandedApplied=*/hasLeftHanded);
        break;
    }
    case LIBINPUT_EVENT_TABLET_TOOL_TIP: {
        struct libinput_event_tablet_tool* const t = libinput_event_get_tablet_tool_event(ev);
        const std::uint32_t toolId = ensureTabletToolId(libinput_event_tablet_tool_get_tool(t));
        const bool down = (libinput_event_tablet_tool_get_tip_state(t) == LIBINPUT_TABLET_TOOL_TIP_DOWN);
        m_compositor->injectTabletToolTip(toolId, down, libinput_event_tablet_tool_get_time(t));
        break;
    }
    case LIBINPUT_EVENT_TABLET_TOOL_BUTTON: {
        struct libinput_event_tablet_tool* const t = libinput_event_get_tablet_tool_event(ev);
        const std::uint32_t toolId = ensureTabletToolId(libinput_event_tablet_tool_get_tool(t));
        const bool pressed = (libinput_event_tablet_tool_get_button_state(t) == LIBINPUT_BUTTON_STATE_PRESSED);
        m_compositor->injectTabletToolButton(toolId, libinput_event_tablet_tool_get_button(t), pressed,
                                             libinput_event_tablet_tool_get_time(t));
        break;
    }
    case LIBINPUT_EVENT_TABLET_PAD_BUTTON: {
        struct libinput_event_tablet_pad* const p = libinput_event_get_tablet_pad_event(ev);
        struct libinput_device* const dev = libinput_event_get_device(ev);
        const auto padIt = m_deviceToPadId.find(dev);
        if (padIt == m_deviceToPadId.end()) {
            break;
        }
        const std::uint32_t timeMs = libinput_event_tablet_pad_get_time(p);
        const std::uint32_t btn = libinput_event_tablet_pad_get_button_number(p);
        const bool pressed = (libinput_event_tablet_pad_get_button_state(p) == LIBINPUT_BUTTON_STATE_PRESSED);
        struct libinput_tablet_pad_mode_group* const grp = libinput_event_tablet_pad_get_mode_group(p);
        if (grp && libinput_tablet_pad_mode_group_button_is_toggle(grp, btn) != 0) {
            if (pressed) {
                m_compositor->injectTabletPadModeSwitch(padIt->second, libinput_tablet_pad_mode_group_get_index(grp),
                                                        timeMs, libinput_event_tablet_pad_get_mode(p));
            }
        } else {
            m_compositor->injectTabletPadButton(padIt->second, timeMs, btn, pressed);
        }
        break;
    }
    case LIBINPUT_EVENT_TABLET_PAD_RING: {
        struct libinput_event_tablet_pad* const p = libinput_event_get_tablet_pad_event(ev);
        struct libinput_device* const dev = libinput_event_get_device(ev);
        const auto padIt = m_deviceToPadId.find(dev);
        if (padIt == m_deviceToPadId.end()) {
            break;
        }
        struct libinput_tablet_pad_mode_group* const grp = libinput_event_tablet_pad_get_mode_group(p);
        std::uint32_t groupIdx = grp ? libinput_tablet_pad_mode_group_get_index(grp) : 0u;
        std::uint32_t ringIdx = libinput_event_tablet_pad_get_ring_number(p);
        if (const auto devMapIt = m_padRingMap.find(dev); devMapIt != m_padRingMap.end()) {
            if (const auto locIt = devMapIt->second.find(ringIdx); locIt != devMapIt->second.end()) {
                groupIdx = locIt->second.groupIndex;
                ringIdx = locIt->second.localIndex;
            }
        }
        const double angle = libinput_event_tablet_pad_get_ring_position(p);
        const std::uint32_t source =
            (libinput_event_tablet_pad_get_ring_source(p) == LIBINPUT_TABLET_PAD_RING_SOURCE_FINGER)
            ? static_cast<std::uint32_t>(ZWP_TABLET_PAD_RING_V2_SOURCE_FINGER)
            : 0u;
        m_compositor->injectTabletPadRing(padIt->second, groupIdx, ringIdx, source, angle, angle < 0.0,
                                          libinput_event_tablet_pad_get_time(p));
        break;
    }
    case LIBINPUT_EVENT_TABLET_PAD_STRIP: {
        struct libinput_event_tablet_pad* const p = libinput_event_get_tablet_pad_event(ev);
        struct libinput_device* const dev = libinput_event_get_device(ev);
        const auto padIt = m_deviceToPadId.find(dev);
        if (padIt == m_deviceToPadId.end()) {
            break;
        }
        struct libinput_tablet_pad_mode_group* const grp = libinput_event_tablet_pad_get_mode_group(p);
        std::uint32_t groupIdx = grp ? libinput_tablet_pad_mode_group_get_index(grp) : 0u;
        std::uint32_t stripIdx = libinput_event_tablet_pad_get_strip_number(p);
        if (const auto devMapIt = m_padStripMap.find(dev); devMapIt != m_padStripMap.end()) {
            if (const auto locIt = devMapIt->second.find(stripIdx); locIt != devMapIt->second.end()) {
                groupIdx = locIt->second.groupIndex;
                stripIdx = locIt->second.localIndex;
            }
        }
        const double pos = libinput_event_tablet_pad_get_strip_position(p);
        const std::uint32_t source =
            (libinput_event_tablet_pad_get_strip_source(p) == LIBINPUT_TABLET_PAD_STRIP_SOURCE_FINGER)
            ? static_cast<std::uint32_t>(ZWP_TABLET_PAD_STRIP_V2_SOURCE_FINGER)
            : 0u;
        m_compositor->injectTabletPadStrip(padIt->second, groupIdx, stripIdx, source, pos, pos < 0.0,
                                           libinput_event_tablet_pad_get_time(p));
        break;
    }
    default:
        break;
    }
}

void LibinputManager::applyDeviceConfigs(const TouchpadConfig& touchpad, const TabletConfig& tablet)
{
    m_deviceConfigs.touchpad = touchpad;
    m_deviceConfigs.tablet = tablet;
    for (struct libinput_device* dev : m_devices) {
        if (dev) {
            applyConfigToDevice(dev);
        }
    }
}

void LibinputManager::applyDeviceConfigs(const InputDeviceConfigs& configs)
{
    m_deviceConfigs = configs;
    for (struct libinput_device* dev : m_devices) {
        if (dev) {
            applyConfigToDevice(dev);
        }
    }
}

namespace {
enum class ClassifiedDeviceKind : std::uint8_t {
    Tablet = 0,
    Touchpad = 1,
    Trackpoint = 2,
    Touch = 3,
    Mouse = 4,
    Keyboard = 5,
    Other = 6,
};

[[nodiscard]] ClassifiedDeviceKind classifyLibinputDevice(struct libinput_device* dev, std::string_view devName)
{
    const bool hasTablet = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TABLET_TOOL) != 0
        || libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TABLET_PAD) != 0;
    if (hasTablet) {
        return ClassifiedDeviceKind::Tablet;
    }
    const bool hasGesture = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_GESTURE) != 0;
    if (libinput_device_config_tap_get_finger_count(dev) > 0 || hasGesture) {
        return ClassifiedDeviceKind::Touchpad;
    }
    const bool hasPointer = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_POINTER) != 0;
    const bool hasTouch = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TOUCH) != 0;
    if (hasPointer) {
        std::string lowerName(devName);
        for (char& ch : lowerName) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
        if (lowerName.find("trackpoint") != std::string::npos || lowerName.find("dualpoint stick") != std::string::npos
            || lowerName.find("pointing stick") != std::string::npos) {
            return ClassifiedDeviceKind::Trackpoint;
        }
        return ClassifiedDeviceKind::Mouse;
    }
    if (hasTouch) {
        return ClassifiedDeviceKind::Touch;
    }
    if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_KEYBOARD) != 0) {
        return ClassifiedDeviceKind::Keyboard;
    }
    return ClassifiedDeviceKind::Other;
}

[[nodiscard]] const char* deviceKindName(ClassifiedDeviceKind kind) noexcept
{
    switch (kind) {
    case ClassifiedDeviceKind::Tablet:
        return "tablet";
    case ClassifiedDeviceKind::Touchpad:
        return "touchpad";
    case ClassifiedDeviceKind::Trackpoint:
        return "trackpoint";
    case ClassifiedDeviceKind::Touch:
        return "touch";
    case ClassifiedDeviceKind::Mouse:
        return "mouse";
    case ClassifiedDeviceKind::Keyboard:
        return "keyboard";
    case ClassifiedDeviceKind::Other:
    default:
        return "other";
    }
}
} // namespace

std::vector<InputDeviceInfo> LibinputManager::listDevices() const
{
    std::vector<InputDeviceInfo> result;
    result.reserve(m_devices.size());
    for (struct libinput_device* dev : m_devices) {
        if (!dev) {
            continue;
        }
        InputDeviceInfo info;
        const char* const sys = libinput_device_get_sysname(dev);
        const char* const name = libinput_device_get_name(dev);
        info.sysname = sys ? sys : "";
        info.name = name ? name : "";
        info.vendorId = libinput_device_get_id_vendor(dev);
        info.productId = libinput_device_get_id_product(dev);
        info.hasPointer = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_POINTER) != 0;
        info.hasKeyboard = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_KEYBOARD) != 0;
        info.hasTouch = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TOUCH) != 0;
        info.hasTablet = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TABLET_TOOL) != 0
            || libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TABLET_PAD) != 0;
        info.hasGesture = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_GESTURE) != 0;
        info.type = deviceKindName(classifyLibinputDevice(dev, info.name));
        result.push_back(std::move(info));
    }
    return result;
}

void LibinputManager::applyConfigToDevice(struct libinput_device* dev)
{
    if (!dev) {
        return;
    }

    const char* const rawName = libinput_device_get_name(dev);
    const std::string_view devName = rawName ? std::string_view(rawName) : std::string_view{};
    const std::uint32_t vendorId = libinput_device_get_id_vendor(dev);
    const std::uint32_t productId = libinput_device_get_id_product(dev);

    const ClassifiedDeviceKind kind = classifyLibinputDevice(dev, devName);
    const bool isTablet = (kind == ClassifiedDeviceKind::Tablet);
    const bool isTouchpad = (kind == ClassifiedDeviceKind::Touchpad);
    const bool isTrackpoint = (kind == ClassifiedDeviceKind::Trackpoint);
    const bool isMouse = (kind == ClassifiedDeviceKind::Mouse);
    const bool isTouch = (kind == ClassifiedDeviceKind::Touch);

    auto applyScrollMethod = [&](ScrollMethod method) {
        if (const std::uint32_t scrollMethods = libinput_device_config_scroll_get_methods(dev); scrollMethods != 0) {
            enum libinput_config_scroll_method want = LIBINPUT_CONFIG_SCROLL_NO_SCROLL;
            switch (method) {
            case ScrollMethod::TwoFinger:
                want = LIBINPUT_CONFIG_SCROLL_2FG;
                break;
            case ScrollMethod::Edge:
                want = LIBINPUT_CONFIG_SCROLL_EDGE;
                break;
            case ScrollMethod::OnButtonDown:
                want = LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN;
                break;
            case ScrollMethod::None:
            default:
                want = LIBINPUT_CONFIG_SCROLL_NO_SCROLL;
                break;
            }
            if (want == LIBINPUT_CONFIG_SCROLL_NO_SCROLL || (scrollMethods & static_cast<std::uint32_t>(want)) != 0) {
                (void)libinput_device_config_scroll_set_method(dev, want);
            }
        }
    };

    auto applyAccel = [&](AccelProfile profile, double speed) {
        if (libinput_device_config_accel_is_available(dev) != 0) {
            const std::uint32_t profiles = libinput_device_config_accel_get_profiles(dev);
            const enum libinput_config_accel_profile wantProf = (profile == AccelProfile::Flat)
                ? LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT
                : LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE;
            if ((profiles & static_cast<std::uint32_t>(wantProf)) != 0) {
                (void)libinput_device_config_accel_set_profile(dev, wantProf);
            }
            (void)libinput_device_config_accel_set_speed(dev, std::clamp(speed, -1.0, 1.0));
        }
    };

    auto applySendEvents = [&](SendEventsMode mode) {
        if (const std::uint32_t modes = libinput_device_config_send_events_get_modes(dev); modes != 0) {
            std::uint32_t wantMode = LIBINPUT_CONFIG_SEND_EVENTS_ENABLED;
            if (mode == SendEventsMode::Disabled) {
                wantMode = LIBINPUT_CONFIG_SEND_EVENTS_DISABLED;
            } else if (mode == SendEventsMode::DisabledOnExternalMouse) {
                wantMode = LIBINPUT_CONFIG_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE;
            }
            if (wantMode == LIBINPUT_CONFIG_SEND_EVENTS_ENABLED || (modes & wantMode) != 0) {
                (void)libinput_device_config_send_events_set_mode(dev, wantMode);
            }
        }
    };

    // Merge matching per-device overrides (in declaration order; later matching rule wins).
    InputDeviceOverride mergedOv;
    bool hasOverride = false;
    for (const InputDeviceOverride& rule : m_deviceConfigs.overrides) {
        if (!matchInputDeviceOverride(rule, devName, vendorId, productId)) {
            continue;
        }
        hasOverride = true;
        if (rule.accelSpeed) {
            mergedOv.accelSpeed = rule.accelSpeed;
        }
        if (rule.accelProfile) {
            mergedOv.accelProfile = rule.accelProfile;
        }
        if (rule.naturalScroll) {
            mergedOv.naturalScroll = rule.naturalScroll;
        }
        if (rule.leftHanded) {
            mergedOv.leftHanded = rule.leftHanded;
        }
        if (rule.middleEmulation) {
            mergedOv.middleEmulation = rule.middleEmulation;
        }
        if (rule.scrollFactor) {
            mergedOv.scrollFactor = rule.scrollFactor;
        }
        if (rule.scrollMethod) {
            mergedOv.scrollMethod = rule.scrollMethod;
        }
        if (rule.scrollButton) {
            mergedOv.scrollButton = rule.scrollButton;
        }
        if (rule.scrollButtonLock) {
            mergedOv.scrollButtonLock = rule.scrollButtonLock;
        }
        if (rule.tapToClick) {
            mergedOv.tapToClick = rule.tapToClick;
        }
        if (rule.disableWhileTyping) {
            mergedOv.disableWhileTyping = rule.disableWhileTyping;
        }
        if (rule.sendEventsMode) {
            mergedOv.sendEventsMode = rule.sendEventsMode;
        }
    }

    double resolvedScrollFactor = 1.0;

    if (isTouchpad) {
        TouchpadConfig tp = m_deviceConfigs.touchpad;
        if (hasOverride) {
            if (mergedOv.accelSpeed) {
                tp.accelSpeed = *mergedOv.accelSpeed;
            }
            if (mergedOv.accelProfile) {
                tp.accelProfile = *mergedOv.accelProfile;
            }
            if (mergedOv.naturalScroll) {
                tp.naturalScroll = *mergedOv.naturalScroll;
            }
            if (mergedOv.leftHanded) {
                tp.leftHanded = *mergedOv.leftHanded;
            }
            if (mergedOv.middleEmulation) {
                tp.middleEmulation = *mergedOv.middleEmulation;
            }
            if (mergedOv.scrollFactor) {
                tp.scrollFactor = *mergedOv.scrollFactor;
            }
            if (mergedOv.scrollMethod) {
                tp.scrollMethod = *mergedOv.scrollMethod;
            }
            if (mergedOv.tapToClick) {
                tp.tapToClick = *mergedOv.tapToClick;
            }
            if (mergedOv.disableWhileTyping) {
                tp.disableWhileTyping = *mergedOv.disableWhileTyping;
            }
            if (mergedOv.sendEventsMode) {
                tp.sendEventsMode = *mergedOv.sendEventsMode;
            }
        }
        resolvedScrollFactor = tp.scrollFactor;

        if (libinput_device_config_tap_get_finger_count(dev) > 0) {
            (void)libinput_device_config_tap_set_enabled(
                dev, tp.tapToClick ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
            (void)libinput_device_config_tap_set_drag_enabled(
                dev, tp.tapAndDrag ? LIBINPUT_CONFIG_DRAG_ENABLED : LIBINPUT_CONFIG_DRAG_DISABLED);
            (void)libinput_device_config_tap_set_drag_lock_enabled(
                dev, tp.tapDragLock ? LIBINPUT_CONFIG_DRAG_LOCK_ENABLED : LIBINPUT_CONFIG_DRAG_LOCK_DISABLED);
            (void)libinput_device_config_tap_set_button_map(
                dev, tp.tapButtonMap == TapButtonMap::Lmr ? LIBINPUT_CONFIG_TAP_MAP_LMR : LIBINPUT_CONFIG_TAP_MAP_LRM);
        }
        if (libinput_device_config_scroll_has_natural_scroll(dev) != 0) {
            (void)libinput_device_config_scroll_set_natural_scroll_enabled(dev, tp.naturalScroll ? 1 : 0);
        }
        if (libinput_device_config_dwt_is_available(dev) != 0) {
            (void)libinput_device_config_dwt_set_enabled(
                dev, tp.disableWhileTyping ? LIBINPUT_CONFIG_DWT_ENABLED : LIBINPUT_CONFIG_DWT_DISABLED);
        }
        if (libinput_device_config_middle_emulation_is_available(dev) != 0) {
            (void)libinput_device_config_middle_emulation_set_enabled(dev,
                                                                      tp.middleEmulation
                                                                          ? LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED
                                                                          : LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED);
        }
        applyScrollMethod(tp.scrollMethod);
        if (const std::uint32_t clickMethods = libinput_device_config_click_get_methods(dev); clickMethods != 0) {
            enum libinput_config_click_method want = LIBINPUT_CONFIG_CLICK_METHOD_NONE;
            switch (tp.clickMethod) {
            case ClickMethod::ButtonAreas:
                want = LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS;
                break;
            case ClickMethod::Clickfinger:
                want = LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER;
                break;
            case ClickMethod::None:
            default:
                want = LIBINPUT_CONFIG_CLICK_METHOD_NONE;
                break;
            }
            if (want == LIBINPUT_CONFIG_CLICK_METHOD_NONE || (clickMethods & static_cast<std::uint32_t>(want)) != 0) {
                (void)libinput_device_config_click_set_method(dev, want);
            }
        }
        applyAccel(tp.accelProfile, tp.accelSpeed);
        applySendEvents(tp.sendEventsMode);
        if (libinput_device_config_left_handed_is_available(dev) != 0) {
            (void)libinput_device_config_left_handed_set(dev, tp.leftHanded ? 1 : 0);
        }
    } else if (isMouse) {
        MouseConfig mc = m_deviceConfigs.mouse;
        SendEventsMode sendMode = SendEventsMode::Enabled;
        if (hasOverride) {
            if (mergedOv.accelSpeed) {
                mc.accelSpeed = *mergedOv.accelSpeed;
            }
            if (mergedOv.accelProfile) {
                mc.accelProfile = *mergedOv.accelProfile;
            }
            if (mergedOv.naturalScroll) {
                mc.naturalScroll = *mergedOv.naturalScroll;
            }
            if (mergedOv.leftHanded) {
                mc.leftHanded = *mergedOv.leftHanded;
            }
            if (mergedOv.middleEmulation) {
                mc.middleEmulation = *mergedOv.middleEmulation;
            }
            if (mergedOv.scrollFactor) {
                mc.scrollFactor = *mergedOv.scrollFactor;
            }
            if (mergedOv.scrollMethod) {
                mc.scrollMethod = *mergedOv.scrollMethod;
            }
            if (mergedOv.scrollButton) {
                mc.scrollButton = *mergedOv.scrollButton;
            }
            if (mergedOv.scrollButtonLock) {
                mc.scrollButtonLock = *mergedOv.scrollButtonLock;
            }
            if (mergedOv.sendEventsMode) {
                sendMode = *mergedOv.sendEventsMode;
            }
        }
        resolvedScrollFactor = mc.scrollFactor;
        applyAccel(mc.accelProfile, mc.accelSpeed);
        if (libinput_device_config_scroll_has_natural_scroll(dev) != 0) {
            (void)libinput_device_config_scroll_set_natural_scroll_enabled(dev, mc.naturalScroll ? 1 : 0);
        }
        if (libinput_device_config_left_handed_is_available(dev) != 0) {
            (void)libinput_device_config_left_handed_set(dev, mc.leftHanded ? 1 : 0);
        }
        if (libinput_device_config_middle_emulation_is_available(dev) != 0) {
            (void)libinput_device_config_middle_emulation_set_enabled(dev,
                                                                      mc.middleEmulation
                                                                          ? LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED
                                                                          : LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED);
        }
        applyScrollMethod(mc.scrollMethod);
        const std::uint32_t scrollBtn =
            (mc.scrollButton != 0) ? mc.scrollButton : libinput_device_config_scroll_get_default_button(dev);
        if (scrollBtn != 0) {
            (void)libinput_device_config_scroll_set_button(dev, scrollBtn);
        }
        (void)libinput_device_config_scroll_set_button_lock(dev,
                                                            mc.scrollButtonLock
                                                                ? LIBINPUT_CONFIG_SCROLL_BUTTON_LOCK_ENABLED
                                                                : LIBINPUT_CONFIG_SCROLL_BUTTON_LOCK_DISABLED);
        applySendEvents(sendMode);
    } else if (isTrackpoint) {
        TrackpointConfig tr = m_deviceConfigs.trackpoint;
        ScrollMethod scrollMethod = ScrollMethod::OnButtonDown;
        std::optional<bool> leftHanded;
        std::optional<bool> middleEmulation;
        SendEventsMode sendMode = SendEventsMode::Enabled;
        if (hasOverride) {
            if (mergedOv.accelSpeed) {
                tr.accelSpeed = *mergedOv.accelSpeed;
            }
            if (mergedOv.accelProfile) {
                tr.accelProfile = *mergedOv.accelProfile;
            }
            if (mergedOv.naturalScroll) {
                tr.naturalScroll = *mergedOv.naturalScroll;
            }
            if (mergedOv.leftHanded) {
                leftHanded = *mergedOv.leftHanded;
            }
            if (mergedOv.middleEmulation) {
                middleEmulation = *mergedOv.middleEmulation;
            }
            if (mergedOv.scrollFactor) {
                tr.scrollFactor = *mergedOv.scrollFactor;
            }
            if (mergedOv.scrollMethod) {
                scrollMethod = *mergedOv.scrollMethod;
            }
            if (mergedOv.scrollButton) {
                tr.scrollButton = *mergedOv.scrollButton;
            }
            if (mergedOv.scrollButtonLock) {
                tr.scrollButtonLock = *mergedOv.scrollButtonLock;
            }
            if (mergedOv.sendEventsMode) {
                sendMode = *mergedOv.sendEventsMode;
            }
        }
        resolvedScrollFactor = tr.scrollFactor;
        applyAccel(tr.accelProfile, tr.accelSpeed);
        if (libinput_device_config_scroll_has_natural_scroll(dev) != 0) {
            (void)libinput_device_config_scroll_set_natural_scroll_enabled(dev, tr.naturalScroll ? 1 : 0);
        }
        if (libinput_device_config_left_handed_is_available(dev) != 0) {
            (void)libinput_device_config_left_handed_set(dev, leftHanded.value_or(false) ? 1 : 0);
        }
        if (libinput_device_config_middle_emulation_is_available(dev) != 0) {
            (void)libinput_device_config_middle_emulation_set_enabled(dev,
                                                                      middleEmulation.value_or(false)
                                                                          ? LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED
                                                                          : LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED);
        }
        applyScrollMethod(scrollMethod);
        const std::uint32_t trScrollBtn =
            (tr.scrollButton != 0) ? tr.scrollButton : libinput_device_config_scroll_get_default_button(dev);
        if (trScrollBtn != 0) {
            (void)libinput_device_config_scroll_set_button(dev, trScrollBtn);
        }
        (void)libinput_device_config_scroll_set_button_lock(dev,
                                                            tr.scrollButtonLock
                                                                ? LIBINPUT_CONFIG_SCROLL_BUTTON_LOCK_ENABLED
                                                                : LIBINPUT_CONFIG_SCROLL_BUTTON_LOCK_DISABLED);
        applySendEvents(sendMode);
    } else if (isTouch) {
        if (libinput_device_config_calibration_has_matrix(dev) != 0) {
            const bool matrixValid = m_deviceConfigs.touch.hasCalibrationMatrix
                && std::all_of(m_deviceConfigs.touch.calibrationMatrix.begin(),
                               m_deviceConfigs.touch.calibrationMatrix.end(), [](float v) {
                                   return std::isfinite(v);
                               });
            if (matrixValid) {
                (void)libinput_device_config_calibration_set_matrix(dev,
                                                                    m_deviceConfigs.touch.calibrationMatrix.data());
            } else {
                float defaultMat[6]{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
                (void)libinput_device_config_calibration_get_default_matrix(dev, defaultMat);
                (void)libinput_device_config_calibration_set_matrix(dev, defaultMat);
            }
        }
        const SendEventsMode sendMode =
            (hasOverride && mergedOv.sendEventsMode) ? *mergedOv.sendEventsMode : SendEventsMode::Enabled;
        applySendEvents(sendMode);
    }

    // Left-handed mode, send-events, and calibration matrix for drawing tablets.
    // Avoid applying left-handed 180-degree rotation twice when both APIs are available.
    if (isTablet) {
        TabletConfig tabCfg = m_deviceConfigs.tablet;
        if (hasOverride && mergedOv.leftHanded) {
            tabCfg.leftHanded = *mergedOv.leftHanded;
        }
        const SendEventsMode sendMode =
            (hasOverride && mergedOv.sendEventsMode) ? *mergedOv.sendEventsMode : SendEventsMode::Enabled;
        applySendEvents(sendMode);
        const bool hasLeftHanded = libinput_device_config_left_handed_is_available(dev) != 0;
        if (hasLeftHanded) {
            (void)libinput_device_config_left_handed_set(dev, tabCfg.leftHanded ? 1 : 0);
        }
        if (libinput_device_config_calibration_has_matrix(dev) != 0) {
            TabletConfig matrixCfg = tabCfg;
            if (hasLeftHanded) {
                matrixCfg.leftHanded = false;
            }
            const std::array<float, 6> matrix = computeTabletCalibrationMatrix(matrixCfg);
            (void)libinput_device_config_calibration_set_matrix(dev, matrix.data());
        }
    }

    m_deviceScrollFactor[dev] = std::isfinite(resolvedScrollFactor) ? std::clamp(resolvedScrollFactor, 0.1, 10.0) : 1.0;
}

void LibinputManager::onDeviceAdded(struct libinput_device* dev)
{
    if (!dev || !m_compositor) {
        return;
    }
    if (std::find(m_devices.begin(), m_devices.end(), dev) == m_devices.end()) {
        libinput_device_ref(dev);
        m_devices.push_back(dev);
        m_compositor->notifyStateChanged(StatePart::InputDevices);
    }
    applyConfigToDevice(dev);

    const char* const name = libinput_device_get_name(dev);
    const char* const sysname = libinput_device_get_sysname(dev);
    const std::string devPath = sysname ? (std::string("/dev/input/") + sysname) : std::string{};
    struct libinput_device_group* const devGroup = libinput_device_get_device_group(dev);

    if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TABLET_TOOL) != 0) {
        TabletDeviceInfo info;
        info.id = m_nextTabletId++;
        info.name = name ? name : "Tablet";
        info.vendorId = libinput_device_get_id_vendor(dev);
        info.productId = libinput_device_get_id_product(dev);
        info.path = devPath;
        m_deviceToTabletId[dev] = info.id;
        if (devGroup) {
            m_groupToTabletId[devGroup] = info.id;
        }
        m_compositor->addTabletDevice(info);
    }

    if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TABLET_PAD) != 0) {
        TabletPadInfo pad;
        pad.id = m_nextPadId++;
        pad.path = devPath;
        pad.buttonCount = static_cast<std::uint32_t>(std::max(0, libinput_device_tablet_pad_get_num_buttons(dev)));
        if (const auto tabIt = m_deviceToTabletId.find(dev); tabIt != m_deviceToTabletId.end()) {
            pad.tabletId = tabIt->second;
        } else if (devGroup) {
            if (const auto grpIt = m_groupToTabletId.find(devGroup); grpIt != m_groupToTabletId.end()) {
                pad.tabletId = grpIt->second;
            }
        }
        auto& ringMap = m_padRingMap[dev];
        auto& stripMap = m_padStripMap[dev];
        ringMap.clear();
        stripMap.clear();
        const int numGroups = libinput_device_tablet_pad_get_num_mode_groups(dev);
        for (int g = 0; g < numGroups; ++g) {
            struct libinput_tablet_pad_mode_group* const mg = libinput_device_tablet_pad_get_mode_group(dev, g);
            if (!mg) {
                continue;
            }
            const std::uint32_t groupIndex = static_cast<std::uint32_t>(pad.groups.size());
            TabletPadGroupInfo gInfo;
            gInfo.modeCount = std::max<std::uint32_t>(1, libinput_tablet_pad_mode_group_get_num_modes(mg));
            gInfo.activeMode = libinput_tablet_pad_mode_group_get_mode(mg);
            for (std::uint32_t b = 0; b < pad.buttonCount; ++b) {
                if (libinput_tablet_pad_mode_group_has_button(mg, b) != 0) {
                    gInfo.buttons.push_back(b);
                }
            }
            const int rings = libinput_device_tablet_pad_get_num_rings(dev);
            for (int r = 0; r < rings; ++r) {
                const auto rawRing = static_cast<std::uint32_t>(r);
                if (libinput_tablet_pad_mode_group_has_ring(mg, rawRing) != 0) {
                    ringMap[rawRing] = PadControlLoc{groupIndex, gInfo.ringCount};
                    ++gInfo.ringCount;
                }
            }
            const int strips = libinput_device_tablet_pad_get_num_strips(dev);
            for (int s = 0; s < strips; ++s) {
                const auto rawStrip = static_cast<std::uint32_t>(s);
                if (libinput_tablet_pad_mode_group_has_strip(mg, rawStrip) != 0) {
                    stripMap[rawStrip] = PadControlLoc{groupIndex, gInfo.stripCount};
                    ++gInfo.stripCount;
                }
            }
            pad.groups.push_back(std::move(gInfo));
        }
        m_deviceToPadId[dev] = pad.id;
        m_compositor->addTabletPad(pad);
    }
}

void LibinputManager::onDeviceRemoved(struct libinput_device* dev)
{
    if (!dev) {
        return;
    }
    m_deviceScrollFactor.erase(dev);
    m_padRingMap.erase(dev);
    m_padStripMap.erase(dev);
    if (const auto padIt = m_deviceToPadId.find(dev); padIt != m_deviceToPadId.end()) {
        if (m_compositor) {
            m_compositor->removeTabletPad(padIt->second);
        }
        m_deviceToPadId.erase(padIt);
    }
    if (const auto tabIt = m_deviceToTabletId.find(dev); tabIt != m_deviceToTabletId.end()) {
        if (struct libinput_device_group* const devGroup = libinput_device_get_device_group(dev)) {
            if (const auto grpIt = m_groupToTabletId.find(devGroup);
                grpIt != m_groupToTabletId.end() && grpIt->second == tabIt->second) {
                m_groupToTabletId.erase(grpIt);
            }
        }
        if (m_compositor) {
            m_compositor->removeTabletDevice(tabIt->second);
        }
        m_deviceToTabletId.erase(tabIt);
    }
    if (const auto it = std::find(m_devices.begin(), m_devices.end(), dev); it != m_devices.end()) {
        libinput_device_unref(*it);
        m_devices.erase(it);
        if (m_compositor) {
            m_compositor->notifyStateChanged(StatePart::InputDevices);
        }
    }
}

std::uint32_t LibinputManager::ensureTabletToolId(struct libinput_tablet_tool* tool)
{
    if (!tool || !m_compositor) {
        return 0;
    }
    if (const auto it = m_toolToId.find(tool); it != m_toolToId.end()) {
        return it->second;
    }
    libinput_tablet_tool_ref(tool);
    TabletToolInfo info;
    info.id = m_nextToolId++;
    switch (libinput_tablet_tool_get_type(tool)) {
    case LIBINPUT_TABLET_TOOL_TYPE_ERASER:
        info.type = ZWP_TABLET_TOOL_V2_TYPE_ERASER;
        break;
    case LIBINPUT_TABLET_TOOL_TYPE_BRUSH:
        info.type = ZWP_TABLET_TOOL_V2_TYPE_BRUSH;
        break;
    case LIBINPUT_TABLET_TOOL_TYPE_PENCIL:
        info.type = ZWP_TABLET_TOOL_V2_TYPE_PENCIL;
        break;
    case LIBINPUT_TABLET_TOOL_TYPE_AIRBRUSH:
        info.type = ZWP_TABLET_TOOL_V2_TYPE_AIRBRUSH;
        break;
    case LIBINPUT_TABLET_TOOL_TYPE_MOUSE:
        info.type = ZWP_TABLET_TOOL_V2_TYPE_MOUSE;
        break;
    case LIBINPUT_TABLET_TOOL_TYPE_LENS:
        info.type = ZWP_TABLET_TOOL_V2_TYPE_LENS;
        break;
    case LIBINPUT_TABLET_TOOL_TYPE_PEN:
    default:
        info.type = ZWP_TABLET_TOOL_V2_TYPE_PEN;
        break;
    }
    info.hardwareSerial = libinput_tablet_tool_get_serial(tool);
    info.hardwareIdWacom = libinput_tablet_tool_get_tool_id(tool);
    if (libinput_tablet_tool_has_tilt(tool) != 0) {
        info.capabilities |= TabletCapTilt;
    }
    if (libinput_tablet_tool_has_distance(tool) != 0) {
        info.capabilities |= TabletCapDistance;
    }
    if (libinput_tablet_tool_has_rotation(tool) != 0) {
        info.capabilities |= TabletCapRotation;
    }
    if (libinput_tablet_tool_has_slider(tool) != 0) {
        info.capabilities |= TabletCapSlider;
    }
    if (libinput_tablet_tool_has_wheel(tool) != 0) {
        info.capabilities |= TabletCapWheel;
    }
    if (libinput_tablet_tool_has_pressure(tool) != 0) {
        info.capabilities |= TabletCapPressure;
    }
    m_toolToId.emplace(tool, info.id);
    m_compositor->addTabletTool(info);
    return info.id;
}

} // namespace Phosphor
