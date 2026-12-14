// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>

struct libinput;
struct libinput_event;
struct udev;

namespace Phosphor {

class Compositor;
class SeatSession;

/// Special compositor-level session hotkey action intercepted before client delivery.
enum class SessionHotkeyKind : std::uint8_t {
    None = 0,
    SwitchVt = 1,
    EmergencyQuit = 2,
};

struct SessionHotkeyAction
{
    SessionHotkeyKind kind = SessionHotkeyKind::None;
    int vtNumber = 0; ///< 1..12 when kind == SwitchVt
};

/// Pure evdev key-chord tracker for VT switch (`Ctrl+Alt+F1..F12`) and
/// emergency quit (`Ctrl+Alt+Backspace`).
class SessionHotkeyTracker
{
public:
    /// Update held modifier state and return any triggered session hotkey action.
    [[nodiscard]] SessionHotkeyAction onKey(std::uint32_t evdevKeycode, bool pressed) noexcept;

    /// Clear tracked modifier state (for example on VT switch suspend).
    void reset() noexcept;

    [[nodiscard]] bool ctrlHeld() const noexcept
    {
        return m_leftCtrl || m_rightCtrl;
    }

    [[nodiscard]] bool altHeld() const noexcept
    {
        return m_leftAlt || m_rightAlt;
    }

private:
    bool m_leftCtrl = false;
    bool m_rightCtrl = false;
    bool m_leftAlt = false;
    bool m_rightAlt = false;
};

/// Callbacks invoked when libinput intercepts a session-level hotkey.
struct LibinputSessionCallbacks
{
    void* userData = nullptr;
    void (*onSwitchVt)(void* userData, int vtNumber) = nullptr;
    void (*onEmergencyQuit)(void* userData) = nullptr;
};

/**
 * @brief libinput udev input manager opening evdev devices via SeatSession.
 *
 * Routes keyboard and pointer events directly into Compositor::inject*, while
 * intercepting VT switch (Ctrl+Alt+F1..F12) and emergency quit
 * (Ctrl+Alt+Backspace) before client delivery.
 */
class LibinputManager
{
public:
    LibinputManager() = default;
    ~LibinputManager();

    LibinputManager(const LibinputManager&) = delete;
    LibinputManager& operator=(const LibinputManager&) = delete;

    [[nodiscard]] bool start(Compositor& compositor, SeatSession& seat, struct udev* udevHandle,
                             const std::string& seatName, const LibinputSessionCallbacks& callbacks);
    void stop();

    [[nodiscard]] int fd() const noexcept;
    [[nodiscard]] bool dispatch();

    void suspend();
    [[nodiscard]] bool resume();

private:
    static int openRestricted(const char* path, int flags, void* userData);
    static void closeRestricted(int fd, void* userData);

    void handleEvent(struct libinput_event* ev);

    Compositor* m_compositor = nullptr;
    SeatSession* m_seat = nullptr;
    struct libinput* m_libinput = nullptr;
    LibinputSessionCallbacks m_callbacks{};
    SessionHotkeyTracker m_hotkeys;
    std::unordered_set<std::uint32_t> m_swallowedKeys;
    std::unordered_map<int, int> m_fdToSeatDeviceId;
    bool m_suspended = false;
};

} // namespace Phosphor
