// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace Phosphor {

/// Callback invoked when libseat activates or deactivates this VT session.
struct SeatSessionCallbacks
{
    void* userData = nullptr;
    void (*onEnableSeat)(void* userData) = nullptr;
    void (*onDisableSeat)(void* userData) = nullptr;
};

/// Abstract seat/session operations seam.
/// The production implementation uses libseat, and unit tests inject a mock.
class ISeatOps
{
public:
    ISeatOps() = default;
    virtual ~ISeatOps() = default;

    ISeatOps(const ISeatOps&) = delete;
    ISeatOps& operator=(const ISeatOps&) = delete;

    [[nodiscard]] virtual bool open(const SeatSessionCallbacks& callbacks) = 0;
    virtual void close() = 0;

    [[nodiscard]] virtual int fd() const noexcept = 0;
    [[nodiscard]] virtual std::string seatName() const = 0;
    [[nodiscard]] virtual bool dispatch(int timeoutMs) = 0;

    [[nodiscard]] virtual int openDevice(const char* path, int& outFd) = 0;
    virtual bool closeDevice(int deviceId) = 0;
    virtual bool acknowledgeDisable() = 0;
    virtual bool switchSession(int vtNumber) = 0;
};

[[nodiscard]] std::unique_ptr<ISeatOps> createRealSeatOps();

/**
 * @brief libseat session wrapper managing DRM/input device fds and VT switches.
 */
class SeatSession
{
public:
    explicit SeatSession(std::unique_ptr<ISeatOps> ops = nullptr);
    ~SeatSession();

    SeatSession(const SeatSession&) = delete;
    SeatSession& operator=(const SeatSession&) = delete;

    [[nodiscard]] bool start(const SeatSessionCallbacks& callbacks);
    void stop();

    [[nodiscard]] bool isOpen() const noexcept
    {
        return m_open;
    }

    [[nodiscard]] bool isActive() const noexcept
    {
        return m_active;
    }

    [[nodiscard]] int fd() const noexcept;
    [[nodiscard]] std::string seatName() const;

    /// Dispatch pending libseat events without blocking (timeoutMs = 0).
    [[nodiscard]] bool dispatch(int timeoutMs = 0);

    /// Wait up to @p timeoutMs for the initial enable_seat event after start().
    [[nodiscard]] bool waitForActive(int timeoutMs);

    /// Open a DRM or input device through libseat. Returns deviceId >= 0 on success.
    [[nodiscard]] int openDevice(const char* path, int& outFd);
    bool closeDevice(int deviceId);

    /// Request a VT switch (1-based VT number, for example Ctrl+Alt+F2 -> 2).
    bool switchSession(int vtNumber);

    /// Acknowledge a disable_seat event after suspending DRM and input devices.
    bool acknowledgeDisable();

private:
    static void handleEnableSeat(void* userData);
    static void handleDisableSeat(void* userData);

    std::unique_ptr<ISeatOps> m_ops;
    SeatSessionCallbacks m_userCallbacks{};
    bool m_open = false;
    bool m_active = false;
};

} // namespace Phosphor
