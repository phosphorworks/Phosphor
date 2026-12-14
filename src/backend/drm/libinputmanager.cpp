// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/drm/LibinputManager.h>
#include <backend/drm/SeatSession.h>
#include <core/Compositor.h>

#include <fcntl.h>
#include <libinput.h>
#include <linux/input-event-codes.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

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
        if (hasVert) {
            vertVal = libinput_event_pointer_get_scroll_value(ptr, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL);
            if (!isWheel && std::abs(vertVal) < 1e-6) {
                vertStop = true;
            } else if (isWheel) {
                vertV120 = static_cast<std::int32_t>(std::lround(
                    libinput_event_pointer_get_scroll_value_v120(ptr, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL)));
            }
        }

        double horizVal = 0.0;
        std::int32_t horizV120 = 0;
        bool horizStop = false;
        if (hasHoriz) {
            horizVal = libinput_event_pointer_get_scroll_value(ptr, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL);
            if (!isWheel && std::abs(horizVal) < 1e-6) {
                horizStop = true;
            } else if (isWheel) {
                horizV120 = static_cast<std::int32_t>(std::lround(
                    libinput_event_pointer_get_scroll_value_v120(ptr, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL)));
            }
        }

        m_compositor->injectPointerScrollGroup(timeMs, source, hasVert, vertVal, isWheel, vertV120, vertStop, hasHoriz,
                                               horizVal, isWheel, horizV120, horizStop);
        break;
    }
    default:
        break;
    }
}

} // namespace Phosphor
